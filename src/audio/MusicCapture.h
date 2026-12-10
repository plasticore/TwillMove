// Fixed-rate PCM capture. The take selects pre-master Music or one mastered Session loop.
// The engine is the sole producer; one non-RT writer
// consumes a pinned reader with no pointer to App, Project, or Engine.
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

enum class MusicCaptureState : uint8_t {
  Idle, Pending, Recording, Complete, Limit, Cancelled, Overflow,
  InvalidSample, Discontinuity, ProjectChanged, AuditionBusy, Empty,
  LoopChanged, LoopTooLong, OutputBoost, PerformanceBusy
};

struct MusicCaptureInfo {
  uint64_t take = 0, project_generation = 0;
  uint64_t first_frame = 0, end_frame = 0;  // absolute 48 kHz clock, end exclusive
  MusicCaptureState state = MusicCaptureState::Idle;
  bool terminal() const noexcept { return state >= MusicCaptureState::Complete; }
  bool successful() const noexcept { return state == MusicCaptureState::Complete || state == MusicCaptureState::Limit; }
};

// Pointer-free identity of the actual Session source the user selected. The next
// complete cycle is measured by the scheduler, not the control thread's transport.
struct MusicLoopTarget {
  uint64_t epoch = 0, scene = 0, track = 0, run = 0;
  uint32_t clip = 0;
  int32_t length = 0;
  uint64_t note_revision = 0;
  bool matches(const MusicLoopTarget& live) const noexcept {
    return epoch == live.epoch && scene == live.scene && track == live.track &&
        run == live.run && clip == live.clip && length == live.length && note_revision == live.note_revision;
  }
};

class Engine;

class MusicCapture {
 public:
  static constexpr size_t kSampleRate = 48000, kChannels = 2;
  static constexpr size_t kRingFrames = 32768;
  static constexpr size_t kMaxFrames = 30 * kSampleRate;
  static_assert((kRingFrames & (kRingFrames - 1)) == 0, "ring wrapping is a mask");
  static_assert(std::atomic<uint64_t>::is_always_lock_free, "audio and control never lock on capture");

  MusicCaptureInfo info(uint64_t take) const noexcept {
    if (!take || requested_.load(std::memory_order_acquire) != take) return {};
    const uint64_t ack = published_.load(std::memory_order_acquire);
    MusicCaptureInfo result{take, project_.load(std::memory_order_relaxed), 0, 0, MusicCaptureState::Pending};
    if ((ack >> 8) == take) {
      result.state = MusicCaptureState(ack & 0xffu);
      result.first_frame = first_.load(std::memory_order_relaxed);
      result.end_frame = end_.load(std::memory_order_acquire);
    }
    return requested_.load(std::memory_order_acquire) == take ? result : MusicCaptureInfo{};
  }

  // Single consumer only. The returned block is one contiguous absolute interval,
  // including when its backing ring interval wraps. A non-success outcome is sticky even
  // if a writer already drained the earlier valid prefix into a temporary file.
  size_t read(uint64_t take, float* stereo, size_t max_frames, uint64_t& first_frame) noexcept {
    if (!stereo || !max_frames || !take || requested_.load(std::memory_order_acquire) != take) return 0;
    if ((published_.load(std::memory_order_acquire) >> 8) != take) return 0;
    const uint64_t r = read_.load(std::memory_order_relaxed);
    const uint64_t w = written_.load(std::memory_order_acquire);
    const size_t n = std::min<size_t>(max_frames, size_t(w - r));
    if (!n) return 0;
    const size_t at = size_t(r) & (kRingFrames - 1);
    const size_t before_wrap = std::min(n, kRingFrames - at);
    std::memcpy(stereo, pcm_.data() + kChannels * at, bytes(before_wrap));
    if (before_wrap < n) std::memcpy(stereo + kChannels * before_wrap, pcm_.data(), bytes(n - before_wrap));
    first_frame = first_.load(std::memory_order_relaxed) + r - ring_origin_.load(std::memory_order_relaxed);
    read_.store(r + n, std::memory_order_release);
    return n;
  }

 private:
  friend class Engine;
  static constexpr size_t bytes(size_t frames) noexcept { return kChannels * sizeof(float) * frames; }

  // One controller. New take admission requires explicit release after terminal and
  // after its sole consumer stops reading. IDs saturate rather than wrapping/aliasing.
  uint64_t request_start(uint64_t project, MusicLoopTarget loop = {}) noexcept {
    if (requested_.load(std::memory_order_acquire) || next_take_ == (std::numeric_limits<uint64_t>::max() >> 8))
      return 0;
    project_.store(project, std::memory_order_relaxed);
    // Publish with requested_. Only the callback reads this, once at admission;
    // control cannot overwrite it before a terminal acknowledgement and release.
    requested_loop_ = loop;
    const uint64_t take = ++next_take_;
    requested_.store(take, std::memory_order_release);
    return take;
  }

  bool request_end(uint64_t take, bool cancel) noexcept {
    const auto current = info(take);
    if (!current.take || current.terminal()) return false;
    // Separate mailboxes, so Stop cannot overwrite the higher-priority Cancel.
    (cancel ? cancel_ : stop_).store(take, std::memory_order_release);
    return true;
  }

  bool release(uint64_t take, bool discard) noexcept {
    if (!info(take).terminal()) return false;
    // Caller has stopped/joined the sole reader. The producer has published terminal and
    // can no longer write to this take. Keep cursor numbers monotonic across takes.
    const uint64_t w = written_.load(std::memory_order_acquire);
    if (discard) read_.store(w, std::memory_order_release);
    else if (read_.load(std::memory_order_acquire) != w) return false;
    requested_.store(0, std::memory_order_release);
    return true;
  }

  bool audio_active() const noexcept { return active_; }
  bool audio_loop_active() const noexcept { return active_ && audio_loop_.run; }
  const MusicLoopTarget& loop_target() const noexcept { return audio_loop_; }
  bool loop_preflight() const noexcept { return loop_turn_ == kUnsetTurn; }

  void refuse_loop(MusicCaptureState reason) noexcept {
    if (audio_loop_active()) finish(reason);
  }

  void loop_clock(uint64_t frame, int64_t elapsed, bool scheduled, unsigned latency) noexcept {
    if (!audio_loop_active() || elapsed < 0) return;
    // A tempo or device pause must not leave a pending take pinned forever. Permit
    // up to one maximal cycle plus sub-block and output-pipeline rounding.
    if (!loop_first_ && frame - loop_armed_at_ > kMaxFrames + latency + 64) {
      finish(MusicCaptureState::LoopTooLong);
      return;
    }
    const uint64_t turn = uint64_t(elapsed / audio_loop_.length);
    if (loop_turn_ == kUnsetTurn) { loop_turn_ = turn; return; }
    if (!scheduled || loop_end_ || turn == loop_turn_) return;
    if (turn != loop_turn_ + 1 || frame > UINT64_MAX - latency) {
      finish(MusicCaptureState::Discontinuity);
      return;
    }
    loop_turn_ = turn;
    const uint64_t edge = frame + latency;
    if (!loop_first_) {
      loop_first_ = true;
      first_frame_ = next_frame_ = edge;
      first_.store(edge, std::memory_order_relaxed);
      end_.store(edge, std::memory_order_relaxed);
    } else if (edge <= first_frame_ || edge - first_frame_ > kMaxFrames) {
      finish(MusicCaptureState::LoopTooLong);
    } else {
      loop_end_ = edge;
    }
  }

  void append_loop(uint64_t frame, const float* stereo, size_t frames) noexcept {
    if (!audio_loop_active() || !loop_first_ || !frames || frame + frames <= first_frame_) return;
    const uint64_t from = std::max(frame, first_frame_);
    const uint64_t to = loop_end_ ? std::min(loop_end_, frame + frames) : frame + frames;
    const bool finished = loop_end_ && to == loop_end_;
    if (to > from) append(from, stereo + kChannels * size_t(from - frame), size_t(to - from));
    if (audio_loop_active() && finished)
      finish(next_frame_ == loop_end_ ? MusicCaptureState::Complete : MusicCaptureState::Discontinuity);
  }

  // Between PCM runs and before ordinary commands; no exported callback ever waits on control.
  template<class AuditionBusy>
  void audio_boundary(uint64_t frame, bool have_snapshot, bool have_frames,
                      uint64_t project, uint64_t epoch, AuditionBusy&& audition_busy) noexcept {
    if (active_) {
      if (cancel_.load(std::memory_order_acquire) == seen_) finish(MusicCaptureState::Cancelled);
      else if (!have_snapshot || audio_project_ != project || audio_epoch_ != epoch)
        finish(MusicCaptureState::ProjectChanged);
      else if (stop_.load(std::memory_order_acquire) == seen_)
        finish(audio_loop_.run ? MusicCaptureState::Cancelled :
               next_frame_ == first_frame_ ? MusicCaptureState::Empty : MusicCaptureState::Complete);
      return;
    }
    const uint64_t take = requested_.load(std::memory_order_acquire);
    if (!take || take == seen_) return;
    const bool cancel = cancel_.load(std::memory_order_acquire) == take;
    const bool stop = stop_.load(std::memory_order_acquire) == take;
    if (!(cancel || stop) && (!have_frames || (!have_snapshot && !requested_loop_.run))) return;
    begin(take, frame, epoch);
    if (cancel) finish(MusicCaptureState::Cancelled);
    else if (stop) finish(audio_loop_.run ? MusicCaptureState::Cancelled : MusicCaptureState::Empty);
    else if (audio_project_ != project) finish(MusicCaptureState::ProjectChanged);
    else if (audio_loop_.run && !have_snapshot) finish(MusicCaptureState::LoopChanged);
    else if (audition_busy()) finish(MusicCaptureState::AuditionBusy);
    // Recording is acknowledged by append(), after the first real accepted PCM frame.
  }

  void audio_scope(uint64_t project, uint64_t epoch) noexcept {
    if (active_ && (project != audio_project_ || epoch != audio_epoch_)) finish(MusicCaptureState::ProjectChanged);
  }

  void append_music(uint64_t frame, const float* stereo, size_t frames) noexcept {
    if (!audio_loop_.run) append(frame, stereo, frames);
  }

  void append(uint64_t frame, const float* stereo, size_t frames) noexcept {
    if (!active_ || !frames) return;
    if (frame != next_frame_ || !stereo) { finish(MusicCaptureState::Discontinuity); return; }
    const size_t n = std::min<size_t>(frames, kMaxFrames - size_t(next_frame_ - first_frame_));
    if (audio_loop_.run && n != frames) { finish(MusicCaptureState::LoopTooLong); return; }
    if (!n) { finish(MusicCaptureState::Limit); return; }
    const uint64_t w = written_.load(std::memory_order_relaxed);
    const uint64_t r = read_.load(std::memory_order_acquire);
    if (w - r + n > kRingFrames) { finish(MusicCaptureState::Overflow); return; }
    for (size_t i = 0; i < kChannels * n; ++i)
      if (!std::isfinite(stereo[i])) { finish(MusicCaptureState::InvalidSample); return; }

    const size_t at = size_t(w) & (kRingFrames - 1);
    const size_t before_wrap = std::min(n, kRingFrames - at);
    std::memcpy(pcm_.data() + kChannels * at, stereo, bytes(before_wrap));
    if (before_wrap < n) std::memcpy(pcm_.data(), stereo + kChannels * before_wrap, bytes(n - before_wrap));
    const bool first = next_frame_ == first_frame_;
    next_frame_ += n;
    written_.store(w + n, std::memory_order_release);
    end_.store(next_frame_, std::memory_order_release);
    if (!audio_loop_.run && next_frame_ - first_frame_ == kMaxFrames) finish(MusicCaptureState::Limit);
    else if (first) publish(MusicCaptureState::Recording);
  }

  // Engine destruction happens *after* the backend stops calling render(). A pinned file
  // consumer then sees cancellation, not a freed Engine or an eternally pending request.
  void shutdown(uint64_t frame) noexcept {
    const uint64_t take = requested_.load(std::memory_order_acquire);
    if (take && take != seen_) begin(take, frame, 0);
    if (active_) finish(MusicCaptureState::Cancelled);
  }

  void begin(uint64_t take, uint64_t frame, uint64_t epoch) noexcept {
    seen_ = take;
    audio_loop_ = requested_loop_;
    loop_armed_at_ = frame;
    loop_turn_ = kUnsetTurn;
    loop_first_ = false;
    loop_end_ = 0;
    audio_project_ = project_.load(std::memory_order_relaxed);
    audio_epoch_ = epoch;
    first_frame_ = next_frame_ = frame;
    first_.store(frame, std::memory_order_relaxed);
    end_.store(frame, std::memory_order_relaxed);
    ring_origin_.store(written_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    active_ = true;
  }

  void publish(MusicCaptureState state) noexcept {
    published_.store((seen_ << 8) | uint8_t(state), std::memory_order_release);
  }

  void finish(MusicCaptureState state) noexcept {
    active_ = false;
    publish(state);  // exclusive end and all PCM stores precede terminal ACK
  }

  // The UI can own a shared_ptr to permit a finishing file writer to outlive Engine.
  // The audio callback never copies or releases that shared_ptr.
  alignas(64) std::array<float, kChannels * kRingFrames> pcm_{};
  alignas(64) std::atomic<uint64_t> written_{0};  // audio producer
  alignas(64) std::atomic<uint64_t> read_{0};     // single consumer
  std::atomic<uint64_t> first_{0}, end_{0}, ring_origin_{0}, published_{0};
  std::atomic<uint64_t> requested_{0}, project_{0}, stop_{0}, cancel_{0};  // controller mailboxes
  MusicLoopTarget requested_loop_{}, audio_loop_{};
  static constexpr uint64_t kUnsetTurn = std::numeric_limits<uint64_t>::max();
  uint64_t loop_turn_ = kUnsetTurn, loop_armed_at_ = 0, loop_end_ = 0;
  bool loop_first_ = false;
  uint64_t next_take_ = 0;  // controller only
  uint64_t seen_ = 0, audio_project_ = 0, audio_epoch_ = 0;  // audio producer only
  uint64_t first_frame_ = 0, next_frame_ = 0;
  bool active_ = false;
};

}  // namespace twill
