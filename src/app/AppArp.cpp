// The editor binds one audible route. The audio callback, not UI frame timing, supplies the take.
// Commit adds the concrete generated notes to the original shared Clip, with one undo transaction.
#include "app/App.h"
#include "app/PianoRollView.h"

#include <algorithm>
#include <limits>

namespace twill {
namespace {
template <class E> E cycle(E value, int dir) {
  const int n = int(E::kCount);
  return E((int(value) + (dir < 0 ? n - 1 : 1)) % n);
}
constexpr size_t kMaxTakeNotes = Engine::kArpReceiptCapacity;
}  // namespace

const char* App::arp_route_error(int index) const {
  if (!session_prototype_) return "ARP needs the serial Session build";
  if (!audio_ok_) return "Audio unavailable";
  if (index < 0 || index >= int(project_.tracks.size())) return "ARP track is unavailable";
  const auto& t = project_.tracks[size_t(index)];
  if (session_grid_.track_index(project_, session_grid_.column_for_track(t.session_id)) != index)
    return "ARP needs a playable Session track";
  if (t.instrument != InstrumentType::Macro && !(t.instrument == InstrumentType::Sampler &&
                                                  t.sampler.mode == SamplerMode::Single))
    return "ARP supports Macro synth or Single sampler; no kit, slice, plugin or MIDI Out";
  if (t.instrument == InstrumentType::Sampler && t.sampler.sample.empty()) return "Load a pitched sample first";
  if (t.mute || (!t.solo && std::any_of(project_.tracks.begin(), project_.tracks.end(),
                                        [](const Track& other) { return other.solo; })))
    return "ARP target is muted or another track is soloed";
  if ((t.swing == kSwingSong ? project_.swing : t.swing) != kSwingStraight || t.timing_ms != 0)
    return "ARP needs straight swing and track timing 0 ms";
  return nullptr;
}

const char* App::arp_binding_error() const {
  if (!arp_.key.epoch || arp_.key.epoch != session_grid_.epoch || !arp_.key.track || !arp_.clip)
    return "Original ARP project or target is no longer available";
  const int track = session_grid_.track_index(project_, session_grid_.column_for_track(arp_.key.track));
  if (track < 0 || track != arp_.track_at_bind || project_.tracks[size_t(track)].session_reset != arp_.reset)
    return "Original ARP track moved or was replaced";
  const auto* clip = project_.find_clip(arp_.clip);
  if (!clip || clip->loopLengthTicks() <= 0 ||
      std::count_if(project_.clips.begin(), project_.clips.end(),
                    [this](const Clip& c) { return c.id == arp_.clip; }) != 1)
    return "Original ARP clip is missing or ambiguous";
  if (arp_.key.scene) {
    const auto slot = session_grid_.slot(arp_.key);
    if (!slot || slot->stop || slot->clip != arp_.clip) return "Original ARP scene or slot changed";
  } else {
    const auto& placements = project_.tracks[size_t(track)].arrangement;
    if (!arp_.placement || std::count(placements.begin(), placements.end(), *arp_.placement) != 1)
      return "Original ARP placement moved or changed";
  }
  return arp_route_error(track);
}

bool App::arp_editor_matches() const {
  if (!arp_.clip || view_ != View::PianoRoll || !open_clip() || open_clip()->id != arp_.clip ||
      track_ != arp_.track_at_bind) return false;
  if (arp_.key.scene)
    return session_roll() && session_editor_.epoch == arp_.key.epoch && session_editor_.scene == arp_.key.scene &&
           session_editor_.track == arp_.key.track;
  return !session_roll() && open_placement() && arp_.placement && *open_placement() == *arp_.placement;
}

bool App::arp_matches_input(SessionSlotKey key) const {
  return arp_.settings.mode != PerfArpMode::Off && arp_.clip && arp_.key.epoch == key.epoch &&
         arp_.key.track == key.track && (!arp_.key.scene || arp_.key.scene == key.scene);
}

int App::arp_references() const {
  int count = 0;
  // Include saved slots on tracks outside the enabled eight columns as well as placements.
  const auto saved = session_grid_.file_layout(project_);
  for (const auto& slots : saved.tracks) for (const auto& s : slots)
    if (s.clip && s.clip == arp_.clip) ++count;
  for (const auto& t : project_.tracks) for (const auto& p : t.arrangement)
    if (p.clip_id && p.clip_id == arp_.clip) ++count;
  return count;
}

void App::discard_arp_take() {
  if (arp_.take) engine_->cancel_arp_take();
  arp_.take = 0;
  arp_.original.reset();
  arp_.receipts.clear();
  arp_.damaged = arp_.pad_take = false;
  arp_.status = Engine::ArpTakeState::Empty;
}

void App::clear_arp(const char* reason) {
  if (!arp_.key.epoch) return;
  const bool was_on = arp_.settings.mode != PerfArpMode::Off;
  discard_arp_take();
  if (was_on) engine_->set_arp({}, 0, {});  // guaranteed disable even under queue pressure
  arp_ = {};
  if (was_on && reason) message(reason, 4);
  invalidate_all();
}

void App::apply_arp_settings(PerfArpSettings settings) {
  if (!arp_editor_matches()) { message("Open Arpeggiator on the target clip again", 3); return; }
  if (settings == arp_.settings) return;
  if (arp_.take) { message("Commit or discard this take before changing ARP", 3); return; }
  if (const auto error = arp_binding_error()) { clear_arp(); message(error, 4); return; }
  // Only accepted settings own new physical keys. Already-held keys keep their original route.
  if (settings.mode != PerfArpMode::Off || arp_.settings.mode != PerfArpMode::Off) {
    sync_engine();
    if (settings.mode != PerfArpMode::Off && (synced_revision_ != history_.revision() ||
        synced_session_ != session_grid_.generation)) {
      message("Audio layout updating; change ARP mode again", 3);
      return;
    }
    if (!engine_->set_arp(arp_.key, arp_.clip, settings, arp_.reset)) {
      message("Audio queue busy; ARP settings unchanged", 3);
      return;
    }
  }
  arp_.settings = settings;
  invalidate_all();
}

std::string App::arp_mode_text() const {
  return arp_editor_matches() ? perf_arp_name(arp_.settings.mode) : "Off";
}

std::string App::arp_take_text() const {
  using S = Engine::ArpTakeState;
  if (!arp_.take) return "Audition only";
  if (arp_.damaged) return "Invalid: discard";
  switch (arp_.status) {
    case S::Pending: return "Armed: play a chord";
    case S::Recording: return "Recording 1 loop";
    case S::Ready: return std::to_string(arp_.receipts.size()) + " notes ready";
    case S::Overflow: return "Too many steps: discard";
    case S::Stale: return "Take interrupted: discard";
    case S::Unsupported: return "Route unavailable: discard";
    case S::Empty: return "No generated notes: discard";
  }
  return "Unavailable";
}

void App::update_arp() {
  if (!arp_.key.epoch) return;
  // A UI-accepted command can later be rejected by an incompatible snapshot (e.g. missing
  // sample data), or an active route can be invalidated. Never keep eating untransformed keys.
  if (arp_.settings.mode != PerfArpMode::Off && !engine_->arp_config_pending() && !engine_->arp_active()) {
    clear_arp("ARP audio route unavailable; audition cleared");
    return;
  }
  if (arp_.checked_revision != history_.revision() || arp_.checked_generation != session_grid_.generation) {
    arp_.checked_revision = history_.revision();
    arp_.checked_generation = session_grid_.generation;
    if (const auto error = arp_binding_error()) { clear_arp(error); return; }
    const Clip& source = *project_.find_clip(arp_.clip);
    if (arp_.take && (!arp_.original || !(*arp_.original == source) ||
                      arp_.original->session_only != source.session_only)) {
      discard_arp_take();
      message("ARP source clip changed; take discarded, no notes written", 4);
      invalidate_all();
    }
  }
  // Acquire completion BEFORE draining: if Ready was observed, every closed pulse is now visible.
  const auto state = arp_.take ? engine_->arp_take_state(arp_.take) : Engine::ArpTakeState::Empty;
  const bool was_damaged = arp_.damaged;
  PerfArpReceipt r;
  while (engine_->pop_arp_receipt(r)) {
    if (!arp_.take || r.take != arp_.take || arp_.damaged) continue;
    const auto& t = r.target;
    if (!arp_.original || t.epoch != arp_.key.epoch || t.track != arp_.key.track || t.scene != arp_.key.scene ||
        t.clip != arp_.clip || t.length != arp_.original->length || !r.fits(t.length) ||
        (!arp_.receipts.empty() && (t != arp_.receipts.back().target ||
         r.start < int64_t(arp_.receipts.back().start) + arp_.receipts.back().length)) ||
        arp_.receipts.size() >= kMaxTakeNotes) {
      arp_.damaged = true;  // never write a prefix after a malformed or stale receipt
      continue;
    }
    arp_.receipts.push_back(r);
  }
  if (state != arp_.status || was_damaged != arp_.damaged) {
    arp_.status = state;
    invalidate_all();
  }
}

void App::start_arp_take() {
  const bool from_pads = performance_open() && arp_matches_input(performance_.focus);
  if (!from_pads && !arp_editor_matches()) { message("Open Arpeggiator on the original clip", 3); return; }
  if (arp_.take) { message("Commit or discard the existing take first", 3); return; }
  if (const auto error = arp_binding_error()) { message(error, 4); return; }
  if (arp_.settings.mode == PerfArpMode::Off) { message("Choose an ARP mode first"); return; }
  const Clip& clip = *project_.find_clip(arp_.clip);
  if (arp_.placement && (arp_.placement->offset || arp_.placement->length < clip.length)) {
    message("Use an untrimmed placement starting at clip tick zero", 4);
    return;
  }
  const Tick step = perf_arp_step_ticks(arp_.settings.rate);
  if (!step || (int64_t(clip.length) + step - 1) / step > int64_t(kMaxTakeNotes)) {
    message("One loop exceeds the ARP take limit; choose a slower rate", 4);
    return;
  }
  sync_engine();
  const auto id = engine_->begin_arp_take(clip.length);
  if (!id) { message("Audio queue busy; take was not armed", 3); return; }
  arp_.original = clip;
  arp_.take = id;
  arp_.receipts.clear();
  arp_.damaged = false;
  arp_.pad_take = from_pads;
  arp_.status = Engine::ArpTakeState::Pending;
  message(engine_->playing() && arp_.key.scene ?
          "ARP armed: hold keys through the active clip downbeat" : "ARP armed: first chord starts one loop", 4);
  invalidate_all();
}

void App::commit_arp_take(bool confirmed) {
  update_arp();
  if (!arp_editor_matches()) { message("Return to the original ARP clip before writing", 3); return; }
  if (const auto error = arp_binding_error()) { message(error, 4); return; }
  if (engine_->playing() || session_locked() || sampling_) {
    message("Stop playback and sampling before writing the finished take", 4);
    return;
  }
  if (!arp_.take || !arp_.original || arp_.status != Engine::ArpTakeState::Ready ||
      arp_.damaged || arp_.receipts.empty()) {
    message(arp_.take ? arp_take_text() : "No take to commit", 3);
    return;
  }
  const Clip& source = *open_clip();
  if (!(source == *arp_.original) || source.session_only != arp_.original->session_only) {
    discard_arp_take();
    message("Original ARP clip changed; nothing written", 3);
    return;
  }
  const size_t count = arp_.receipts.size();
  if (!confirmed) {
    const int refs = arp_references();
    const std::string where = refs > 1 ? std::to_string(refs) + " linked references" : "This clip";
    const uint64_t take = arp_.take;
    open_inspector("Commit to Clip", {
      {"Append " + std::to_string(count) + " notes", [where] { return where; }, nullptr, [this, take] {
        if (arp_.take == take) commit_arp_take(true);
        else message("Take changed; nothing written", 3);
      }},
      {"Back", [] { return std::string("Keep take"); }, nullptr, [this] { open_arpeggiator(); }},
    }, "Overdub: existing notes stay");
    return;
  }

  Clip updated = source;
  // Never reuse an existing ID, even if the counter in an older project lagged behind its notes.
  uint64_t next = std::max<uint32_t>(source.next_note_id, 1);
  for (const auto& n : source.notes) next = std::max(next, uint64_t(n.id) + 1);
  if (next + count > std::numeric_limits<uint32_t>::max()) {
    message("ARP clip has no remaining note IDs; nothing written", 4);
    return;
  }
  updated.notes.reserve(updated.notes.size() + count);
  for (const auto& r : arp_.receipts) {
    Note n;
    n.id = uint32_t(next++);
    n.start = r.start;
    n.length = r.length;
    n.pitch = r.pitch;
    n.velocity = r.velocity;
    updated.notes.push_back(n);  // enabled, 100% probability, no locks
  }
  updated.next_note_id = uint32_t(next);
  updated.sort();
  history_.end_gesture();
  if (!history_.change_clip(updated)) { message("Could not write the original clip", 3); return; }
  discard_arp_take();
  close_inspector();
  message(std::to_string(count) + " ARP notes added. Undo removes this take.", 3);
  invalidate_all();
}

void App::play_arp_pads() {
  if (!arp_editor_matches() || arp_.settings.mode == PerfArpMode::Off) { message("Choose an ARP mode first"); return; }
  if (const auto error = arp_binding_error()) { message(error, 4); return; }
  if (song_busy()) { message("Stop Song before playing ARP pads", 3); return; }
  const int col = session_grid_.column_for_track(arp_.key.track);
  const auto focus = arp_.key.scene ? arp_.key : session_grid_.slot_key(session_row_, col);
  show(View::Session);
  open_performance(focus);  // no implicit transport launch and no raw note-record arm
}

void App::return_to_arp_clip() {
  if (!edit_session_cell_allowed()) return;
  if (const auto error = arp_binding_error()) { clear_arp(); message(error, 3); return; }
  if (arp_.key.scene) open_session_editor(arp_.key);
  else {
    open(arp_.track_at_bind, *arp_.placement);
    show(View::PianoRoll);
  }
  open_arpeggiator();
}

void App::open_arpeggiator() {
  if (view_ != View::PianoRoll || !open_clip()) { message("Open a clip first"); return; }
  roll_->finish_edit();
  sync_engine();
  if (const auto error = arp_route_error(track_)) { clear_arp(); message(error, 4); return; }
  if (!arp_editor_matches()) {
    clear_arp("Previous ARP target cleared");
    const auto& track = project_.tracks[size_t(track_)];
    arp_.key = session_roll() ? session_editor_ : SessionSlotKey{session_grid_.epoch, 0, track.session_id};
    if (!arp_.key.scene && open_placement()) arp_.placement = *open_placement();
    arp_.clip = open_clip()->id;
    arp_.track_at_bind = track_;
    arp_.reset = track.session_reset;
    arp_.checked_revision = history_.revision();
    arp_.checked_generation = session_grid_.generation;
  }
  if (const auto error = arp_binding_error()) { clear_arp(); message(error, 4); return; }
  const auto id = arp_.clip;
  open_inspector("Arpeggiator", {
    {"Mode", [this] { return std::string(perf_arp_name(arp_.settings.mode)); }, [this](int d, bool) {
      auto s = arp_.settings; s.mode = cycle(s.mode, d); apply_arp_settings(s);
    }},
    {"Division", [this] { return std::string(perf_arp_name(arp_.settings.rate)); }, [this](int d, bool) {
      auto s = arp_.settings; s.rate = cycle(s.rate, d); apply_arp_settings(s);
    }},
    {"Gate", [this] { return std::to_string(arp_.settings.gate_percent) + "%"; }, [this](int d, bool coarse) {
      auto s = arp_.settings; s.gate_percent = std::clamp(s.gate_percent + d * (coarse ? 10 : 1), 1, 100); apply_arp_settings(s);
    }},
    {"Pattern", [this] { return std::string(perf_arp_name(arp_.settings.pattern)); }, [this](int d, bool) {
      auto s = arp_.settings; s.pattern = cycle(s.pattern, d); apply_arp_settings(s);
    }},
    {"Arm one loop", [this] { return arp_take_text(); }, nullptr, [this] { start_arp_take(); }},
    {"Play pads", [] { return std::string("Performance keyboard"); }, nullptr, [this] { play_arp_pads(); }},
    {"Commit to Clip", [this] { return arp_.take ? arp_take_text() : std::string("Overdub"); }, nullptr,
                      [this] { commit_arp_take(); }},
    {"Discard take", [this] { return arp_.take ? std::string("Keep original") : std::string("-"); }, nullptr,
        [this] { if (arp_.take) { discard_arp_take(); message("ARP take discarded"); } }},
  }, "Track " + std::to_string(track_ + 1) + " / Clip #" + std::to_string(id));
}
}  // namespace twill
