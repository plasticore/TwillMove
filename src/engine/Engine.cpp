#include "engine/Engine.h"

#include <algorithm>
#include <chrono>
#include <cmath>

#if defined(__linux__) && !TWILL_PLUGINS
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#define TWILL_FUTEX_WAKE 1
#else
#define TWILL_FUTEX_WAKE 0
#endif

namespace twill {

namespace {

constexpr float kGlideSeconds = 0.06f;
constexpr float kQuietLevel = 1e-4f;
constexpr int kQuietBlocksToFree = Engine::kSampleRate / 10 / Engine::kSubBlock;  // 100 ms of silence
constexpr int kMaxRingSamples = Engine::kSampleRate * 10;  // a released voice is freed after 10 s
constexpr float kChokeSeconds = 0.005f;
constexpr float kAudibleTail = 0.03f;  // -30 dB

// A track's settings with a note's parameter locks on top.
struct Settings {
  MacroSettings macro;
  SnapSamplerParams sampler;
  ToneSettings tone;
};
Settings locked(const SnapTrack& t, const Note& n, const LaneValue* lanes = nullptr, int lane_count = 0) {
  Settings s{t.macro, t.sampler, t.tone};
  // Automation first, then the note's own locks.
  for (int i = 0; i < lane_count; ++i) {
    const ParamId id = lanes[i].id;
    if (id >= 40 && id < 60) s.tone.set(id, lanes[i].value);
    else if (id >= 20 && id < 40) s.sampler.set(id, lanes[i].value);
    else if (id < 20) s.macro.set(id, lanes[i].value);
  }
  for (int i = 0; i < n.num_locks; ++i) {
    const ParamId id = n.locks[i].id;
    const float v = n.locks[i].value;
    if (id >= 40 && id < 60) s.tone.set(id, v);
    else if (id >= 20 && id < 40) s.sampler.set(id, v);
    else if (id < 20) s.macro.set(id, v);
  }
  return s;
}

float get_param(const Settings& s, ParamId id) {
  if (id >= 40 && id < 60) return s.tone.get(id);
  if (id >= 20 && id < 40) {
    switch (id) {  // SnapSampler has no getter; these are the modulatable ones
      case kParamSampleStart: return s.sampler.start;
      case kParamGrainPosition: return s.sampler.grain_position;
      case kParamGrainSize: return s.sampler.grain_size;
      case kParamGrainDensity: return s.sampler.grain_density;
      case kParamFineTune: return s.sampler.fine;
      default: return 0;
    }
  }
  return s.macro.get(id);
}

void set_param(Settings& s, ParamId id, float v) {
  if (id >= 40 && id < 60) s.tone.set(id, v);
  else if (id >= 20 && id < 40) s.sampler.set(id, v);
  else s.macro.set(id, v);
}

MacroParams macro_params_for(const MacroSettings& s, const ToneSettings& tone, float note) {
  MacroParams p;
  p.engine = s.engine;
  p.harmonics = s.harmonics;
  p.timbre = s.timbre;
  p.morph = s.morph;
  p.decay = s.decay;
  p.lpg_colour = s.lpg_colour;
  p.fm_amount = s.fm_amount;
  p.timbre_amount = s.timbre_amount;
  p.morph_amount = s.morph_amount;
  p.use_lpg = tone.amp_mode == 0;
  p.note = note;
  return p;
}

}  // namespace

Engine::Engine(int max_voices, int max_synth_voices)
    : effects_(std::make_unique<Effects>()), music_capture_(std::make_shared<MusicCapture>()) {
  max_synth_voices_ = max_synth_voices > 0 && max_synth_voices < max_voices ? max_synth_voices : 0;
  reset_midi_cc();
  for (auto& peak : group_peak_) peak.store(0.f, std::memory_order_relaxed);
  for (auto& gr : insert_gr_) gr.store(0.f, std::memory_order_relaxed);
  for (auto& off : urgent_off_) off.store(0, std::memory_order_relaxed);
  publish_session();
  max_voices_ = std::max(1, max_voices);
  voices_.reserve(size_t(max_voices_ + kCutReserve));
  for (int i = 0; i < max_voices_ + kCutReserve; ++i) {
    voices_.push_back(std::make_unique<Voice>());
    voices_.back()->tone.reset();
  }
  jobs_.resize(voices_.size());
  job_out_.resize(voices_.size());
  voice_zones_.reset(new std::atomic<int32_t>[voices_.size()]);
  for (size_t i = 0; i < voices_.size(); ++i) voice_zones_[i].store(-1);
  // Each voice's noise generator starts the same way every time, so a render is repeatable, and
  // differently from the others', so voices don't share their noise.
  for (size_t i = 0; i < voices_.size(); ++i) voices_[i]->synth->seed_random(0x21u + uint32_t(i) * 0x9E3779B9u);
  clean_audition_synth_.push(new PlaitsVoice());  // after all other fallible construction
}

Engine::~Engine() {
  if (!workers_.empty()) {
#if TWILL_FUTEX_WAKE
    quit_workers_.store(true);
    wake_sleepers();
#else
    {
      std::lock_guard<std::mutex> lock(wake_mutex_);
      quit_workers_.store(true);
    }
    wake_.notify_all();
#endif
    for (std::thread& w : workers_) w.join();
  }
  music_capture_->shutdown(clock_);
  PlaitsVoice* spare;
  while (clean_audition_synth_.pop(spare)) delete spare;
  while (used_audition_synth_.pop(spare)) delete spare;
  Snapshot* s;
  while (incoming_.pop(s)) delete s;
  collect_garbage();
  delete snap_;
  for (auto* owner : session_note_owners_) delete owner;
}

void Engine::sounding_zones(int track, std::vector<int>& out) const {
  out.clear();
  for (size_t i = 0; i < voices_.size(); ++i) {
    const int32_t v = voice_zones_[i].load(std::memory_order_relaxed);
    if (v >= 0 && (v >> 20) == track) out.push_back(v & 0xFFFFF);
  }
}

bool Engine::submit(std::unique_ptr<Snapshot> snapshot) {
  collect_garbage();
  // The usual producer is build_snapshot, but a direct engine client can also supply a projection.
  // Never pass an untrusted bus subscript/gain to the callback or evict the last playable plan.
  if (!snapshot || !snapshot->actions_valid || !valid_actions(snapshot->actions) ||
      !snapshot->mix_routing_valid || !snapshot->insert_fx_plan_valid ||
      snapshot->tracks.size() > kMaxTracks) return false;
  snapshot->has_track_insert = false;
  for (const auto& t : snapshot->tracks) {
    const bool internal = t.instrument == InstrumentType::Macro || t.instrument == InstrumentType::Sampler;
    if ((t.mix_group && (!snapshot->mix_routing || t.mix_group > kMixGroupCount || !internal)) ||
        (t.insert_fx.active() && !internal) || t.insert_fx.bus_only()) return false;
    snapshot->has_track_insert |= t.insert_fx.active();
  }
  snapshot->has_insert_fx = snapshot->has_track_insert || snapshot->master_insert.active() ||
      std::any_of(snapshot->group_inserts.begin(), snapshot->group_inserts.end(),
                  [](const InsertPlan& plan) { return plan.active(); });
  for (const auto& gain : snapshot->group_gains)
    if (!(gain.left >= 0 && gain.left <= kMixGroupMaxLevel &&
          gain.right >= 0 && gain.right <= kMixGroupMaxLevel)) return false;
  snapshot->mix_command_watermark = command_sequence_;
  if (observer_) observer_->snapshot_event(Observer::SnapshotEvent::BeforeEnqueue, snapshot->revision);
  Snapshot* submitted = snapshot.release();
  if (incoming_.push(submitted)) return true;
  delete submitted;
  return false;
}

void Engine::collect_garbage() {
  PlaitsVoice* used;
  if (used_audition_synth_.pop(used)) {
    // Callback no longer reads this oscillator. Run the typed reset/reconstruction here,
    // outside real time. Reuse the exact allocation; no new allocation to refill the spare.
    used->reset_dormant();
    if (!clean_audition_synth_.push(used)) delete used;  // spare ownership invariant
  }
  Snapshot* s;
  while (outgoing_.pop(s)) {
    if (observer_) observer_->snapshot_event(Observer::SnapshotEvent::Collected, s->revision);
    delete s;
  }
}

bool Engine::queue_command(Command cmd) {
  cmd.sequence = ++command_sequence_;
  if (commands_.push(cmd)) return true;
  // Lost or fallback commands are a discontinuity for a latched gesture. The audio
  // consumer orders this barrier against real Ons/Offs; it leaves all other sources alone.
  urgent_arp_pressure_.store(cmd.sequence, std::memory_order_release);
  if (cmd.kind == Command::Stop) {
    urgent_stop_.store(cmd.sequence, std::memory_order_release);
  } else if (cmd.kind == Command::StopSong) {
    urgent_song_stop_.store(cmd.sequence, std::memory_order_release);
  } else if (cmd.kind == Command::ClearArp) {
    urgent_arp_clear_.store(cmd.sequence, std::memory_order_release);
  } else if (cmd.kind == Command::CancelArpTake) {
    urgent_arp_cancel_.store(cmd.sequence, std::memory_order_release);
  } else if (cmd.kind == Command::DisableArpLatch) {
    urgent_latch_off_.store(cmd.sequence, std::memory_order_release);
  } else if (cmd.kind == Command::ResetArpInput) {
    urgent_arp_reset_.store(cmd.sequence, std::memory_order_release);
  } else if (cmd.kind == Command::LiveOff) {
    urgent_off_[size_t(cmd.owner)].store(cmd.sequence, std::memory_order_release);
    have_urgent_off_.store(true, std::memory_order_release);
  } else return false;
  return true;
}

void Engine::play() {
  if (queue_command(Command{Command::Play, 0, 0, 0, nullptr}))
    play_checked_after_ = callbacks() + 2;  // read after enqueue, not before a possible preemption
}
void Engine::stop() { queue_command(Command{Command::Stop, 0, 0, 0, nullptr}); }
void Engine::stop_song() { queue_command(Command{Command::StopSong, 0, 0, 0, nullptr}); }
void Engine::set_tempo_override(double bpm) { queue_command(Command{Command::Tempo, 0, 0, bpm, nullptr}); }
void Engine::locate(Tick t) { queue_command(Command{Command::Locate, 0, 0, double(t), nullptr}); }
void Engine::audition(int track, uint8_t pitch, float seconds, MixInputTarget mix) {
  Command cmd{Command::Audition, track, pitch, double(seconds), nullptr};
  cmd.mix_input = mix;
  queue_command(cmd);
}
void Engine::live_note(int track, uint8_t pitch, uint8_t velocity, MixInputTarget mix) {
  if (track < 0 || track >= kMaxTracks || pitch >= kMidiPitches) return;
  Command cmd{velocity ? Command::LiveOn : Command::LiveOff, track, pitch,
              double(velocity), nullptr, 0, int(live_key(track, pitch))};
  if (velocity) cmd.mix_input = mix;
  queue_command(cmd);
}

bool Engine::live_input(size_t slot, int track, uint8_t pitch, uint8_t velocity, SessionSlotKey target,
                        ClipId arp_intent, MixInputTarget mix) {
  if (slot >= kInputSlots || (velocity && (track < 0 || track >= kMaxTracks || pitch >= kMidiPitches ||
                                            bool(target.epoch) != bool(target.track) || (arp_intent && !target.track) || velocity > 127)))
    return false;
  Command cmd{velocity ? Command::LiveOn : Command::LiveOff, track, pitch,
              double(velocity), nullptr, 0, int(kTrackLiveKeys + slot)};
  cmd.session.epoch = target.epoch;
  cmd.session.track = target.track;
  cmd.session.scene = target.scene;
  cmd.arp_clip = arp_intent;
  if (velocity) cmd.mix_input = mix;
  return queue_command(cmd);
}

bool Engine::has_authored_mix_target(const Command& c) const {
  return c.mix_input.track_id && (c.mix_input.routed || group_mixer_.active() || inserts_processing());
}

int Engine::resolve_mix_input(const Command& c, int track, bool session_bound) const {
  if (!snap_) return -1;
  if (!has_authored_mix_target(c)) return track;  // preserve the all-direct legacy input path
  const auto& key = c.mix_input;
  if (key.project_generation != snap_->mix_project_generation) return -1;
  int found = -1;
  for (int i = 0; i < int(snap_->tracks.size()); ++i) {
    const auto& t = snap_->tracks[i];
    if (t.mix_track_id != key.track_id) continue;
    if (found >= 0 || t.mix_source_reset != key.source_reset || t.mix_group != key.group ||
        t.instrument != key.instrument) return -1;
    found = i;
  }
  // A Scene's explicit live owner remains narrower than an audio source ID.
  return session_bound && found != track ? -1 : found;
}

void Engine::apply_ordered_command(const Command& cmd) {
  // Snapshots are adopted before the FIFO. Do not let an older unbound attack fall through to
  // the new occupant/path when a grouped topology changed. Off has independent source ownership.
  if ((cmd.kind == Command::Audition || (cmd.kind == Command::LiveOn && !cmd.session.track)) &&
      !has_authored_mix_target(cmd) && cmd.track >= 0 && cmd.track < kMaxTracks &&
      cmd.sequence <= stale_mix_index_[cmd.track]) return;
  if (session_mode_.load() && playing_.load() && (cmd.kind == Command::Play || cmd.kind == Command::Locate))
    return;
  switch (cmd.kind) {
    case Command::StopSong:
      if (cmd.sequence <= applied_song_stop_) return;
      applied_song_stop_ = cmd.sequence;
      break;
    case Command::Stop:
      if (cmd.sequence <= applied_stop_) return;
      applied_stop_ = cmd.sequence;
      break;
    case Command::Play:
    case Command::Audition:
      if (cmd.sequence <= applied_stop_) return;
      break;
    case Command::LiveOn:
      if (cmd.sequence <= applied_stop_ || cmd.sequence <= applied_off_[size_t(cmd.owner)])
        return;
      break;
    case Command::LiveOff: {
      uint64_t& applied = applied_off_[size_t(cmd.owner)];
      if (cmd.sequence <= applied) return;
      applied = cmd.sequence;
      break;
    }
    default:
      break;
  }
  apply_command(cmd);
}

void Engine::drain_commands() {
  const size_t available = commands_.readable();
  size_t urgent_count = 0;
  if (const uint64_t sequence = urgent_stop_.exchange(0, std::memory_order_acq_rel))
    urgent_commands_[urgent_count++] = UrgentCommand{sequence, kLiveKeys};
  if (const uint64_t sequence = urgent_song_stop_.exchange(0, std::memory_order_acq_rel))
    urgent_commands_[urgent_count++] = UrgentCommand{sequence, kLiveKeys + 1};
  if (const uint64_t sequence = urgent_arp_clear_.exchange(0, std::memory_order_acq_rel))
    urgent_commands_[urgent_count++] = UrgentCommand{sequence, kLiveKeys + 2};
  if (const uint64_t sequence = urgent_arp_cancel_.exchange(0, std::memory_order_acq_rel))
    urgent_commands_[urgent_count++] = UrgentCommand{sequence, kLiveKeys + 3};
  if (const uint64_t sequence = urgent_arp_reset_.exchange(0, std::memory_order_acq_rel))
    urgent_commands_[urgent_count++] = UrgentCommand{sequence, kLiveKeys + 4};
  if (const uint64_t sequence = urgent_arp_pressure_.exchange(0, std::memory_order_acq_rel))
    urgent_commands_[urgent_count++] = UrgentCommand{sequence, kLiveKeys + 5};
  if (const uint64_t sequence = urgent_latch_off_.exchange(0, std::memory_order_acq_rel))
    urgent_commands_[urgent_count++] = UrgentCommand{sequence, kLiveKeys + 6};
  if (have_urgent_off_.exchange(false, std::memory_order_acq_rel)) {
    for (size_t key = 0; key < urgent_off_.size(); ++key)
      if (const uint64_t sequence = urgent_off_[key].exchange(0, std::memory_order_acq_rel))
        urgent_commands_[urgent_count++] = UrgentCommand{sequence, key};
  }
  std::sort(urgent_commands_.begin(), urgent_commands_.begin() + urgent_count,
            [](const UrgentCommand& a, const UrgentCommand& b) { return a.sequence < b.sequence; });
  const auto apply_urgent = [this](const UrgentCommand& urgent) {
    if (urgent.key == kLiveKeys)
      apply_ordered_command(Command{Command::Stop, 0, 0, 0, nullptr, urgent.sequence});
    else if (urgent.key == kLiveKeys + 1)
      apply_ordered_command(Command{Command::StopSong, 0, 0, 0, nullptr, urgent.sequence});
    else if (urgent.key == kLiveKeys + 2)
      apply_ordered_command(Command{Command::ClearArp, 0, 0, 0, nullptr, urgent.sequence});
    else if (urgent.key == kLiveKeys + 3)
      apply_ordered_command(Command{Command::CancelArpTake, 0, 0, 0, nullptr, urgent.sequence});
    else if (urgent.key == kLiveKeys + 4)
      apply_ordered_command(Command{Command::ResetArpInput, 0, 0, 0, nullptr, urgent.sequence});
    else if (urgent.key == kLiveKeys + 5)
      apply_ordered_command(Command{Command::ArpQueuePressure, 0, 0, 0, nullptr, urgent.sequence});
    else if (urgent.key == kLiveKeys + 6)
      apply_ordered_command(Command{Command::DisableArpLatch, 0, 0, 0, nullptr, urgent.sequence});
    else
      apply_ordered_command(Command{Command::LiveOff, 0, 0, 0, nullptr, urgent.sequence, int(urgent.key)});
  };
  size_t urgent = 0;
  for (size_t i = 0; i < available; ++i) {
    Command cmd;
    if (!commands_.pop(cmd)) break;
    while (urgent < urgent_count && urgent_commands_[urgent].sequence < cmd.sequence)
      apply_urgent(urgent_commands_[urgent++]);
    apply_ordered_command(cmd);
  }
  while (urgent < urgent_count) apply_urgent(urgent_commands_[urgent++]);
}

bool Engine::emit_midi(MidiEvent event) {
  const MidiMessage& m = event.m;
  const bool note = m.is_note_on() || m.is_note_off();
  const size_t key = midi_debt_key(m);
  if ((note && midi_owed_[key]) ||
      (midi_owed_[kMidiStop] && (m.status == 0xF8 || m.status == 0xFA || m.status == 0xFC)))
    return false;
  if (midi_out_.push(event)) return true;
  if (m.is_note_off() || m.status == 0xFC) {
    midi_owed_[key] = true;
    deferred_midi_[(midi_debt_start_ + midi_debt_count_++) % deferred_midi_.size()] = event;
  }
  return false;
}

void Engine::retry_midi_offs() {
  // Bound the work even if the MIDI consumer keeps making room while we drain.
  for (size_t i = 0; i < 1024 && midi_debt_count_ > 0; ++i) {
    const MidiEvent& event = deferred_midi_[midi_debt_start_];
    if (!midi_out_.push(event)) return;
    midi_owed_[midi_debt_key(event.m)] = false;
    midi_debt_start_ = (midi_debt_start_ + 1) % deferred_midi_.size();
    --midi_debt_count_;
  }
}

bool Engine::hold_midi(MidiEvent event) {
  const size_t key = midi_debt_key(event.m);
  uint16_t& held = midi_holds_[key];
  if (held == 0) {
    if (!emit_midi(event)) return false;
    midi_timed_[key] = event.kind == MidiEvent::Message;
  }
  ++held;
  return true;
}

void Engine::release_midi(MidiEvent event) {
  const size_t key = midi_debt_key(event.m);
  uint16_t& held = midi_holds_[key];
  if (held == 0 || --held != 0) return;
  // A live Off must stay behind a scheduled On for the same wire key.
  if (midi_timed_[key]) event.kind = MidiEvent::Message;
  emit_midi(event);
}

void Engine::midi_note(const SnapTrack& t, uint8_t pitch, uint8_t velocity, int64_t gate, int track, uint64_t run) {
  const uint8_t ch = uint8_t(t.midi_channel & 15);
  if (!hold_midi(MidiEvent{MidiEvent::Message, clock_, 0, MidiMessage{uint8_t(0x90 | ch), pitch, velocity}}))
    return;
  const uint64_t occurrence = run ? ++session_note_counter_ : 0;
  session_trace(SessionEvent::On, run, pitch, velocity, clock_, occurrence);
  for (PendingOff& p : pending_offs_)
    if (p.samples <= 0) {
      p = PendingOff{uint8_t(0x80 | ch), pitch, gate, run, occurrence, track, t.track_id, snap_->session.epoch};
      return;
    }
  session_trace(SessionEvent::Off, run, pitch, 0, clock_, occurrence);
  release_midi(MidiEvent{MidiEvent::Message, clock_, 0, MidiMessage{uint8_t(0x80 | ch), pitch, 0}});
}

void Engine::release_live(int owner, bool stop_one_shots) {
  LiveMidi& midi = live_midi_[size_t(owner)];
  if (midi.wire_key >= 0) {
    release_midi(MidiEvent{MidiEvent::Now, clock_, 0,
                           MidiMessage{uint8_t(0x80 | (midi.wire_key / int(kMidiPitches))),
                                       uint8_t(midi.wire_key % int(kMidiPitches)), 0}});
    midi.wire_key = -1;
  }
#if TWILL_PLUGINS
  LivePlugin& held = live_plugin_[size_t(owner)];
  if (held.instance) {
    for (int t = 0; t < kMaxTracks; ++t)
      if (plugin_[t].inst == held.instance) {
        plugin_event(t, held.pitch, 0, clock_);
        break;
      }
    held = {};
  }
#endif
  for (auto& v : voices_)
    if (v->live_owner == owner && v->track >= 0 && v->gate > 0) {
      v->live_owner = -1;
      if (stop_one_shots || !v->one_shot) release(*v);
    }
}

void Engine::send_cc(int track, int which, int value) {
  const SnapTrack& t = snap_->tracks[size_t(track)];
  value = std::max(0, std::min(127, value));
  if (track < kMaxTracks && cc_sent_[track][which] == value) return;
  const uint8_t controller = uint8_t(t.midi_cc[which] & 127);
  if (midi_out(MidiMessage{uint8_t(0xB0 | (t.midi_channel & 15)), controller, uint8_t(value)}, clock_)) {
    // A real lane or step lock took over this physical wire. Never issue a delayed reset over it.
    auto& wire = expression_wires_[(t.midi_channel & 15) * 129 + controller];
    if (wire.listed) { wire.owned = false; wire.last = -1; wire.wanted_grid = 0; }
    if (track < kMaxTracks) cc_sent_[track][which] = int16_t(value);
    if (observer_ && session_mode_.load())
      session_trace(SessionEvent::Control, session_run_for_track(track), controller, float(value), clock_);
  }
}

void Engine::update_midi_cc() {
  for (int ti = 0; ti < int(snap_->tracks.size()) && ti < kMaxTracks; ++ti) {
    if (snap_->tracks[size_t(ti)].instrument != InstrumentType::MidiOut) continue;
    for (int li = 0; li < lane_counts_[ti]; ++li) {
      const LaneValue& lv = lane_values_[ti][li];
      if (lv.id != kParamMidiCcA && lv.id != kParamMidiCcB) continue;
      const int which = lv.id - kParamMidiCcA;
      if (clock_ < cc_held_until_[ti][which]) continue;
      const auto& t = snap_->tracks[ti];
      const int cc = t.midi_cc[which] & 127;
      // Mod wheel / macros override regular automation temporarily, but never a P-lock.
      if (expression_wires_[(t.midi_channel & 15) * 129 + cc].wanted_grid == expression_grid_) continue;
      // While a performance lane uses an alias, don't let its ordinary A/B sibling undo a lock.
      if ((t.midi_cc[1 - which] & 127) == cc && clock_ < cc_held_until_[ti][1 - which]) continue;
      send_cc(ti, which, int(std::lround(lv.value)));
    }
  }
}

void Engine::reset_midi_cc() {
  for (auto& t : cc_sent_) t[0] = t[1] = -1;
  for (auto& t : cc_held_until_) t[0] = t[1] = 0;
}

void Engine::flush_midi_notes() {
  for (PendingOff& p : pending_offs_)
    if (p.samples > 0) {
      release_midi(MidiEvent{MidiEvent::Message, clock_, 0, MidiMessage{p.status, p.pitch, 0}});
      p.samples = 0;
    }
}

bool Engine::preview(const SampleData* sample) {
  return queue_command(Command{Command::Preview, 0, 0, 0, sample});
}

void Engine::apply_command(const Command& c) {
  switch (c.kind) {
    case Command::Play:
      if (!playing_.load()) ++recall_generation_;
      if (!playing_.load()) arp_transport_change(true);
      reset_midi_cc();  // lanes send their values again from here
      if (!playing_.load() && snap_ && snap_->midi_clock_out) {
        midi_out(MidiMessage{0xFA, 0, 0}, clock_);  // start; the first clock goes with it
        next_midi_clock_ = double(clock_);
      }
      if (!playing_.load()) {
        elapsed_ = 0;
        tape_.audio_reanchor();
        phase_anchor_ = tick_;
        phase_clock_ = clock_;
        // Free-running LFOs start from the top with playback, so a song plays the same each time.
        for (auto& f : matrix_frames_) f = {};
        for (auto& t : track_lfo_phase_) std::fill(std::begin(t), std::end(t), 0.0f);
        for (auto& t : track_lfo_random_)
          for (float& r : t) {
            rng_ = rng_ * 1664525u + 1013904223u;
            r = (rng_ >> 8) / float(1 << 24) * 2 - 1;
          }
      }
      if (!playing_.load()) {
        started_at_ = tick_;
        first_block_ = true;
        looped_ = false;
      }
      playing_.store(true);
      anchor_tick_ = tick_;
      anchor_clock_ = clock_;
      break;
    case Command::StopSong:
      finish_song(SessionResult::Applied);
      break;
    case Command::Stop: {
      // O(1) only: the UI owns prefix selection after the terminal publication.
      // Never round a partly heard bar up, and never recover a locate/source change.
      const auto state = take_->status.load(std::memory_order_acquire);
      if ((state == SessionTake::Recording || state == SessionTake::Ending) &&
          snap_ && snap_->revision == take_->snapshot && take_->bar > 0) {
        // clock_ is the first unheard frame. The last scheduler grid may still
        // be on the preceding bar when Stop lands exactly on the downbeat.
        const double phase = transport_phase(clock_, tempo() * kTicksPerQuarter / (60.0 * kSampleRate));
        const double whole = std::floor((phase - take_->start + 1.e-8) / take_->bar);
        if (whole >= 1 && whole <= 1024) take_->recoverable = Tick(whole) * take_->bar;
      }
      take_->interrupt(SessionTake::Interrupted);
    }
      ++recall_generation_;
      tape_.audio_reanchor();
      fill_request_ = {};
      finish_fill(grid_phase_, false, FillResult::Stopped);
      live_macro_ = {};
      playing_action_ = {};
      if (action_tail_) macro_dsp_.reset();
      else macro_dsp_.set({}, snap_);
      action_tail_ = false;
      publish_performance_macro();
      music_capture_->refuse_loop(MusicCaptureState::LoopChanged);
      arp_transport_change(false);
      clear_performance_axes();
      performance_ = {};
      have_performance_ = false;
      for (size_t i = 0; i < expression_count_; ++i) retire_expression(expression_keys_[i]);
      if (playing_.load() && snap_ && snap_->midi_clock_out) midi_out(MidiMessage{0xFC, 0, 0}, clock_);
      playing_.store(false);
      std::fill(std::begin(lane_counts_), std::end(lane_counts_), 0);
      // A stopped transport also ends handheld performance keys. Keep the external keyboard's
      // independent owners (including same-channel/same-pitch MIDI) out of that release.
      for (size_t i = 0; i < kPerformanceInputCount; ++i)
        release_live(int(kTrackLiveKeys + kPerformanceInputStart + i), true);
      if (session_mode_.load()) {
        clear_session(!song_sequence_);
        if (song_sequence_) {
          session_mode_.store(song_previous_mode_);
          clear_song_status(SessionResult::Applied);
        }
        // Stop all sequenced Arrangement voices as well. A live MIDI keyboard owns its
        // own releases; never synthesize its Note Off during a Session handoff.
        for (auto& v : voices_)
          if (v->sequenced && v->track >= 0 && v->gate > 0) release(*v);
      } else {
        release_all();
      }
      flush_midi_notes();
#if TWILL_PLUGINS
      plugins_all_off();
      live_plugin_.fill({});
#endif
      publish_session_captures();
      stop_generation_.fetch_add(1, std::memory_order_release);
      break;
    case Command::Locate:
      if (action_tail_) {
        macro_dsp_.reset();
        playing_action_ = {};
        action_tail_ = false;
        combine_performance_macro(true);
      }
      take_->interrupt(SessionTake::Interrupted);
      ++recall_generation_;
      tape_.audio_reanchor();
      fill_request_ = {};
      finish_fill(grid_phase_, false, FillResult::Stopped);
      music_capture_->refuse_loop(MusicCaptureState::LoopChanged);
      arp_transport_change(false);
      reset_midi_cc();
      tick_ = anchor_tick_ = phase_anchor_ = c.value;
      phase_clock_ = clock_;
      anchor_clock_ = clock_;
      started_at_ = tick_;
      first_block_ = true;
      looped_ = false;
      position_.store(Tick(tick_));
  elapsed_ticks_.store(elapsed_, std::memory_order_relaxed);
      break;
    case Command::Audition: {
      take_->interrupt(SessionTake::Unsupported);
      if (music_capture_->audio_loop_active())
        music_capture_->refuse_loop(MusicCaptureState::AuditionBusy);  // don't change the ordinary audition
      if (music_capture_->audio_active()) break;  // preserve the manual pre-master capture policy
      const int track = resolve_mix_input(c, c.track);
      if (snap_ && track >= 0 && track < int(snap_->tracks.size())) {
        Note n;
        n.pitch = c.pitch;
        n.velocity = 102;  // 0.8 of full scale
        const SnapTrack& t = snap_->tracks[size_t(track)];
        const int64_t gate = std::max<int64_t>(kSubBlock, int64_t(c.value * kSampleRate));
#if TWILL_PLUGINS
        if (t.instrument == InstrumentType::Plugin) {
          if (plugin_[track].inst) plugin_[track].audition = true;
          plugin_note(track, c.pitch, uint8_t(n.velocity), gate);
          break;
        }
#endif
        if (t.instrument == InstrumentType::MidiOut) {  // heard on the MIDI device
          midi_note(t, c.pitch, uint8_t(n.velocity), gate);
          break;
        }
        if (start_multi(track, t, n, gate, -1, 0, nullptr, true)) break;
        Voice* v = allocate(track, t, c.pitch);
        start_voice(*v, track, n, gate, false, -1, nullptr, false, true);
      }
      break;
    }
    case Command::Tempo:
      if (c.value != tempo_override_) { ++recall_generation_; take_->interrupt(SessionTake::Changed); }
      if (snap_) arp_reanchor_preview(tempo() * kTicksPerQuarter / (60.0 * kSampleRate));
      if (song_sequence_ && c.value != tempo_override_) finish_song(SessionResult::Stale);
      if (snap_ && playing_.load()) {
        phase_anchor_ = transport_phase(clock_, tempo() * kTicksPerQuarter / (60.0 * kSampleRate));
        phase_clock_ = clock_;
      }
      tempo_override_ = c.value;
      anchor_tick_ = tick_;  // the new tempo takes effect from here
      anchor_clock_ = clock_;
      break;
    case Command::Preview:
      if (c.sample) take_->interrupt(SessionTake::Unsupported);
      if (c.sample) music_capture_->refuse_loop(MusicCaptureState::AuditionBusy);
      preview_ = c.sample;
      preview_pos_ = 0;
      break;
    case Command::LiveOn: {
      take_->interrupt(SessionTake::Unsupported);
      // Claims are explicit: do not turn an outside player's existing note into an ARP input
      // on a coincident pitch, and never play a stale claimed On as a raw note.
      const bool physical = c.owner >= int(kTrackLiveKeys) && c.owner < int(kLiveKeys);
      const unsigned slot = physical ? unsigned(c.owner - int(kTrackLiveKeys)) : 0;
      if (physical && arp_wait_off_.test(slot)) break;  // no raw fallback of a held, cancelled key
      if (c.arp_clip) {
        const auto cutoff = std::max({arp_clear_sequence_, arp_input_barrier_,
                                      arp_latch_ ? arp_pressure_barrier_ : uint64_t(0)});
        const bool valid_source = arp_track_ >= 0 && (has_authored_mix_target(c)
            ? resolve_mix_input(c, arp_track_, true) == arp_track_
            : c.sequence > stale_mix_source_[arp_track_]);
        if (c.sequence > cutoff && valid_source && c.arp_clip == arp_clip_ &&
            c.session.epoch == arp_key_.epoch && c.session.track == arp_key_.track &&
            (!arp_key_.scene || c.session.scene == arp_key_.scene) &&
            physical) {
          release_live(c.owner);
          arp_press_input(slot, c.pitch, uint8_t(c.value));
        }
        break;
      }
      if (physical && arp_latch_ && arp_claimed_.test(slot)) {
        // A route switch without a physical Off cannot turn this key into a fresh raw attack.
        arp_transport_change(false);
        break;
      }
      arp_release_input(c.owner, false);  // a recycled physical owner cannot remain in both routes
      int track = c.track;
      if (c.session.epoch) {
        // Snapshots are adopted before commands, even if the user moved a track AFTER pressing
        // the pad. Follow its stable ID or drop the On; never sound the replacement at its index.
        if (!snap_ || snap_->session.epoch != c.session.epoch) break;
        track = -1;
        for (const auto& column : snap_->session.columns)
          if (column.track == c.session.track) { track = column.render_index; break; }
        if (track >= kMaxTracks || (track >= 0 && !has_authored_mix_target(c) &&
                                   c.sequence <= stale_mix_source_[track])) break;
      }
      track = resolve_mix_input(c, track, c.session.epoch != 0);
      if (snap_ && track >= 0 && track < int(snap_->tracks.size())) {
        const SnapTrack& t = snap_->tracks[size_t(track)];
        release_live(c.owner);
#if TWILL_PLUGINS
        if (t.instrument == InstrumentType::Plugin) {
          plugin_note(track, c.pitch, uint8_t(c.value), 0);
          live_plugin_[size_t(c.owner)] = LivePlugin{plugin_[track].inst, c.pitch};
          break;
        }
#endif
        if (t.instrument == InstrumentType::MidiOut) {
          const MidiMessage m{uint8_t(0x90 | (t.midi_channel & 15)), c.pitch, uint8_t(c.value)};
          if (hold_midi(MidiEvent{MidiEvent::Now, clock_, 0, m}))
            live_midi_[size_t(c.owner)].wire_key = int16_t(midi_debt_key(m));
          break;
        }
        Note n;
        n.pitch = c.pitch;
        n.velocity = uint8_t(c.value);
        // The live path is as observable as the sequenced one: tests need to see which pitch a
        // physical key actually started, not only that something sounded.
        if (start_multi(track, t, n, INT64_MAX / 2, c.owner)) {
          if (observer_) observer_->note_on(track, c.pitch, clock_, MacroParams());
          break;
        }
        Voice* v = allocate(track, t, c.pitch);
        start_voice(*v, track, n, INT64_MAX / 2, false);
        if (v->track == track) v->live_owner = c.owner;
        if (observer_ && v->track == track) observer_->note_on(track, c.pitch, clock_, v->params);
      }
      break;
    }
    case Command::LiveOff:
      arp_release_input(c.owner, true);
      release_live(c.owner);
      break;
    case Command::SetArp:
    case Command::ClearArp:
    case Command::BeginArpTake:
    case Command::CancelArpTake:
    case Command::ResetArpInput:
    case Command::ArpQueuePressure:
    case Command::DisableArpLatch:
      apply_arp_command(c);
      break;
    case Command::Session:
      apply_session(c.session, c.sequence);
      break;
  }
}

Engine::Voice* Engine::allocate(int track, const SnapTrack& t, uint8_t pitch) {
  const bool kit = t.instrument == InstrumentType::Sampler && t.sampler.mode == SamplerMode::Kit;
  auto same = [&](const Voice& v) { return v.track == track && v.cut_left == 0 && (!kit || v.note.pitch == pitch); };
  const bool synth = t.instrument == InstrumentType::Macro;
  // Mono tracks keep one note, like a mono synth (in a kit: one per drum). A synth keeps its voice,
  // for legato and glide (its envelope dips to the new note, Adsr::retrigger); a sample's note is
  // cut, fading out, and the new one starts on another voice.
  if (t.voices == 1) {
    if (synth) for (auto& v : voices_)
      if (same(*v) && v->fill_source) return v.get();
    for (auto& v : voices_)
      if (same(*v)) {
        if (synth) return v.get();
        cut(*v);
      }
  }
  // At the track's polyphony: take its oldest held note.
  int held = 0;
  Voice* oldest_held = nullptr;
  for (auto& v : voices_)
    if (same(*v) && v->gate > 0) {
      ++held;
      if (!oldest_held || (v->fill_source != oldest_held->fill_source ?
                           v->fill_source : v->started < oldest_held->started)) oldest_held = v.get();
    }
  if (held >= t.voices && oldest_held) cut(*oldest_held);
  return any_voice(synth);
}


Engine::Voice* Engine::allocate_fill(int track, const SnapTrack& t, uint8_t pitch, uint64_t run, bool layered) {
  const bool synth = t.instrument == InstrumentType::Macro;
  const bool kit = t.instrument == InstrumentType::Sampler && t.sampler.mode == SamplerMode::Kit;
  Voice* free = nullptr;
  Voice* own = nullptr;
  Voice* own_held = nullptr;
  int busy = 0, synths = 0, held = 0;
  for (auto& entry : voices_) {
    Voice* v = entry.get();
    if (v->track < 0) { if (!free) free = v; continue; }
    if (v->cut_left) continue;
    ++busy;
    synths += v->instrument == InstrumentType::Macro;
    if (v->track != track) continue;
    const bool matching = !kit || v->note.pitch == pitch;
    const bool ours = v->sequenced && v->session_run == run && (!layered || v->started != clock_);
    if (matching && v->gate > 0) {
      ++held;
      if (ours && (!own_held || v->started < own_held->started)) own_held = v;
    }
    if (ours && (!own || v->gate < own->gate)) own = v;  // prefer a quiet/old release in this run
  }
  const bool track_limit = !layered && held >= t.voices;
  const bool pool_limit = busy >= max_voices_ || (synth && max_synth_voices_ && synths >= max_synth_voices_);
  if (synth && t.voices == 1 && track_limit && own_held) return own_held;
  Voice* replace = track_limit ? own_held : pool_limit ? own : nullptr;
  if (!free || ((track_limit || pool_limit) && !replace)) {
    fill_missed_.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
  }
  if (replace) cut(*replace);  // never cut another sequencer, external key, or live pad
  return free;
}

void Engine::cut(Voice& v) {
  if (v.track < 0 || v.cut_left > 0) return;
  if (arp_voice_ == &v) close_arp_pulse(arp_phase());  // precise gate on a higher-priority steal
  if (v.gate > 0) session_trace(SessionEvent::Off, v.session_run, v.note.pitch, 0, clock_, v.session_occurrence);
  v.cut_left = kCutSamples;
  v.gate = 0;  // no longer a held note: not counted, not released again
  v.live_owner = -1;
  v.released = clock_;
}

Engine::Voice* Engine::any_voice(bool synth) {
  // With the synth voices all in use, a macro note takes one of them, so the macro oscillators
  // never cost more than their limit however many samples play.
  // Voices fading out after a cut don't count: they are the reserve's.
  int synths = 0, busy = 0;
  Voice* free_voice = nullptr;
  for (auto& v : voices_) {
    if (v->track < 0) {
      if (!free_voice) free_voice = v.get();
      continue;
    }
    if (v->cut_left > 0) continue;
    ++busy;
    synths += v->instrument == InstrumentType::Macro;
  }
  const bool synth_only = synth && max_synth_voices_ && synths >= max_synth_voices_;
  if (free_voice && busy < max_voices_ && !synth_only) return free_voice;
  // At the limit: the oldest released note (of the synth voices, if that's the limit), else the
  // oldest held one, fades out to make room.
  Voice* best = nullptr;
  for (auto& v : voices_) {
    if (v->track < 0 || v->cut_left > 0) continue;
    if (synth_only && v->instrument != InstrumentType::Macro) continue;
    const bool better = !best || (v->fill_source != best->fill_source ? v->fill_source :
       (v->gate == 0 && best->gate > 0) ||
       ((v->gate == 0) == (best->gate == 0) && v->started < best->started));
    if (better) best = v.get();
  }
  // Count it if what's cut off is a held note, or a tail still loud enough to notice going (above
  // -30 dB), so the app can say so. Quieter tails vanish unnoticed in a mix.
  if (best && (best->gate > 0 || best->last_peak * best->gain > kAudibleTail))
    voices_stolen_.store(voices_stolen_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
  if (best) cut(*best);
  if (free_voice) return free_voice;
  // The reserve is in use too (many cuts at once): the voice nearest the end of its fade, at once.
  Voice* last = nullptr;
  for (auto& v : voices_)
    if (v->cut_left > 0 && (!last || (v->fill_source != last->fill_source ?
                                    v->fill_source : v->cut_left < last->cut_left))) last = v.get();
  return last ? last : best ? best : voices_[0].get();
}

bool Engine::start_sampler(Voice& v, const SnapTrack& t, const SnapSamplerParams& sm, const Note& n, int zone) {
  v.xfade = 0;  // set for a multisample zone below
  v.grain_mode = sm.mode == SamplerMode::Grain;
  if (v.grain_mode) { v.grain.reset(); v.grain_fine_at_onset = sm.fine; }
  v.pan = 0;
  v.send_add[0] = v.send_add[1] = v.send_add[2] = 0;
  v.choke = 0;
  v.fade = 1;
  v.fade_per_block = 1;
  v.kit_filter = 0;
  v.kit_drive = 0;
  v.kit_filter_a = 0;
  v.kit_filter_hp = false;
  v.kit_drive_g = 1;
  v.kit_drive_mk = 1;
  v.kit_lp[0] = v.kit_lp[1] = 0.f;
  v.done = false;
  v.dir = 1;
  const SampleData* smp = nullptr;
  double semitones = 0;
  float a = sm.start, b = sm.end;
  LoopMode loop = sm.loop;
  float la = sm.loop_start, lb = sm.loop_end;
  bool reverse = sm.reverse;
  int frames_a = -1, frames_b = -1, frames_la = -1, frames_lb = -1;  // multi: in frames, not fractions

  switch (sm.mode) {
    case SamplerMode::Multi: {
      if (zone < 0 || zone >= int(t.zones.size())) return false;
      const SnapZone& z = t.zones[size_t(zone)];
      smp = z.sample;
      semitones = z.tune_after_keytrack ? (n.pitch - z.root) * z.keytrack + z.tune
                                        : (n.pitch - z.root + z.tune) * z.keytrack;
      semitones += sm.fine;
      v.gain = (1 - z.veltrack + z.veltrack * n.velocity / 127.0f) * z.gain;
      v.pan = z.pan;
      frames_a = z.begin, frames_b = z.end, frames_la = z.loop_a, frames_lb = z.loop_b;
      v.xfade = z.loop ? z.xfade : 0;
      v.xfade_linear = z.xfade_linear;
      loop = z.loop ? LoopMode::Forward : LoopMode::Off;
      reverse = false;
      break;
    }
    case SamplerMode::Grain:
    case SamplerMode::Single:
      smp = t.sample;
      semitones = n.pitch - sm.root + sm.fine;
      break;
    case SamplerMode::Slice: {
      smp = t.sample;
      const int i = n.pitch - sm.root;
      if (sm.slice_transients && t.sample) {
        const std::vector<int>& pts = t.slice_points;
        if (i < 0 || i + 1 >= int(pts.size())) return false;
        a = float(pts[size_t(i)]) / t.sample->frames;
        b = float(pts[size_t(i) + 1]) / t.sample->frames;
      } else {
        if (i < 0 || i >= sm.slices) return false;
        const float w = (b - a) / sm.slices;
        a = sm.start + w * i;
        b = a + w;
      }
      la = a, lb = b;  // a loop, if on, stays inside the slice
      semitones = sm.fine;
      break;
    }
    case SamplerMode::Kit: {
      const int i = n.pitch - kKitFirstNote;
      if (i < 0 || i >= kKitSlots) return false;
      smp = t.kit[i];
      semitones = t.sampler.kit[i].tune + sm.fine;
      v.gain *= t.sampler.kit[i].level;
      v.pan = t.sampler.kit[i].pan;
      v.send_add[0] = t.sampler.kit[i].send_chorus;
      v.send_add[1] = t.sampler.kit[i].send_delay;
      v.send_add[2] = t.sampler.kit[i].send_reverb;
      v.choke = t.sampler.kit[i].choke;
      if (const float secs = kit_decay_seconds(t.sampler.kit[i].decay); secs > 0)
        v.fade_per_block = std::pow(0.001f, float(kSubBlock) / (secs * float(kSampleRate)));  // -60 dB in secs
      v.kit_filter = std::clamp(t.sampler.kit[i].filter, -1.f, 1.f);
      v.kit_drive = std::clamp(t.sampler.kit[i].drive, 0.f, 1.f);
      if (std::abs(v.kit_filter) > 0.005f) {
        v.kit_filter_hp = v.kit_filter > 0.f;
        const float hz = v.kit_filter_hp ? 20.f * std::pow(400.f, v.kit_filter)
                                         : 20000.f * std::pow(120.f / 20000.f, -v.kit_filter);
        v.kit_filter_a = 1.f - std::exp(-6.2831853f * hz / float(kSampleRate));
      }
      if (v.kit_drive > 0.005f) {
        v.kit_drive_g = 1.f + v.kit_drive * 8.f;
        v.kit_drive_mk = 1.f / fast_tanh(v.kit_drive_g);
      }
      v.kit_lp[0] = v.kit_lp[1] = 0.f;
      a = std::clamp(t.sampler.kit[i].start, 0.f, 0.9f), b = 1, la = 0, lb = 1;
      loop = LoopMode::Off;
      reverse = false;
      break;
    }
  }
  if (!smp || smp->frames < 2) return false;
  if (sm.mode == SamplerMode::Kit && n.pitch == kKitFirstNote) kick_triggered_ = true;
  const int frames = smp->frames;
  v.sample = smp;
  v.begin = std::max(0, std::min(frames - 1, int(a * frames)));
  v.end = std::max(v.begin + 1, std::min(frames, int(b * frames)));
  v.loop_a = std::max(v.begin, std::min(v.end - 1, int(la * frames)));
  v.loop_b = std::max(v.loop_a + 1, std::min(v.end, int(lb * frames)));
  if (frames_a >= 0) {
    v.begin = std::max(0, std::min(frames - 1, frames_a));
    v.end = std::max(v.begin + 1, std::min(frames, frames_b));
    v.loop_a = std::max(v.begin, std::min(v.end - 1, frames_la));
    v.loop_b = std::max(v.loop_a + 1, std::min(v.end, frames_lb));
  }
  v.loop = loop;
  v.inc = v.base_inc = std::pow(2.0, semitones / 12.0);
  if ((sm.mode == SamplerMode::Single || sm.mode == SamplerMode::Slice) && sm.fit_bars > 0 && v.end > v.begin) {
    const double target_bars = (sm.fit_bars == 1 ? 0.5 : double(1 << (sm.fit_bars - 2)));
    const double bpm = std::max(1.0, double(snap_->tempo));
    const double bar_beats = std::max(0.25, double(snap_->bar_beats));
    const double target_frames = target_bars * bar_beats * (60.0 / bpm) * double(kSampleRate);
    const double ratio = std::clamp(double(v.end - v.begin) / std::max(1.0, target_frames), 0.25, 4.0);
    v.base_inc *= ratio;
    v.inc = v.base_inc;
  }
  if (reverse) {
    v.pos = v.end - 1;
    v.dir = -1;
  } else {
    v.pos = v.begin;
  }
  // Modulators on Start move where the note starts, as they are now: at full depth by everything
  // from Start to End (or the whole slice, drum or zone), kept inside it.
  if (!v.grain_mode) {
    float moved = 0;
    for (int m = 0; m < kModulators; ++m)
      if (t.mods[m].type != ModType::Off && t.mods[m].dest == kParamSampleStart) moved += t.mods[m].depth * v.mod_out[m];
    if (moved != 0) {
      v.pos = std::max(double(v.begin), std::min(double(v.end - 1), v.pos + v.dir * double(moved) * (v.end - v.begin)));
      // Past the loop's end: where it would be after going round.
      const double len = v.loop_b - v.loop_a;
      if (v.loop == LoopMode::Forward) {
        if (v.dir > 0 && v.pos >= v.loop_b) v.pos = v.loop_a + std::fmod(v.pos - v.loop_a, len);
        if (v.dir < 0 && v.pos < v.loop_a) v.pos = v.loop_b - 1 - std::fmod(v.loop_b - 1 - v.pos, len);
      } else if (v.loop == LoopMode::PingPong) {
        if (v.dir > 0 && v.pos >= v.loop_b) {
          v.pos = std::max(double(v.loop_a), 2.0 * v.loop_b - v.pos);
          v.dir = -1;
        } else if (v.dir < 0 && v.pos < v.loop_a) {
          v.pos = std::min(double(v.loop_b - 1), 2.0 * v.loop_a - v.pos);
          v.dir = 1;
        }
      }
    }
  }

  // Choke: other notes on this track in the same group stop quickly.
  if (v.choke > 0)
    for (auto& o : voices_)
      if (o.get() != &v && o->track == v.track && o->choke == v.choke &&
          o->fill_source == v.fill_source && (!v.fill_source || o->session_run == v.session_run))
        o->env.kill(kChokeSeconds);  // share the kit choke only within the ordinary source or this Fill run
  return true;
}

void Engine::start_voice(Voice& v, int track, const Note& n, int64_t gate, bool legato, int zone,
                         const SnapClip* source, bool arp_generated, bool audition, uint64_t fill_owner) {
  if (arp_voice_ == &v) close_arp_pulse(arp_phase());  // a mono retrigger can reuse without cut()
  const SnapTrack& t = snap_->tracks[size_t(track)];
  if (v.track >= 0 && v.gate > 0 && v.session_run)
    session_trace(SessionEvent::Off, v.session_run, v.note.pitch, 0, clock_, v.session_occurrence);
  v.track = track;
  v.cut_left = 0;
  v.instrument = t.instrument;
  v.note = n;
  v.gain = n.velocity / 127.0f;
  v.gate = gate;
  v.quiet = 0;
  v.block_peak = 0;
  v.last_peak = 0;
  v.started = clock_;  // clock_ is the start of the current sub-block
  v.arp_source = arp_generated;
  v.fill_source = fill_owner != 0;
  v.live_owner = arp_generated ? kArpVoiceOwner : -1;
  v.session_run = source && source == &snap_->recall.clip ? UINT64_MAX : fill_owner;
  v.session_occurrence = 0;
  v.sequenced = source != nullptr;
  // Sampler start below resets its tone/envelope and holds no dormant audio block.
  // A retriggered Macro may keep resonator/FM/oscillator and filter history.
  const bool macro = t.instrument == InstrumentType::Macro;
  v.audition_sound = audition || (macro && (v.audition_synth_dirty || v.audition_filter_dirty));
  v.audition_filter_dirty = v.audition_sound;
  if (macro) v.audition_synth_dirty = v.audition_sound;
  v.one_shot = false;
  v.zone = zone;
  if (!legato) {  // a legato note carries its modulators on, as it does the amp envelope
    v.mod_started = clock_;
    for (int m = 0; m < kModulators; ++m) {
      v.mod_phase[m] = 0;
      auto& random = v.session_run == UINT64_MAX ? recall_dsp_rng_ : v.arp_source ? arp_dsp_rng_ : v.fill_source ? fill_rng_ : rng_;
      random = random * 1664525u + 1013904223u;
      v.mod_random[m] = (random >> 8) / float(1 << 24) * 2 - 1;
      v.mod_out[m] = 0;
    }
  }
  v.mx.trigger(t.matrix, legato, v.mod_random[0]);
  if (!legato && !t.matrix_mask) update_modulators(v, t);  // a legato note's are already running
  // Resolve the trigger from its actual clip, including its first step after a switch/wrap.
  // A sampler captures its start/loop/tuning here; for a live note, use the active track lanes.
  LaneValue onset[kMaxLanesPerClip];
  const LaneValue* lanes = onset;
  int count = 0;
  if (source) {
    for (const Lane& lane : source->lanes) {
      if (count == kMaxLanesPerClip) break;
      if (lane.param < kParamMidiCcA) onset[count++] = {lane.param, lane.value_at(n.start)};
    }
  } else if (playing_.load(std::memory_order_relaxed) && track >= 0 && track < kMaxTracks) {
    lanes = lane_values_[track];
    count = lane_counts_[track];
  }
  Settings s = locked(t, n, lanes, count);
  // Window edits are latched at note onset. Never jump an active read head.
  if (t.matrix_mask && t.instrument == InstrumentType::Sampler && s.sampler.mode == SamplerMode::Single) {
    auto& sm = s.sampler;
    v.mx.src[MVelocity] = n.velocity / 127.f;
    v.mx.src[MKey] = std::clamp((n.pitch - 60) / 48.f, -1.f, 1.f);
    for (int j = MWheel; j < MCount; j++) v.mx.src[j] = matrix_frames_[track].src[j];
    for (int j = 0; j < 3; j++) {
      auto& l = t.matrix.lfo[j];
      const auto& o = l.retrigger ? v.mx.osc[j] : matrix_frames_[track].osc[j];
      float x = l.retrigger ? matrix_wave(l, l.phase, v.mod_random[j], v.mod_random[j + 1]) : o.value;
      v.mx.src[MLfo1 + j] = l.delay || l.fade ? 0.f : l.unipolar ? .5f + .5f * x : x;
    }
    for (const auto& a : t.matrix.routes)
      if (!a.bypass) {
        float delta = a.depth * v.mx.src[a.source];
        if (a.dest == kParamSampleStart) sm.start = std::clamp(sm.start + delta, 0.f, 1.f);
        if (a.dest == kParamSampleEnd) sm.end = std::clamp(sm.end + delta, 0.f, 1.f);
        if (a.dest == kParamLoopStart) sm.loop_start = std::clamp(sm.loop_start + delta, 0.f, 1.f);
        if (a.dest == kParamLoopEnd) sm.loop_end = std::clamp(sm.loop_end + delta, 0.f, 1.f);
      }
  }
  if (t.instrument == InstrumentType::Sampler) {
    v.tone.reset();
    v.env.reset();
    if (!start_sampler(v, t, s.sampler, n, zone)) {
      v.track = -1;  // nothing to play (no sample, or the note has no slice or kit slot)
      return;
    }
    // Kit drums are one-shots: the note's end doesn't release them. They stop at the end of the
    // sample, or early when choked, stolen (a drum hit again at one voice per drum) or stopped.
    if (t.sampler.mode == SamplerMode::Kit ||
        (t.sampler.mode == SamplerMode::Multi && zone >= 0 && zone < int(t.zones.size()) && t.zones[size_t(zone)].one_shot)) {
      v.one_shot = true;
      v.gate = INT64_MAX / 2;
    }
    v.env.gate_on();
    return;
  }
  // Macro oscillator.
  const float note = float(n.pitch);
  v.params = macro_params_for(s.macro, s.tone, note);
  if (legato) {
    v.pitch_target = note;  // a gliding note slews from the current pitch; others go straight there
    if (!n.glide) v.glide_note = note;
    v.synth->legato_on();    // reopens the gate without a new edge if the last note just ended
    if (t.matrix.amp_restart)
      v.env.retrigger();
    else
      v.env.resume();
  } else {
    std::fill_n(v.wide_buf, Voice::kWideDelay, 0.f);
    v.wide_pos = 0;
    v.kit_filter = 0;
    v.kit_drive = 0;
    v.kit_filter_a = 0;
    v.kit_filter_hp = false;
    v.kit_drive_g = 1;
    v.kit_drive_mk = 1;
    v.kit_lp[0] = v.kit_lp[1] = 0.f;
    v.glide_note = v.pitch_target = note;
    v.synth->note_on();
    v.env.retrigger();
  }
}

bool Engine::start_multi(int track, const SnapTrack& t, const Note& n, int64_t gate, int live_owner, uint64_t run,
                         const SnapClip* source, bool audition) {
  if (t.instrument != InstrumentType::Sampler || t.sampler.mode != SamplerMode::Multi) return false;
  // The zones this note plays: those holding its key and velocity, of each round robin only its
  // turn, and of each random group one.
  constexpr int kMaxLayers = 16;
  int play[kMaxLayers], count = 0;
  const int tr = std::min(track, kMaxTracks - 1);
  const bool fill = run && fill_run(session_column_for_track(track)) == run;
  auto& random = fill ? fill_rng_ : rng_;
  auto& turns = fill ? fill_seq_turn_[tr] : seq_turn_[tr];
  auto& last = fill ? fill_seq_last_[tr] : seq_last_[tr];
  bool turned[kSeqGroups] = {};
  int candidates[kSeqGroups] = {}, pick[kSeqGroups];
  bool last_there[kSeqGroups] = {};
  // One random number for the note, for zones that play over a range of it.
  random = random * 1664525u + 1013904223u;
  const float chance = (random >> 8) / float(1 << 24);
  auto matches = [&](const SnapZone& z) {
    return n.pitch >= z.lo_key && n.pitch <= z.hi_key && n.velocity >= z.lo_vel && n.velocity <= z.hi_vel &&
           chance >= z.lo_rand && (chance < z.hi_rand || z.hi_rand >= 1);
  };
  auto is_random = [](const SnapZone& z) { return z.seq == SeqMode::Random || z.seq == SeqMode::TrueRandom; };
  // Random groups: count the zones the note could play, then choose one (a Random group never the
  // one it played last, when there's another).
  for (int i = 0; i < int(t.zones.size()); ++i) {
    const SnapZone& z = t.zones[size_t(i)];
    if (!is_random(z) || !matches(z)) continue;
    const int g = z.seq_group % kSeqGroups;
    ++candidates[g];
    if (z.seq == SeqMode::Random && i == last[g]) last_there[g] = true;
  }
  for (int g = 0; g < kSeqGroups; ++g) {
    pick[g] = -1;
    const bool skip_last = last_there[g] && candidates[g] > 1;
    if (candidates[g] == 0) continue;
    random = random * 1664525u + 1013904223u;
    pick[g] = int((random >> 8) % uint32_t(candidates[g] - (skip_last ? 1 : 0)));  // the pick-th, counting on
  }
  for (int i = 0; i < int(t.zones.size()); ++i) {
    const SnapZone& z = t.zones[size_t(i)];
    if (!matches(z)) continue;
    const int g = z.seq_group % kSeqGroups;
    if (is_random(z)) {
      if (pick[g] < 0) continue;
      if (z.seq == SeqMode::Random && i == last[g] && candidates[g] > 1) continue;
      if (pick[g]-- == 0) {
        if (count < kMaxLayers) play[count++] = i;
        last[g] = i;
        pick[g] = -1;
      }
      continue;
    }
    if (z.seq == SeqMode::RoundRobin && z.seq_length > 0) {
      turned[g] = true;
      if (turns[g] % z.seq_length + 1 != z.seq_position) continue;
    }
    if (count < kMaxLayers) play[count++] = i;
  }
  for (int g = 0; g < kSeqGroups; ++g)
    if (turned[g]) ++turns[g];
  if (count == 0) return true;

  // Polyphony in notes: a mono track lets its last note go; at the limit, the oldest held note goes.
  int held = 0;
  uint64_t oldest = UINT64_MAX;
  int oldest_pitch = -1;
  uint64_t oldest_fill = UINT64_MAX;
  int oldest_fill_pitch = -1;
  uint64_t oldest_fill_run = 0;
  for (size_t i = 0; i < voices_.size(); ++i) {
    const Voice* v = voices_[i].get();
    if (v->track == track && v->gate > 0) {
      // Count each note once, by its oldest layer (layers start together: the first of those).
      bool first = true;
      for (size_t j = 0; j < voices_.size() && first; ++j) {
        const Voice* o = voices_[j].get();
        if (j != i && o->track == track && o->gate > 0 && o->note.pitch == v->note.pitch &&
            (o->started < v->started || (o->started == v->started && j < i)))
          first = false;
      }
      if (!first) continue;
      ++held;
      if (v->started < oldest) oldest = v->started, oldest_pitch = v->note.pitch;
      if (v->fill_source && (!fill || v->session_run == run) && v->started < oldest_fill) {
        oldest_fill = v->started;
        oldest_fill_pitch = v->note.pitch;
        oldest_fill_run = v->session_run;
      }
    }
  }
  if (held >= t.voices && oldest_pitch >= 0) {
    if (fill && oldest_fill_pitch < 0) { fill_missed_.fetch_add(1, std::memory_order_relaxed); return true; }
    for (auto& v : voices_)
      if (v->track == track && v->gate > 0 && (!oldest_fill_run || v->session_run == oldest_fill_run) &&
          (t.voices == 1 || v->note.pitch == (oldest_fill_run ? oldest_fill_pitch : oldest_pitch))) cut(*v);
  }
  for (int k = 0; k < count; ++k) {
    Voice* v = fill ? allocate_fill(track, t, n.pitch, run, true) : any_voice(false);
    if (!v) break;  // no more layers at the bounded voice limit
    start_voice(*v, track, n, gate, false, play[k], source, false, audition, fill ? run : 0);
    v->live_owner = v->track == track ? live_owner : -1;
    if (v->track == track && run) {
      v->session_run = run;
      v->session_occurrence = ++session_note_counter_;
      session_trace(SessionEvent::On, run, n.pitch, n.velocity, clock_, v->session_occurrence);
    }
  }
  return true;
}

void Engine::start_note(int track, const Note& n, double tps, const SnapClip& source, uint64_t run) {
  const bool fill = run && fill_run(session_column_for_track(track)) == run;
  if (n.probability < 100) {
    auto& random = fill ? fill_rng_ : rng_;
    random ^= random << 13;
    random ^= random >> 17;
    random ^= random << 5;
    if (int(random % 100) >= n.probability) return;
  }
  // Keep consuming the original probability stream, even when masking this track.
  if (track == recall_track_ && &source != &snap_->recall.clip) {
    // A normal attack also seeds its modulator slots, even when they are all off.
    auto& random = fill ? fill_rng_ : rng_;
    for (int m = 0; m < kModulators; ++m) random = random * 1664525u + 1013904223u;
    return;
  }
  const SnapTrack& t = snap_->tracks[size_t(track)];
#if TWILL_PLUGINS
  if (t.instrument == InstrumentType::Plugin) {
    plugin_note(track, n.pitch, n.velocity, std::max<int64_t>(kSubBlock, int64_t(n.length / tps)));
    if (observer_) observer_->note_on(track, n.pitch, clock_, MacroParams());
    return;
  }
#endif
  if (t.instrument == InstrumentType::MidiOut) {
    const int64_t gate = std::max<int64_t>(kSubBlock, int64_t(n.length / tps));
    // Locked controllers go out just before the note, and hold until it ends.
    for (int i = 0; i < n.num_locks; ++i) {
      const ParamId id = n.locks[i].id;
      if (id != kParamMidiCcA && id != kParamMidiCcB) continue;
      const int which = id - kParamMidiCcA;
      send_cc(track, which, int(std::lround(n.locks[i].value)));
      if (track < kMaxTracks) cc_held_until_[track][which] = clock_ + uint64_t(gate);
    }
    midi_note(t, n.pitch, n.velocity, gate, track, run);
    if (observer_) observer_->note_on(track, n.pitch, clock_, MacroParams());
    return;
  }
  if (start_multi(track, t, n, std::max<int64_t>(kSubBlock, int64_t(n.length / tps)), -1, run, &source)) {
    if (observer_) observer_->note_on(track, n.pitch, clock_, MacroParams());
    return;
  }
  Voice* v = fill ? allocate_fill(track, t, n.pitch, run) : allocate(track, t, n.pitch);
  if (!v) return;
  // Legato (no retrigger) on a one-voice macro track, when this note overlaps the last or starts
  // where it ended (its gate closed within the last couple of grid blocks): for gliding notes, and
  // for every note on a legato track.
  const bool touching =
      v->track == track && v->sequenced && v->session_run == run && v->live_owner < 0 && (v->gate > 0 || clock_ - v->released <= uint64_t(2 * kSubBlock));
  const bool legato =
      t.instrument == InstrumentType::Macro && t.voices == 1 && touching && (n.glide || t.legato);
  start_voice(*v, track, n, std::max<int64_t>(kSubBlock, int64_t(n.length / tps)), legato, -1,
              &source, false, run == UINT64_MAX, fill ? run : 0);
  if (v->track == track) {
    v->session_run = run;
    v->session_occurrence = run ? ++session_note_counter_ : 0;
    session_trace(SessionEvent::On, run, n.pitch, n.velocity, clock_, v->session_occurrence);
  }
  if (observer_ && v->track == track) observer_->note_on(track, n.pitch, clock_, v->params);
}

void Engine::schedule(double t0, double t1, double phase) {
  const double tps = tempo() * kTicksPerQuarter / (60.0 * kSampleRate);
  for (int ti = 0; ti < int(snap_->tracks.size()); ++ti) {
    const int col = session_column_for_track(ti);
    if (col >= 0 && (session_runs_[col].scene >= 0 || fill_run(col))) continue;
    // The transport itself ends at Song EOF, including for untouched Arrangement tracks.
    // Clip the look-ahead before it can emit an onset beyond the final edge one grid early.
    double end = t1;
    if (song_sequence_) {
      const double edge = song_origin_ + snap_->song_plan.total_ticks;
      if (edge < phase + (t1 - t0)) {
        end = t0 + std::max(0.0, edge - phase);
        if (std::abs(end - std::round(end)) < 1e-8) end = std::round(end);
      }
    }
    if (col >= 0 && session_pending_[col].scene >= 0) {
      // Arrangement searches the block ahead. Do not emit a downbeat from the old
      // source one grid early while the quantized handoff is still pending.
      const auto& pending = session_pending_[col];
      if (!pending.immediate && pending.tick < phase + (end - t0)) {
        end = t0 + std::max(0.0, pending.tick - phase);
        if (std::abs(end - std::round(end)) < 1e-8) end = std::round(end);
      }
    }
    if (end > t0) schedule_arrangement_track(ti, t0, end, tps);
  }
}

void Engine::schedule_arrangement_track(int ti, double t0, double t1, double tps) {
  const SnapTrack& t = snap_->tracks[size_t(ti)];
  if (!t.audible) return;
  const bool loop = snap_->loop && snap_->loop_end > snap_->loop_start;
  const double ls = snap_->loop_start, le = snap_->loop_end;
  // How far ahead of the transport this track's notes are found: early is ahead, late behind.
  double lead = -t.timing_ms * 0.001 * kSampleRate * tps;
  if (loop) lead = std::max(-(le - ls) / 2, std::min((le - ls) / 2, lead));
  if (lead == 0) {
    schedule_track(ti, t0, t1, tps);
    return;
  }
  double a = first_block_ && lead > 0 ? t0 : t0 + lead, b = t1 + lead;
  if (loop && lead > 0 && t0 < le && b > le) {
    // Early, near the loop's end: the notes just after the loop's start, ahead of the wrap.
    if (a < le) schedule_track(ti, a, le, tps);
    schedule_track(ti, ls + std::max(0.0, a - le), ls + (b - le), tps);
  } else if (loop && lead < 0 && looped_ && t0 >= ls && a < ls) {
    // Late, just after the wrap: the notes from the loop's end.
    schedule_track(ti, le - (ls - a), std::min(le, le - (ls - b)), tps);
    if (b > ls) schedule_track(ti, ls, b, tps);
  } else {
    if (lead < 0 && !looped_) a = std::max(a, started_at_);  // nothing from before the start
    if (a < b) schedule_track(ti, a, b, tps);
  }
}

void Engine::schedule_track(int ti, double t0, double t1, double tps) {
  const SnapTrack& t = snap_->tracks[size_t(ti)];
  // Swing: the notes that play in [t0, t1) are those whose places, swung, fall there; each one's
  // end is swung too, so its length changes with it. The loop's ends stay put: a note swung past
  // the end plays at it, before the wrap, and none from before the start plays after it.
  const int swing = t.swing;
  const Tick unit = snap_->swing_unit;
  if (swing > kSwingStraight) {
    const bool loop = snap_->loop && snap_->loop_end > snap_->loop_start;
    auto fixed = [&](double x) { return loop && (x == double(snap_->loop_start) || x == double(snap_->loop_end)); };
    if (!fixed(t0)) t0 = unswing_tick(t0, swing, unit, snap_->bar_ticks);
    if (!fixed(t1)) t1 = unswing_tick(t1, swing, unit, snap_->bar_ticks);
    if (t1 <= t0) return;
  }
  for (const SnapPlacement& pl : t.placements) {
    if (pl.start >= t1) break;  // placements are sorted by start
    double a = std::max(t0, double(pl.start)), b = std::min(t1, double(pl.start + pl.length));
    if (a >= b) continue;
    // Into clip time, looping the clip.
    const double len = pl.clip->length;
    double la = std::fmod(a - pl.start + pl.offset, len), lb = la + (b - a);
    double segments[2][2] = {{la, std::min(lb, len)}, {0, lb - len}};
    for (int k = 0; k < 2; ++k) {
      const double* seg = segments[k];
      if (seg[1] <= seg[0]) continue;
      const auto& notes = pl.clip->notes;
      auto it = std::lower_bound(notes.begin(), notes.end(), seg[0],
                                 [](const Note& n, double s) { return n.start < s; });
      // The song position of clip time 0 in this segment.
      const double origin = k == 0 ? a - la : a + (len - la);
      for (; it != notes.end() && it->start < seg[1]; ++it) {
        if (swing <= kSwingStraight) {
          start_note(ti, *it, tps, *pl.clip);
          continue;
        }
        const double at = origin + it->start;
        Note n = *it;
        const Tick bar = snap_->bar_ticks;
        n.length = Tick(std::lround(swing_tick(at + it->length, swing, unit, bar) - swing_tick(at, swing, unit, bar)));
        start_note(ti, n, tps, *pl.clip);
      }
    }
  }
}

void Engine::release(Voice& v, uint64_t trace_sample) {
  session_trace(SessionEvent::Off, v.session_run, v.note.pitch, 0,
                trace_sample ? trace_sample : clock_, v.session_occurrence);
  v.gate = 0;
  v.released = clock_;
  if (v.instrument == InstrumentType::Macro) v.synth->note_off();
  v.env.gate_off();
}

void Engine::release_all() {
  for (auto& v : voices_)
    if (v->gate > 0) release(*v);
}

// A stretch of frames with every read inside the sample and no loop, end or crossfade in reach.
void Engine::render_sampler_run(Voice& v, float* l, float* r, int n) {
  const SampleData& s = *v.sample;
  const int16_t* pcm = s.pcm.data();
  constexpr float kScale = 1.0f / 32767.0f;
  double pos = v.pos;
  const double inc = v.inc;
  if (s.channels == 1) {
    for (int i = 0; i < n; ++i) {
      const int i0 = int(pos);
      const float t = float(pos - i0);
      const int16_t* p = pcm + (i0 - 1);
      l[i] = r[i] = hermite4(p[0] * kScale, p[1] * kScale, p[2] * kScale, p[3] * kScale, t);
      pos += inc;
    }
  } else {
    for (int i = 0; i < n; ++i) {
      const int i0 = int(pos);
      const float t = float(pos - i0);
      const int16_t* p = pcm + 2 * (i0 - 1);
      l[i] = hermite4(p[0] * kScale, p[2] * kScale, p[4] * kScale, p[6] * kScale, t);
      r[i] = hermite4(p[1] * kScale, p[3] * kScale, p[5] * kScale, p[7] * kScale, t);
      pos += inc;
    }
  }
  v.pos = pos;
}

void Engine::render_sampler(Voice& v, float* l, float* r, int n) {
  const SampleData& s = *v.sample;
  const int last = s.frames - 1;
  auto at = [&](int i, int ch) { return s.at(std::max(0, std::min(last, i)), ch); };
  const bool mono = s.channels == 1;
  for (int i = 0; i < n; ++i) {
    if (v.done) {
      l[i] = r[i] = 0;
      continue;
    }
    // Most of a sample is far from its ends, its loop points and its crossfade: there, a run of
    // frames needs none of the checks below. (Forwards only; the rest takes the careful way.)
    if (v.dir > 0 && v.pos >= 1 && v.pos >= v.begin) {
      double limit = v.loop == LoopMode::Off ? double(v.end) : double(v.loop_b);
      if (v.xfade > 0 && v.loop == LoopMode::Forward) limit = std::min(limit, double(v.loop_b - v.xfade));
      limit = std::min(limit, double(last - 2));
      // Frames whose read and whose step both stay short of the limit.
      const double room = (limit - v.pos) / v.inc - 1;
      const int k = room > 0 ? int(std::min(room, double(n - i))) : 0;
      if (k > 0) {
        render_sampler_run(v, l + i, r + i, k);
        i += k - 1;
        continue;
      }
    }
    const int i0 = int(std::floor(v.pos));
    const float t = float(v.pos - i0);
    l[i] = hermite4(at(i0 - 1, 0), at(i0, 0), at(i0 + 1, 0), at(i0 + 2, 0), t);
    r[i] = mono ? l[i] : hermite4(at(i0 - 1, 1), at(i0, 1), at(i0 + 1, 1), at(i0 + 2, 1), t);
    // A crossfaded loop: over its last `xfade` frames, the audio the same distance before the
    // loop's start fades in as the end fades out; at the end the loop's start carries on from it.
    if (v.xfade > 0 && v.loop == LoopMode::Forward && v.dir > 0 && v.pos >= v.loop_b - v.xfade && v.pos < v.loop_b) {
      const float x = float((v.pos - (v.loop_b - v.xfade)) / v.xfade);  // 0..1 across the fade
      float g_out, g_in;
      if (v.xfade_linear) g_out = 1 - x, g_in = x;
      else g_out = std::cos(x * 1.5707963f), g_in = std::sin(x * 1.5707963f);
      const int j0 = i0 - (v.loop_b - v.loop_a);
      const float pl = hermite4(at(j0 - 1, 0), at(j0, 0), at(j0 + 1, 0), at(j0 + 2, 0), t);
      const float pr = mono ? pl : hermite4(at(j0 - 1, 1), at(j0, 1), at(j0 + 1, 1), at(j0 + 2, 1), t);
      l[i] = l[i] * g_out + pl * g_in;
      r[i] = r[i] * g_out + pr * g_in;
    }
    v.pos += v.inc * v.dir;
    switch (v.loop) {
      case LoopMode::Off:
        if (v.pos >= v.end || v.pos < v.begin) v.done = true;
        break;
      case LoopMode::Forward: {
        const double len = v.loop_b - v.loop_a;
        if (v.dir > 0 && v.pos >= v.loop_b) v.pos -= len;
        if (v.dir < 0 && v.pos < v.loop_a) v.pos += len;
        break;
      }
      case LoopMode::PingPong:
        if (v.dir > 0 && v.pos >= v.loop_b) {
          v.pos = 2.0 * v.loop_b - v.pos;
          v.dir = -1;
        } else if (v.dir < 0 && v.pos < v.loop_a) {
          v.pos = 2.0 * v.loop_a - v.pos;
          v.dir = 1;
        }
        break;
    }
  }
}

void Engine::update_lanes(double tick) {
  for (int ti = 0; ti < int(snap_->tracks.size()) && ti < kMaxTracks; ++ti) {
    int& count = lane_counts_[ti];
    const int col = session_column_for_track(ti);
    if (fill_run(col)) { count = 0; continue; }
    if (col >= 0 && session_runs_[col].scene >= 0) continue;  // active Session/STOP filled it
    count = 0;
    for (const SnapPlacement& pl : snap_->tracks[size_t(ti)].placements) {
      if (pl.start > tick) break;
      if (tick >= pl.start + pl.length || pl.clip->lanes.empty()) continue;
      const Tick ct = Tick(std::fmod(tick - pl.start + pl.offset, double(pl.clip->length)));
      for (const Lane& l : pl.clip->lanes)
        if (count < kMaxLanesPerClip) lane_values_[ti][count++] = LaneValue{l.param, l.value_at(ct)};
      break;
    }
  }
}

namespace {
float lfo_value(LfoShape shape, float ph, float random) {
  switch (shape) {
    case LfoShape::Sine: return std::sin(6.2831853f * ph);
    case LfoShape::Triangle: return 1 - 4 * std::fabs(ph - 0.5f);
    case LfoShape::Saw: return 2 * ph - 1;
    case LfoShape::Square: return ph < 0.5f ? 1 : -1;
    case LfoShape::Random: return random;
  }
  return 0;
}
}  // namespace

float Engine::lfo_hz_now(const Modulator& m) const {
  return m.sync ? float(tempo() / 60.0 / lfo_sync_beats(m.rate, snap_->bar_beats)) : lfo_hz(m.rate);
}

void Engine::update_track_lfos(bool playing) {
  for (int ti = 0; ti < int(snap_->tracks.size()) && ti < kMaxTracks; ++ti) {
    const SnapTrack& t = snap_->tracks[size_t(ti)];
    if (t.matrix_mask && clock_ % 48 == 0) {
      auto& frame = matrix_frames_[ti];
      frame.controls(t.matrix, performance_[ti].values);
      for (int j = 0; j < 3; j++) {
        const auto& l = t.matrix.lfo[j];
        if (!(t.matrix_mask & (1u << (MLfo1 + j)))) continue;
        const float beats = matrix_beats(l.sync, snap_->bar_beats);
        const float scale = j ? 1 : frame.rate;
        const float hz = l.sync ? float(tempo() / 60) / beats : l.hz;
        frame.hz[j] = hz * scale;
        if (l.retrigger) continue;
        frame.osc[j].advance(l, 4.f * kSubBlock / kSampleRate, hz * scale, 17 + 12347 * j,
                             l.sync && playing && scale == 1 ? tick_ / (beats * kTicksPerQuarter) : -1);
      }
    }
    for (int i = 0; i < kModulators; ++i) {
      const Modulator& m = t.mods[i];
      if (m.type != ModType::Lfo || m.retrigger) continue;
      float& ph = track_lfo_phase_[ti][i];
      const float before = ph;
      if (m.sync && playing) {  // where the song is in the cycle: lines up with the bars
        const double cycle = lfo_sync_beats(m.rate, snap_->bar_beats) * kTicksPerQuarter;
        ph = float(tick_ / cycle - std::floor(tick_ / cycle));
      } else {
        ph += lfo_hz_now(m) * kSubBlock / float(kSampleRate);
        ph -= std::floor(ph);
      }
      if (ph < before) {  // a new cycle: a new random value
        rng_ = rng_ * 1664525u + 1013904223u;
        track_lfo_random_[ti][i] = (rng_ >> 8) / float(1 << 24) * 2 - 1;
      }
    }
  }
}

void Engine::update_modulators(Voice& v, const SnapTrack& t) {
  const float sr = float(kSampleRate);
  const float elapsed = float(clock_ - v.mod_started) / sr;
  if (t.matrix_mask) {
    v.mx.step(t.matrix, t.matrix_mask, matrix_frames_[v.track], kSubBlock / sr, elapsed,
              v.gate > 0 ? -1.f : float(clock_ - v.released) / sr,
              matrix_curve(v.env.level(), t.matrix.amp_curve), v.note.velocity / 127.f,
              std::clamp((v.note.pitch - 60) / 48.f, -1.f, 1.f));
  }
  for (int i = 0; i < kModulators; ++i) {
    const Modulator& m = t.mods[i];
    float out = 0;
    switch (m.type) {
      case ModType::Off:
        break;
      case ModType::Envelope: {
        const float a = env_seconds(m.attack), d = env_seconds(m.decay);
        out = elapsed < a ? elapsed / a : std::exp(-4.6f * (elapsed - a) / d);
        break;
      }
      case ModType::Lfo: {
        if (!m.retrigger && v.track >= 0 && v.track < kMaxTracks) {  // the track's, kept by update_track_lfos
          out = lfo_value(m.shape, track_lfo_phase_[v.track][i], track_lfo_random_[v.track][i]);
          break;
        }
        float& ph = v.mod_phase[i];
        ph += lfo_hz_now(m) * kSubBlock / sr;
        if (ph >= 1) {
          ph -= std::floor(ph);
          auto& random = v.session_run == UINT64_MAX ? recall_dsp_rng_ : v.arp_source ? arp_dsp_rng_ : v.fill_source ? fill_rng_ : rng_;
          random = random * 1664525u + 1013904223u;
          v.mod_random[i] = (random >> 8) / float(1 << 24) * 2 - 1;
        }
        out = lfo_value(m.shape, ph, v.mod_random[i]);
        break;
      }
      case ModType::Velocity:
        out = v.note.velocity / 127.0f;
        break;
      case ModType::KeyTrack:
        out = std::max(-1.0f, std::min(1.0f, (v.note.pitch - 60) / 48.0f));
        break;
    }
    v.mod_out[i] = out;
  }
}

// One voice's grid block (n samples): its sound after the track's level and pan, and its sends,
// into `out`, for render_block to add up in voice order. Touches only the voice and `out`, and
// reads what render_block set up for the block, so voices can render on several threads at once.
void Engine::render_voice(Voice& v, int n, bool grid_start, bool grid_end, float glide_step, VoiceOut& out) {
  float main[kSubBlock], aux[kSubBlock], vl[kSubBlock], vr[kSubBlock];
  const SnapTrack& t = snap_->tracks[size_t(v.track)];
  const int tl = v.track < kMaxTracks ? v.track : 0;
  const int column = session_column_for_track(tl);
  const uint64_t fill = fill_run(column);
  const bool current = !v.sequenced || column < 0 ||
      (fill ? v.session_run == fill :
       v.session_run ? session_runs_[column].run == v.session_run : session_runs_[column].scene < 0);
  const int lanes = current && v.track < kMaxTracks ? lane_counts_[tl] : 0;
  Settings set = locked(t, v.note, lane_values_[tl], lanes);
  // Mixer automation: level and pan.
  float track_level = t.level, track_pan = t.pan;
  float send_c = t.send_chorus, send_d = t.send_delay, send_r = t.send_reverb;
  for (int li = 0; li < lanes; ++li) {
    const LaneValue& lv = lane_values_[tl][li];
    if (lv.id == kParamLevel) track_level = lv.value;
    if (lv.id == kParamPan) track_pan = lv.value;
    if (lv.id == kParamSendChorus) send_c = lv.value;
    if (lv.id == kParamSendDelay) send_d = lv.value;
    if (lv.id == kParamSendReverb) send_r = lv.value;
  }
  // A kit drum's own sends on top (zero for every other voice).
  send_c = std::min(1.0f, send_c + v.send_add[0]);
  send_d = std::min(1.0f, send_d + v.send_add[1]);
  send_r = std::min(1.0f, send_r + v.send_add[2]);
  float pitch_offset = current ? performance_[tl].pitch : 0.f;
  unsigned routed_macros = t.matrix_mask & ((1u << MMacro1) | (1u << MMacro2) | (1u << MMacro3) | (1u << MMacro4));
  if (current && have_performance_) {
    const auto& axis = performance_[tl].values;
    for (int j = 0; j < 2; ++j) {
      if (routed_macros & (1u << (MMacro1 + j))) continue;
      const float amount = axis[2 + j];
      if (amount == 0) continue;
      const ParamId param = performance_macro_param(t.instrument,
          j == 0 ? PerformanceTarget::Macro1 : PerformanceTarget::Macro2);
      if (param == kParamNone || v.note.lock(param)) continue;  // a P1 note lock stays authoritative
      const float base = get_param(set, param);  // already includes a regular automation lane
      set_param(set, param, base + amount * (amount < 0 ? base : 1.f - base));
    }
  }
  for (int m = 0; m < kModulators; ++m) {
    const Modulator& mod = t.mods[m];
    if (mod.type == ModType::Off || mod.dest == kParamNone) continue;
    const float amount = mod.depth * v.mod_out[m];
    if (mod.dest == kParamPitch) {
      pitch_offset += amount * 24;
    } else if (mod.dest == kParamFineTune && v.instrument == InstrumentType::Sampler) {
      pitch_offset += amount;  // a semitone at full depth; Start is start_sampler's
    } else if (const ParamInfo* info = param_info(mod.dest)) {
      set_param(set, mod.dest, get_param(set, mod.dest) + amount * (info->max - info->min));
    }
  }
  const bool stereo_out = set.macro.output == MacroOutput::Stereo;
  const bool wide_out = set.macro.output == MacroOutput::Wide;
  const bool stereo_synth = stereo_out || wide_out;
  float blend = set.macro.output == MacroOutput::Main ? 0.f : set.macro.output == MacroOutput::Aux ? 1.f : .5f;
  float spray = std::clamp(set.sampler.grain_spray, 0.f, 1.f);
  float scatter = std::clamp(set.sampler.grain_scatter, 0.f, 1.f);
  float spread = std::clamp(set.sampler.grain_spread, 0.f, 1.f);
  if (t.matrix_mask)
    for (const auto& r : t.matrix.routes) {
      if (!r.source || r.bypass) continue;
      const float x = r.depth * v.mx.src[r.source];
      switch (r.dest) {
        case kParamPitch:
          pitch_offset += 24 * x;
          break;
        case kParamFineTune:
          pitch_offset += x;
          break;
        case kParamLevel:
          track_level = std::clamp(track_level * std::clamp(1 + x, 0.f, 2.f), 0.f, 1.8f);
          break;
        case kParamPan:
          track_pan = std::clamp(track_pan + x, -1.f, 1.f);
          break;
        case MXMix:
          blend = std::clamp(blend + x, 0.f, 1.f);
          break;
        case MXSpray:
          spray += x;
          break;
        case MXScatter:
          scatter += x;
          break;
        case MXSpread:
          spread += x;
          break;
        default:
          if (r.dest < 20 || (r.dest >= 31 && r.dest <= 49)) {
            auto id = ParamId(r.dest);
            set_param(set, id, std::clamp(get_param(set, id) + x, 0.f, 1.f));
          }
      }
    }
  spray = std::clamp(spray, 0.f, 1.f);
  scatter = std::clamp(scatter, 0.f, 1.f);
  spread = std::clamp(spread, 0.f, 1.f);
  set.tone.resonance = std::clamp(set.tone.resonance, 0.f, 0.95f);
  if (grid_start) {
    v.tone.set(set.tone, float(kSampleRate));
    if (v.session_run && observer_) {
      session_trace(SessionEvent::Parameter, v.session_run, kParamTimbre, set.macro.timbre, clock_, v.session_occurrence);
      session_trace(SessionEvent::Parameter, v.session_run, kParamLevel, track_level, clock_, v.session_occurrence);
    }
  }
  float env_from = 1, env_to = 1;
  const bool use_adsr = v.instrument == InstrumentType::Sampler || set.tone.amp_mode == 1;
  if (use_adsr && grid_start) {
    env_from = v.env.advance(set.tone, kSubBlock, float(kSampleRate));
    env_to = v.env.level();
  } else if (use_adsr) {
    env_from = env_to = v.env.level();
  }
  if (t.matrix.amp_curve != 0) {
    env_from = matrix_curve(env_from, t.matrix.amp_curve);
    env_to = matrix_curve(env_to, t.matrix.amp_curve);
  }
  if (v.fade_per_block < 1) {  // a kit slot's decay, on top of the envelope
    env_from *= v.fade;
    if (grid_start) v.fade *= v.fade_per_block;
    env_to *= v.fade;
    if (v.fade < 0.001f) v.done = true;  // faded out: free it at the end of the grid block
  }

  if (v.instrument == InstrumentType::Macro) {
    if (grid_start) v.glide_note += (v.pitch_target - v.glide_note) * glide_step;
    MacroParams p = macro_params_for(set.macro, set.tone, v.glide_note + pitch_offset);
    // With the ADSR in charge the low-pass gate stays open and the envelope is applied here, as
    // a plain amplifier: the gate's own slow closing would otherwise smooth the envelope away
    // (a retriggered note's attack, for one, would be inaudible).
    p.level = 1;
    p.envelope = env_to;  // what the FM, timbre and morph amounts follow
    p.arp_step = float(60.0 * kSampleRate / (tempo() * arp_steps_per_beat(set.macro.arp_rate)));
    v.params = p;
    v.synth->render(p, main, aux, n);
    if (stereo_out) {
      const float cross = std::clamp(std::abs(blend - 0.5f), 0.f, 0.45f);
      for (int i = 0; i < n; ++i) {
        const float e = use_adsr ? env_from + (env_to - env_from) * float(i + 1) / float(n) : 1.0f;
        vl[i] = ((1.f - cross) * main[i] + cross * aux[i]) * e;
        vr[i] = ((1.f - cross) * aux[i] + cross * main[i]) * e;
      }
    } else if (wide_out) {
      for (int i = 0; i < n; ++i) {
        const float mix = (1.f - blend * 0.5f) * main[i] + (blend * 0.5f) * aux[i];
        const float side = 0.25f * (main[i] - aux[i]);
        const float delayed = v.wide_buf[v.wide_pos];
        v.wide_buf[v.wide_pos] = mix;
        if (++v.wide_pos >= Voice::kWideDelay) v.wide_pos = 0;
        const float e = use_adsr ? env_from + (env_to - env_from) * float(i + 1) / float(n) : 1.0f;
        vl[i] = (mix + side) * e;
        vr[i] = (0.55f * mix + 0.45f * delayed - side) * e;
      }
    } else {
      for (int i = 0; i < n; ++i) {
        const float x = blend == 0     ? main[i]
                        : blend == 1   ? aux[i]
                        : blend == .5f ? .5f * (main[i] + aux[i])
                                       : (1 - blend) * main[i] + blend * aux[i];
        const float e = use_adsr ? env_from + (env_to - env_from) * float(i + 1) / float(n) : 1.0f;
        vl[i] = vr[i] = x * e;
      }
    }
  } else {
    v.inc = v.base_inc * (pitch_offset != 0 ? std::exp2(pitch_offset / 12.0) : 1.0);
    if (v.grain_mode) {
      const auto& sm = set.sampler;
      const float fine = sm.fine - v.grain_fine_at_onset;
      v.grain.render(*v.sample, v.begin, v.end, v.dir < 0, v.inc * (fine != 0 ? std::exp2(fine / 12.0) : 1.0),
                     sm.grain_position, sm.grain_size, sm.grain_density, v.gate > 0 && v.cut_left == 0, vl, vr, n,
                     spray, scatter, spread);
    } else render_sampler(v, vl, vr, n);
    if (v.one_shot && (std::abs(v.kit_filter) > 0.005f || v.kit_drive > 0.005f)) {
      if (v.kit_filter_a > 0.f) {
        const float a = v.kit_filter_a;
        const bool hp = v.kit_filter_hp;
        for (int i = 0; i < n; ++i) {
          v.kit_lp[0] += a * (vl[i] - v.kit_lp[0]);
          if (std::abs(v.kit_lp[0]) < 1e-24f) v.kit_lp[0] = 0.f;
          v.kit_lp[1] += a * (vr[i] - v.kit_lp[1]);
          if (std::abs(v.kit_lp[1]) < 1e-24f) v.kit_lp[1] = 0.f;
          vl[i] = hp ? vl[i] - v.kit_lp[0] : v.kit_lp[0];
          vr[i] = hp ? vr[i] - v.kit_lp[1] : v.kit_lp[1];
        }
      }
      if (v.kit_drive > 0.005f) {
        const float g = v.kit_drive_g;
        const float mk = v.kit_drive_mk;
        for (int i = 0; i < n; ++i) {
          vl[i] = fast_tanh(vl[i] * g) * mk;
          vr[i] = fast_tanh(vr[i] * g) * mk;
        }
      }
    }
    // The envelope, ramped across the block.
    if (env_from == env_to) {
      for (int i = 0; i < n; ++i) vl[i] *= env_to, vr[i] *= env_to;
    } else {
      const float step = (env_to - env_from) / float(n);
      for (int i = 0; i < n; ++i) {
        const float e = env_from + step * float(i + 1);
        vl[i] *= e;
        vr[i] *= e;
      }
    }
  }
  v.tone.process(vl, vr, n, v.instrument == InstrumentType::Macro && !stereo_synth);
  bool cut_done = false;
  if (v.cut_left > 0) {  // cut off for a new note: a straight fade to silence
    for (int i = 0; i < n; ++i) {
      const float g = float(std::max(0, v.cut_left - i - 1)) / float(kCutSamples);
      vl[i] *= g;
      vr[i] *= g;
    }
    v.cut_left = std::max(0, v.cut_left - n);
    cut_done = v.cut_left == 0;
  }

  // Mix. The macro oscillator is mono: equal-power pan. Samples are stereo: balance, plus
  // the kit slot's own pan.
  float gl, gr;
  if (v.instrument == InstrumentType::Macro) {
    if (track_pan != v.cached_pan) {
      v.cached_pan = track_pan;
      v.pan_l = std::cos((track_pan + 1) * 0.785398f);
      v.pan_r = std::sin((track_pan + 1) * 0.785398f);
    }
    gl = v.pan_l;
    gr = v.pan_r;
  } else {
    const float pan = std::max(-1.0f, std::min(1.0f, track_pan + v.pan));
    gl = pan > 0 ? 1 - pan : 1;
    gr = pan < 0 ? 1 + pan : 1;
  }
  gl *= track_level * v.gain;
  gr *= track_level * v.gain;
  float& peak = v.block_peak;
  float meter = 0;
  out.tl = tl;
  out.audition = v.audition_sound;
  out.sends = send_c != 0 || send_d != 0 || send_r != 0;
  out.send_c = send_c, out.send_d = send_d, out.send_r = send_r;
  for (int i = 0; i < n; ++i) {
    const float l = vl[i] * gl, r = vr[i] * gr;
    out.l[i] = l;
    out.r[i] = r;
    peak = std::max(peak, std::max(std::fabs(vl[i]), std::fabs(vr[i])));
    meter = std::max(meter, std::max(std::fabs(l), std::fabs(r)));
  }
  out.meter = meter;

  if (v.gate > 0) {
    v.gate -= n;
    if (v.gate <= 0) release(v, clock_ + uint64_t(n));
    else if (v.one_shot && grid_end && v.env.idle()) v.track = -1;  // choked or hit again: free
  } else if (grid_end) {
    v.quiet = peak < kQuietLevel ? v.quiet + 1 : 0;
    bool finished;
    if (v.instrument == InstrumentType::Sampler) finished = v.done || v.env.idle();
    else if (use_adsr) finished = v.env.idle();
    else finished = v.quiet > kQuietBlocksToFree;
    if (finished || clock_ - v.started > uint64_t(kMaxRingSamples)) v.track = -1;  // free
  }
  if (v.instrument == InstrumentType::Sampler && v.done && grid_end) v.track = -1;
  if (cut_done) v.track = -1;  // faded out after a cut: free
  if (grid_end) {
    v.last_peak = peak;
    peak = 0;
  }
}

void Engine::start_workers(int count, void (*set_priority)(bool), const std::atomic<bool>* follow) {
#ifndef __EMSCRIPTEN__
  for (int i = 0; i < count && workers_.size() < 7; ++i)
    workers_.emplace_back([this, set_priority, follow] { worker_main(set_priority, follow); });
#else
  (void)count, (void)set_priority, (void)follow;
#endif
}

namespace {
inline void cpu_relax() {
#if defined(__aarch64__) || defined(__arm__)
  asm volatile("yield");
#elif defined(__x86_64__) || defined(__i386__)
  __builtin_ia32_pause();
#endif
}
}  // namespace

void Engine::worker_main(void (*set_priority)(bool), const std::atomic<bool>* follow) {
  bool real_time = false;
  while (!quit_workers_.load(std::memory_order_relaxed)) {
    // Real-time only while the audio thread is (checked as each callback starts and as it goes).
    const bool want = set_priority && (!follow || follow->load(std::memory_order_relaxed));
    if (want != real_time && set_priority) {
      set_priority(want);
      real_time = want;
    }
#if TWILL_FUTEX_WAKE
    // Wait for an actual batch, not every callback (silence and light loads stay serial).
    // Register before checking the predicate. A racing post either becomes visible here
    // or changes the epoch, in which case FUTEX_WAIT cannot miss the wakeup.
    if (!work_waiting()) {
      sleepers_.fetch_add(1, std::memory_order_seq_cst);
      const uint32_t epoch = wake_epoch_.load();
      if (!quit_workers_.load() && !work_waiting())
        syscall(SYS_futex, &wake_epoch_, FUTEX_WAIT_PRIVATE, epoch, nullptr, nullptr, 0);
      sleepers_.fetch_sub(1, std::memory_order_seq_cst);
      continue;
    }
#else
    if (!in_callback_.load(std::memory_order_acquire)) {
      std::unique_lock<std::mutex> lock(wake_mutex_);
      wake_.wait(lock, [this] { return quit_workers_.load() || in_callback_.load(); });
      continue;
    }
#endif
#if TWILL_PLUGINS
    if (plugin_task_state_.load(std::memory_order_acquire) == 1) {
      int posted = 1;
      if (plugin_task_state_.compare_exchange_strong(posted, 2, std::memory_order_acq_rel)) {
        run_plugin_task();
        plugin_task_state_.store(3, std::memory_order_release);
      }
    }
#endif
    claim_jobs();
    // Nothing left to take: spin a little for the next grid block's voices (they come microseconds
    // apart while a callback renders), then sleep until there is work. A helper never holds its core
    // while the audio thread does something else (a plugin, the effects): other threads, such as a
    // plugin's own, need it. On a kernel without real-time throttling they would otherwise get only
    // its small reserve for ordinary threads, waiting most of a second for it.
    const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(kHelperSpinUs);
    bool work = false;
    while (in_callback_.load(std::memory_order_acquire) && !quit_workers_.load(std::memory_order_relaxed)) {
      if ((work = work_waiting())) break;
      if (std::chrono::steady_clock::now() >= until) break;
      cpu_relax();
    }
#if !TWILL_FUTEX_WAKE
    if (work || !in_callback_.load(std::memory_order_acquire)) continue;
    sleepers_.fetch_add(1, std::memory_order_seq_cst);
    {
      std::unique_lock<std::mutex> lock(wake_mutex_);
      wake_.wait(lock, [this] { return quit_workers_.load() || work_waiting(); });
    }
    sleepers_.fetch_sub(1, std::memory_order_seq_cst);
#endif
  }
}

// A job of the current grid block not yet taken, or the plugins' block.
bool Engine::work_waiting() const {
  const uint64_t s = job_state_.load(std::memory_order_seq_cst);
  if ((uint32_t(s >> 16) & 0xffff) > (uint32_t(s) & 0xffff)) return true;
#if TWILL_PLUGINS
  if (plugin_task_state_.load(std::memory_order_seq_cst) == 1) return true;
#endif
  return false;
}

// After posting work: wakes any helper asleep waiting for it. (A helper counts itself in sleepers_
// before it checks for work under the lock, and this reads sleepers_ after the work is posted, so
// one of the two always sees the other.)
void Engine::wake_sleepers() {
  std::atomic_thread_fence(std::memory_order_seq_cst);
  if (sleepers_.load(std::memory_order_seq_cst) == 0) return;
#if TWILL_FUTEX_WAKE
  static_assert(sizeof(wake_epoch_) == 4 && std::atomic<uint32_t>::is_always_lock_free);
  wake_epoch_.fetch_add(1);
  syscall(SYS_futex, &wake_epoch_, FUTEX_WAKE_PRIVATE, 7, nullptr, nullptr, 0);
#else
  { std::lock_guard<std::mutex> lock(wake_mutex_); }
  wake_.notify_all();
#endif
}

// Takes the current grid block's voices until none are left, rendering each.
void Engine::claim_jobs() {
  for (;;) {
    uint64_t s = job_state_.load(std::memory_order_acquire);
    const uint32_t count = uint32_t(s >> 16) & 0xffff, next = uint32_t(s) & 0xffff;
    if (next >= count) return;
    // The block's details, read before taking the job: valid if the take succeeds, since nothing
    // changes them while a job of the block is still to be taken.
    const int n = job_n_.load(std::memory_order_relaxed);
    const bool gs = job_grid_start_.load(std::memory_order_relaxed), ge = job_grid_end_.load(std::memory_order_relaxed);
    const float glide = job_glide_.load(std::memory_order_relaxed);
    if (!job_state_.compare_exchange_weak(s, s + 1, std::memory_order_acq_rel, std::memory_order_acquire)) continue;
    render_voice(*voices_[size_t(jobs_[next])], n, gs, ge, glide, job_out_[next]);
    job_done_.fetch_add(1, std::memory_order_release);
  }
}

// This grid block's voices (jobs_), shared out between the audio thread and the helpers.
void Engine::render_jobs() {
  job_done_.store(0, std::memory_order_relaxed);
  const uint64_t block = (job_state_.load(std::memory_order_relaxed) >> 32) + 1;
  job_state_.store(block << 32 | uint64_t(n_jobs_) << 16, std::memory_order_release);
  wake_sleepers();
  claim_jobs();
  // Waiting for helpers still rendering. If one isn't done after a while it may have been taken off
  // its core (by a thread of higher priority, or this one on the same core): sleep a little, so it
  // can finish, rather than spin on.
  for (int spins = 0; job_done_.load(std::memory_order_acquire) < n_jobs_; ++spins) {
    if (spins < 4000) cpu_relax();
    else std::this_thread::sleep_for(std::chrono::microseconds(20));
  }
}

void Engine::render(float* out, int frames) {
  // Timed as a whole, so the load counts everything the callback does.
  const auto t0 = std::chrono::steady_clock::now();
  if (!workers_.empty()) {
#if TWILL_FUTEX_WAKE
    in_callback_.store(true, std::memory_order_release);
#else
    {
      std::lock_guard<std::mutex> lock(wake_mutex_);
      in_callback_.store(true, std::memory_order_release);
    }
    wake_.notify_all();
#endif
  }
  render_block(out, frames);
  if (!workers_.empty()) in_callback_.store(false, std::memory_order_release);
  if (frames <= 0) return;
  const double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  const float load = float(took * kSampleRate / frames);
  const float a = 1.0f - std::exp(-float(frames) / kSampleRate);  // about a second
  load_avg_.store(load_avg_.load(std::memory_order_relaxed) + (load - load_avg_.load(std::memory_order_relaxed)) * a,
                  std::memory_order_relaxed);
  if (load > load_peak_.load(std::memory_order_relaxed)) load_peak_.store(load, std::memory_order_relaxed);
  if (load > load_max_.load(std::memory_order_relaxed)) load_max_.store(load, std::memory_order_relaxed);
  if (load > 1) late_.fetch_add(1, std::memory_order_relaxed);
}

void Engine::reconcile_mix_sources(const Snapshot& next, const MixTrackMatches& matched) {
  const auto& old = *snap_;
  const int old_count = int(old.tracks.size()), next_count = int(next.tracks.size());
  bool topology_changed = false;
  for (int i = 0; i < std::max(old_count, next_count); ++i) {
    const bool moved_or_replaced = matched.old_for_new[i] != i;
    topology_changed |= moved_or_replaced;
    if (moved_or_replaced || old.tracks[i].mix_group != next.tracks[i].mix_group)
      stale_mix_index_[i] = next.mix_command_watermark;
  }
  if (!topology_changed) return;  // fader/solo/mute/reroute is not a change of voice ownership
  const auto previous_source_cutoffs = stale_mix_source_;
  for (int i = 0; i < next_count; ++i) {
    const int from = matched.old_for_new[i];
    stale_mix_source_[i] = from >= 0 ? previous_source_cutoffs[from] : next.mix_command_watermark;
  }

  for (auto& holder : voices_) {
    Voice& v = *holder;
    if (v.track < 0 || v.track >= old_count) continue;
    const int dest = matched.new_for_old[v.track];
    if (dest == v.track) continue;
    // Ambiguous/deleted sources have no destination. A legacy live_note(index, pitch) also has
    // no stable owner capable of delivering its Off to a different index. MIDI input slots and
    // performance pads are stable Off owners, so their voices can follow the actual track.
    const bool index_owner = v.live_owner >= 0 && v.live_owner < int(kTrackLiveKeys);
    if (dest < 0 || index_owner) {
      if (arp_voice_ == &v) close_arp_pulse(arp_phase());
      if (v.gate > 0) release(v);
      v.track = -1;  // a release tail must not escape into the new source's group either
    } else {
      v.track = dest;
    }
  }

  // A split callback can render a few frames before the next scheduler grid. Rehome the
  // old lane/filter-modulation context or clear it; never use the preceding index occupant's.
  // Fixed scratch, used only on source order/replacement, not in the steady render loop.
  struct TrackState {
    LaneValue lanes[kMaxLanesPerClip];
    int lane_count;
    MatrixFrame matrix;
    float lfo_phase[kModulators], lfo_random[kModulators];
    int seq_turn[kSeqGroups], seq_last[kSeqGroups];
    int16_t cc[2];
    uint64_t cc_until[2];
  };
  std::array<TrackState, kMaxTracks> cached;
  for (int i = 0; i < old_count; ++i) {
    auto& a = cached[i];
    a.matrix = matrix_frames_[i];
    a.lane_count = lane_counts_[i];
    std::copy_n(lane_values_[i], a.lane_count, a.lanes);
    std::copy_n(track_lfo_phase_[i], kModulators, a.lfo_phase);
    std::copy_n(track_lfo_random_[i], kModulators, a.lfo_random);
    std::copy_n(seq_turn_[i], kSeqGroups, a.seq_turn);
    std::copy_n(seq_last_[i], kSeqGroups, a.seq_last);
    std::copy_n(cc_sent_[i], 2, a.cc);
    std::copy_n(cc_held_until_[i], 2, a.cc_until);
  }
  for (int i = 0; i < std::max(old_count, next_count); ++i) {
    const int from = matched.old_for_new[i];
    if (from == i) continue;
    const auto* a = from >= 0 ? &cached[from] : nullptr;
    matrix_frames_[i] = a ? a->matrix : MatrixFrame{};
    lane_counts_[i] = a ? a->lane_count : 0;
    if (a) {
      std::copy_n(a->lanes, a->lane_count, lane_values_[i]);
      std::copy_n(a->lfo_phase, kModulators, track_lfo_phase_[i]);
      std::copy_n(a->lfo_random, kModulators, track_lfo_random_[i]);
      std::copy_n(a->seq_turn, kSeqGroups, seq_turn_[i]);
      std::copy_n(a->seq_last, kSeqGroups, seq_last_[i]);
    } else {
      std::fill_n(track_lfo_phase_[i], kModulators, 0.f);
      std::fill_n(track_lfo_random_[i], kModulators, 0.f);
      std::fill_n(seq_turn_[i], kSeqGroups, 0);
      std::fill_n(seq_last_[i], kSeqGroups, 0);
    }
    if (old.session.epoch) continue;  // Session already migrated its physical controller cache
    // Timed MIDI Off and physical owner releases keep their original wire identity. This is
    // only the per-index controller cache; never send Note Off to unrelated wire keys here.
    for (int c = 0; c < 2; ++c) {
      const bool same_wire = a && old.tracks[from].midi_channel == next.tracks[i].midi_channel &&
          old.tracks[from].midi_cc[c] == next.tracks[i].midi_cc[c];
      cc_sent_[i][c] = same_wire ? a->cc[c] : -1;
      cc_held_until_[i][c] = same_wire ? a->cc_until[c] : 0;
    }
  }
}

bool Engine::inserts_processing() const {
  return track_insert_mask_ || master_insert_.active() ||
      std::any_of(group_inserts_.begin(), group_inserts_.end(),
                  [](const InsertProcessor& slot) { return slot.active(); });
}

void Engine::adopt_inserts(const Snapshot* old, const Snapshot& next, const MixTrackMatches& matched) {
  if (!next.has_insert_fx && !inserts_processing()) return;
  const bool same_project = same_mix_project(old, next);
  if (track_insert_mask_ || next.has_track_insert) {
    // Only a genuine change of index needs a scratch copy. The copy is fixed-size and all
    // state remains owned by the callback, never by a retiring Snapshot or a voice worker.
    bool moved = false;
    for (int i = 0; i < int(next.tracks.size()); ++i)
      moved |= matched.old_for_new[i] >= 0 && matched.old_for_new[i] != i;
    const auto apply = [&](const std::array<InsertProcessor, kMaxTracks>* previous) {
      track_insert_mask_ = 0;
      for (int i = 0; i < kMaxTracks; ++i) {
        auto& insert = track_inserts_[i];
        const int from = matched.old_for_new[i];
        if (i >= int(next.tracks.size())) {
          insert.adopt(InsertPlan{}, true);
          continue;
        }
        if (from >= 0 && previous) insert = (*previous)[from];
        insert.adopt(next.tracks[i].insert_fx, from < 0);
        if (insert.active()) track_insert_mask_ |= uint16_t(1u << i);
      }
    };
    if (moved) {
      const auto previous = track_inserts_;
      apply(&previous);
    } else {
      apply(nullptr);
    }
  }
  for (int g = 0; g < kMixGroupCount; ++g)
    group_inserts_[g].adopt(next.group_inserts[g], !same_project || !group_mixer_.active());
  master_insert_.adopt(next.master_insert, !same_project || master_bypass_);
}

void Engine::prepare_track_inserts(int frames, bool group_mix, bool grid_end, const InsertContext& ctx) {
  const auto tracks = track_insert_mask_;
  for (int t = 0; t < kMaxTracks; ++t)
    if (tracks & (1u << t)) std::fill_n(track_insert_dry_[t].data(), 2 * frames, 0.f);
  for (int k = 0; k < n_jobs_; ++k) {
    const VoiceOut& v = job_out_[k];
    if (!(tracks & (1u << v.tl))) continue;
    if (v.audition) track_inserts_[v.tl].mark_audition();
    auto& dry = track_insert_dry_[v.tl];
    for (int i = 0; i < frames; ++i) {
      dry[2 * i] += v.l[i];
      dry[2 * i + 1] += v.r[i];
    }
  }
  for (int t = 0; t < kMaxTracks; ++t) {
    if (!(tracks & (1u << t))) continue;
    auto& insert = track_inserts_[t];
    auto* dry = track_insert_dry_[t].data();
    if (group_mix) group_mixer_.process_track_insert(t, insert, dry, frames, ctx);
    else insert.process(dry, frames, ctx);
    // Keep the same addition order through the end of this scheduler grid even if the
    // insert reaches exact bypass in the middle of a split callback.
    if (grid_end && !insert.active()) track_insert_mask_ &= uint16_t(~(1u << t));
  }
}

void Engine::publish_insert_meters() {
  const bool next = inserts_processing();
  if (!next && !was_insert_metered_) return;
  for (int t = 0; t < kMaxTracks; ++t)
    insert_gr_[t].store(track_inserts_[t].gain_reduction_db(), std::memory_order_relaxed);
  for (int g = 0; g < kMixGroupCount; ++g)
    insert_gr_[kMaxTracks + g].store(group_inserts_[g].gain_reduction_db(), std::memory_order_relaxed);
  insert_gr_.back().store(master_bypass_ ? 0.f : master_insert_.gain_reduction_db(), std::memory_order_relaxed);
  was_insert_metered_ = next;
}

namespace {
MusicLoopTarget loop_target(const Engine::SessionCaptureStamp& s) {
  return {s.epoch, s.scene, s.track, s.run, s.clip, s.length, s.note_revision};
}
}  // namespace

uint64_t Engine::start_session_loop_capture(uint64_t project, const SessionCaptureStamp& source) {
  if (performance_macro_busy() || !project || !source.epoch || !source.scene || !source.track || !source.run ||
      !source.clip || source.length <= 0) return 0;
  return music_capture_->request_start(project, loop_target(source));
}


void Engine::set_performance_macro(const PerformanceMacroRequest& request) {
  // Single writer. The consumer never waits for an in-flight publication.
  auto& m = macro_mailbox_;
  const uint64_t version = m.version.load(std::memory_order_relaxed) + 2;
  m.version.store(version - 1);
  m.project.store(request.project);
  m.stop.store(request.stop);
  m.solo.store(request.solo);
  m.fill_token.store(request.fill_token);
  m.fill_epoch.store(request.fill_epoch);
  m.fill_layout.store(request.fill_layout);
  static_assert(uint32_t(PerformanceFilter::Wash) <= 7u, "PerformanceFilter fits in 3 bits of macro_mailbox_.flags");
  m.flags.store(uint32_t(request.muted_groups & 3u) | ((uint32_t(request.filter) & 7u) << 2) |
                (request.releasing ? 32u : 0u) | ((uint32_t(request.fill_row + 1) & 3u) << 6));
  m.version.store(version);
}

void Engine::read_performance_macro() {
  const auto& m = macro_mailbox_;
  const uint64_t version = m.version.load();
  if (version == macro_seen_ || (version & 1)) return;
  PerformanceMacroRequest request;
  request.project = m.project.load();
  request.stop = m.stop.load();
  request.solo = m.solo.load();
  request.fill_token = m.fill_token.load();
  request.fill_epoch = m.fill_epoch.load();
  request.fill_layout = m.fill_layout.load();
  const uint32_t flags = m.flags.load();
  if (m.version.load() != version) return;
  macro_seen_ = version;
  request.muted_groups = uint8_t(flags & 3u);
  request.filter = PerformanceFilter((flags >> 2) & 7u);
  request.releasing = (flags & 32u) != 0;
  request.fill_row = int((flags >> 6) & 3u) - 1;
  if (request.stop != stop_generation_.load(std::memory_order_relaxed) || music_capture_->audio_loop_active()) {
    if (request.fill_token) {
      seen_fill_token_ = request.fill_token;
      fill_status(music_capture_->audio_loop_active() ? FillResult::Exporting : FillResult::Stopped, request.fill_row);
    }
    request = {};  // a held command from the old transport or a running bounce is never replayed
  }
  fill_request_ = {request.fill_token, request.project, request.fill_epoch, request.fill_layout, request.fill_row};
  if (!snap_ || request.project != snap_->mix_project_generation) request = {};
  live_macro_ = request;
  if (request.solo) take_->interrupt(SessionTake::Unsupported);
  combine_performance_macro(true);
}

void Engine::combine_performance_macro(bool live_edge) {
  auto request = live_macro_;
  if (snap_ && playing_action_.end) {
    request.project = snap_->mix_project_generation;
    request.muted_groups |= playing_action_.muted_groups;
    if (request.filter == PerformanceFilter::Off) {
      request.filter = playing_action_.filter;
      if (!live_edge) request.releasing = playing_action_.releasing;
    }
  }
  macro_dsp_.set(request, snap_);
  publish_performance_macro();
}

void Engine::update_arrangement_action(bool arrangement) {
  // Random access makes seeks and loop restarts independent of every prior edge.
  // At most 11 comparisons per audio grid; only changed states touch the DSP.
  PerformanceAction next;
  if (arrangement && !master_bypass_) {
    const auto& actions = snap_->actions;
    const double at = tick_ + 1.e-8;
    auto it = std::upper_bound(actions.begin(), actions.end(), at,
        [](double tick, const PerformanceAction& a) { return tick < a.start; });
    if (it != actions.begin() && at < (--it)->end) next = *it;
  }
  if (!arrangement && action_tail_) {
    // Session/Song must not inherit a filter tail or muted groups from Arrange.
    macro_dsp_.reset();
    action_tail_ = false;
    playing_action_ = {};
    combine_performance_macro(true);
    return;
  }
  if (next == playing_action_) return;
  playing_action_ = next;
  if (next.end) action_tail_ = true;
  combine_performance_macro(false);
}

void Engine::publish_performance_macro() {
  if (action_tail_ && !macro_dsp_.active()) action_tail_ = false;
  const bool active = macro_dsp_.active() || fill_.mask;
  if (macro_audible_.load(std::memory_order_relaxed) != active)
    macro_audible_.store(active, std::memory_order_release);
}

void Engine::loop_capture_clock(bool scheduled, double tps) {
  if (!music_capture_->audio_loop_active()) return;
  if (!snap_ || !playing_.load(std::memory_order_relaxed) || !session_mode_.load(std::memory_order_relaxed) ||
      song_sequence_ || master_bypass_) {
    music_capture_->refuse_loop(MusicCaptureState::LoopChanged);
    return;
  }
  if (preview_) {
    music_capture_->refuse_loop(MusicCaptureState::AuditionBusy);
    return;
  }
  if (output_boost_.load(std::memory_order_relaxed) != 1.f) {
    music_capture_->refuse_loop(MusicCaptureState::OutputBoost);
    return;
  }
  const auto& target = music_capture_->loop_target();
  for (int col = 0; col < SessionGrid::kColumns; ++col) {
    if (snap_->session.columns[col].track != target.track) continue;
    const auto source = session_capture(col);  // pointer-free acknowledgement from this same producer
    if (!target.matches(loop_target(source))) break;
    if (music_capture_->loop_preflight() &&
        (!(tps > 0) || !std::isfinite(tps) ||
         double(source.length) > tps * (MusicCapture::kMaxFrames + kSubBlock))) {
      music_capture_->refuse_loop(MusicCaptureState::LoopTooLong);
      return;
    }
    music_capture_->loop_clock(clock_, source.elapsed, scheduled, kOutputDelay);
    return;
  }
  music_capture_->refuse_loop(MusicCaptureState::LoopChanged);
}

void Engine::capture_boundary(bool frames) {
  const auto* snapshot = snap_;
  music_capture_->audio_boundary(clock_, snapshot != nullptr, frames,
      snapshot ? snapshot->mix_project_generation : 0, snapshot ? snapshot->session.epoch : 0,
      [this] { return audition_blocks_capture(); });
  if (macro_dsp_.active() || fill_.mask) music_capture_->refuse_loop(MusicCaptureState::PerformanceBusy);
}

bool Engine::audition_blocks_capture() {
  bool busy = audition_wet_ != 0 || clock_ < audition_chorus_until_;
  for (const auto& voice : voices_) {
    const auto& v = *voice;
    busy |= v.audition_synth_dirty || v.audition_filter_dirty || (v.track >= 0 && v.audition_sound);
  }
  for (const auto& slot : track_inserts_) busy |= slot.audition_history();
  for (const auto& slot : group_inserts_) busy |= slot.audition_history();
#if TWILL_PLUGINS
  for (const auto& plugin : plugin_) busy |= plugin.inst && plugin.audition;
#endif
  // A refused Start authorizes cleaning only already-dormant sources. Never zero a
  // sounding voice or feedback line; keep genuine music and normal note input intact.
  audition_cleanup_ = busy;
  return busy;
}

void Engine::clean_dormant_audition() {
  for (size_t i = 0; i < voices_.size(); ++i) {
    auto& v = *voices_[i];
    if (v.audition_synth_dirty && (v.track < 0 || v.instrument != InstrumentType::Macro)) {
      // Voice jobs from the prior callback are already joined. Transfer exactly one pointer
      // each way; the ordinary control collector does every allocation and destruction.
      PlaitsVoice* fresh;
      if (!used_audition_synth_.has_space() || !clean_audition_synth_.pop(fresh)) continue;
      fresh->seed_random(0x21u + uint32_t(i) * 0x9E3779B9u);
      auto* old = v.synth.release();
      v.synth.reset(fresh);  // former owner is empty; there is nothing to destroy
      used_audition_synth_.push(old);
      v.audition_synth_dirty = false;
      if (v.track < 0) {
        v.tone.reset();
        v.env.reset();
        v.audition_filter_dirty = v.audition_sound = false;
      }
      return;
    }
    if (v.track < 0 && v.audition_filter_dirty) {
      v.tone.reset();
      v.env.reset();
      v.audition_filter_dirty = v.audition_sound = false;
      return;
    }
  }
}

void Engine::mark_audition_sends(float chorus, float delay, float reverb, int frames) {
  // If part of a route was muted, tracking may be conservative. It must not be optimistic:
  // a very long echo can otherwise reappear after a deceptively quiet gap.
  if (chorus != 0.f) audition_chorus_until_ = clock_ + uint64_t(frames) + Effects::kChorusHistoryFrames;
  if (delay != 0.f) audition_wet_ |= Effects::AuditionDelay;
  if (reverb != 0.f) audition_wet_ |= mix_.reverb_lofi ? Effects::AuditionLoFi : Effects::AuditionReverb;
}

Engine::RecallClock Engine::recall_clock() const {
  for (int i = 0; i < 4; ++i) {
    const auto seq = recall_version_.load();
    if (seq & 1) continue;
    RecallClock result{recall_published_generation_.load(), recall_tick_.load(), recall_playing_.load()};
    if (seq == recall_version_.load()) return result;
  }
  return {};  // do not splice a torn timing observation into a take
}

void Engine::update_recall(double tps) {
  const auto& r = snap_->recall;
  const uint64_t wanted = r.ticket && r.ticket == recall_requested_.load(std::memory_order_acquire) &&
      r.clock_generation == recall_generation_ && r.track >= 0 && r.track < int(snap_->tracks.size()) &&
      r.clip.length > 0 && !r.clip.notes.empty() && !music_capture_->audio_active() &&
      (snap_->tracks[r.track].instrument == InstrumentType::Macro ||
       snap_->tracks[r.track].instrument == InstrumentType::Sampler) ? r.ticket : 0;
  if (wanted == recall_ticket_ && (recall_track_ < 0 || r.track == recall_track_)) return;
  // A dedicated run marker means cancellation never releases a physical key or Session voice.
  if (recall_ticket_) for (auto& v : voices_)
    if (v->sequenced && v->session_run == UINT64_MAX && v->track >= 0) cut(*v);
  recall_track_ = -1;
  recall_ticket_ = wanted;
  recall_next_ = 0;
  if (!wanted) return;
  const double now = transport_phase(clock_, tps);
  recall_origin_ = playing_.load() ? std::ceil((now - 1e-8) / snap_->bar_ticks) * snap_->bar_ticks
                                    : double(clock_) * tps;
}

void Engine::schedule_recall(double tps) {
  const auto& r = snap_->recall;
  const double now = playing_.load(std::memory_order_relaxed) ? grid_phase_ : double(clock_) * tps;
  if (now + 1e-8 < recall_origin_) return;
  if (recall_track_ < 0) {
    recall_track_ = r.track;
    for (auto& v : voices_)
      if (v->track == recall_track_ && v->sequenced) cut(*v);
  }
  if (now + 1e-8 >= recall_origin_ + r.clip.length) {
    recall_origin_ += r.clip.length;
    recall_next_ = 0;
  }
  // This immutable list is sorted and bounded by the PLAY capture capacity. Only the existing
  // grid and voice path run; audition never sends a Play, Launch or Note On back to the UI.
  while (recall_next_ < r.clip.notes.size() &&
         r.clip.notes[recall_next_].start <= now - recall_origin_ + 1e-8)
    start_note(recall_track_, r.clip.notes[recall_next_++], tps, r.clip, UINT64_MAX);
}

void Engine::render_block(float* out, int frames) {
  // Consume the old route first: a coalesced frame preceding a rerouting snapshot must not
  // migrate to the new physical destination. An as-yet-unknown key gets another read after adoption.
  if (snap_) read_performance_axes(false);
  // Leave the incoming snapshot queued until there is room to retire the old one.
  // The callback is the only producer of outgoing_, so this reserves its next slot.
  for (size_t adopted = 0; adopted < kSnapshotQueueSize; ++adopted) {
    collect_session_note_owners();
    Snapshot* s;
    if ((snap_ && !outgoing_.has_space()) || !incoming_.pop(s)) break;
    Snapshot* old = snap_;
    const bool identify_mix = old && (group_mixer_.active() || s->mix_routing ||
                                      inserts_processing() || s->has_insert_fx);
    const auto matches = identify_mix ? match_mix_sources(old, *s) : MixTrackMatches{};
    if (old) reconcile_arp(*s);  // no pointers into the retired route escape this callback
    if (old && old->session.epoch) reconcile_session_snapshot(*s, !identify_mix);  // may release old column
    if (old) reconcile_performance_routes(*s, identify_mix ? &matches : nullptr);
    if (identify_mix) reconcile_mix_sources(*s, matches);
    if (old && (old->tempo != s->tempo || old->bar_ticks != s->bar_ticks ||
                old->session.epoch != s->session.epoch)) ++recall_generation_;
    // A tempo change takes effect from here: re-anchor the tick position.
    if (!snap_ || (tempo_override_ <= 0 && snap_->tempo != s->tempo)) {
      if (snap_) arp_reanchor_preview(tempo() * kTicksPerQuarter / (60.0 * kSampleRate));
      if (snap_ && playing_.load()) {
        phase_anchor_ = transport_phase(clock_, tempo() * kTicksPerQuarter / (60.0 * kSampleRate));
        phase_clock_ = clock_;
      }
      anchor_tick_ = tick_;
      anchor_clock_ = clock_;
    }
    group_mixer_.adopt(old, *s, matches);
    adopt_inserts(old, *s, matches);  // last old-plan reads precede publishing it to outgoing_
    music_capture_->audio_scope(s->mix_project_generation, s->session.epoch);
    snap_ = s;
    if (!same_mix_project(old, *s)) {
      live_macro_ = {};
      playing_action_ = {};
      action_tail_ = false;
    }
    macro_dsp_.adopt(old, *s);
    publish_performance_macro();
    // Sampler voices on a sample the new snapshot doesn't use stop here, so it can be freed.
    for (auto& v : voices_) {
      if (v->track < 0 || v->instrument != InstrumentType::Sampler || !v->sample) continue;
      bool used = false;
      if (v->track < int(snap_->tracks.size())) {
        const SnapTrack& t = snap_->tracks[size_t(v->track)];
        used = t.sample == v->sample;
        for (const SampleData* k : t.kit) used = used || k == v->sample;
        for (const SnapZone& z : t.zones) used = used || z.sample == v->sample;
      }
      if (!used) v->track = -1;
    }
#if TWILL_PLUGINS
    sync_plugins();
#endif
    // All reads of old are complete, including the tempo comparison. Voice
    // jobs from the previous render block have joined before adoption starts.
    if (old && session_pins(old)) {
      // There can be at most kColumns distinct pinned owners. Free unpinned
      // entries before adoption; the reserved outgoing slot kept that bounded.
      *std::find(session_note_owners_.begin(), session_note_owners_.end(), nullptr) = old;
    } else if (old) publish_retired_snapshot(old);
    revision_.store(snap_->revision);
  }
  if (audition_cleanup_) clean_dormant_audition();  // source users are quiescent at this edge
  capture_boundary(frames > 0);  // arm/stop before older queued ordinary auditions
  tape_.audio_boundary();        // adopt or release the tape's buffers, and run a slice of its copy
  // Commands after the snapshot, so an audition plays the newest settings when not capturing.
  retry_midi_offs();
  drain_commands();
  read_performance_macro();
  collect_session_note_owners();
  if (snap_) read_performance_axes(true);
  // A snapshot may move, mute or remove a track even in a split callback with no new grid tick.
  publish_session_captures();
  callbacks_.fetch_add(1);

  std::fill(out, out + 2 * frames, 0.0f);
  // Where this callback sits in time, for whoever sends the MIDI out.
  midi_out_.push(MidiEvent{MidiEvent::Anchor, clock_,
                           std::chrono::duration_cast<std::chrono::microseconds>(
                               std::chrono::steady_clock::now().time_since_epoch())
                               .count(),
                           MidiMessage{}});
  if (!snap_) return;

  bool playing = playing_.load();
  bool session = session_mode_.load();
  const double tps = tempo() * kTicksPerQuarter / (60.0 * kSampleRate);
  update_recall(tps);
  const float glide_step = 1.0f - std::exp(-float(kSubBlock) / (kGlideSeconds * kSampleRate));
  float bus_chorus[2 * kSubBlock], bus_delay[2 * kSubBlock], bus_reverb[2 * kSubBlock];
  // The tape's own scratch: one track's output, and the Music bus mixed with the device input.
  float tape_solo[2 * kSubBlock], tape_in[2 * kSubBlock], tape_playback[2 * kSubBlock];
  const TapeDeck::Source tape_source = tape_.source();
  const bool tape_open = tape_.state() != TapeDeck::State::Closed;
  const bool tape_solo_source = tape_open && tape_source == TapeDeck::Source::SoloTrack;
  int tape_solo_track = -1;
  if (tape_solo_source && tape_.solo_track()) {
    const uint64_t id = tape_.solo_track(), reset = tape_.solo_reset();
    for (int i = 0; i < int(snap_->tracks.size()) && i < kMaxTracks; ++i) {
      const auto& track = snap_->tracks[size_t(i)];
      if (track.track_id == id && track.mix_source_reset == reset) { tape_solo_track = i; break; }
    }
  }
  float peaks[kMaxTracks] = {};
  std::array<float, kMixGroupCount> group_peaks{};
  float master_peak = 0;
  int active = 0;

  for (int pos = 0; pos < frames;) {
    if (pos) capture_boundary(true);  // dedicated Stop/Cancel need not wait for a long callback
    // A callback can end partway through a grid block; the rest of it comes next callback. Work
    // that happens once per block runs at its start (grid_start) or end (grid_end) only, so a
    // split block behaves exactly like a whole one.
    const int n = std::min(int(kSubBlock - clock_ % kSubBlock), frames - pos);
    const bool grid_start = clock_ % kSubBlock == 0;
    const bool grid_end = (clock_ + uint64_t(n)) % kSubBlock == 0;
    if (pos && grid_start) read_performance_macro();
#if TWILL_PLUGINS
    // A plugin block ends here: each plugin plays it, and it sounds over the one starting.
    if (clock_ % kPluginBlock == 0) run_plugins();
#endif
    // Read the previous acknowledged turn before scheduling this one. A request
    // serviced at the next edge can capture that edge, without waiting an extra turn.
    if (music_capture_->audio_loop_active()) loop_capture_clock(false, tps);
    if (grid_start && (playing || fill_request_.token || fill_.mask)) {
      grid_phase_ = transport_phase(clock_, tps);
      if (fill_request_.token || fill_.mask) fill_edges(grid_phase_, tps);
    }
    if (grid_start && recall_ticket_) schedule_recall(tps);
    if (playing && grid_start) {
      if (session) {
        session_grid(tps, grid_phase_);
        // Song can finish between two scheduler grids of this SAME callback. Do not run any
        // more Arrangement notes, automation or outgoing MIDI clocks on a stopped transport.
        playing = playing_.load(std::memory_order_relaxed);
        session = session_mode_.load(std::memory_order_relaxed);
      }
      if (fill_.mask) schedule_fill_notes(grid_phase_, tps);
      if (music_capture_->audio_loop_active()) loop_capture_clock(true, tps);
    }
    if ((grid_start || first_block_ || session) && (!snap_->actions.empty() || action_tail_))
      update_arrangement_action(playing && !session && !song_sequence_);
    if (grid_start && take_->status.load(std::memory_order_relaxed) != SessionTake::Idle)
      capture_session_take(playing, grid_phase_);
    // Arm may arrive at a callback boundary inside the 12-frame scheduler grid. Observe
    // that partial block too: waiting until grid_start can miss the entire next bar.
    if (tape_open && playing && tape_.state() == TapeDeck::State::Armed)
      tape_.audio_clock(clock_, transport_phase(clock_, tps), tps, n, true);
    if (playing && grid_start) {
      // Notes for the whole grid block start at its first sample. Ticks come from the anchor
      // rather than being summed per block, so long playback doesn't drift.
      const uint64_t block_end = clock_ + kSubBlock;
      double t0 = tick_, t1 = anchor_tick_ + double(block_end - anchor_clock_) * tps;
      if (snap_->loop && t0 < snap_->loop_end && t1 >= snap_->loop_end) {
        schedule(t0, snap_->loop_end, grid_phase_);
        first_block_ = false;
        looped_ = true;
        t1 = snap_->loop_start + (t1 - snap_->loop_end);
        anchor_tick_ = t1;
        anchor_clock_ = block_end;
        schedule(snap_->loop_start, t1, grid_phase_ + snap_->loop_end - t0);
      } else {
        schedule(t0, t1, grid_phase_);
      }
      first_block_ = false;
      tick_ = t1;
      elapsed_ += kSubBlock * tps;
    }
    // MIDI Out notes due to end.
    for (PendingOff& p : pending_offs_)
      if (p.samples > 0 && p.samples <= n) {
        session_trace(SessionEvent::Off, p.run, p.pitch, 0, clock_ + uint64_t(p.samples), p.occurrence);
        release_midi(MidiEvent{MidiEvent::Message, clock_ + uint64_t(p.samples), 0, MidiMessage{p.status, p.pitch, 0}});
        p.samples = 0;
      } else if (p.samples > 0) {
        p.samples -= n;
      }
#if TWILL_PLUGINS
    // Plugin notes due to end.
    for (PluginOff& p : plugin_offs_)
      if (p.samples > 0 && p.samples <= n) {
        plugin_event(p.track, p.pitch, 0, clock_ + uint64_t(p.samples));
        p.samples = 0;
      } else if (p.samples > 0) {
        p.samples -= n;
      }
#endif
    // MIDI clock: 24 a beat, on its own steady grid (not the song position, which jumps at loops).
    if (playing && snap_->midi_clock_out) {
      const double every = 60.0 * kSampleRate / (tempo() * 24);
      if (next_midi_clock_ < double(clock_)) next_midi_clock_ = double(clock_);  // just switched on
      while (next_midi_clock_ < double(clock_ + uint64_t(n))) {
        midi_out(MidiMessage{0xF8, 0, 0}, uint64_t(next_midi_clock_ + 0.5));
        next_midi_clock_ += every;
      }
    }
    if (grid_start) {
      if (playing) update_lanes(tick_);
      else std::fill(std::begin(lane_counts_), std::end(lane_counts_), 0);
      if (arp_track_ >= 0) arp_grid(tps);        // same sample grid; no second transport
      update_performance();                       // Session / Arrangement share this projection
      if (playing) update_midi_cc();              // native P-lock > live > ordinary lane
      if (expression_count_) flush_expression();  // retry a release even when transport is stopped
      // The effects and master: the project's settings, then any lane for them on any track.
      update_track_lfos(playing);
      mix_ = snap_->mix;
      uint64_t master_run = 0;
      for (int ti = 0; ti < int(snap_->tracks.size()) && ti < kMaxTracks; ++ti)
        for (int li = 0; li < lane_counts_[ti]; ++li)
          if (lane_values_[ti][li].id >= 300) {
            const auto& lane = lane_values_[ti][li];
            mix_.set(lane.id, lane.value);
            if (observer_ && session && lane.id == kParamMasterLevel)
              master_run = session_run_for_track(ti);
          }
      if (observer_ && session) {
        if (!master_run)
          for (const auto& active_run : session_runs_)
            if (active_run.run) { master_run = active_run.run; break; }
        session_trace(SessionEvent::Parameter, master_run, kParamMasterLevel, mix_.master, clock_);
      }
    }

    std::fill(bus_chorus, bus_chorus + 2 * n, 0.0f);
    std::fill(bus_delay, bus_delay + 2 * n, 0.0f);
    std::fill(bus_reverb, bus_reverb + 2 * n, 0.0f);
    // If an edit removes the pinned track, record silence rather than capturing another track
    // or leaving part of the fixed-length take unwritten.
    if (tape_solo_source) std::fill_n(tape_solo, 2 * n, 0.0f);
    // The voices that sound in this grid block, in order. Their modulators are updated here, one
    // after another: the random LFOs share one generator.
    const int focus = grid_start && clock_ % 768 == 0 ? matrix_focus_.load(std::memory_order_relaxed) : -1;
    const Voice* meter_voice = nullptr;
    n_jobs_ = 0;
    for (size_t vi = 0; vi < voices_.size(); ++vi) {
      Voice& v = *voices_[vi];
      if (v.track < 0) continue;
      if (v.track >= int(snap_->tracks.size())) {  // its track went away
        v.track = -1;
        continue;
      }
      const SnapTrack& t = snap_->tracks[size_t(v.track)];
      // The track changed instrument under this voice, or the voice was never one that sounds
      // here (MIDI Out tracks play on the MIDI device, not on voices).
      if (t.instrument != v.instrument || v.instrument == InstrumentType::MidiOut) {
        v.track = -1;
        continue;
      }
      // Track settings can change while a note sounds; the note keeps its pitch and locks.
      // Modulators go on top.
      if (grid_start) update_modulators(v, t);
      if (v.track == focus && (!meter_voice || v.started >= meter_voice->started)) meter_voice = &v;
      jobs_[n_jobs_++] = int(vi);
    }
    if (focus >= 0 && focus < kMaxTracks) {
      for (int j = 1; j < MCount + 3; j++) {
        float value = 0;
        if (meter_voice) {
          const auto& mx = meter_voice->mx;
          value = j == MAmp ? meter_voice->env.level() : j < MCount ? mx.src[j] : mx.phase[j - MCount];
        }
        matrix_meter_[focus][j].store(int(value * 32767), std::memory_order_relaxed);
      }
    }
    // Each renders on its own (render_voice), then they're added up in voice order, so the sum is
    // the same however the work was shared out.
    // Trace callbacks must remain ordered and confined to the audio thread.
    constexpr int parallel_min = TWILL_FUTEX_WAKE ? 5 : 2;
    if (!workers_.empty() && !observer_ && n_jobs_ >= parallel_min) {
      job_n_.store(n, std::memory_order_relaxed);
      job_grid_start_.store(grid_start, std::memory_order_relaxed);
      job_grid_end_.store(grid_end, std::memory_order_relaxed);
      job_glide_.store(glide_step, std::memory_order_relaxed);
      render_jobs();
    } else {
      for (int k = 0; k < n_jobs_; ++k) render_voice(*voices_[size_t(jobs_[k])], n, grid_start, grid_end, glide_step, job_out_[k]);
    }
    decltype(macro_dsp_)::Gates performance_gates;
    macro_dsp_.mix_gates(performance_gates, n);
    const bool group_mix = group_mixer_.active();
    const GroupMixer<kSubBlock>::Buses buses{out + 2 * pos, bus_chorus, bus_delay, bus_reverb};
    if (group_mix) group_mixer_.begin();
    const uint16_t inserted_tracks = track_insert_mask_;
    // Check retained history BEFORE processing: a bank can become truly clean by the
    // end of this block while still having emitted its final audition frames into it.
    bool master_audition = false;
    if (inserted_tracks)
      for (const auto& insert : track_inserts_) master_audition |= insert.audition_history();
    if (group_mix)
      for (const auto& insert : group_inserts_) master_audition |= insert.audition_history();
    double beat_phase = -1.0;
    if (playing_.load(std::memory_order_relaxed)) {
      beat_phase = std::fmod(grid_phase_ / double(kTicksPerQuarter), 1.0);
      if (beat_phase < 0.0) beat_phase += 1.0;
    }
    const InsertContext insert_ctx{beat_phase, kick_triggered_};
    kick_triggered_ = false;
    if (inserted_tracks) prepare_track_inserts(n, group_mix, grid_end, insert_ctx);
    for (int k = 0; k < n_jobs_; ++k) {
      const VoiceOut& vo = job_out_[k];
      if (vo.audition) {
        master_audition = true;
        if (vo.sends) mark_audition_sends(vo.send_c, vo.send_d, vo.send_r, n);
        if (group_mix) group_mixer_.mark_audition_for_route(vo.tl, group_inserts_);
      }
      const unsigned track_bit = 1u << vo.tl;
      const float* solo = performance_gates.track(vo.tl);
      if (inserted_tracks & track_bit) {
        // Inserted dry is added once below. Every send stays here in its original
        // voice order, retaining its individual gain, including per-pad Kit sends.
        if (group_mix) group_mixer_.add_voice_sends(vo, buses, n, solo);
        else if (vo.sends) {
          for (int i = 0; i < n; ++i) {
            float l = vo.l[i], r = vo.r[i];
            if (solo) { l *= solo[i]; r *= solo[i]; }
            bus_chorus[2 * i] += l * vo.send_c, bus_chorus[2 * i + 1] += r * vo.send_c;
            bus_delay[2 * i] += l * vo.send_d, bus_delay[2 * i + 1] += r * vo.send_d;
            bus_reverb[2 * i] += l * vo.send_r, bus_reverb[2 * i + 1] += r * vo.send_r;
          }
        }
      } else if (group_mix) {
        group_mixer_.add_voice(vo, buses, n, solo);
      } else {
        // Compatibility path: no group or solo gate; retain the old voice sums and wet sends exactly.
        float* o = out + 2 * pos;
        for (int i = 0; i < n; ++i) {
          float l = vo.l[i], r = vo.r[i];
          if (solo) { l *= solo[i]; r *= solo[i]; }
          o[2 * i] += l;
          o[2 * i + 1] += r;
          if (vo.sends) {  // after the track's level and pan
            bus_chorus[2 * i] += l * vo.send_c, bus_chorus[2 * i + 1] += r * vo.send_c;
            bus_delay[2 * i] += l * vo.send_d, bus_delay[2 * i + 1] += r * vo.send_d;
            bus_reverb[2 * i] += l * vo.send_r, bus_reverb[2 * i + 1] += r * vo.send_r;
          }
        }
      }
      peaks[vo.tl] = std::max(peaks[vo.tl], vo.meter);
      // Non-inserted tracks use their voice sum. Inserted tracks are tapped once below,
      // after the track insert, so the dry voices cannot be counted a second time.
      if (vo.tl == tape_solo_track && !(inserted_tracks & track_bit)) {
        for (int i = 0; i < n; ++i) {
          float l = vo.l[i], r = vo.r[i];
          if (solo) { l *= solo[i]; r *= solo[i]; }
          tape_solo[2 * i] += l;
          tape_solo[2 * i + 1] += r;
        }
      }
      ++active;
    }
    // Dry insert outputs go in fixed track order. Liveness (e.g. a voice cutting off inside
    // a split callback) cannot move an EQ tail across the unaffected voices' original sums.
    if (inserted_tracks) {
      for (int t = 0; t < kMaxTracks; ++t) {
        if (!(inserted_tracks & (1u << t))) continue;
        const float* dry = track_insert_dry_[t].data();
        const float* solo = performance_gates.track(t);
        if (t == tape_solo_track)
          for (int j = 0; j < 2 * n; ++j) tape_solo[j] += dry[j] * (solo ? solo[j / 2] : 1.0f);
        if (group_mix) group_mixer_.add_track_dry(t, dry, buses, n, solo);
        else if (solo) for (int j = 0; j < 2 * n; ++j) buses.dry[j] += dry[j] * solo[j / 2];
        else for (int j = 0; j < 2 * n; ++j) buses.dry[j] += dry[j];
      }
    }

#if TWILL_PLUGINS
    // Plugin tracks: what each played for the last plugin block, through the track's level, pan
    // (balance: a plugin is stereo) and sends, with their automation, as a voice is.
    for (int ti = 0; ti < int(snap_->tracks.size()) && ti < kMaxTracks; ++ti) {
      PluginTrack& pt = plugin_[ti];
      if (!pt.inst) continue;
      const SnapTrack& t = snap_->tracks[size_t(ti)];
      float track_level = t.level, track_pan = t.pan;
      float send_c = t.send_chorus, send_d = t.send_delay, send_r = t.send_reverb;
      for (int li = 0; li < lane_counts_[ti]; ++li) {
        const LaneValue& lv = lane_values_[ti][li];
        if (lv.id == kParamLevel) track_level = lv.value;
        if (lv.id == kParamPan) track_pan = lv.value;
        if (lv.id == kParamSendChorus) send_c = lv.value;
        if (lv.id == kParamSendDelay) send_d = lv.value;
        if (lv.id == kParamSendReverb) send_r = lv.value;
      }
      if (pt.audition) {
        master_audition = true;
        mark_audition_sends(send_c, send_d, send_r, n);
      }
      const float pan = std::max(-1.0f, std::min(1.0f, track_pan));
      const float gl = (pan > 0 ? 1 - pan : 1) * track_level, gr = (pan < 0 ? 1 + pan : 1) * track_level;
      const int at = int(clock_ % kPluginBlock);
      float* o = out + 2 * pos;
      float& meter = peaks[ti];
      const float* solo = performance_gates.track(ti);
      for (int i = 0; i < n; ++i) {
        float l = pt.out[0][at + i] * gl, r = pt.out[1][at + i] * gr;
        meter = std::max(meter, std::max(std::fabs(l), std::fabs(r)));  // track meter is pre-group
        if (group_mix) {
          const float gate = group_mixer_.direct_weight(ti, i);
          l *= gate; r *= gate;
        }
        if (solo) { l *= solo[i]; r *= solo[i]; }
        o[2 * i] += l;
        o[2 * i + 1] += r;
        bus_chorus[2 * i] += l * send_c, bus_chorus[2 * i + 1] += r * send_c;
        bus_delay[2 * i] += l * send_d, bus_delay[2 * i + 1] += r * send_d;
        bus_reverb[2 * i] += l * send_r, bus_reverb[2 * i + 1] += r * send_r;
      }
    }
#endif

    // The tape's Solo Track source: that one track, before the shared returns and the master.
    if (tape_solo_source)
      tape_.audio_write(TapeDeck::Source::SoloTrack, tape_solo, size_t(n), clock_);

    if (group_mix) {
      std::array<const float*, kMixGroupCount> mutes{};
      for (int g = 0; g < kMixGroupCount; ++g)
        if (performance_gates.group_mask & (1u << g)) mutes[g] = performance_gates.groups[g].data();
      group_mixer_.finish(buses, n, group_peaks, group_inserts_, mutes, insert_ctx);
      if (!group_mixer_.active())
        for (auto& insert : group_inserts_) insert.clear();  // disconnected group cannot leak a prior tail
    }

    // Effects returns. They run every block (their tails keep ringing after a send goes to zero);
    // with nothing sent their output is exactly zero.
    float* block = out + 2 * pos;
    effects_->process(mix_, float(tempo()), bus_chorus, bus_delay, bus_reverb, block, n, snap_->bar_beats);

    // Internal capture: Music is dry + shared returns, before both master chains and file preview.
    // No second render, hardware resampling, output boost, limiter delay or device monitor.
    music_capture_->append_music(clock_, block, size_t(n));
    // The tape's Mix + Ext In source: the Music bus with whatever the device heard since the last
    // callback. This mailbox preserves sample order, not alignment to the output device clock.
    if (tape_open && tape_source == TapeDeck::Source::MixExtIn) {
      tape_.audio_ext(tape_in, size_t(n));
      for (int i = 0; i < 2 * n; ++i) tape_in[i] += block[i];
      tape_.audio_write(TapeDeck::Source::MixExtIn, tape_in, size_t(n), clock_);
    }
    master_audition |= audition_wet_ != 0 || clock_ < audition_chorus_until_;
    if (audition_cleanup_ && audition_wet_)
      audition_wet_ = effects_->scrub_sleeping_audition_tails(audition_wet_);
    if (!master_bypass_ && master_insert_.active()) {
      if (master_audition) master_insert_.mark_audition();
      master_audition |= master_insert_.audition_history();
      master_insert_.process(block, n, insert_ctx);
    }

    macro_dsp_.process_filter(block, n, snap_ ? tempo() : 120.0);  // the saved insert remains intact; device/preview audio is not filtered
    publish_performance_macro();

    // The sample browser's preview skips the Music insert, as well as its shared sends.
    if (preview_) {
      master_audition = true;
      for (int i = 0; i < n && preview_; ++i) {
        out[2 * (pos + i)] += 0.8f * preview_->left(preview_pos_);
        out[2 * (pos + i) + 1] += 0.8f * preview_->right(preview_pos_);
        if (++preview_pos_ >= preview_->frames) preview_ = nullptr;
      }
    }
    // Master, a grid block at a time so automation lands the same at any callback size: EQ
    // (bypassed when flat), compressor, then level and the limiter.
    uint8_t unsafe = 0;
    if (!master_bypass_) {
      master_audition = effects_->master_eq(mix_, block, n, master_audition);
      master_audition = effects_->master_compressor(mix_, block, n, master_audition);
      unsafe = effects_->master_out(mix_, block, n,
          output_boost_.load(std::memory_order_relaxed), master_audition);
    }
    // This source has already passed through the master. Add Tape afterward so it is not
    // compressed again, delayed again, or captured into its own overdub.
    if (tape_open && tape_source == TapeDeck::Source::MasterPerf)
      tape_.audio_write(TapeDeck::Source::MasterPerf, block, size_t(n), clock_);
    const auto tape_state = tape_open ? tape_.state() : TapeDeck::State::Closed;
    if (tape_state == TapeDeck::State::Playing || tape_state == TapeDeck::State::OverdubCopy ||
        tape_state == TapeDeck::State::Overdub) {
      std::fill_n(tape_playback, 2 * n, 0.0f);
      tape_.audio_play(tape_playback, size_t(n), clock_);
      // The ordinary limiter cannot see this post-master sum. Protect it with one
      // zero-delay linked peak ceiling, leaving unchanged frames exactly as they were.
      constexpr float kTapeLimiterCeiling = 0.966f;  // same ceiling as Effects::master_out
      const float ceiling = !master_bypass_ && mix_.limiter ? kTapeLimiterCeiling : 1.0f;
      for (int i = 0; i < 2 * n; i += 2) {
        const float tl = std::isfinite(tape_playback[i]) ? tape_playback[i] : 0.0f;
        const float tr = std::isfinite(tape_playback[i + 1]) ? tape_playback[i + 1] : 0.0f;
        if (tl == 0.0f && tr == 0.0f) continue;
        const float l = block[i] + tl, r = block[i + 1] + tr;
        const float peak = std::max(std::fabs(l), std::fabs(r));
        const float gain = peak > ceiling ? ceiling / peak : 1.0f;
        block[i] = l * gain;
        block[i + 1] = r * gain;
      }
    }
    // Session loop export is the actual final master signal, including Tape when it is audible.
    if (!master_bypass_ && music_capture_->audio_loop_active()) {
      if (unsafe & Effects::MasterBoost) music_capture_->refuse_loop(MusicCaptureState::OutputBoost);
      else if (unsafe & Effects::MasterAudition) music_capture_->refuse_loop(MusicCaptureState::AuditionBusy);
      else music_capture_->append_loop(clock_, block, size_t(n));
    }
    for (int i = 0; i < 2 * n; ++i) master_peak = std::max(master_peak, std::fabs(block[i]));
    clock_ += uint64_t(n);
    pos += n;
  }
  publish_insert_meters();
  comp_gr_.store(effects_->gain_reduction_db(), std::memory_order_relaxed);
  for (int t = 0; t < kMaxTracks; ++t)
    if (peaks[t] > track_peak_[t].load(std::memory_order_relaxed)) track_peak_[t].store(peaks[t]);
  for (int g = 0; g < kMixGroupCount; ++g)
    if (group_peaks[g] > group_peak_[g].load(std::memory_order_relaxed))
      group_peak_[g].store(group_peaks[g], std::memory_order_relaxed);
  if (master_peak > master_peak_.load(std::memory_order_relaxed)) master_peak_.store(master_peak);

  position_.store(Tick(tick_));
  clock_frames_.store(clock_, std::memory_order_relaxed);
  // An unwrapped transport coordinate survives Arrangement and Session wraps. While stopped
  // measure the same engine's free-running frames at project tempo. No UI timer or fake run.
  if (snap_->session.epoch) {
    const uint64_t seq = recall_version_.load(std::memory_order_relaxed);
    recall_version_.store(seq + 1);
    recall_published_generation_.store(recall_generation_);
    recall_playing_.store(playing);
    recall_tick_.store(std::llround(playing ? transport_phase(clock_, tps) : double(clock_) * tps));
    recall_version_.store(seq + 2);
  }
  elapsed_ticks_.store(elapsed_, std::memory_order_relaxed);
  active_voices_.store(active * kSubBlock / std::max(1, frames));  // average over the callback
  for (size_t i = 0; i < voices_.size(); ++i) {
    const Voice& v = *voices_[i];
    int32_t z = -1;
    if (v.track >= 0 && v.track < int(snap_->tracks.size()) && v.instrument == InstrumentType::Sampler) {
      const SnapTrack& t = snap_->tracks[size_t(v.track)];
      const int pad = int(v.note.pitch) - kKitFirstNote;
      if (t.sampler.mode == SamplerMode::Multi && v.zone >= 0 && v.zone < int(t.zones.size()))
        z = (v.track << 20) | t.zones[size_t(v.zone)].index;
      else if (t.sampler.mode == SamplerMode::Kit && pad >= 0 && pad < kKitSlots)
        z = (v.track << 20) | pad;
    }
    voice_zones_[i].store(z, std::memory_order_relaxed);
  }
}

#if TWILL_PLUGINS
// A note on or off for a plugin track, at `sample` on the engine's clock: timed within the plugin
// block being gathered (an off due exactly at its end goes in as its last frame).
void Engine::plugin_event(int track, uint8_t pitch, uint8_t velocity, uint64_t sample) {
  if (track < 0 || track >= kMaxTracks || pitch > 127) return;
  PluginTrack& pt = plugin_[track];
  if (!pt.inst) return;
  if (velocity == 0) {
    if (pt.held[pitch] == 0) return;  // never struck, or already let go
    --pt.held[pitch];
  } else if (pt.held[pitch] < 255) {
    ++pt.held[pitch];
  }
  if (pt.count >= int(sizeof pt.events / sizeof pt.events[0])) return;
  const uint64_t block = clock_ - clock_ % kPluginBlock;
  const uint64_t into = sample > block ? sample - block : 0;
  pt.events[pt.count++] = PluginEvent{uint32_t(std::min<uint64_t>(into, kPluginBlock - 1)), pitch, velocity};
}

// A note now, and its end `gate` samples later (none: a live note, ended by the keyboard).
void Engine::plugin_note(int track, uint8_t pitch, uint8_t velocity, int64_t gate) {
  plugin_event(track, pitch, std::max<uint8_t>(1, velocity), clock_);
  if (gate <= 0) return;
  for (PluginOff& p : plugin_offs_)
    if (p.samples <= 0) {
      p = PluginOff{track, pitch, gate};
      return;
    }
  plugin_event(track, pitch, 0, clock_);  // no room to wait: end it now
}

// Stop: every note a plugin holds let go of.
void Engine::plugins_all_off() {
  for (PluginOff& p : plugin_offs_) p.samples = 0;
  for (int ti = 0; ti < kMaxTracks; ++ti)
    for (int k = 0; k < 128; ++k)
      while (plugin_[ti].held[k]) plugin_event(ti, uint8_t(k), 0, clock_);
}

// The new snapshot's instances, track by track. One that moved to another track takes its notes,
// its pending block and its output with it; one that went is no longer played (the app lets go of
// its notes once nothing plays it: PluginInstance::released).
void Engine::sync_plugins() {
  finish_plugin_task();  // nothing plays an instance while the tracks change
  PluginTrack was[kMaxTracks];
  for (int ti = 0; ti < kMaxTracks; ++ti) was[ti] = plugin_[ti];
  for (int ti = 0; ti < kMaxTracks; ++ti) {
    PluginInstance* inst = nullptr;
    if (ti < int(snap_->tracks.size()) && snap_->tracks[size_t(ti)].instrument == InstrumentType::Plugin)
      inst = snap_->tracks[size_t(ti)].plugin;
    PluginTrack& pt = plugin_[ti];
    if (pt.inst == inst) continue;
    pt = PluginTrack{};
    pt.inst = inst;
    if (!inst) continue;
    for (int from = 0; from < kMaxTracks; ++from)
      if (was[from].inst == inst) {
        pt = was[from];
        for (PluginOff& p : plugin_offs_)
          if (p.track == from && p.samples > 0) p.track = ti;
        break;
      }
  }
  for (LivePlugin& held : live_plugin_)
    if (held.instance && std::none_of(std::begin(plugin_), std::end(plugin_),
                                    [&](const PluginTrack& t) { return t.inst == held.instance; }))
      held = {};
  // Notes waiting to end on a track that has no plugin now: gone with it.
  for (PluginOff& p : plugin_offs_)
    if (p.samples > 0 && (p.track < 0 || p.track >= kMaxTracks || !plugin_[p.track].inst)) p.samples = 0;
}

void Engine::run_plugins() {
  if (workers_.empty()) {
    for (PluginTrack& pt : plugin_) {
      if (!pt.inst) continue;
      pt.inst->process(pt.events, pt.count, pt.out[0], pt.out[1], kPluginBlock);
      pt.count = 0;
    }
    return;
  }
  // With helpers: what a helper played of the block before last sounds over the next one, and the
  // block just gathered goes to a helper now, to play alongside the voices. Plugins can take long
  // (and may wait on their own threads); the audio thread renders voices meanwhile instead of
  // waiting. If no helper takes it by the next plugin block, the audio thread plays it then.
  finish_plugin_task();
  bool any = false;
  for (int ti = 0; ti < kMaxTracks; ++ti) {
    PluginTrack& pt = plugin_[ti];
    PluginTask& tk = plugin_task_[ti];
    if (pt.inst && tk.inst == pt.inst) {
      std::copy(tk.out[0], tk.out[0] + kPluginBlock, pt.out[0]);
      std::copy(tk.out[1], tk.out[1] + kPluginBlock, pt.out[1]);
    } else {
      std::fill(pt.out[0], pt.out[0] + kPluginBlock, 0.0f);
      std::fill(pt.out[1], pt.out[1] + kPluginBlock, 0.0f);
    }
    tk.inst = pt.inst;
    tk.count = pt.count;
    std::copy(pt.events, pt.events + pt.count, tk.events);
    pt.count = 0;
    any = any || pt.inst;
  }
  if (!any) return;
  plugin_task_state_.store(1, std::memory_order_seq_cst);
  wake_sleepers();
}

void Engine::run_plugin_task() {
  for (PluginTask& tk : plugin_task_)
    if (tk.inst) tk.inst->process(tk.events, tk.count, tk.out[0], tk.out[1], kPluginBlock);
}

void Engine::finish_plugin_task() {
  const int state = plugin_task_state_.load(std::memory_order_acquire);
  if (state == 0) return;
  int posted = 1;
  if (state == 1 && plugin_task_state_.compare_exchange_strong(posted, 2, std::memory_order_acq_rel)) {
    run_plugin_task();
  } else {
    // A helper is playing it: as render_jobs waits for a voice.
    for (int spins = 0; plugin_task_state_.load(std::memory_order_acquire) != 3; ++spins) {
      if (spins < 4000) cpu_relax();
      else std::this_thread::sleep_for(std::chrono::microseconds(20));
    }
  }
  plugin_task_state_.store(0, std::memory_order_release);
}
#endif

}  // namespace twill
