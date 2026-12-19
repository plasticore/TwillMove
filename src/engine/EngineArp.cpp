// The performance arpeggiator is an input transform. The ordinary sample grid dispatches
// one owned voice; neither the UI clock nor a second playback engine produces notes.
#include "engine/Engine.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace twill {
namespace {
constexpr double kEdgeTolerance = 1e-8;
struct Binding { int track = -1; Tick length = 0; };

Binding binding(const Snapshot& s, SessionSlotKey key, ClipId id) {
  if (!key.epoch || key.epoch != s.session.epoch || !key.track || !id) return {};
  for (const auto& col : s.session.columns) {
    const int ti = col.render_index;
    if (col.track != key.track || ti < 0 || ti >= int(s.tracks.size()) || ti >= kMaxTracks) continue;
    const auto& t = s.tracks[ti];
    if (t.track_id != key.track || !t.audible) return {};
    if (t.instrument != InstrumentType::Macro &&
        !(t.instrument == InstrumentType::Sampler &&
          (t.sampler.mode == SamplerMode::Single || t.sampler.mode == SamplerMode::Grain) &&
          t.sample && t.sample->frames >= 2)) return {};
    if (key.scene) {
      for (int r = 0; r < SessionGrid::kScenes; ++r)
        if (s.session.scenes[r] == key.scene) {
          const auto& slot = col.slots[r];
          if (!slot.stop && slot.id == id && slot.clip && slot.clip->id == id)
            return {ti, slot.clip->length};
        }
    } else {
      const auto& clips = t.arrangement_clips;
      const auto it = std::lower_bound(clips.begin(), clips.end(), id,
          [](const SnapClip* clip, ClipId value) { return clip->id < value; });
      if (it != clips.end() && (*it)->id == id) return {ti, (*it)->length};
    }
    break;
  }
  return {};
}
}  // namespace

bool Engine::set_arp(SessionSlotKey target, ClipId clip, const PerfArpSettings& settings,
                     uint64_t track_reset, bool latch) {
  const bool clear = !target.epoch || settings.mode == PerfArpMode::Off;
  if (!clear && (!target.track || !clip || !perf_arp_valid(settings))) return false;
  Command cmd{clear ? Command::ClearArp : Command::SetArp, 0, 0, 0, nullptr};
  cmd.session.epoch = target.epoch;
  cmd.session.track = target.track;
  cmd.session.scene = target.scene;
  cmd.arp_reset = track_reset;  // a queued UI snapshot may not yet be the playing revision
  cmd.arp_clip = clip;
  cmd.arp_settings = settings;
  cmd.arp_latch = !clear && latch;
  // A latch-only Off must not be lost to a full command queue. Its sole safe effect is
  // to disable this transient policy, so its overflow mailbox only needs the sequence.
  const auto& last = arp_ui_last_;
  const bool off_only = !clear && !latch && last.kind == Command::SetArp && last.arp_latch &&
      last.session.epoch == target.epoch && last.session.scene == target.scene &&
      last.session.track == target.track && last.arp_clip == clip &&
      last.arp_settings == settings && last.arp_reset == track_reset;
  auto message = cmd;
  if (off_only) message.kind = Command::DisableArpLatch;
  if (!queue_command(message)) {
    // With latch Off throughout, keep P5A's unchanged still-physical route on refusal.
    // When latch was or would be involved, never leave an ambiguous sustained selection.
    if (!last.arp_latch && !latch) return false;
    Command panic{Command::ClearArp, 0, 0, 0, nullptr};
    queue_command(panic);
    arp_ui_last_ = panic;
    arp_ui_config_ = command_sequence_;
    return false;
  }
  arp_ui_last_ = cmd;
  arp_ui_config_ = command_sequence_;
  return true;
}

void Engine::reset_arp_input() {
  queue_command(Command{Command::ResetArpInput, 0, 0, 0, nullptr});
}

uint64_t Engine::begin_arp_take(Tick length) {
  const uint64_t id = command_sequence_ + 1;
  if (!queue_command(Command{Command::BeginArpTake, 0, 0, double(length), nullptr})) return 0;
  arp_ui_take_ = id;
  return id;
}

void Engine::cancel_arp_take() {
  arp_ui_take_ = 0;
  queue_command(Command{Command::CancelArpTake, 0, 0, 0, nullptr});
}

Engine::ArpTakeState Engine::arp_take_state(uint64_t id) const {
  if (!id || id != arp_ui_take_) return ArpTakeState::Stale;
  const uint64_t status = arp_published_.load(std::memory_order_acquire);
  if ((status >> 8) != id) return (status >> 8) < id ? ArpTakeState::Pending : ArpTakeState::Stale;
  return ArpTakeState(uint8_t(status));
}

void Engine::publish_arp(ArpTakeState state) {
  arp_state_ = state;
  arp_published_.store((arp_take_id_ << 8) | uint8_t(state), std::memory_order_release);
}

void Engine::invalidate_arp(ArpTakeState why, bool completed_too) {
  if (arp_state_ == ArpTakeState::Pending || arp_state_ == ArpTakeState::Recording ||
      (completed_too && arp_state_ == ArpTakeState::Ready)) {
    arp_open_receipt_ = {};
    arp_next_step_ = -1;  // captured-loop origin and free preview origin can be far apart
    publish_arp(why);
  }
}

double Engine::arp_phase(double tps) const {
  if (playing_.load(std::memory_order_relaxed)) return transport_phase(clock_, tps);
  return arp_preview_phase_ + double(clock_ - arp_preview_clock_) * tps;
}

double Engine::arp_phase() const {
  return snap_ ? arp_phase(tempo() * kTicksPerQuarter / (60.0 * kSampleRate)) : 0;
}

void Engine::arp_reanchor_preview(double old_tps) {
  if (arp_track_ < 0 || playing_.load(std::memory_order_relaxed)) return;
  arp_preview_phase_ = arp_phase(old_tps);
  arp_preview_clock_ = clock_;
}

void Engine::close_arp_pulse(double end) {
  if (!arp_voice_) return;
  // Normal notes have priority and may already have taken this voice. Do not release them.
  if (arp_voice_->live_owner == kArpVoiceOwner && arp_voice_->track >= 0 && arp_voice_->gate > 0)
    release(*arp_voice_);
  arp_voice_ = nullptr;
  const auto receipt = arp_open_receipt_;
  arp_open_receipt_ = {};
  if (!receipt.take || receipt.take != arp_take_id_ || arp_state_ != ArpTakeState::Recording) return;
  const double duration = std::min(end, arp_off_) - arp_on_;
  if (!(duration > 0)) return;  // consumed and cut before a single positive interval
  PerfArpReceipt actual = receipt;
  actual.length = std::min(actual.length, std::max<Tick>(1, Tick(std::llround(duration))));
  if (!actual.fits(arp_take_length_) || arp_take_notes_ >= kArpReceiptCapacity ||
      !arp_receipts_.push(actual)) {
    arp_next_step_ = -1;
    arp_forget_inputs();  // losing an edge cancels this gesture, not another voice on this pitch
    publish_arp(ArpTakeState::Overflow);  // earlier receipts cannot authorize a partial write
  } else {
    ++arp_take_notes_;
  }
}

void Engine::arp_press_input(unsigned slot, uint8_t pitch, uint8_t velocity) {
  const bool first_physical = !arp_held_.size();
  const bool was_silent = !arp_pool_.size();
  if (!arp_held_.set(slot, pitch, velocity)) return;
  arp_claimed_.set(slot);
  if (arp_latch_) {
    if (first_physical) {
      // New gesture after all previous fingers went up: replace (never append to) the
      // previous selection. Do not cut the incumbent gate or seek the running grid.
      arp_gesture_.clear();
      arp_gesture_peak_.fill(0);
      arp_cursor_.rewind();
    }
    if (velocity > arp_gesture_peak_[pitch]) {
      arp_gesture_peak_[pitch] = velocity;
      arp_gesture_.set(pitch, pitch, velocity);  // one retained root, even across recycled slots
      arp_pool_ = arp_gesture_.chord_pool(arp_settings_.chord);
    }
    arp_latch_populated_.store(true, std::memory_order_release);
  } else {
    arp_pool_ = arp_held_.chord_pool(arp_settings_.chord);
  }
  if (first_physical) arp_watchdog_ = clock_ + 120u * kSampleRate;
  if (was_silent)
    arp_new_preview_ = !playing_.load(std::memory_order_relaxed) && arp_state_ != ArpTakeState::Recording;
}

void Engine::arp_release_input(int owner, bool physical_off) {
  if (owner < int(kTrackLiveKeys) || owner >= int(kLiveKeys)) return;
  const auto slot = unsigned(owner - int(kTrackLiveKeys));
  if (physical_off) arp_wait_off_.reset(slot);  // valid even after disable, reroute or project replacement
  if (!arp_claimed_.test(slot)) return;
  arp_claimed_.reset(slot);
  if (!arp_held_.release(slot)) return;
  if (arp_latch_) {
    if (arp_held_.size() == 0) arp_watchdog_ = 0;  // no lost physical Off: intentional sustain
    return;  // retain the whole gesture, including fingers that were released first
  }
  arp_pool_ = arp_held_.chord_pool(arp_settings_.chord);
  if (arp_pool_.size()) return;
  close_arp_pulse(arp_phase());
  arp_cursor_.rewind();
  arp_next_step_ = -1;
  if (arp_state_ == ArpTakeState::Pending) arp_take_origin_ = -1;
}

void Engine::arp_forget_inputs() {
  // Old owners cannot sound on a replacement track (even as raw notes) until they
  // really release. Other players' held notes and their MIDI debts are untouched.
  arp_wait_off_ |= arp_claimed_;
  arp_claimed_.reset();
  arp_held_.clear();
  arp_gesture_.clear();
  arp_gesture_peak_.fill(0);
  arp_pool_ = {};
  arp_watchdog_ = 0;
  arp_latch_populated_.store(false, std::memory_order_release);
}

void Engine::arp_transport_change(bool keep_keys) {
  if (arp_track_ < 0) return;
  if (!keep_keys || arp_state_ == ArpTakeState::Recording) invalidate_arp(ArpTakeState::Stale, false);
  close_arp_pulse(arp_phase());
  if (!keep_keys) arp_forget_inputs();
  arp_cursor_.rewind();
  arp_next_step_ = -1;
  arp_take_origin_ = -1;
  arp_new_preview_ = true;
}

void Engine::arp_handoff(int track) {
  if (arp_track_ >= 0 && snap_ && track >= 0 && track < int(snap_->tracks.size()) &&
      snap_->tracks[track].track_id == arp_key_.track) arp_transport_change(false);
}

void Engine::reconcile_arp(const Snapshot& next) {
  if (arp_track_ < 0) return;
  const Binding dest = binding(next, arp_key_, arp_clip_);
  const auto& old = snap_->tracks[arp_track_];
  if (dest.track < 0 || dest.length != arp_length_ || old.track_reset != next.tracks[dest.track].track_reset ||
      old.instrument != next.tracks[dest.track].instrument ||
      (old.instrument == InstrumentType::Sampler && old.sample != next.tracks[dest.track].sample) ||
      (old.instrument == InstrumentType::Macro && old.macro.engine != next.tracks[dest.track].macro.engine)) {
    invalidate_arp(ArpTakeState::Stale, true);
    arp_transport_change(false);
    arp_track_ = -1;
    arp_latch_ = false;
    arp_latch_enabled_.store(false, std::memory_order_release);
    arp_enabled_.store(false, std::memory_order_release);
    return;
  }
  // Conservative capture policy: never merge a take across an edited project. Audition
  // itself can remain on a compatible stable track through ordinary edits/reordering.
  if (snap_->revision != next.revision) invalidate_arp(ArpTakeState::Stale, true);
  arp_track_ = dest.track;
}

void Engine::apply_arp_command(const Command& c) {
  if (c.kind == Command::ResetArpInput || c.kind == Command::ArpQueuePressure) {
    // Urgent mailboxes can precede a previously enqueued config outside this callback's
    // FIFO watermark. Remember pressure even while latch is Off, then reject older latched
    // Ons/takes when that config arrives. Do not reject ordinary nonlatched P5A input.
    const bool pressure = c.kind == Command::ArpQueuePressure;
    auto& barrier = pressure ? arp_pressure_barrier_ : arp_input_barrier_;
    if (c.sequence <= barrier) return;
    barrier = c.sequence;
    if (!pressure || arp_latch_) arp_transport_change(false);  // Ready survives gesture-only release
    return;
  }
  if (c.kind == Command::DisableArpLatch) {
    if (c.sequence <= arp_clear_sequence_) return;
    arp_clear_sequence_ = c.sequence;
    arp_transport_change(false);
    arp_latch_ = false;
    arp_latch_enabled_.store(false, std::memory_order_release);
    arp_config_ack_.store(c.sequence, std::memory_order_release);
    return;
  }
  if (c.kind == Command::CancelArpTake) {
    if (c.sequence <= arp_cancel_sequence_) return;
    arp_cancel_sequence_ = c.sequence;
    invalidate_arp(ArpTakeState::Stale, true);
    return;
  }
  if (c.kind == Command::SetArp || c.kind == Command::ClearArp) {
    if (c.sequence <= arp_clear_sequence_) return;
    if (c.kind == Command::ClearArp) arp_clear_sequence_ = c.sequence;
    const SessionSlotKey key{c.session.epoch, c.session.scene, c.session.track};
    if (c.kind == Command::SetArp && arp_track_ >= 0 &&
        arp_key_.epoch == key.epoch && arp_key_.track == key.track && arp_key_.scene == key.scene &&
        c.arp_clip == arp_clip_ && c.arp_settings == arp_settings_ &&
        (c.arp_reset == UINT64_MAX || c.arp_reset == snap_->tracks[arp_track_].track_reset)) {
      // Only the transient switch changed: a Ready take still describes this exact Clip.
      if (c.arp_latch != arp_latch_) {
        arp_transport_change(false);
        arp_latch_ = c.arp_latch;
        arp_latch_enabled_.store(arp_latch_, std::memory_order_release);
      }
      arp_config_ack_.store(c.sequence, std::memory_order_release);
      return;
    }
    invalidate_arp(ArpTakeState::Stale, true);
    arp_transport_change(false);
    arp_track_ = -1;
    arp_latch_ = false;
    if (c.kind == Command::SetArp && snap_) {
      const Binding dest = binding(*snap_, key, c.arp_clip);
      if (dest.track >= 0 && dest.length > 0 && perf_arp_valid(c.arp_settings) &&
          (c.arp_reset == UINT64_MAX || snap_->tracks[dest.track].track_reset == c.arp_reset)) {
        arp_track_ = dest.track;
        arp_length_ = dest.length;
        arp_key_ = key;
        arp_clip_ = c.arp_clip;
        arp_settings_ = c.arp_settings;
        arp_latch_ = c.arp_latch;
        arp_cursor_.reset();
        arp_next_step_ = -1;
        arp_new_preview_ = true;
      }
    }
    arp_latch_enabled_.store(arp_latch_, std::memory_order_release);
    arp_enabled_.store(arp_track_ >= 0, std::memory_order_release);
    arp_config_ack_.store(c.sequence, std::memory_order_release);
    return;
  }
  // Begin is a new distinct take, even if the old one just reached its last boundary.
  arp_open_receipt_ = {};
  close_arp_pulse(arp_phase());
  arp_take_id_ = c.sequence;
  arp_take_length_ = Tick(c.value);
  arp_take_notes_ = 0;
  arp_take_origin_ = -1;
  if (c.sequence <= std::max({arp_cancel_sequence_, arp_clear_sequence_, arp_input_barrier_, applied_stop_,
                               arp_latch_ ? arp_pressure_barrier_ : uint64_t(0)}) ||
      (arp_track_ >= 0 && arp_take_length_ != arp_length_)) { publish_arp(ArpTakeState::Stale); return; }
  if (arp_track_ < 0 || arp_take_length_ <= 0) { publish_arp(ArpTakeState::Unsupported); return; }
  const auto& t = snap_->tracks[arp_track_];
  if (t.swing != kSwingStraight || t.timing_ms) { publish_arp(ArpTakeState::Unsupported); return; }
  const Tick step = perf_arp_step_ticks(arp_settings_.rate);
  if (1 + (arp_take_length_ - 1) / step > int(kArpReceiptCapacity)) {
    publish_arp(ArpTakeState::Overflow); return;
  }
  uint64_t run = 0;
  const int column = t.session_column;
  if (playing_.load() && column >= 0) {
    const auto& active = session_runs_[column];
    if (active.scene >= 0) {
      if (!active.run || active.scene >= SessionGrid::kScenes ||
          snap_->session.columns[column].slots[active.scene].id != arp_clip_ ||
          (arp_key_.scene && snap_->session.scenes[active.scene] != arp_key_.scene)) {
        publish_arp(ArpTakeState::Stale); return;
      }
      run = active.run;
    }
  }
  arp_target_ = {arp_key_.epoch, arp_key_.track, arp_key_.scene, run, arp_clip_, arp_length_};
  publish_arp(ArpTakeState::Pending);  // armed; no fabricated empty recording while navigating to the pads
}

void Engine::arp_grid(double tps) {
  if (!(tps > 0) || !std::isfinite(tps)) {
    invalidate_arp(ArpTakeState::Unsupported, false);
    close_arp_pulse(arp_off_);
    arp_forget_inputs();
    return;
  }
  const bool playing = playing_.load(std::memory_order_relaxed);
  if (!playing && arp_new_preview_ && arp_pool_.size() && arp_state_ != ArpTakeState::Recording) {
    // The actual first audio grid is preview zero, even if the UI On arrived mid-grid.
    arp_preview_clock_ = clock_;
    arp_preview_phase_ = 0;
    arp_new_preview_ = false;
  }
  const double now = arp_phase(tps);
  if (arp_voice_ && (arp_voice_->live_owner != kArpVoiceOwner || arp_voice_->track < 0 ||
                     arp_voice_->gate <= 0 || now + kEdgeTolerance >= arp_off_))
    close_arp_pulse(now);
  if (arp_state_ == ArpTakeState::Recording && now + kEdgeTolerance >= arp_take_origin_ + arp_take_length_) {
    close_arp_pulse(arp_take_origin_ + arp_take_length_);
    if (arp_state_ == ArpTakeState::Recording)
      publish_arp(arp_take_notes_ ? ArpTakeState::Ready : ArpTakeState::Empty);
    arp_forget_inputs();  // stop the audition at the take boundary; no unintended second pass
    arp_cursor_.rewind();
    arp_next_step_ = -1;
    return;
  }
  if (!arp_pool_.size()) return;
  if (!playing && arp_watchdog_ && clock_ >= arp_watchdog_ &&
      arp_state_ != ArpTakeState::Pending && arp_state_ != ArpTakeState::Recording) {
    arp_transport_change(false);  // a stuck key cannot keep a stopped preview running indefinitely
    return;
  }
  const Tick step = perf_arp_step_ticks(arp_settings_.rate);
  double grid_origin = 0;
  const auto& track = snap_->tracks[arp_track_];
  const int column = track.session_column;
  const SessionRun* run = playing && column >= 0 && session_runs_[column].run ? &session_runs_[column] : nullptr;
  if (run) grid_origin = run->origin;
  if (arp_state_ == ArpTakeState::Pending) {
    if (arp_take_origin_ < 0) {
      // A running, matching Session Clip is recorded from an actual wrap. Otherwise this
      // is an explicit audition take: the next transport subdivision becomes its local zero.
      const Tick span = arp_target_.run ? arp_take_length_ : step;
      arp_take_origin_ = grid_origin + std::max(0.0, std::ceil((now - grid_origin - kEdgeTolerance) / span)) * span;
    }
    if (now + kEdgeTolerance >= arp_take_origin_) {
      close_arp_pulse(arp_take_origin_);
      arp_cursor_.reset();  // each take starts the same deterministic musical sequence
      arp_next_step_ = 0;
      publish_arp(ArpTakeState::Recording);
    }
  }
  if (arp_state_ == ArpTakeState::Recording) grid_origin = arp_take_origin_;
  // An explicit cancel/tempo re-anchor can leave an old grid ordinal in another musical
  // coordinate. Never emit missed steps in a burst: only one real current edge may sound.
  if (arp_next_step_ < 0 || now - (grid_origin + double(arp_next_step_) * step) >
                                kSubBlock * tps + kEdgeTolerance)
    arp_next_step_ = int64_t(std::max(0.0, std::ceil((now - grid_origin - kEdgeTolerance) / step)));
  const double edge = grid_origin + double(arp_next_step_) * step;
  if (now + kEdgeTolerance < edge) return;
  ++arp_next_step_;  // step ordinal, not accumulated floating time; no burst of missed events
  close_arp_pulse(edge);  // gate 100%: Off unambiguously precedes the following On
  const PerfArpNote choice = arp_cursor_.next(arp_settings_, arp_pool_);
  if (!choice.velocity) return;

  // The transformer must not steal somebody else's held key to make a generated attack.
  // Released tails follow the ordinary allocator's existing crossfade/voice budgets.
  const bool synth = track.instrument == InstrumentType::Macro;
  int track_held = 0, busy = 0, synths = 0;
  bool released = false, synth_released = false, reuse_mono = false, free = false;
  for (const auto& v : voices_) {
    if (v->track < 0) { free = true; continue; }
    if (v->cut_left) continue;
    if (v->track == arp_track_) {
      if (v->gate > 0) ++track_held;
      // allocate() first cuts a mono sampler's old tail. It is not then a candidate
      // for any_voice; do not accidentally cut an unrelated held voice in a full pool.
      if (!synth && track.voices == 1) continue;
    }
    ++busy;
    synths += v->instrument == InstrumentType::Macro;
    if (v->gate == 0) {
      released = true;
      synth_released |= v->instrument == InstrumentType::Macro;
      reuse_mono |= synth && track.voices == 1 && v->track == arp_track_;
    }
  }
  const bool synth_limited = synth && max_synth_voices_ && synths >= max_synth_voices_;
  if (track_held >= track.voices || (!reuse_mono &&
      ((synth_limited && !synth_released) ||
       (!synth_limited && (busy >= max_voices_ || (!free && busy > 0)) && !released)))) {
    invalidate_arp(ArpTakeState::Unsupported, false);  // no partial write and no unrelated Off
    arp_forget_inputs();
    arp_cursor_.rewind();
    arp_next_step_ = -1;
    return;
  }
  Tick gate = perf_arp_gate_ticks(arp_settings_);
  Tick local = 0;
  if (arp_state_ == ArpTakeState::Recording) {
    local = Tick(std::llround(edge - arp_take_origin_));
    if (local < 0 || local >= arp_take_length_) return;
    gate = std::min(gate, arp_take_length_ - local);
  }
  Note note;
  note.pitch = choice.pitch;
  note.velocity = choice.velocity;
  Voice* v = allocate(arp_track_, track, note.pitch);
  start_voice(*v, arp_track_, note, INT64_MAX / 2, false, -1, nullptr, true);
  if (v->track != arp_track_) return;  // no realized sampler voice, no receipt
  arp_voice_ = v;
  arp_on_ = edge;
  arp_off_ = edge + gate;
  if (observer_) observer_->note_on(arp_track_, note.pitch, clock_, v->params);
  if (arp_state_ == ArpTakeState::Recording)
    arp_open_receipt_ = {arp_take_id_, local, gate, note.pitch, note.velocity, arp_target_};
}

}  // namespace twill
