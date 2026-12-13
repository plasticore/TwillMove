// A fixed-length tape: one main buffer and an equal undo snapshot, both 48 kHz stereo float.
//
// The control thread allocates the two buffers once, when the deck opens, and hands them over by
// pointer. The audio thread never allocates, locks or waits, and the control thread reclaims them
// only after the audio thread has published that it let go (the same request/acknowledge discipline
// MusicCapture uses for its pinned reader).
//
// The tape's grid is the song's. An armed deck begins writing at the first frame of the next bar
// head, closes its loop after the requested number of bars, and then plays. An overdub copies the
// main buffer into the undo buffer a fixed budget per callback, then mixes new input into the main
// buffer for one pass of the loop. Undo swaps the two buffers: it costs nothing and is exact.
//
// Varispeed (0.5x / 1.0x / 2.0x) and reverse are read modes: they move the head at a different rate
// or in the other direction, and never change what is recorded. An overdub needs its mix position
// to be a whole frame at the head, so it only starts at 1.0x forward, and the head is latched there
// until the pass is over.
//
// Nothing here changes what the engine plays until a deck is open. A closed deck writes nothing and
// adds nothing to the output.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>

namespace twill {

class TapeDeck {
 public:
  static constexpr size_t kSampleRate = 48000, kChannels = 2;
  static constexpr size_t kMainFrames = 30 * kSampleRate;  // maximum; UI allocates only the selected length
  static constexpr size_t kUndoFrames = kMainFrames;      // same actual length as main
  static constexpr size_t kExtFrames = 8192;               // the external input mailbox, in frames
  // Main -> undo never blocks the callback: a fixed budget of frames per callback, so a 15 s
  // snapshot takes about a quarter of a second of audio callbacks and no single one is long.
  static constexpr size_t kCopyPerCallback = 16384;

  enum class State : uint8_t {
    Closed = 0,   // no buffers adopted
    Empty,        // buffers adopted, nothing on the tape yet
    Armed,        // waiting for the next bar head
    Recording,    // writing the tape from its first frame
    Playing,      // the loop is closed and playing
    OverdubCopy,  // main -> undo, before any new input is mixed
    Overdub,      // new input mixed into the tape
  };
  enum class Source : uint8_t { MasterPerf = 0, MixExtIn, SoloTrack };
  enum class Action : uint8_t { None = 0, Arm, Overdub, Undo, Cancel };
  // Varispeed is a read mode: the tape plays at half, normal or double rate, and its pitch follows
  // the rate. At 1.0x forward a position is always a whole frame, so playback is bit-exact; the
  // other rates interpolate linearly, which at 2.0x aliases and is the lo-fi grain.
  enum class Speed : uint8_t { Half = 0, Normal = 1, Double = 2 };
  static constexpr int kPosShift = 16;         // a tape position is 1/65536 of a frame
  static constexpr int64_t kOne = int64_t(1) << kPosShift;
  static constexpr size_t kWaveBuckets = 256;  // stereo peaks published by the sole PCM writer
  static constexpr size_t kLiveBuckets = 128;  // the overdub's live waveform, across the tape

  // ---- control thread ----
  // Hands over the two buffers. `tape_frames` must be within kMainFrames. Refuses while a deck is
  // open or a handover has not been acknowledged; the buffers stay the caller's until then.
  bool open(Source source, size_t tape_frames, uint64_t bar_ticks, uint64_t solo_track,
            float* main, float* undo, uint64_t solo_reset = 0) noexcept {
    if (state() != State::Closed || !main || !undo || main == undo || control_read_ ||
        open_request_.load(std::memory_order_relaxed) != open_ack_id_.load(std::memory_order_acquire) ||
        close_pending()) return false;
    if (!tape_frames || tape_frames > kMainFrames || !bar_ticks) return false;
    pending_source_ = source;
    pending_frames_ = tape_frames;
    pending_bar_ticks_ = bar_ticks;
    pending_solo_ = solo_track;
    pending_solo_reset_ = solo_reset;
    pending_main_ = main;
    pending_undo_ = undo;
    open_request_.store(next_id_++, std::memory_order_release);
    return true;
  }
  // Asks the audio thread to let go. The caller may free the buffers once state() is Closed again.
  bool close() noexcept {
    if (state() == State::Closed || control_read_ || action_pending() || close_pending()) return false;
    close_request_.store(next_id_++, std::memory_order_release);
    return true;
  }
  bool act(Action action) noexcept {
    if (control_read_ || action_pending() || close_pending()) return false;
    const State st = state();
    const bool valid = (action == Action::Arm && st == State::Empty) ||
        (action == Action::Cancel && st == State::Armed) ||
        (action == Action::Overdub && can_overdub()) ||
        (action == Action::Undo && (st == State::OverdubCopy || st == State::Overdub ||
                                   (st == State::Playing && undo_available())));
    if (!valid) return false;
    action_kind_.store(uint8_t(action), std::memory_order_relaxed);
    action_id_.store(next_id_++, std::memory_order_release);
    return true;
  }
  // The audio thread's published state, and what it last recorded.
  State state() const noexcept { return State(published_.load(std::memory_order_acquire)); }
  bool open_ack() const noexcept { return state() != State::Closed; }
  // The frame the current take started at, on the engine's 48 kHz clock, and the song ticks the
  // transport had played there. Both stay valid until the next take.
  uint64_t first_frame() const noexcept { return first_frame_.load(std::memory_order_acquire); }
  double start_ticks() const noexcept { return start_ticks_.load(std::memory_order_acquire); }
  size_t tape_frames() const noexcept { return tape_frames_.load(std::memory_order_acquire); }
  Source source() const noexcept { return Source(source_.load(std::memory_order_acquire)); }
  bool undo_available() const noexcept { return undo_valid_.load(std::memory_order_acquire); }
  uint64_t content_version() const noexcept { return version_.load(std::memory_order_acquire); }
  // Waveforms never share the underlying PCM. The audio writer publishes small atomic envelopes.
  float wave_peak(size_t channel, size_t bucket) const noexcept {
    if (channel >= kChannels || bucket >= kWaveBuckets) return 0.f;
    return wave_public_[channel][bucket].load(std::memory_order_relaxed);
  }
  // Varispeed and reverse change what the tape plays, never what it records. Both refuse while an
  // overdub is in flight: its mix position is fixed at 1.0x forward.
  bool set_speed(Speed speed) noexcept {
    if (control_read_ || action_pending() || close_pending() ||
        state() == State::OverdubCopy || state() == State::Overdub) return false;
    speed_.store(uint8_t(speed), std::memory_order_release);
    return true;
  }
  bool set_reverse(bool reverse) noexcept {
    if (control_read_ || action_pending() || close_pending() ||
        state() == State::OverdubCopy || state() == State::Overdub) return false;
    reverse_.store(reverse, std::memory_order_release);
    return true;
  }
  Speed speed() const noexcept { return Speed(speed_.load(std::memory_order_acquire)); }
  bool reverse() const noexcept { return reverse_.load(std::memory_order_acquire); }
  // An overdub mixes new input at the tape head, so it needs that head at 1.0x forward.
  bool can_overdub() const noexcept {
    return state() == State::Playing && speed() == Speed::Normal && !reverse();
  }
  // Read the acknowledgement before state: a just-accepted overdub may still
  // present as Playing until the audio callback starts its copy.
  bool take_in_progress() const noexcept {
    if (action_pending()) return true;
    const auto s = state();
    return s == State::Armed || s == State::Recording || s == State::OverdubCopy || s == State::Overdub;
  }
  // The tape frame being read, for the playhead.
  size_t playhead() const noexcept { return playhead_.load(std::memory_order_acquire); }
  bool live_active() const noexcept { return live_active_.load(std::memory_order_acquire); }
  // The peak of what the current overdub has mixed into each bucket of the tape.
  float live_peak(size_t bucket) const noexcept {
    return bucket < kLiveBuckets ? live_[bucket].load(std::memory_order_acquire) : 0.0f;
  }
  // What a Drop writes at the current speed and direction: one pass of the tape, as heard.
  size_t rendered_frames() const noexcept {
    const size_t tape = tape_frames_.load(std::memory_order_acquire);
    if (!tape) return 0;
    const auto rate = uint64_t(rate_of(speed()));
    return size_t(((uint64_t(tape) << kPosShift) + rate - 1) / rate);
  }
  // Control-thread lease. After request, AUDIO must acknowledge a quiescent tape at a callback
  // boundary. Until release, the pointer, samples, play mode and version are immutable; ordinary
  // playback continues. No waiting, allocation, capture copying or file I/O in the audio handoff.
  uint64_t request_read() noexcept {
    if (control_read_ || action_pending() || close_pending() || state() != State::Playing) return 0;
    control_read_ = next_id_++;
    read_request_.store(control_read_, std::memory_order_release);
    return control_read_;
  }
  bool read_ready(uint64_t token) const noexcept {
    return token && token == control_read_ && granted_.load(std::memory_order_acquire) == token;
  }
  uint64_t read_version(uint64_t token) const noexcept {
    return read_ready(token) ? content_version() : 0;
  }
  void release_read(uint64_t token) noexcept {
    if (!token || token != control_read_) return;
    released_.store(token, std::memory_order_release);
    control_read_ = 0;
  }
  // Copy an immutable source or render a pass in the current fixed speed and direction.
  // An unacknowledged/released lease never grants a pointer to callers.
  bool copy_read(uint64_t token, float* out, size_t frames) const noexcept {
    if (!read_ready(token) || !out || !frames || frames != tape_frames()) return false;
    std::memcpy(out, main_.load(std::memory_order_relaxed), frames * kChannels * sizeof(float));
    return true;
  }
  bool render_read(uint64_t token, float* out, size_t frames) const noexcept {
    if (!read_ready(token) || !out || !frames || frames != rendered_frames()) return false;
    const float* main = main_.load(std::memory_order_relaxed);
    const size_t tape = tape_frames();
    if (speed() == Speed::Normal && !reverse()) return copy_read(token, out, frames);
    const int64_t span = int64_t(tape) << kPosShift;
    const int64_t step = reverse() ? -rate_of(speed()) : rate_of(speed());
    int64_t at = 0;
    for (size_t i = 0; i < frames; ++i) {
      if ((at & (kOne - 1)) == 0) {
        const auto idx = size_t(at >> kPosShift);
        out[2 * i] = main[2 * idx]; out[2 * i + 1] = main[2 * idx + 1];
      } else {
        out[2 * i] = out[2 * i + 1] = 0.f;
        read_at(main, tape, at, out + 2 * i);
      }
      at = wrap(at + step, span);
    }
    return true;
  }

  // The external input mailbox: the control thread pushes what the device heard, the audio thread
  // takes it. Frame-level jitter, never sample-accurate; a full mailbox drops the newest frames.
  size_t ext_push(const float* stereo, size_t frames) noexcept {
    if (!stereo || !frames || state() == State::Closed || close_pending() ||
        source() != Source::MixExtIn) return 0;
    const uint64_t w = ext_written_.load(std::memory_order_relaxed);
    const uint64_t r = ext_read_.load(std::memory_order_acquire);
    const size_t n = std::min(frames, kExtFrames - size_t(w - r));
    for (size_t i = 0; i < n; ++i) {
      const size_t at = size_t(w + i) & (kExtFrames - 1);
      ext_[2 * at] = stereo[2 * i];
      ext_[2 * at + 1] = stereo[2 * i + 1];
    }
    ext_written_.store(w + n, std::memory_order_release);
    return n;
  }

  // ---- audio thread ----
  // Once per callback, before any audio: adopt or release the buffers, apply the pending action, and
  // run a slice of the main -> undo copy.
  void audio_boundary() noexcept {
    // Release first: once the UI has finished a copy, its subsequent control may be accepted at
    // this very boundary. The audio thread never waits for a reader.
    const uint64_t released = released_.load(std::memory_order_acquire);
    if (rt_read_ && released >= rt_read_) rt_read_ = 0;
    const uint64_t open = open_request_.load(std::memory_order_acquire);
    if (open && open != open_seen_ && state_ == State::Closed) {
      open_seen_ = open;
      main_.store(pending_main_, std::memory_order_relaxed);
      undo_.store(pending_undo_, std::memory_order_relaxed);
      source_.store(uint8_t(pending_source_), std::memory_order_relaxed);
      tape_frames_.store(pending_frames_, std::memory_order_relaxed);
      bar_ticks_ = pending_bar_ticks_;
      solo_track_.store(pending_solo_, std::memory_order_relaxed);
      solo_reset_.store(pending_solo_reset_, std::memory_order_relaxed);
      ext_read_.store(ext_written_.load(std::memory_order_acquire), std::memory_order_release);
      working_wave_ = {};
      publish_wave();
      arm_turn_ = kUnsetTurn;
      undo_valid_.store(false, std::memory_order_relaxed);
      playback_from_ = 0;
      pos_ = 0;
      playhead_.store(0, std::memory_order_relaxed);
      live_active_.store(false, std::memory_order_relaxed);
      set(State::Empty);
      open_ack_id_.store(open, std::memory_order_release);
    }
    const uint64_t close = close_request_.load(std::memory_order_acquire);
    if (close && close != close_seen_ && !rt_read_) {
      close_seen_ = close;
      main_.store(nullptr, std::memory_order_relaxed);
      undo_.store(nullptr, std::memory_order_relaxed);
      tape_frames_.store(0, std::memory_order_relaxed);
      undo_valid_.store(false, std::memory_order_relaxed);
      ext_read_.store(ext_written_.load(std::memory_order_acquire), std::memory_order_release);
      live_active_.store(false, std::memory_order_relaxed);
      set(State::Closed);
      close_ack_id_.store(close, std::memory_order_release);
    }
    const uint64_t id = action_id_.load(std::memory_order_acquire);
    if (id != action_seen_ && !rt_read_) {
      action_seen_ = id;
      apply(Action(action_kind_.load(std::memory_order_relaxed)));
      action_ack_.store(id, std::memory_order_release);
    }
    const auto req = read_request_.load(std::memory_order_acquire);
    if (req != read_seen_) {
      if (req <= released) {
        read_seen_ = req;  // cancelled before adoption
      } else if (state_ == State::Playing && !rt_read_) {
        read_seen_ = rt_read_ = req;
        granted_.store(req, std::memory_order_release);
      }
    }
    if (state_ == State::OverdubCopy) {
      float* main = main_.load(std::memory_order_relaxed);
      float* undo = undo_.load(std::memory_order_relaxed);
      const size_t n = std::min(kCopyPerCallback, tape_frames_.load(std::memory_order_relaxed) - copy_done_);
      if (main && undo && n)
        std::memcpy(undo + kChannels * copy_done_, main + kChannels * copy_done_,
                    kChannels * sizeof(float) * n);
      copy_done_ += n;
      if (copy_done_ >= tape_frames_.load(std::memory_order_relaxed)) {
        undo_valid_.store(true, std::memory_order_release);
        working_wave_ = {};
        live_active_.store(true, std::memory_order_relaxed);
        set(State::Overdub);
      }
    }
  }

  // At each rendered segment's start: `elapsed` unwrapped song ticks, `frame` the
  // engine's 48 kHz clock there, `tps` its ticks per sample. An armed deck starts writing at the
  // first frame of the next bar head, however the callbacks are cut.
  void audio_clock(uint64_t frame, double elapsed, double tps, int sub_block, bool playing) noexcept {
    if (state_ != State::Armed || !playing || tps <= 0 || !std::isfinite(tps) ||
        elapsed < 0 || !std::isfinite(elapsed) || sub_block <= 0 || !bar_ticks_) return;
    const double bar = double(bar_ticks_);
    if (arm_turn_ == kUnsetTurn) arm_turn_ = std::floor(elapsed / bar);
    const double edge = (arm_turn_ + 1) * bar;  // the bar head this deck waits for
    if (elapsed > edge + 0.5 * tps) {            // a jump past it, not the exact grid head
      arm_turn_ = std::floor(elapsed / bar);
      return;
    }
    const double to_edge = (edge - elapsed) / tps;
    if (to_edge > double(sub_block)) return;     // end equality is the first frame of the next block
    const uint64_t at = frame + uint64_t(std::max(0.0, std::round(to_edge)));
    first_frame_.store(at, std::memory_order_relaxed);
    start_ticks_.store(edge, std::memory_order_relaxed);
    set(State::Recording);
  }

  // Called on a true transport discontinuity, never on a regular song-loop wrap.
  void audio_reanchor() noexcept { if (state_ == State::Armed) arm_turn_ = kUnsetTurn; }

  // The signal this deck records, at one of the engine's three grab points. Only the configured
  // source is taken; the others are ignored, so the engine may call all three.
  void audio_write(Source source, const float* stereo, size_t frames, uint64_t frame) noexcept {
    if (state_ == State::Closed || source != Source(source_.load(std::memory_order_relaxed))) return;
    if (!stereo || !frames) return;
    const size_t tape = tape_frames_.load(std::memory_order_relaxed);
    float* main = main_.load(std::memory_order_relaxed);
    if (!main || !tape) return;
    if (state_ == State::Recording) {
      const uint64_t start = first_frame_.load(std::memory_order_relaxed);
      const uint64_t end = start + tape;
      const uint64_t from = std::max(frame, start);
      const uint64_t to = std::min(end, frame + frames);
      if (to > from) {
        std::memcpy(main + kChannels * size_t(from - start), stereo + kChannels * size_t(from - frame),
                    kChannels * sizeof(float) * size_t(to - from));
        for (uint64_t f = from; f < to; ++f) {
          const size_t off = size_t(f - start);
          update_wave(off, tape, main + kChannels * off);
        }
      }
      if (to >= end) {  // the loop closes on the last frame of the last bar
        pos_ = 0;
        playback_from_ = end;
        playhead_.store(0, std::memory_order_relaxed);
        set(State::Playing);
      }
    } else if (state_ == State::Overdub) {
      const size_t n = std::min(frames, tape - overdub_done_);
      // The head is latched at 1.0x forward for the whole overdub, so it is a whole frame here.
      const size_t head = size_t(pos_ >> kPosShift);
      for (size_t i = 0; i < n; ++i) {
        const size_t at = head + i < tape ? head + i : head + i - tape;
        main[2 * at] += stereo[2 * i];
        main[2 * at + 1] += stereo[2 * i + 1];
        const size_t b = at * kLiveBuckets / tape;
        update_wave(at, tape, main + kChannels * at);
        const float peak = std::max(std::fabs(stereo[2 * i]), std::fabs(stereo[2 * i + 1]));
        if (peak > live_[b].load(std::memory_order_relaxed)) live_[b].store(peak, std::memory_order_relaxed);
      }
      overdub_done_ += n;
      if (overdub_done_ >= tape) {
        publish_wave();  // also clears buckets whose new overdub cancelled to silence
        live_active_.store(false, std::memory_order_relaxed);
        set(State::Playing);
      }
    }
  }

  // What the tape plays, added into the engine's output. Playback is silent until the loop closes.
  void audio_play(float* out, size_t frames, uint64_t frame) noexcept {
    if (!out || !frames) return;
    if (state_ != State::Playing && state_ != State::OverdubCopy && state_ != State::Overdub) return;
    if (frame < playback_from_) {
      const size_t skip = size_t(std::min<uint64_t>(frames, playback_from_ - frame));
      if (skip == frames) return;
      out += kChannels * skip;
      frames -= skip;
    }
    const size_t tape = tape_frames_.load(std::memory_order_relaxed);
    const float* main = main_.load(std::memory_order_relaxed);
    if (!main || !tape) return;
    // An overdub's head stays at 1.0x forward for as long as it runs, whatever the read mode says.
    const Speed speed = Speed(speed_.load(std::memory_order_relaxed));
    const bool reverse = reverse_.load(std::memory_order_relaxed);
    const int64_t rate = state_ != State::Playing ? kOne : reverse ? -rate_of(speed) : rate_of(speed);
    const int64_t span = int64_t(tape) << kPosShift;
    for (size_t i = 0; i < frames; ++i) {
      read_at(main, tape, pos_, out + 2 * i);
      pos_ = wrap(pos_ + rate, span);
    }
    playhead_.store(size_t(pos_ >> kPosShift), std::memory_order_relaxed);
  }

  // The external input heard since the last call; missing frames are silence.
  void audio_ext(float* stereo, size_t frames) noexcept {
    if (!stereo) return;
    const uint64_t r = ext_read_.load(std::memory_order_relaxed);
    const uint64_t w = ext_written_.load(std::memory_order_acquire);
    const size_t n = std::min(frames, size_t(w - r));
    for (size_t i = 0; i < frames; ++i) {
      if (i < n) {
        const size_t at = size_t(r + i) & (kExtFrames - 1);
        stereo[2 * i] = ext_[2 * at];
        stereo[2 * i + 1] = ext_[2 * at + 1];
      } else {
        stereo[2 * i] = 0;
        stereo[2 * i + 1] = 0;
      }
    }
    ext_read_.store(r + n, std::memory_order_release);
  }

  // The stable track ID the Solo Track source follows; 0 for the other sources.
  uint64_t solo_reset() const noexcept { return solo_reset_.load(std::memory_order_acquire); }
  uint64_t solo_track() const noexcept { return solo_track_.load(std::memory_order_acquire); }

 private:
  static constexpr uint64_t kUnsetTurn = std::numeric_limits<uint64_t>::max();
  bool action_pending() const noexcept {
    return action_id_.load(std::memory_order_relaxed) != action_ack_.load(std::memory_order_acquire);
  }
  bool close_pending() const noexcept {
    return close_request_.load(std::memory_order_relaxed) != close_ack_id_.load(std::memory_order_acquire);
  }
  void changed() noexcept { version_.fetch_add(1, std::memory_order_release); }
  using Wave = std::array<std::array<float, kWaveBuckets>, kChannels>;
  void publish_wave() noexcept {
    for (size_t c=0; c<kChannels; ++c)
      for (size_t b=0; b<kWaveBuckets; ++b) wave_public_[c][b].store(working_wave_[c][b], std::memory_order_relaxed);
  }
  void update_wave(size_t off, size_t frames, const float* input) noexcept {
    const size_t b = off * kWaveBuckets / frames;
    for (size_t c=0; c<kChannels; ++c) {
      const float peak = std::fabs(input[c]);
      if (peak > working_wave_[c][b]) {
        working_wave_[c][b] = peak;
        wave_public_[c][b].store(peak, std::memory_order_relaxed);
      }
    }
  }
  static int64_t wrap(int64_t at, int64_t span) noexcept {
    if (at < 0 || at >= span) { at %= span; if (at < 0) at += span; }
    return at;
  }
  static int64_t rate_of(Speed speed) noexcept {
    return speed == Speed::Half ? kOne / 2 : speed == Speed::Double ? kOne * 2 : kOne;
  }
  // Add one interpolated frame into the live stereo bus; immutable forward export uses memcpy.
  static void read_at(const float* main, size_t tape, int64_t at, float* out) noexcept {
    const size_t i0 = size_t(at >> kPosShift);
    const int64_t frac = at & (kOne - 1);
    if (frac == 0) {
      out[0] += main[2 * i0];
      out[1] += main[2 * i0 + 1];
      return;
    }
    const size_t i1 = i0 + 1 < tape ? i0 + 1 : 0;
    const float w = float(frac) / float(kOne);
    out[0] += main[2 * i0] + (main[2 * i1] - main[2 * i0]) * w;
    out[1] += main[2 * i0 + 1] + (main[2 * i1 + 1] - main[2 * i0 + 1]) * w;
  }

  void set(State state) noexcept {
    state_ = state;
    published_.store(uint8_t(state), std::memory_order_release);
  }

  void apply(Action action) noexcept {
    switch (action) {
      case Action::Arm:
        if (state_ == State::Empty) {
          arm_turn_ = kUnsetTurn;
          changed();
          set(State::Armed);
        }
        break;
      case Action::Overdub:
        // The mix position must be a whole frame at the tape head, so an overdub only starts at
        // 1.0x forward. The latch in audio_play keeps it there until the pass is over.
        if (state_ == State::Playing && speed_.load(std::memory_order_relaxed) == uint8_t(Speed::Normal) &&
            !reverse_.load(std::memory_order_relaxed)) {
          // Changing back from half speed may leave a fractional head: begin a write on a
          // real sample. Never let a rounded head alter the speed or original tape contents.
          pos_ &= ~(kOne - 1);
          copy_done_ = overdub_done_ = 0;
          undo_wave_ = working_wave_;
          undo_valid_.store(false, std::memory_order_relaxed);
          changed();
          for (auto& v : live_) v.store(0.0f, std::memory_order_relaxed);
          set(State::OverdubCopy);
        }
        break;
      case Action::Undo:
        if (state_ == State::Overdub || (state_ == State::Playing && undo_valid_.load(std::memory_order_relaxed))) {
          // Swapping the two buffers restores the pre-overdub tape exactly, at no cost.
          float* main = main_.load(std::memory_order_relaxed);
          main_.store(undo_.load(std::memory_order_relaxed), std::memory_order_relaxed);
          undo_.store(main, std::memory_order_relaxed);
          working_wave_ = undo_wave_;
          publish_wave();
          changed();
          undo_valid_.store(false, std::memory_order_relaxed);
          live_active_.store(false, std::memory_order_relaxed);
          set(State::Playing);
        } else if (state_ == State::OverdubCopy) {
          // No input mixes until the copy is complete; cancelling now leaves main intact.
          undo_valid_.store(false, std::memory_order_release);
          changed();
          set(State::Playing);
        }
        break;
      case Action::Cancel:
        if (state_ == State::Armed) set(State::Empty);
        break;
      default:
        break;
    }
  }

  // Control thread only.
  Source pending_source_ = Source::MasterPerf;
  size_t pending_frames_ = 0;
  uint64_t pending_bar_ticks_ = 0, pending_solo_ = 0, pending_solo_reset_ = 0;
  float* pending_main_ = nullptr;
  float* pending_undo_ = nullptr;
  uint64_t next_id_ = 1, control_read_ = 0;

  // Shared, single writer each.
  std::atomic<uint64_t> open_request_{0}, close_request_{0};
  std::atomic<uint8_t> action_kind_{0};
  std::atomic<uint64_t> action_id_{0}, action_ack_{0}, open_ack_id_{0}, close_ack_id_{0};
  std::atomic<uint64_t> read_request_{0}, granted_{0}, released_{0}, version_{0};
  std::atomic<uint64_t> solo_track_{0}, solo_reset_{0};
  std::array<std::array<std::atomic<float>, kWaveBuckets>, kChannels> wave_public_{};
  std::atomic<uint8_t> published_{0};
  std::atomic<float*> main_{nullptr};
  std::atomic<float*> undo_{nullptr};
  std::atomic<size_t> tape_frames_{0};
  std::atomic<uint8_t> source_{0};
  std::atomic<bool> undo_valid_{false};
  std::atomic<uint64_t> first_frame_{0};
  std::atomic<double> start_ticks_{0};
  std::atomic<uint8_t> speed_{uint8_t(Speed::Normal)};  // control writes, audio reads
  std::atomic<bool> reverse_{false};                     // control writes, audio reads
  std::atomic<size_t> playhead_{0};                      // audio writes, control reads
  std::atomic<bool> live_active_{false};                 // audio writes, control reads
  std::array<std::atomic<float>, kLiveBuckets> live_{};  // audio writes, control reads
  alignas(64) std::atomic<uint64_t> ext_written_{0};  // control producer
  alignas(64) std::atomic<uint64_t> ext_read_{0};     // audio consumer
  std::array<float, kChannels * kExtFrames> ext_{};

  // Audio thread only.
  State state_ = State::Closed;
  uint64_t open_seen_ = 0, close_seen_ = 0, action_seen_ = 0;
  uint64_t bar_ticks_ = 0, read_seen_ = 0, rt_read_ = 0, playback_from_ = 0;
  Wave working_wave_{}, undo_wave_{};
  uint64_t arm_turn_ = kUnsetTurn;
  int64_t pos_ = 0;  // the tape head, in 1/65536 of a frame
  size_t copy_done_ = 0, overdub_done_ = 0;
};

}  // namespace twill
