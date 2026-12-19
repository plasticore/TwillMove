// Performance keyboard: UI owns physical presses and commits notes to the playing Session Clip.
// No second transport. Only the audio scheduler knows which slot is actually playing and its phase.
#include "app/App.h"
#include "app/ArrangementView.h"
#include "app/FactoryData.h"
#include "app/Paper.h"
#include "model/PortableProject.h"

#include <algorithm>
#include <array>
#include <cctype>

namespace twill {
namespace {
struct PadKey { Button button; const char* name; };
constexpr std::array<PadKey, 8> kPads{{
  {kDown, "DOWN"}, {kB, "B"}, {kLeft, "LEFT"}, {kRight, "RIGHT"},
  {kY, "Y"}, {kA, "A"}, {kUp, "UP"}, {kX, "X"},
}};
constexpr uint32_t kPadMask = kLeft | kDown | kUp | kRight | kY | kB | kX | kA;
constexpr uint32_t kPerformanceChordButtons = kY | kB | kA;
constexpr uint8_t kSoft = 56, kNormal = 100, kAccent = 127;
constexpr Tick kCaptureGrid = kTicksPerQuarter / 4;
static_assert(kPads.size() == Engine::kPerformanceInputCount, "Each pad needs an independent live owner");
constexpr int kSliceBankSize = int(kPads.size());

bool is_slicer(const Track& t) {
  return t.instrument == InstrumentType::Sampler && t.sampler.mode == SamplerMode::Slice;
}
int last_slice_bank(int slices) { return (std::max(1, slices) - 1) / kSliceBankSize; }
int first_slice(int bank, int slices) { return std::min(bank, last_slice_bank(slices)) * kSliceBankSize; }

// Preserve a circular approach to the downbeat: halfway from the last tick to zero
// means near the bar line, never the middle of the clip.
int64_t blend_ticks(int64_t raw, int64_t grid, int strength) {
  return (raw * (100 - strength) + grid * strength + 50) / 100;
}

std::string drum_label(const std::string& path, int slot) {
  if (path.empty()) return "EMPTY";
  auto name = path.substr(path.find_last_of("/\\") + 1);
  name = name.substr(0, name.find_last_of('.'));
  if (path.rfind("assets/", 0) == 0) {
    // Portable files store a digest, not a file name. Identify bundled drums by content;
    // unknown imports have no reliable name after relocation. Never guess by slot number.
    static const auto factory = [] {
      std::map<std::string, std::string> names;
      for (int i = 0; i < kNumFactoryFiles; ++i) {
        const auto& file = kFactoryFiles[i];
        std::string stem = file.name;
        names.emplace(portable_sha256(file.data, file.size), stem.substr(0, stem.find_last_of('.')));
      }
      return names;
    }();
    const auto found = factory.find(name);
    if (found == factory.end()) return "PAD " + std::to_string(slot + 1);
    name = found->second;
  }
  if (name.size() > 3 && std::isdigit(static_cast<unsigned char>(name[0])) &&
      std::isdigit(static_cast<unsigned char>(name[1])) && name[2] == ' ') name.erase(0, 3);
  return name.empty() ? "PAD " + std::to_string(slot + 1) : caps(name);
}

std::string pitch_name(int pitch) {
  return std::string(key_name(pitch)) + std::to_string(pitch / 12 - 1);
}

bool same_slot(SessionSlotKey a, SessionSlotKey b) {
  return a.epoch == b.epoch && a.scene == b.scene && a.track == b.track;
}
}  // namespace

Tick App::performance_onset(Tick local, Tick length, int strength) {
  if (!strength || length <= 0) return local;
  const Tick grid = std::min(kCaptureGrid, length);
  const Tick left = local / grid * grid;
  const Tick right = Tick(std::min<int64_t>(length, int64_t(left) + grid));
  const Tick nearest = local - left < right - local ? left : right;
  return Tick(blend_ticks(local, nearest, strength) % length);
}

int App::performance_track() const {
  const auto& key = performance_.focus;
  if (!key.epoch || key.epoch != session_grid_.epoch) return -1;
  const int col = session_grid_.column_for_track(key.track);
  const int track = session_grid_.track_index(project_, col);
  return track >= 0 && project_.tracks[size_t(track)].session_reset == performance_.track_reset ? track : -1;
}

int App::sample_slice_count(const Track& t) const {
  const auto found = samples_.find(sample_key(t.sampler.sample));
  if (found == samples_.end() || !found->second || found->second->frames < 2) return 0;
  const auto& sm = t.sampler;
  const int count = sm.slice_transients ? int(transient_slices(*found->second, sm.start, sm.end, sm.slices).size()) - 1
                                        : sm.slices;
  return std::max(0, std::min(count, 128 - sm.root));
}

uint8_t App::performance_pitch(int track, size_t i) const {
  const Track& t = project_.tracks[size_t(track)];
  if (is_kit(t))
    return uint8_t(kKitFirstNote + performance_.kit_bank * int(kPads.size()) + int(i));
  // A Slicer addresses its slices chromatically by note. Eight-slice bounces land directly on
  // pads 1–8; older/larger slicers still reach all their slices with R1+Up/Down.
  if (is_slicer(t))
    return uint8_t(std::clamp(t.sampler.root + first_slice(performance_.slice_bank, sample_slice_count(t)) +
                              int(i), 0, 127));
  // Scale degrees, not chromatic semitones passed through Scale Lock (which would duplicate pads).
  return uint8_t(project_.scale_context().degree_pitch(performance_.octave_reference, int(i)));
}

bool App::set_performance_focus(SessionSlotKey key) {
  if (!focus_session_slot(key)) return false;
  const int track = session_grid_.track_index(project_, session_column_);
  if (track < 0) return false;
  if (performance_.focus.track != key.track) performance_.slice_bank = 0;
  if (performance_open()) {
    const auto old = performance_.focus;
    if (old.track != key.track) {
      release_performance(true);
      retain_armed_recall();
      performance_.written = 0;
    }
    if (!same_slot(old, key)) {
      performance_.launch_press = {};
      if (arp_matches_input(old))
        engine_->reset_arp_input();  // even an Arrangement-bound route cannot carry its old chord to another row
    }
  }
  if (arp_.key.epoch && (key.epoch != arp_.key.epoch || key.track != arp_.key.track ||
                         (arp_.key.scene && key.scene != arp_.key.scene)))
    clear_arp("ARP target changed; audition cleared");
  performance_.focus = key;
  performance_.track_reset = project_.tracks[size_t(track)].session_reset;
  invalidate_all();
  return true;
}

void App::open_arrangement_performance() {
  session_grid_.refresh(project_, p_.max_tracks());
  if (track_ < 0 || track_ >= int(project_.tracks.size())) return;
  const uint64_t track = project_.tracks[size_t(track_)].session_id;
  const int col = session_grid_.column_for_track(track);
  if (col < 0) {
    message("This track has no Session column", 3);
    return;
  }
  // Stay on Arrangement. Prefer this track's sounding slot, then an existing Session
  // reference to the arrangement clip under the cursor. Never bind or launch on entry.
  const auto stamp = engine_->session_capture(col);
  const auto active = SessionSlotKey{stamp.epoch, stamp.scene, stamp.track};
  const auto active_slot = session_grid_.slot(active);
  if (stamp.run && stamp.track == track && active_slot && active_slot->clip == stamp.clip) {
    open_performance(active);
    return;
  }
  const auto placement = arrangement_->placement_at_cursor(track_);
  const auto selected = session_grid_.slot_key(session_row_, col);
  SessionSlotKey first_clip{}, first_empty{};
  for (int offset = 0; offset < SessionGrid::kScenes; ++offset) {
    const auto key = session_grid_.slot_key((session_row_ + offset) % SessionGrid::kScenes, col);
    const auto slot = session_grid_.slot(key);
    if (!slot || slot->stop) continue;
    if (slot->clip) {
      if (placement && slot->clip == placement->clip_id) { open_performance(key); return; }
      if (!first_clip.epoch) first_clip = key;
    } else if (!first_empty.epoch) first_empty = key;
  }
  open_performance(first_clip.epoch ? first_clip : first_empty.epoch ? first_empty : selected);
}

void App::open_performance(SessionSlotKey key) {
  if (song_busy()) {
    message("Stop Song before opening the performance keyboard", 3);
    return;
  }
  if (!set_performance_focus(key)) {
    message("Select a Session track to play", 2);
    return;
  }
  session_launch_press_ = {};
  close_inspector();
  if (view_ == View::Arrangement) {
    arrangement_->pointer({Gesture::Cancel});
    pointer_.cancel();
  }
  history_.end_gesture();
  performance_.control = false;
  performance_.slice_bank = 0;
  performance_.inhibited_buttons = 0;
  performance_.launch_press = {};
  performance_.stop_generation = engine_->stop_generation();
  performance_.was_playing = engine_->playing();
  input_.wait_for_neutral();  // the menu's A and the shortcut's Y are not new pad notes
  invalidate_all();
}

void App::set_performance_control(bool control) {
  if (performance_.control == control) return;
  release_performance(true);
  if (inspector_open()) close_inspector();
  performance_.control = control;
  performance_.launch_press = {};
  // Existing presses cannot acquire a different action in the new layer. Keep L1 itself down:
  // the player can use another L1 shortcut without releasing the modifier between chords.
  performance_.inhibited_buttons |= input_.raw() & kPadMask;
  focus_session_slot(performance_.focus);  // discard an unconfirmed Control cursor on return
  invalidate_all();
}

void App::launch_performance_target(bool cancel_queued) {
  const auto key = performance_.focus;
  if (performance_track() < 0) return;
  const auto slot = session_grid_.slot(key);
  if (slot && !slot->clip && !slot->stop && performance_.armed && !engine_->playing() && !session_locked())
    history_.create_session_clip(key, new_session_clip_length());
  const auto launch = session_grid_.slot(key);
  if (launch && (launch->clip || launch->stop))
    send_session_at(key, Engine::SessionAction::LaunchSlot, false, cancel_queued);
  else message("Choose a Session clip, or arm + L1 on an empty stopped cell", 3);
}

void App::stop_performance_transport() {
  // Stop still owns held one-shot voices; an ordinary pad Off would let them ring out.
  // If Stop wins the audio race, finalization falls back to the last confirmed capture stamp.
  engine_->stop();
  release_performance(true);
  performance_.launch_press = {};
  performance_.inhibited_buttons = 0;
  input_.wait_for_neutral();
  invalidate_all();
}

bool App::performance_can_write(const Engine::SessionCaptureStamp& stamp) const {
  if (!performance_.armed || !stamp.run || stamp.epoch != performance_.focus.epoch ||
      stamp.track != performance_.focus.track || performance_track() < 0) return false;
  const auto slot = session_grid_.slot({stamp.epoch, stamp.scene, stamp.track});
  const auto* clip = slot && !slot->stop && slot->clip == stamp.clip ? project_.find_clip(stamp.clip) : nullptr;
  return clip && stamp.length > 0 && clip->loopLengthTicks() == stamp.length;
}

const char* App::performance_record_label() const {
  if (!performance_.armed) return "";
  if (arp_matches_input(performance_.focus)) {
    if (arp_.take && arp_.status == Engine::ArpTakeState::Recording) return "REC";
    return arp_.take && arp_.status == Engine::ArpTakeState::Pending ? "WAIT" : "ARM";
  }
  const int col = session_grid_.column_for_track(performance_.focus.track);
  if (performance_can_write(engine_->session_capture(col))) return "REC";
  const int queued = engine_->session_state(col).queued;
  return queued >= 0 && queued < SessionGrid::kScenes ? "WAIT" : "ARM";
}

void App::end_performance_note(size_t index, const Engine::SessionCaptureStamp& end) {
  auto& pad = performance_.pads[index];
  const auto start = pad.onset;
  // A launch/STOP between UI polls provides no exact old-run end stamp. Retain the last actually
  // observed old-run tick, never extrapolate into the next Clip or discard a valid held phrase.
  const auto released_at = same_performance_run(start, end) ? end : pad.last;
  pad.onset = pad.last = {};  // disarm + physical release cannot duplicate the note
  if (!same_performance_run(start, released_at) || released_at.elapsed < start.elapsed || start.elapsed < 0 ||
      start.length <= 0 || start.local < 0 || start.local >= start.length ||
      performance_.focus.track != start.track || performance_track() < 0) return;
  const auto slot = session_grid_.slot({start.epoch, start.scene, start.track});
  const Clip* clip = slot && slot->clip == start.clip && !slot->stop ? project_.find_clip(start.clip) : nullptr;
  if (!clip || clip->loopLengthTicks() != start.length) return;

  const Tick grid = std::min(kCaptureGrid, start.length);
  Note n;
  n.start = performance_onset(start.local, start.length, pad.strength);
  // Bound before rounding: across one or more wraps use elapsed, never local_off - local_on.
  const int64_t gate = std::min<int64_t>(released_at.elapsed - start.elapsed, start.length);
  const int64_t rounded = std::max<int64_t>(grid, (gate + grid / 2) / grid * grid);
  const auto duration = blend_ticks(std::max<int64_t>(1, gate), rounded, pad.strength);
  n.length = Tick(std::min<int64_t>(start.length - n.start, duration));
  n.pitch = pad.pitch;
  n.velocity = pad.velocity;
  // Add only the completed note: a keypress is one undo step; a cancelled take leaves no stub.
  if (history_.add_note(start.clip, n)) {
    recall_off(index, true);  // no duplicate in Keep Last, including disarm while held
    ++performance_.written;
    invalidate(content_);
  }
}

void App::release_performance(bool finish_notes) {
  performance_.l2_tap = false;  // an input handoff is never a tap
  if (!performance_open()) return;
  const auto end = finish_notes
      ? engine_->session_capture(session_grid_.column_for_track(performance_.focus.track))
      : Engine::SessionCaptureStamp{};
  release_performance_axes(finish_notes, end);
  for (size_t i = 0; i < performance_.pads.size(); ++i) {
    auto& pad = performance_.pads[i];
    if (!pad.down) continue;
    engine_->live_input(Engine::kPerformanceInputStart + i, pad.track, pad.pitch, 0);
    if (finish_notes) end_performance_note(i, end);
    recall_off(i);
    pad = {};
  }
  invalidate(content_);
}

void App::leave_performance(bool finish_notes) {
  if (recall_.open) close_recall();
  if (!performance_open()) return;
  release_performance(finish_notes);
  if (finish_notes) retain_armed_recall();
  else armed_recall_.reset();
  performance_.written = 0;
  if (arp_.listening) engine_->reset_arp_input();  // clears released-but-latched notes and leaves a Ready take committable
  if (inspector_open()) close_inspector();
  performance_.focus = {};
  performance_.armed = performance_.control = false;
  performance_.inhibited_buttons = 0;
  performance_.launch_press = {};
  input_.wait_for_neutral();  // in particular: held Select must not become a Browse chord
  invalidate_all();
}

void App::finish_released_performance_pads(uint32_t held, const Engine::SessionCaptureStamp& stamp) {
  for (size_t i = 0; i < kPads.size(); ++i) {
    auto& pad = performance_.pads[i];
    if (!pad.down) continue;
    if (pad.onset.run) {
      if (same_performance_run(pad.onset, stamp)) pad.last = stamp;
      else end_performance_note(i, stamp);  // the voice may still be held across a switch
    }
    if (held & kPads[i].button) continue;
    engine_->live_input(Engine::kPerformanceInputStart + i, pad.track, pad.pitch, 0);
    end_performance_note(i, stamp);
    recall_off(i);
    pad = {};
    invalidate(content_);
  }
}

void App::handle_performance(const InputState& state, uint64_t now) {
  const auto& in = input_;
  const bool playing = engine_->playing();
  const uint64_t stop = engine_->stop_generation();
  const bool transport_stopped = stop != performance_.stop_generation || (performance_.was_playing && !playing);
  performance_.stop_generation = stop;
  performance_.was_playing = playing;
  if (state.input_discontinuity || transport_stopped) {
    release_performance(true);
    performance_.axes.source = state.stick_source;
    performance_.axes.present = state.stick_source ? uint8_t(state.stick_axis_mask & 15) : 0;
    performance_.inhibited_buttons = 0;
    performance_.launch_press = {};
    input_.wait_for_neutral();
    return;
  }
  performance_.inhibited_buttons &= in.raw();
  // L2 alone toggles the base dynamic on release. In a chord it is only a modifier;
  // it never changes the velocity of an already-sounding physical press.
  if (!performance_.control && in.pressed(kL2)) performance_.l2_tap = in.raw() == kL2;
  if (in.raw() & ~uint32_t(kL2)) performance_.l2_tap = false;
  if (in.released(kL2)) {
    if (performance_.l2_tap && !performance_.control) performance_.soft = !performance_.soft;
    performance_.l2_tap = false;
  }
  if (in.pressed(kL2) || in.released(kL2) || (in.held(kL2) && in.released(kR))) invalidate(content_);
  if (in.pressed(kSelect)) {
    leave_performance(true);
    return;
  }
  // Never dispatch a modifier's fingers as notes, but still release a pad that was already down.
  const bool modifiers = in.held(kSelect) || in.held(kMenu);
  if (!modifiers && in.held(kR) && in.pressed(kStart)) {
    stop_performance_transport();
    return;
  }
  // An edit/move in another controller may precede the next UI frame. Refresh layout first;
  // no numeric track destined for a stale audio snapshot may be given a Note On.
  if (!performance_.control && in.pressed(kPadMask)) sync_engine();
  const int track = performance_track();
  if (track < 0) {
    leave_performance(false);
    return;
  }
  const int col = session_grid_.column_for_track(performance_.focus.track);
  const auto stamp = engine_->session_capture(col);
  update_performance_axes(state, now, track, stamp, !modifiers && !performance_.control && audio_ok_ &&
                          synced_session_ == session_grid_.generation &&
                          engine_->playing_revision() >= session_layout_snapshot_);
  finish_released_performance_pads(in.raw(), stamp);
  // A launch requires the entire L1 gesture to be bare. A held/new pad, any chord,
  // overlay, controller loss or retarget cancels it. Test raw keys so an inhibited
  // but still physically held key cannot turn a shortcut into a stray launch.
  if ((in.raw() & ~uint32_t(kL)) || inspector_open() || notice_open()) performance_.launch_press = {};
  else if (in.pressed(kL)) performance_.launch_press = performance_.focus;
  if (in.released(kL)) {
    const auto target = performance_.launch_press;
    performance_.launch_press = {};
    if (target.epoch && same_slot(target, performance_.focus)) {
      launch_performance_target(true);  // repeated taps cancel queued launches, like Session
      return;
    }
  }
  if (modifiers) return;
  const auto pressed = [&](uint32_t keys) { return in.pressed(keys & ~performance_.inhibited_buttons); };
  const auto repeat = [&](uint32_t keys) { return in.pressed_or_repeat(keys & ~performance_.inhibited_buttons); };
  // Only in PLAY. Either edge completes the chord; the raw Start above also disarms
  // L1's release-to-launch even if there is no take or the request is refused.
  if (in.held(kL | kStart) && in.pressed(kL | kStart) && !(in.raw() & (kR | kL2 | kR2)) &&
      !in.pressed(kPadMask) && !inspector_open()) {
    open_recall();  // even a pad still down has an explicit end at this handoff
    return;
  }
  if (in.held(kL) && pressed(kPerformanceChordButtons)) {
    // L1 is a modifier, not part of the musical keyboard. Already audible pads keep
    // their owner until physical release, or until an explicit layer/keyboard exit.
    const bool exit = pressed(kY);
    const bool layer = pressed(kB);
    performance_.inhibited_buttons |= in.raw() & kPerformanceChordButtons;
    if (exit) { leave_performance(true); return; }
    if (layer) { set_performance_control(!performance_.control); return; }
    if (performance_.armed) {
      finish_performance_automation(true, stamp);
      for (size_t i = 0; i < performance_.pads.size(); ++i)
        if (performance_.pads[i].down) end_performance_note(i, stamp);
      retain_armed_recall();
    } else performance_.written = 0;
    performance_.armed = !performance_.armed;
    if (arp_matches_input(performance_.focus)) {
      // Same record shortcut as P3. Only the generated audio receipts own these keys;
      // unrelated axis automation keeps its normal arm/finish behavior.
      if (performance_.armed && !arp_.take) start_arp_take();
      else if (!performance_.armed && arp_.pad_take) {
        update_arp();
        if (arp_.status == Engine::ArpTakeState::Pending || arp_.status == Engine::ArpTakeState::Recording) {
          discard_arp_take();
          message("ARP take stopped early; no notes written", 3);
        }
      }
    }
    invalidate_all();
    return;
  }
  if (performance_.control) {
    if (inspector_open()) { handle_inspector(); return; }
    if (pressed(kX)) { open_performance_axis_menu(); return; }
    if (pressed(kY) && in.raw() == kY && arp_matches_input(performance_.focus)) {
      toggle_arp_latch();  // never a pad, autorepeat or an L1+Y exit
      return;
    }
    move_session_cursor(int(repeat(kDown)) - int(repeat(kUp)), int(repeat(kRight)) - int(repeat(kLeft)));
    if (pressed(kB)) { set_performance_control(false); return; }
    if (pressed(kA) && !set_performance_focus(session_grid_.slot_key(session_row_, session_column_)))
      message("No track in that column", 2);
    return;
  }

  if (in.raw() == (kR | kL2) && in.pressed(kR | kL2)) {
    performance_.strength = uint8_t((performance_.strength + 25) % 125);
    invalidate(content_);
    return;
  }
  if (in.raw() == (kL | kR) && in.pressed(kL | kR)) {
    performance_.launch_press = {};
    commit_performance_macros();
    return;
  }
  const Track& focus = project_.tracks[size_t(track)];
  const bool slicer = is_slicer(focus);
  const int slices = slicer ? sample_slice_count(focus) : 0;
  if (in.held(kR) && pressed(kUp | kDown)) {
    const int octaves = int(pressed(kUp)) - int(pressed(kDown));
    performance_.inhibited_buttons |= in.raw() & (kUp | kDown);
    if (is_kit(focus))
      performance_.kit_bank = std::clamp(performance_.kit_bank + octaves, 0, 1);
    else if (slicer) {
      const int bank = std::min(performance_.slice_bank, last_slice_bank(slices));
      performance_.slice_bank = std::clamp(bank + octaves, 0, last_slice_bank(slices));
    }
    else
      // Even B minor pentatonic still has eight distinct legal pitches at both ends.
      performance_.octave_reference = std::clamp(performance_.octave_reference + octaves * 12, 0, 96);
    invalidate(content_);
  }
  if (in.held(kR2) && !in.held(kR) && !in.held(kL) && focus.instrument != InstrumentType::MidiOut) {
    const uint32_t directions = in.raw() & (kLeft | kRight | kUp | kDown);
    performance_.inhibited_buttons |= directions;
    if (in.pressed(directions)) {
      const auto target = (directions & (kLeft | kRight)) ? PerformanceTarget::Macro1 : PerformanceTarget::Macro2;
      bool assigned = false;
      for (int axis = 0; axis < kPerformanceAxisCount; ++axis)
        assigned |= project_.performance_axes.target(axis) == target;
      if (!assigned) message("Assign that Macro in Control > X first", 3);
      else message(std::string(performance_can_write(stamp) ? "REC " : "LIVE ") +
                   param_name(focus, performance_param(target)), 1);
    }
  }
  if (!pressed(kPadMask)) return;
  if (!audio_ok_ || synced_session_ != session_grid_.generation ||
      engine_->playing_revision() < session_layout_snapshot_) {
    message(audio_ok_ ? "Track layout updating; play the pad again" : "Audio unavailable", 2);
    return;
  }
  const auto mix_target = mix_input_target(track);
  const int slice_start = first_slice(performance_.slice_bank, slices);
  const bool arp_input = arp_matches_input(performance_.focus);
  const bool can_recall = !arp_input && !recall_blocker(track, true);
  // Read one clock for the whole chord before enqueueing its first On. Never
  // accept a recoverable pad with neither a coherent timestamp nor an owner.
  const auto clock = can_recall ? engine_->recall_clock() : Engine::RecallClock{};
  if (can_recall && !clock.generation) { message("Clock busy: play the pad again", 2); return; }
  const bool writing = !arp_input && performance_can_write(stamp);
  for (size_t i = 0; i < kPads.size(); ++i) {
    auto& pad = performance_.pads[i];
    if (pad.down || !pressed(kPads[i].button)) continue;
    if (slicer && slice_start + int(i) >= slices) continue;
    const uint8_t pitch = slicer ? uint8_t(focus.sampler.root + slice_start + int(i)) : performance_pitch(track, i);
    const uint8_t velocity = in.held(kL2) ? kAccent : performance_.soft ? kSoft : kNormal;
    if (!engine_->live_input(Engine::kPerformanceInputStart + i, track, pitch, velocity,
                             performance_.focus, arp_input ? arp_.clip : 0, mix_target)) {
      message("Audio command queue full", 2);
      continue;
    }
    pad = {true, pitch, track, {}, {}, velocity, performance_.strength};
    if (can_recall) recall_on(i, track, pitch, velocity, clock);
    // Save the actual sounding slot, even if another row is selected or waiting for its boundary.
    if (writing) pad.onset = pad.last = stamp;
    last_midi_in_us_ = p_.micros();  // playing pads also keeps a sleeping handheld awake
    invalidate(content_);
  }
}

void App::draw_performance(Canvas& c) {
  using FF = FontFace;
  const int track = performance_track();
  if (track < 0) { c.fill(content_, theme_.background); return; }
  const Track& focus = project_.tracks[size_t(track)];
  const bool kit = is_kit(focus);
  const bool slice = is_slicer(focus);
  const int slices = slice ? sample_slice_count(focus) : 0;
  const int slice_start = first_slice(performance_.slice_bank, slices);
  const auto& th = theme_;
  const auto& title = Font::get(FF::CondensedBold, u(16));
  const auto& body = Font::get(FF::CondensedSemiBold, u(11));
  const auto& padtext = Font::get(FF::CondensedBold, u(19));
  const int margin = int(u(10)), x = content_.x + margin, y = content_.y;
  c.fill(content_, th.background);
  const int available = content_.w - 2 * margin;
  const bool accent = input_.held(kL2) && !input_.held(kR);
  const std::string dynamic = accent ? "ACCENT 127" : performance_.soft ? "SOFT 56" : "NORMAL 100";
  std::string heading = "PLAY  /  " + dynamic + "  /  SNAP 1/16: " +
                        std::to_string(performance_.strength) + "%";
  if ((performance_.armed || performance_.written) && !arp_matches_input(performance_.focus))
    heading += "  /  " + std::to_string(performance_.written) + " WRITTEN";
  c.text(title, x, y + u(20), fit_text(title, heading, available).c_str(), th.text);
  const int column = session_grid_.column_for_track(performance_.focus.track);
  const auto stamp = engine_->session_capture(column);
  const int sounding_row = stamp.run && stamp.epoch == performance_.focus.epoch &&
      stamp.track == performance_.focus.track ? session_grid_.row_for_scene(stamp.scene) : -1;
  std::string target = "TR " + std::to_string(track + 1);
  const auto duration = [this](Tick length) {
    return length % project_.bar_ticks() == 0
        ? std::to_string(length / project_.bar_ticks()) + " BAR(S)" : std::to_string(length) + " TICKS";
  };
  if (sounding_row >= 0)
    target += " / ACTIVE S" + std::to_string(sounding_row + 1) + " / " + duration(stamp.length);
  else if (engine_->playing()) target += engine_->session_state(column).muted ? " / MUTED" : " / ARRANGEMENT";
  else target += " / NO ACTIVE SESSION CLIP";
  if (performance_.armed) target += std::string(" / ") + performance_record_label();
  const int target_row = session_grid_.row_for_scene(performance_.focus.scene);
  if (target_row >= 0 && sounding_row != target_row) {
    target += " / TARGET S" + std::to_string(target_row + 1);
    if (const auto slot = session_grid_.slot(performance_.focus)) {
      if (slot->stop) target += " STOP";
      else if (!slot->clip) target += " NEW: " + duration(new_session_clip_length());
      else if (const auto* clip = project_.find_clip(slot->clip)) target += " " + duration(clip->loopLengthTicks());
    }
  }
  c.text(body, x, y + u(37), fit_text(body, target, available).c_str(), performance_.armed ? th.error : th.text);
  const std::string layout = kit ? (performance_.kit_bank ? "KIT: PADS 9-16" : "KIT: PADS 1-8")
      : slice ? (slices ? "SLICER: SLICES " + std::to_string(slice_start + 1) + "-" +
                          std::to_string(std::min(slice_start + kSliceBankSize, slices)) + " / " + std::to_string(slices)
                        : std::string("SLICER: NO PLAYABLE SLICES"))
      : std::string(key_name(project_.key)) + " " + scale_name(project_.scale) +
        " / OCT " + std::to_string(performance_.octave_reference / 12 - 1);
  const auto arp_hint = arp_matches_input(performance_.focus)
      ? std::string("  / ARP ") + perf_arp_name(arp_.settings.mode) +
        (arp_.settings.chord == PerfArpChord::Off ? "" : std::string(" ") + perf_arp_name(arp_.settings.chord)) +
        (arp_.latch ? (arp_.retained ? " / LATCH HELD" : " / LATCH ON") : "") +
        (arp_.take ? " / " + arp_take_text() : "") : "";
  const auto range = kit ? "   /   " + pitch_name(performance_pitch(track, 0)) + "-" +
      pitch_name(performance_pitch(track, 7)) + "   /   " + key_name(project_.key) + " " +
      scale_name(project_.scale) + " (FIXED PADS)" : std::string{};
  c.text(body, x, y + u(53), fit_text(body, layout + arp_hint + range, available).c_str(), th.text_secondary);
  const std::string axes = performance_axes_status();
  c.text(body, x, y + u(68), axes.c_str(), performance_.axes.touched ? th.primary : th.text_secondary);
  const int gap = std::max(4, int(u(6)));
  const unsigned macro_mask = focus.matrix.mask() & ((1u << MMacro1) | (1u << MMacro2) | (1u << MMacro3) | (1u << MMacro4));
  int top = y + int(u(76));
  if (macro_mask) {
    const Rect strip{x, y + int(u(74)), available, int(u(26))};
    top = y + int(u(105));
    for (int j = 0; j < 4; ++j) {
      const Rect mcell{strip.x + j * strip.w / 4, strip.y,
                       (j + 1) * strip.w / 4 - j * strip.w / 4 - gap, strip.h};
      const bool active_m = (macro_mask & (1u << (MMacro1 + j))) != 0;
      c.fill_rounded(mcell, u(10), active_m ? th.surface_high : th.surface_low);
      if (active_m) {
        const float live_v = std::clamp(focus.matrix.macro[size_t(j)] + performance_.axes.sent[size_t(2 + j)], -1.f, 1.f);
        const std::string mlabel = "M" + std::to_string(j + 1) + " " + focus.matrix.names[size_t(j)];
        c.text(body, mcell.x + int(u(6)), body.baseline_in(mcell.y, mcell.h - int(u(6))),
               fit_text(body, mlabel, mcell.w - int(u(12))).c_str(), th.text);
        const Rect bar{mcell.x + int(u(6)), mcell.bottom() - int(u(7)), std::max(4, mcell.w - int(u(12))), int(u(4))};
        draw_m3_slider(c, bar, (live_v + 1.0f) * 0.5f, j < 2 ? th.primary : th.tertiary, th.surface_highest,
                       th.text, u(0.8f), true);
      } else {
        const std::string mlabel = "M" + std::to_string(j + 1) + " --";
        c.text(body, mcell.x + int(u(6)), body.baseline_in(mcell.y, mcell.h),
               fit_text(body, mlabel, mcell.w - int(u(12))).c_str(), th.text_secondary);
      }
    }
  }
  const int bottom = content_.bottom() - int(u(74));
  const int width = content_.w - 2 * margin, height = std::max(4, bottom - top);
  for (size_t i = 0; i < kPads.size(); ++i) {
    const int row = int(i) / 4, col = int(i) % 4;
    const Rect cell{x + col * width / 4, top + row * height / 2,
                    (col + 1) * width / 4 - col * width / 4 - gap, height / 2 - gap};
    const auto& held = performance_.pads[i];
    const bool enabled = !slice || slice_start + int(i) < slices;
    const int pitch = held.down ? held.pitch
                    : slice ? focus.sampler.root + slice_start + int(i) : performance_pitch(track, i);
    const float rad = held.down ? std::min(u(24), cell.h * 0.48f) : std::min(u(14), cell.h * 0.24f);
    const Color bg = held.down ? th.primary : enabled ? th.surface_high : th.surface_low;
    const Color ink = held.down ? th.on_primary : enabled ? th.text : th.text_secondary;
    c.fill_rounded(cell, rad, bg);
    if (!held.down && enabled) c.stroke_rounded(cell, rad, std::max(1, int(u(1))), th.outline_var);
    const std::string key = std::to_string(i + 1) + "  " + kPads[i].name;
    const int slot = pitch - kKitFirstNote;
    const std::string note = kit && slot >= 0 && slot < kKitSlots ? drum_label(focus.sampler.kit[size_t(slot)].sample, slot)
                                 : slice ? (held.down || enabled ? "SLICE " + std::to_string(pitch - focus.sampler.root + 1) : "--")
                                         : pitch_name(pitch);
    const auto label = key + (held.down ? "  v" + std::to_string(held.velocity) : std::string{});
    c.text(body, cell.x + int(u(10)), body.baseline_in(cell.y, cell.h / 2),
           fit_text(body, label, cell.w - int(u(20))).c_str(), held.down ? ink : th.text_secondary);
    const auto& nf = padtext.measure(note.c_str()) <= cell.w - int(u(20)) ? padtext : body;
    c.text(nf, cell.x + int(u(10)), nf.baseline_in(cell.y + cell.h / 2, cell.h / 2),
           fit_text(nf, note, cell.w - int(u(20))).c_str(), ink);
  }
  const int pucks_w = int(u(136));
  const int text_w = width - pucks_w - int(u(12));
  const std::string controls = std::string(kit ? "R1+UP/DOWN: KIT BANK   "
                                         : slice ? (slices > kSliceBankSize ? "R1+UP/DOWN: SLICE BANK   " : "")
                                                 : "R1+UP/DOWN: OCTAVE   ") +
      (arp_matches_input(performance_.focus) ? "L1+A: ARM ARP TAKE" : "L1+A: REC ARM");
  c.text(body, x, bottom + u(15), fit_text(body, controls, text_w).c_str(), th.text);
  c.text(body, x, bottom + u(31), fit_text(body, "L2: SOFT / HOLD: ACCENT   R1+L2: REC SNAP", text_w).c_str(), th.text);
  c.text(body, x, bottom + u(47), fit_text(body, "L1 TAP: LAUNCH TARGET   R1+START: STOP ALL", text_w).c_str(), th.text_secondary);
  c.text(body, x, bottom + u(63), fit_text(body, recall_hint(track), text_w).c_str(), th.primary);

  // Dual Hall Stick 2D circular puck visualizers (M1/M2 left, M3/M4 right).
  const float pr = u(24);
  const float cy = float(bottom + int(u(34)));
  const float cx0 = float(content_.right() - margin - int(u(96)));
  const float cx1 = float(content_.right() - margin - int(u(34)));
  const auto draw_puck = [&](float cx, const char* lbl, float ax, float ay, Color col) {
    c.fill_circle(cx, cy, pr, th.surface_high);
    c.stroke_rounded(Rect{int(cx - pr), int(cy - pr), int(pr * 2), int(pr * 2)}, pr, std::max(1, int(u(1))), th.outline_var);
    c.hline(int(cx - pr + u(5)), int(cx + pr - u(5)), int(cy), th.outline_var);
    c.vline(int(cx), int(cy - pr + u(5)), int(cy + pr - u(5)), th.outline_var);
    const float px = cx + std::clamp(ax, -1.f, 1.f) * (pr - u(8));
    const float py = cy - std::clamp(ay, -1.f, 1.f) * (pr - u(8));
    c.fill_circle(px, py, u(6.5f), col);
    c.text(body, cx - body.measure(lbl) * 0.5f, int(cy + pr + u(12)), lbl, th.text_secondary);
  };
  draw_puck(cx0, "L-STICK", performance_.axes.filtered[0], performance_.axes.filtered[1], th.primary);
  draw_puck(cx1, "R-STICK", performance_.axes.filtered[2], performance_.axes.filtered[3], th.tertiary);
}
}  // namespace twill
