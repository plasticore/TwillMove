// The tape's control side: allocate its two buffers once, hand them to the engine, and drive its
// arm / overdub / undo. The audio thread never allocates: the buffers are allocated here, on the UI
// thread, and reclaimed here only after the engine has published that it let go of them.
//
// The device input for Mix + Ext In is read here too, on the UI thread, and pushed into the deck's
// lock-free mailbox: frame-accurate, not sample-accurate.
#include "app/App.h"

#include <algorithm>
#include <cmath>
#include <new>
#include <string>

#include "app/AppCapture.h"
#include "app/CaptureFile.h"
#include "app/InstrumentView.h"
#include "app/Paper.h"
#include "engine/Engine.h"
#include "engine/Sample.h"
#include "model/Edit.h"
#include "platform/Platform.h"

namespace twill {
namespace {
constexpr int kTapeBars[] = {1, 2, 4, 8};
constexpr int kTapeSlices = 8;   // one per pad
constexpr int kTapeRoot = 60;    // slice i and the dropped sample's root note both start here
constexpr const char* kTapeTitle = "Tape";

const char* tape_source_name(TapeDeck::Source source) {
  switch (source) {
    case TapeDeck::Source::MixExtIn: return "MIX+EXT IN";
    case TapeDeck::Source::SoloTrack: return "SOLO TRK";
    default: return "MASTER+PERF";
  }
}
const char* tape_speed_name(TapeDeck::Speed speed) {
  return speed == TapeDeck::Speed::Half ? "0.5x" : speed == TapeDeck::Speed::Double ? "2.0x" : "1.0x";
}
const char* tape_drop_label(App::TapeDrop target) {
  switch (target) {
    case App::TapeDrop::Sampler: return "Sampler >";
    case App::TapeDrop::Clip: return "Sampler Clip >";
    default: return "Slicer  >";
  }
}
const char* tape_drop_word(App::TapeDrop target) {
  return target == App::TapeDrop::Sampler ? "Sampler" : target == App::TapeDrop::Clip ? "Sampler Clip" : "Slicer";
}
int step_tape_bars(int bars, int step) {
  const int n = int(std::size(kTapeBars));
  int at = 0;
  for (int i = 0; i < n; ++i)
    if (kTapeBars[i] == bars) at = i;
  return kTapeBars[std::clamp(at + step, 0, n - 1)];
}
int step_tape_source(TapeDeck::Source source, int step) {
  const int n = 3;
  return (int(source) + step + n) % n;
}

// Solo taps native voices or their track insert. MIDI Out and hosted plug-ins
// do not feed that tap, even when they can be heard on a different bus.
bool tape_can_tap(const Track& track) {
#if TWILL_PLUGINS
  if (track.instrument == InstrumentType::Plugin) return false;
#endif
  return track.instrument != InstrumentType::MidiOut;
}

// A Drop must not hide a new sample behind an existing mixer gate. Do not
// alter the user's Solo settings to make a silent destination appear valid.
bool tape_route_open(const Project& p, const Track& track, int max_tracks,
                     bool left = true, bool right = true) {
  if (track.mute || !(track.level > 0) || !std::isfinite(track.level)) return false;
  const auto* bus = track.mix_group ? &p.mix_groups[size_t(track.mix_group - 1)] : nullptr;  // validated
  if (bus && (bus->mute || !(bus->level > 0))) return false;
  if (!track.solo && !(bus && bus->solo)) {
    const int count = std::min(max_tracks, int(p.tracks.size()));
    for (int i = 0; i < count; ++i) if (p.tracks[size_t(i)].solo) return false;
    for (const auto& group : p.mix_groups) if (group.solo) return false;
  }
  return (left && track.pan < 1 && (!bus || bus->pan < 1)) ||
         (right && track.pan > -1 && (!bus || bus->pan > -1));
}
}  // namespace

int App::tape_frames_for(int bars) const {
  if (bars <= 0) return 0;
  return bounce_frames(project_, Tick(bars) * project_.bar_ticks());
}

bool App::tape_open() {
  TapeDeck& deck = engine_->tape();
  if (!audio_ok_) { message("Tape needs a running audio output", 4); return false; }
  if (deck.state() != TapeDeck::State::Closed) { message("The tape is already open", 3); return false; }
  if (tape_main_ || tape_undo_) {
    message("The tape is still releasing its buffers", 3);
    return false;
  }
  if (std::find(std::begin(kTapeBars), std::end(kTapeBars), tape_bars_) == std::end(kTapeBars)) {
    message("The tape takes 1, 2, 4 or 8 bars", 3);
    return false;
  }
  const Tick bar = project_.bar_ticks();
  const int frames = tape_frames_for(tape_bars_);
  if (bar <= 0 || project_.tempo <= 0 || frames <= 0) { message("The tape needs a tempo", 3); return false; }
  // A take longer than the capacity is refused, never silently truncated.
  if (size_t(frames) > TapeDeck::kMainFrames) {
    message("The tape holds " + std::to_string(TapeDeck::kMainFrames / TapeDeck::kSampleRate) + " s; " + std::to_string(tape_bars_) + " bars need " +
            std::to_string(int(std::ceil(double(frames) / double(Engine::kSampleRate)))) +
            " s at this tempo", 5);
    return false;
  }
  if (portable_busy()) { message("Wait for the project operation before opening a tape", 4); return false; }
  uint64_t solo = 0, solo_reset = 0;
  if (tape_source_ == TapeDeck::Source::SoloTrack) {
    if (track_ < 0 || track_ >= int(project_.tracks.size()) ||
        !project_.tracks[size_t(track_)].session_id ||
        !tape_can_tap(project_.tracks[size_t(track_)])) {
      message("Select an audio track before opening a Solo Track tape", 4);
      return false;
    }
    solo = project_.tracks[size_t(track_)].session_id;
    solo_reset = project_.tracks[size_t(track_)].mix_source_reset;
  }
  if (tape_source_ == TapeDeck::Source::MixExtIn) {
    if (instrument_->recorder_open()) { message("Close the sample recorder first", 4); return false; }
    Platform::CaptureInfo info;
    std::string error;
    if (!p_.capture_open("", info, error)) {
      message("No input for Mix + Ext In: " + (error.empty() ? std::string("none available") : error), 4);
      return false;
    }
    if (info.sample_rate != Engine::kSampleRate) {
      p_.capture_close();
      message("Mix + Ext In needs a 48 kHz input; this one runs at " + std::to_string(info.sample_rate), 5);
      return false;
    }
    if (!Platform::valid_capture_format(info.sample_rate, info.channels)) {
      p_.capture_close();
      message("Unsupported Mix + Ext In channel count", 4);
      return false;
    }
    tape_input_channels_ = info.channels;
    tape_input_open_ = true;
    p_.capture_monitor(false, 0, 0);  // external monitoring stays off: it feeds back
  }
  const uint64_t tape_bytes = 2 * TapeDeck::kChannels * sizeof(float) * uint64_t(frames);
  if (!capture_has_memory(tape_bytes)) {
    if (tape_input_open_) { p_.capture_close(); tape_input_open_ = false; }
    message("Not enough memory for this tape length", 4);
    return false;
  }
  tape_main_.reset(new (std::nothrow) float[TapeDeck::kChannels * size_t(frames)]{});
  tape_undo_.reset(new (std::nothrow) float[TapeDeck::kChannels * size_t(frames)]{});
  if (!tape_main_ || !tape_undo_) {
    tape_main_.reset();
    tape_undo_.reset();
    if (tape_input_open_) { p_.capture_close(); tape_input_open_ = false; }
    message("Not enough memory for this tape length", 4);
    return false;
  }
  if (!deck.open(tape_source_, size_t(frames), uint64_t(bar), solo, tape_main_.get(), tape_undo_.get(), solo_reset)) {
    tape_main_.reset();
    tape_undo_.reset();
    if (tape_input_open_) { p_.capture_close(); tape_input_open_ = false; }
    message("The tape did not open", 4);
    return false;
  }
  tape_closing_ = false;
  tape_open_bars_ = tape_bars_;
  tape_committed_ = true;  // an empty tape has nothing to lose
  tape_arm_pending_ = tape_input_lost_ = tape_input_incomplete_ = tape_solo_degraded_ = false;
  tape_saved_version_ = 0;
  tape_project_ = mix_project_generation_;
  tape_solo_id_ = solo;
  tape_solo_reset_ = solo_reset;
  tape_open_tempo_ = project_.tempo;
  tape_open_bar_ = bar;
  message("Tape open: " + std::to_string(tape_bars_) + (tape_bars_ == 1 ? " bar" : " bars") +
          ". Arm it to record", 4);
  invalidate_all();
  return true;
}

bool App::tape_close() {
  TapeDeck& deck = engine_->tape();
  if (deck.state() == TapeDeck::State::Closed || tape_closing_) return false;
  if (tape_drop_pending()) { message("Wait for the tape Drop before closing", 4); return false; }
  if (tape_uncommitted() && !confirm_twice("discard tape", "Drop or close the tape: press A again to discard it"))
    return false;
  if (!deck.close()) return false;
  tape_closing_ = true;
  tape_arm_pending_ = false;
  tape_committed_ = true;  // closing discards the take along with the buffers
  if (tape_input_open_) { p_.capture_close(); tape_input_open_ = false; }
  message("Tape closed", 2);
  invalidate_all();
  return true;
}

bool App::tape_close_for_project() {
  if (tape_uncommitted() || tape_drop_pending()) {
    message("Drop or close the tape before switching projects", 5);
    return false;
  }
  if (tape_closing_ || !tape_main_) return true;
  if (engine_->tape().state() == TapeDeck::State::Closed) {
    message("Wait for the tape to open, then close it before switching projects", 4);
    return false;
  }
  return tape_close();
}

void App::tape_reclaim() {
  if (tape_drop_pending()) finish_tape_drop();
  // Only once the audio thread has published that it let go: it may still be reading them.
  if (tape_closing_ && engine_->tape().state() == TapeDeck::State::Closed) {
    tape_main_.reset();
    tape_undo_.reset();
    tape_closing_ = false;
    invalidate_all();
  }
  // The deck's state is published by the audio thread; the panel's rows follow it.
  const TapeDeck::State state = engine_->tape().state();
  if (state != TapeDeck::State::Empty) tape_arm_pending_ = false;
  if (tape_solo_id_ && !tape_closing_ && !tape_solo_degraded_ &&
      (state == TapeDeck::State::Recording || state == TapeDeck::State::Overdub) &&
      tape_source_track() < 0) {
    tape_solo_degraded_ = true;
    message("Solo track changed during the take. Its remaining input is silent", 5);
    invalidate_all();
  }
  if (state != tape_seen_state_) {
    tape_seen_state_ = state;
    if (tape_panel()) refresh_tape_panel();
  }
}

bool App::tape_arm() {
  TapeDeck& deck = engine_->tape();
  if (deck.state() != TapeDeck::State::Empty) { message("The tape is not empty", 3); return false; }
  if (tape_closing_ || portable_busy()) return false;
  if (tape_input_lost_) { message("Close and reopen the tape before recording again", 4); return false; }
  if (tape_solo_id_ && tape_source_track() < 0) {
    message("The tape source track changed. Close and reopen the tape", 4);
    return false;
  }
  if (project_.tempo != tape_open_tempo_ || project_.bar_ticks() != tape_open_bar_ || tempo_override_) {
    message("Tape requires its opening tempo and meter without external clock. Close and reopen it", 5);
    return false;
  }
  if (!deck.act(TapeDeck::Action::Arm)) return false;
  tape_arm_pending_ = true;
  tape_committed_ = false;  // a new take the project does not have yet
  message("Tape armed: it records from the next bar head", 3);
  invalidate_all();
  return true;
}

bool App::tape_overdub() {
  TapeDeck& deck = engine_->tape();
  if (deck.state() != TapeDeck::State::Playing) { message("Record a take before overdubbing", 3); return false; }
  if (!deck.can_overdub()) {
    message("An overdub needs the tape at 1.0x forward", 4);
    return false;
  }
  if (tape_closing_ || tape_drop_pending() || portable_busy()) return false;
  if (project_.tempo != tape_open_tempo_ || project_.bar_ticks() != tape_open_bar_ || tempo_override_) {
    message("Restore the tape's original tempo and meter before overdubbing", 4);
    return false;
  }
  if (tape_input_lost_ || (tape_solo_id_ && tape_source_track() < 0)) {
    message("Overdub source no longer available. Close and reopen the tape", 4);
    return false;
  }
  if (!deck.act(TapeDeck::Action::Overdub)) return false;
  tape_committed_ = false;
  message("Overdub: the tape snapshots itself first", 2);
  invalidate_all();
  return true;
}

bool App::tape_undo() {
  TapeDeck& deck = engine_->tape();
  const TapeDeck::State state = deck.state();
  const bool undoable = state == TapeDeck::State::Overdub || state == TapeDeck::State::OverdubCopy ||
      (state == TapeDeck::State::Playing && deck.undo_available());
  if (!undoable) { message("Nothing to undo on the tape", 3); return false; }
  if (tape_closing_ || tape_drop_pending() || !deck.act(TapeDeck::Action::Undo)) return false;
  tape_input_incomplete_ = false;  // undo restores the complete pre-overdub recording
  tape_committed_ = false;
  message("Tape undo requested", 2);
  invalidate_all();
  return true;
}

bool App::tape_cancel() {
  TapeDeck& deck = engine_->tape();
  if (deck.state() != TapeDeck::State::Armed) return false;
  if (!deck.act(TapeDeck::Action::Cancel)) return false;
  message("Tape disarmed", 2);
  invalidate_all();
  return true;
}

void App::tape_lose_input(const char* reason) {
  // Losing a device after a completed take cannot invalidate recorded audio.
  // A fault while writing does invalidate this version, not an earlier Undo.
  tape_input_incomplete_ = engine_->tape().take_in_progress();
  if (tape_input_open_) { p_.capture_close(); tape_input_open_ = false; }
  tape_input_lost_ = true;
  message(std::string(reason) + (tape_input_incomplete_ ? ". Take incomplete" : ". Reopen to record again"), 5);
  invalidate_all();
}

void App::pump_tape_input() {
  if (!tape_input_open_) return;
  tape_input_.clear();
  const size_t frames = p_.capture_read(tape_input_);
  const Platform::CaptureHealth health = p_.capture_health();
  if (health.fault != Platform::CaptureFault::None) {
    tape_lose_input("Tape input lost");
    return;
  }
  const int ch = tape_input_channels_;
  if (ch <= 0 || frames != tape_input_.size() / size_t(ch) || tape_input_.size() % size_t(ch)) {
    tape_lose_input("Tape input format changed");
    return;
  }
  // The input can supply samples before audio_boundary adopts this opening.
  // They predate any possible Arm and must not be counted as a mailbox overrun.
  if (!engine_->tape().open_ack()) return;
  if (frames > TapeDeck::kExtFrames) { tape_lose_input("Tape input overrun"); return; }
  tape_push_.resize(2 * frames);
  for (size_t f = 0; f < frames; ++f) {
    const float* in = tape_input_.data() + f * size_t(ch);
    if (!std::isfinite(in[0]) || (ch > 1 && !std::isfinite(in[1]))) {
      tape_lose_input("Invalid tape input");
      return;
    }
    tape_push_[2 * f] = in[0];
    tape_push_[2 * f + 1] = ch >= 2 ? in[1] : in[0];
  }
  if (engine_->tape().ext_push(tape_push_.data(), frames) != frames)
    tape_lose_input("Tape input overrun");
}

bool App::tape_set_speed(TapeDeck::Speed speed) {
  if (tape_drop_pending()) { message("Wait for the tape Drop before changing speed", 3); return false; }
  if (!engine_->tape().set_speed(speed)) {
    message("An overdub holds the tape at 1.0x", 3);
    return false;
  }
  invalidate_all();
  return true;
}

bool App::tape_set_reverse(bool reverse) {
  if (tape_drop_pending()) { message("Wait for the tape Drop before changing direction", 3); return false; }
  if (!engine_->tape().set_reverse(reverse)) {
    message("An overdub holds the tape playing forward", 3);
    return false;
  }
  invalidate_all();
  return true;
}

bool App::tape_panel() const { return inspector_open() && inspector_title() == kTapeTitle; }

void App::open_tape() {
  if (music_capture_panel()) { message("Close Music capture first", 3); return; }
  if (instrument_->recorder_open()) { message("Close Device Input first", 3); return; }
  tape_seen_state_ = engine_->tape().state();
  refresh_tape_panel();
}

void App::refresh_tape_panel() {
  const TapeDeck::State state = engine_->tape().state();
  const bool open = state != TapeDeck::State::Closed;
  const int row = inspector_sel_;  // open_inspector() starts at the top; keep the reader's row
  std::vector<InspectorField> fields;
  auto action = [&fields](const char* label, const char* value, std::function<void()> fn) {
    fields.push_back({label, [value] { return std::string(value); }, nullptr, std::move(fn)});
  };

  fields.push_back({"Length", [this, open] {
    const int bars = open ? tape_open_bars_ : tape_bars_;
    return std::to_string(bars) + (bars == 1 ? " bar" : " bars");
  }, [this, open](int step, bool) {
    if (open) { message("Close the tape to change its length", 3); return; }
    set_tape_bars(step_tape_bars(tape_bars_, step));
    invalidate(inspector_rect_);
  }});
  fields.push_back({"Source", [this, open] {
    return std::string(tape_source_name(open ? engine_->tape().source() : tape_source_));
  }, [this, open](int step, bool) {
    if (open) { message("Close the tape to change its source", 3); return; }
    set_tape_source(TapeDeck::Source(step_tape_source(tape_source_, step)));
    invalidate(inspector_rect_);
  }});
  fields.push_back({"Speed", [this] { return std::string(tape_speed_name(engine_->tape().speed())); },
                    [this](int step, bool) {
                      const int now = int(engine_->tape().speed());
                      const int next = std::clamp(now + step, 0, 2);
                      if (next != now) tape_set_speed(TapeDeck::Speed(next));
                      invalidate(inspector_rect_);
                    }});
  fields.push_back({"Reverse", [this] { return std::string(engine_->tape().reverse() ? "On" : "Off"); },
                    [this](int, bool) {
                      tape_set_reverse(!engine_->tape().reverse());
                      invalidate(inspector_rect_);
                    }});

  switch (state) {
    case TapeDeck::State::Closed:
      action("Open tape", "press A", [this] { tape_open(); });
      break;
    case TapeDeck::State::Empty:
      action("Arm", "press A", [this] { tape_arm(); });
      action("Close tape", "press A", [this] { tape_close(); });
      break;
    case TapeDeck::State::Armed:
      action("Disarm", "press A", [this] { tape_cancel(); });
      action("Close tape", "press A", [this] { tape_close(); });
      break;
    case TapeDeck::State::Recording:
      action("Close tape", "press A", [this] { tape_close(); });
      break;
    case TapeDeck::State::Playing:
      action("Overdub", "press A", [this] { tape_overdub(); });
      if (engine_->tape().undo_available()) action("Undo", "press A", [this] { tape_undo(); });
      action("Close tape", "press A", [this] { tape_close(); });
      break;
    case TapeDeck::State::OverdubCopy:
    case TapeDeck::State::Overdub:
      action("Undo", "press A", [this] { tape_undo(); });
      action("Close tape", "press A", [this] { tape_close(); });
      break;
  }
  // One composite row: left/right picks the target, A drops. The default is the Slicer.
  fields.push_back({"< Drop:", [this] { return std::string(tape_drop_label(tape_drop_)); },
                    [this](int step, bool) {
                      tape_drop_ = TapeDrop((int(tape_drop_) + step + 3) % 3);
                      invalidate(inspector_rect_);
                    },
                    [this] { tape_drop(tape_drop_); }});

  open_inspector(kTapeTitle, std::move(fields));
  if (row > 0 && !inspector_fields_.empty())
    select_inspector_row(std::min(row, int(inspector_fields_.size()) - 1));
}

bool App::tape_uncommitted() const {
  if (tape_closing_) return false;  // the owner confirmed discard; reclamation is still asynchronous
  const TapeDeck& deck = engine_->tape();
  const auto state = deck.state();
  if (state == TapeDeck::State::Empty || state == TapeDeck::State::Closed)
    return tape_arm_pending_;
  return !tape_committed_ || deck.content_version() != tape_saved_version_ ||
         deck.speed() != tape_saved_speed_ || deck.reverse() != tape_saved_reverse_;
}

int App::tape_find_track(uint64_t mix_id) const {
  const int count = std::min(int(project_.tracks.size()), p_.max_tracks());
  for (int i = 0; mix_id && i < count; ++i)
    if (project_.tracks[size_t(i)].mix_track_id == mix_id) return i;
  return -1;
}

int App::tape_source_track() const {
  if (!tape_solo_id_ || tape_project_ != mix_project_generation_) return -1;
  const int count = std::min(int(project_.tracks.size()), p_.max_tracks());
  for (int i = 0; i < count; ++i) {
    const auto& track = project_.tracks[size_t(i)];
    if (track.session_id == tape_solo_id_ && track.mix_source_reset == tape_solo_reset_ &&
        tape_can_tap(track)) return i;
  }
  return -1;
}

bool App::tape_empty_target(int index, TapeDrop target) const {
  if (index < 0 || index >= std::min(int(project_.tracks.size()), p_.max_tracks()) ||
      index == tape_source_track()) return false;
  const auto& track = project_.tracks[size_t(index)];
  if (!tape_can_tap(track) || !track.arrangement.empty() ||
      !tape_route_open(project_, track, p_.max_tracks())) return false;
  // Keep any unslotted edited material too. A track owns one instrument; editing that
  // instrument must not silently revoice an old clip when it is inserted again.
  for (const Clip& clip : project_.clips)
    if (clip.track == index && (!clip.notes.empty() || !clip.lanes.empty())) return false;
  const int column = session_grid_.column_for_track(track.session_id);
  if (column < 0) return target != TapeDrop::Clip;
  const auto& col = session_grid_.columns[size_t(column)];
  for (auto id : col.clips) if (id) return false;
  for (bool stop : col.stops) if (stop) return false;
  for (auto id : col.fills) if (id) return false;
  const auto play = engine_->session_state(column);
  return play.active < 0 && play.queued < 0 && !play.muted;
}

bool App::tape_drop_allowed() {
  if (tape_project_ != mix_project_generation_ || tape_closing_) return false;
  if (tape_solo_id_ && (tape_solo_degraded_ || tape_source_track() < 0)) {
    message("Solo source changed. Tape kept; no track was replaced", 5);
    return false;
  }
  if (tape_input_incomplete_) {
    message("Tape input was interrupted. Undo the incomplete pass or close the tape", 5);
    return false;
  }
  if (engine_->tape().rendered_frames() > kCaptureFileMaxFrames) {
    message("Drop is limited to 30 s. Increase the tape speed", 5);
    return false;
  }
  if (!valid_mix_routing(project_) || !valid_insert_fx(project_) || !(project_.mix.master > 0)) {
    message("Check the Master level and mixer before dropping", 4);
    return false;
  }
  if (song_busy() || recording_ || sampling_ || arp_.take || music_capture_claimed() ||
      (capture_ && capture_->work) || instrument_->recorder_open() || portable_busy()) {
    message("Finish Song or recording before dropping", 3);
    return false;
  }
  const int root_fd = p_.portable_root_fd();
  if (root_fd < 0 || !capture_file_supported(root_fd)) {
    message("No protected WAV folder", 4);
    return false;
  }
  return true;
}

bool App::tape_drop(TapeDrop target) {
  TapeDeck& deck = engine_->tape();
  if (tape_drop_pending()) { message("Waiting for the tape Drop", 3); return false; }
  if (deck.state() != TapeDeck::State::Playing) {
    message("Drop needs a recorded tape that is playing", 3);
    return false;
  }
  if (!tape_drop_allowed()) return false;
  int to = -1;
  if (target == TapeDrop::Clip) {
    if (tape_empty_target(track_, target)) to = track_;
  } else {
    const int n = std::min(int(project_.tracks.size()), p_.max_tracks());
    for (int i = 0; i < n; ++i)
      if (tape_empty_target(i, target)) { to = i; break; }
  }
  if (to < 0) {
    message(target == TapeDrop::Clip ? "Choose an audible empty Session track for the Sampler Clip"
                                    : "Need an audible empty track. Check Solo, Mute and Group levels", 4);
    return false;
  }
  const uint64_t token = deck.request_read();
  if (!token) { message("The tape is still changing. Retry Drop shortly", 4); return false; }
  tape_drop_token_ = token;
  tape_drop_target_ = target;
  const auto& track = project_.tracks[size_t(to)];
  tape_drop_track_ = track.mix_track_id;
  tape_drop_track_reset_ = track.mix_source_reset;
  message("Waiting for the tape to finish its audio block", 3);
  invalidate_all();
  return true;
}

void App::finish_tape_drop() {
  TapeDeck& deck = engine_->tape();
  const uint64_t token = tape_drop_token_;
  if (!token || !deck.read_ready(token)) return;

  // We hold a callback-acknowledged read lease only while copying. The finish path is
  // one UI call, so no other UI edits can run before the resulting project transaction.
  const auto release = [&] {
    deck.release_read(token);
    tape_drop_token_ = 0;
    invalidate_all();
  };
  const TapeDrop target = tape_drop_target_;
  const int to = tape_find_track(tape_drop_track_);
  if (!tape_drop_allowed()) { release(); return; }
  if (!tape_empty_target(to, target) || project_.tracks[size_t(to)].mix_source_reset != tape_drop_track_reset_) {
    release();
    message("The destination track changed. Retry Drop to an empty track", 4);
    return;
  }

  const size_t frames = deck.rendered_frames();
  const uint64_t version = deck.read_version(token);
  const uint64_t deck_bytes = deck.tape_frames() * 2 * TapeDeck::kChannels * sizeof(float);
  const int col = session_grid_.column_for_track(project_.tracks[size_t(to)].session_id);
  SessionSlotKey slot;
  Clip clip;
  if (target == TapeDrop::Clip) {
    const Tick bar = project_.bar_ticks();
    if (bar <= 0 || project_.tempo <= 0) {
      release();
      message("The new tape clip needs a valid tempo and meter", 4);
      return;
    }
    const double seconds = double(frames) / double(Engine::kSampleRate);
    const Tick ticks = Tick(std::llround(seconds * double(project_.tempo) / 60.0 * double(kTicksPerQuarter)));
    const Tick length = std::max<Tick>(1, (ticks + bar - 1) / bar) * bar;
    slot = session_grid_.slot_key(0, col);
    clip.length = length;
    Note note;
    note.id = clip.next_note_id++;
    note.pitch = uint8_t(kTapeRoot);
    note.length = length;
    clip.notes.push_back(note);
  }
  std::unique_ptr<float[]> pcm;
  bool rendered = false;
  if (frames && version) {
    const uint64_t export_bytes = uint64_t(frames) * 2 * (sizeof(float) + sizeof(int16_t));
    if (!capture_has_memory(deck_bytes + export_bytes)) {
      release();
      message("Not enough memory to Drop this tape. The take is still on the deck", 5);
      return;
    }
    pcm.reset(new (std::nothrow) float[2 * frames]);
    if (!pcm) {
      release();
      message("Not enough memory to Drop this tape. The take is still on the deck", 5);
      return;
    }
    rendered = deck.render_read(token, pcm.get(), frames);
  }
  release();  // no audio pointer is used during the WAV write or project edit
  if (!rendered) { message("Could not read the tape. Nothing was dropped", 4); return; }

  std::string path, error;
  auto wav = encode_wav16(pcm.get(), int(frames));
  pcm.reset();
  // Even an apparently open route can eliminate all signal from a
  // one-sided recording. Inspect the actual stereo PCM16 before publication.
  bool left = false, right = false;
  for (size_t i = 44; i + 3 < wav.size() && !(left && right); i += 4) {
    left |= (wav[i] | wav[i + 1]) != 0;
    right |= (wav[i + 2] | wav[i + 3]) != 0;
  }
  if (!tape_route_open(project_, project_.tracks[size_t(to)], p_.max_tracks(), left, right)) {
    message((left || right) ? "Check the destination pan. Tape kept" : "Silent take. No track was changed", 5);
    return;
  }
  const std::string base = "Tape " + std::to_string(tape_open_bars_) +
      (tape_open_bars_ == 1 ? " bar " : " bars ") + tape_drop_word(target);
  std::string logical;
  if (!publish_rendered_sample(wav, base, logical, path, error, deck_bytes)) {
    message("Tape Drop failed: " + (error.empty() ? std::string("could not prepare or save the WAV") : error), 6);
    return;
  }

  const int source = tape_source_track();
  history_.begin_group();
  if (target == TapeDrop::Clip && !history_.write_session_clip(slot, {}, std::move(clip))) {
    history_.end_group();
    message("Tape WAV saved but no clip was created: " + path, 5);
    return;
  }

  Track t = project_.tracks[size_t(to)];
  t.instrument = InstrumentType::Sampler;
  t.sampler = SamplerSettings{};
  t.sampler.mode = target == TapeDrop::Slicer ? SamplerMode::Slice : SamplerMode::Single;
  t.sampler.sample = logical;
  t.sampler.root = kTapeRoot;
  t.sampler.slices = kTapeSlices;
  t.sampler.slice_transients = false;
  history_.change_track(to, t);
  if (target != TapeDrop::Clip && source >= 0) {
    const Track& from = project_.tracks[size_t(source)];
    history_.set_track_flags(source, true, from.solo, from.voices);
  }
  history_.end_group();

  tape_saved_version_ = version;
  tape_saved_speed_ = deck.speed();
  tape_saved_reverse_ = deck.reverse();
  tape_committed_ = true;
  session_grid_.refresh(project_, p_.max_tracks());
  const bool still_on_tape = tape_panel();
  if (still_on_tape) close_inspector();
  message(std::string("Dropped the tape to ") + tape_drop_word(target) + ": " + path, 5);
  if (still_on_tape && target != TapeDrop::Clip && col >= 0) open_performance(session_grid_.slot_key(session_row_, col));
  invalidate_all();
}

void App::draw_tape(Canvas& c) {
  const TapeDeck& deck = engine_->tape();
  const int pad = int(u(14));
  const Rect area{content_.x + pad, content_.y + pad, inspector_rect_.x - content_.x - 2 * pad, content_.h - 2 * pad};
  if (area.w < int(u(55)) || area.h < int(u(85))) return;
  c.fill(area, theme_.panel);
  const Font& small = Font::get(FontFace::CondensedSemiBold, u(13));
  const auto line = [&](int y, const std::string& text, Color col) {
    const std::string fit = fit_text(small, text, float(area.w - pad * 2));
    c.text(small, area.x + pad, area.y + int(u(float(y))), fit.c_str(), col);
  };
  // Top line: the whole read mode at a glance.
  const bool open = deck.state() != TapeDeck::State::Closed;
  const int bars = open ? tape_open_bars_ : tape_bars_;
  line(22, "TAPE [" + std::to_string(bars) + (bars == 1 ? " BAR" : " BARS") + "] | SRC: " +
            tape_source_name(open ? deck.source() : tape_source_) + " | SPD: " +
            tape_speed_name(deck.speed()) + " | REV: " + (deck.reverse() ? "ON" : "OFF"), theme_.text);
  const char* state = "CLOSED";
  switch (deck.state()) {
    case TapeDeck::State::Empty: state = "EMPTY: ARM TO RECORD"; break;
    case TapeDeck::State::Armed: state = "ARMED: WAITING FOR THE BAR HEAD"; break;
    case TapeDeck::State::Recording: state = "RECORDING"; break;
    case TapeDeck::State::Playing: state = "PLAYING"; break;
    case TapeDeck::State::OverdubCopy: state = "OVERDUB: SNAPSHOTTING"; break;
    case TapeDeck::State::Overdub: state = "OVERDUB"; break;
    default: break;
  }
  if (tape_input_lost_) state = tape_input_incomplete_ ? "INPUT LOST: INCOMPLETE TAKE" :
      deck.state() == TapeDeck::State::Playing ? "INPUT LOST: DROP STILL AVAILABLE" : "INPUT LOST: REOPEN";
  else if (tape_drop_pending()) state = "PREPARING DROP";
  else if (tape_solo_degraded_) state = "SOLO SOURCE LOST: PARTIAL TAKE";
  line(40, state, theme_.text_secondary);

  const Rect wave{area.x + pad, area.y + int(u(52)), area.w - 2 * pad, area.h - int(u(52)) - int(u(36))};
  if (wave.w < 8 || wave.h < 16) return;
  c.fill(wave, theme_.row_white);
  c.stroke_rect(wave, std::max(1, int(u(1))), theme_.divider);
  const size_t tape = deck.tape_frames();
  if (open && tape) {
    const int half = std::max(1, wave.h / 4 - 2);
    for (int channel = 0; channel < 2; ++channel) {
      const int mid = wave.y + wave.h * (1 + 2 * channel) / 4;
      c.hline(wave.x, wave.right(), mid, theme_.grid_beat);
      for (int ix = 0; ix < wave.w; ++ix) {
        const size_t from = size_t(ix) * TapeDeck::kWaveBuckets / size_t(wave.w);
        const size_t end = std::max(from + 1, size_t(ix + 1) * TapeDeck::kWaveBuckets / size_t(wave.w));
        float v = 0;
        for (size_t j = from; j < end; ++j) v = std::max(v, deck.wave_peak(size_t(channel), j));
        const int h = int(std::min(v, 1.f) * float(half));
        if (h > 0) c.vline(wave.x + ix, mid - h, mid + h + 1, theme_.note);
      }
    }
    // The overdub's live input, over the recorded tape, in amber.
    if (deck.live_active()) {
      for (int channel = 0; channel < 2; ++channel) {
        const int mid = wave.y + wave.h * (1 + 2 * channel) / 4;
        for (int ix = 0; ix < wave.w; ++ix) {
          const float v = deck.live_peak(size_t(ix) * TapeDeck::kLiveBuckets / size_t(wave.w));
          const int h = int(std::min(v, 1.f) * float(half));
          if (h > 0) c.vline(wave.x + ix, mid - h, mid + h + 1, theme_.tape_live);
        }
      }
    }
  }
  // The bar heads the tape was quantized to, then the head itself.
  const int marks = open ? tape_open_bars_ : bars;
  for (int b = 1; b < marks && b < 64; ++b)
    c.vline(wave.x + int(int64_t(b) * wave.w / marks), wave.y, wave.bottom(), theme_.grid_bar);
  if (open && tape)
    c.vline(wave.x + int(uint64_t(deck.playhead()) * uint64_t(wave.w) / uint64_t(tape)), wave.y, wave.bottom(),
            theme_.playhead_line);

  // Bottom line: the one exit, with the target the panel's row currently shows.
  line(int(area.h / u(1)) - 14, std::string("< Drop: ") + tape_drop_label(tape_drop_), theme_.text);
}

}  // namespace twill
