// Performance keyboard: UI owns physical presses and commits notes to the playing Session Clip.
// No second transport. Only the audio scheduler knows which slot is actually playing and its phase.
#include "app/App.h"
#include "app/ArrangementView.h"

#include <algorithm>
#include <array>

namespace twill {
namespace {
struct PadKey { Button button; const char* name; };
constexpr std::array<PadKey, 8> kPads{{
  {kDown, "DOWN"}, {kB, "B"}, {kLeft, "LEFT"}, {kRight, "RIGHT"},
  {kY, "Y"}, {kA, "A"}, {kUp, "UP"}, {kX, "X"},
}};
constexpr uint32_t kPadMask = kLeft | kDown | kUp | kRight | kY | kB | kX | kA;
constexpr uint32_t kPerformanceChordButtons = kY | kB | kA;
constexpr uint8_t kPadVelocity = 100;
constexpr Tick kCaptureGrid = kTicksPerQuarter / 4;
static_assert(kPads.size() == Engine::kPerformanceInputCount, "Each pad needs an independent live owner");
constexpr int kSliceBankSize = int(kPads.size());

bool is_slicer(const Track& t) {
  return t.instrument == InstrumentType::Sampler && t.sampler.mode == SamplerMode::Slice;
}
int last_slice_bank(int slices) { return (std::max(1, slices) - 1) / kSliceBankSize; }
int first_slice(int bank, int slices) { return std::min(bank, last_slice_bank(slices)) * kSliceBankSize; }

// Nearest cyclic grid onset; a downbeat anticipated by a few ticks records at zero, not at the
// previous sixteenth. The final interval can be shorter than a grid unit. All gates stay in-clip.
Tick grid_onset(Tick local, Tick length, Tick grid) {
  const Tick left = local / grid * grid;
  const Tick right = Tick(std::min<int64_t>(length, int64_t(left) + grid));
  return local - left < right - local ? left : (right == length ? 0 : right);
}

std::string pitch_name(int pitch) {
  return std::string(key_name(pitch)) + std::to_string(pitch / 12 - 1);
}

bool same_slot(SessionSlotKey a, SessionSlotKey b) {
  return a.epoch == b.epoch && a.scene == b.scene && a.track == b.track;
}
}  // namespace

int App::performance_track() const {
  const auto& key = performance_.focus;
  if (!key.epoch || key.epoch != session_grid_.epoch) return -1;
  const int col = session_grid_.column_for_track(key.track);
  const int track = session_grid_.track_index(project_, col);
  return track >= 0 && project_.tracks[size_t(track)].session_reset == performance_.track_reset ? track : -1;
}

int App::performance_slice_count(const Track& t) const {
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
    return uint8_t(std::clamp(t.sampler.root + first_slice(performance_.slice_bank, performance_slice_count(t)) +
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
    if (old.track != key.track) release_performance(true);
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

void App::end_performance_note(PerformancePad& pad, const Engine::SessionCaptureStamp& end) {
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
  n.start = grid_onset(start.local, start.length, grid);
  // Bound before rounding: across one or more wraps use elapsed, never local_off - local_on.
  const int64_t gate = std::min<int64_t>(released_at.elapsed - start.elapsed, start.length);
  const int64_t rounded = std::max<int64_t>(grid, (gate + grid / 2) / grid * grid);
  n.length = Tick(std::min<int64_t>(start.length - n.start, rounded));
  n.pitch = pad.pitch;
  n.velocity = kPadVelocity;
  // Add only the completed note: a keypress is one undo step; a cancelled take leaves no stub.
  history_.add_note(start.clip, n);
}

void App::release_performance(bool finish_notes) {
  if (!performance_open()) return;
  const auto end = finish_notes
      ? engine_->session_capture(session_grid_.column_for_track(performance_.focus.track))
      : Engine::SessionCaptureStamp{};
  release_performance_axes(finish_notes, end);
  for (size_t i = 0; i < performance_.pads.size(); ++i) {
    auto& pad = performance_.pads[i];
    if (!pad.down) continue;
    engine_->live_input(Engine::kPerformanceInputStart + i, pad.track, pad.pitch, 0);
    if (finish_notes) end_performance_note(pad, end);
    pad = {};
  }
  invalidate(content_);
}

void App::leave_performance(bool finish_notes) {
  if (!performance_open()) return;
  release_performance(finish_notes);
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
      else end_performance_note(pad, stamp);  // the voice may still be held across a switch
    }
    if (held & kPads[i].button) continue;
    engine_->live_input(Engine::kPerformanceInputStart + i, pad.track, pad.pitch, 0);
    end_performance_note(pad, stamp);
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
      for (auto& pad : performance_.pads)
        if (pad.down) end_performance_note(pad, stamp);
    }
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

  const Track& focus = project_.tracks[size_t(track)];
  const bool slicer = is_slicer(focus);
  const int slices = slicer ? performance_slice_count(focus) : 0;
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
  if (!pressed(kPadMask)) return;
  if (!audio_ok_ || synced_session_ != session_grid_.generation ||
      engine_->playing_revision() < session_layout_snapshot_) {
    message(audio_ok_ ? "Track layout updating; play the pad again" : "Audio unavailable", 2);
    return;
  }
  const auto mix_target = mix_input_target(track);
  const int slice_start = first_slice(performance_.slice_bank, slices);
  for (size_t i = 0; i < kPads.size(); ++i) {
    auto& pad = performance_.pads[i];
    if (pad.down || !pressed(kPads[i].button)) continue;
    if (slicer && slice_start + int(i) >= slices) continue;
    const uint8_t pitch = slicer ? uint8_t(focus.sampler.root + slice_start + int(i)) : performance_pitch(track, i);
    const bool arp_input = arp_matches_input(performance_.focus);
    if (!engine_->live_input(Engine::kPerformanceInputStart + i, track, pitch, kPadVelocity,
                             performance_.focus, arp_input ? arp_.clip : 0, mix_target)) {
      message("Audio command queue full", 2);
      continue;
    }
    pad = {true, pitch, track, {}, {}};
    // Save the actual sounding slot, even if another row is selected or waiting for its boundary.
    if (!arp_input && performance_.armed && stamp.run && stamp.epoch == performance_.focus.epoch &&
        stamp.track == performance_.focus.track) pad.onset = pad.last = stamp;
    last_midi_in_us_ = p_.micros();  // playing pads also keeps a sleeping handheld awake
    invalidate(content_);
  }
}

void App::draw_performance(Canvas& c) {
  using FF = FontFace;
  const int track = performance_track();
  if (track < 0) { c.fill(content_, theme_.header); return; }
  const Track& focus = project_.tracks[size_t(track)];
  const bool kit = is_kit(focus);
  const bool slice = is_slicer(focus);
  const int slices = slice ? performance_slice_count(focus) : 0;
  const int slice_start = first_slice(performance_.slice_bank, slices);
  const auto& th = theme_;
  const auto& title = Font::get(FF::CondensedBold, u(17));
  const auto& body = Font::get(FF::CondensedSemiBold, u(12));
  const auto& padtext = Font::get(FF::CondensedBold, u(19));
  const int margin = int(u(9)), x = content_.x + margin, y = content_.y;
  c.fill(content_, th.header);
  c.text(title, x, y + u(20), "PERFORMANCE KEYBOARD", th.text);
  const int column = session_grid_.column_for_track(performance_.focus.track);
  const auto stamp = engine_->session_capture(column);
  const int sounding_row = stamp.run && stamp.epoch == performance_.focus.epoch &&
      stamp.track == performance_.focus.track ? session_grid_.row_for_scene(stamp.scene) : -1;
  std::string target = "TR " + std::to_string(track + 1);
  if (sounding_row >= 0) target += " / ACTIVE SCENE " + std::to_string(sounding_row + 1);
  else if (engine_->playing()) target += engine_->session_state(column).muted ? " / MUTED" : " / ARRANGEMENT";
  else target += " / NO ACTIVE SESSION CLIP";
  if (performance_.armed) target += sounding_row >= 0 ? " / REC" : " / ARMED";
  const int target_row = session_grid_.row_for_scene(performance_.focus.scene);
  if (target_row >= 0 && sounding_row != target_row) {
    target += " / TARGET SCENE " + std::to_string(target_row + 1);
    if (const auto slot = session_grid_.slot(performance_.focus))
      target += slot->stop ? " STOP" : !slot->clip ? " EMPTY" : "";
  }
  c.text(body, x, y + u(37), target.c_str(), performance_.armed ? th.cursor : th.text);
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
  c.text(body, x, y + u(53), (layout + arp_hint).c_str(), th.text_secondary);
  const std::string axes = performance_axes_status();
  c.text(body, x, y + u(68), axes.c_str(), performance_.axes.touched ? th.note : th.text_secondary);
  const int top = y + int(u(76)), gap = int(u(4));
  const int bottom = content_.bottom() - int(u(56));
  const int width = content_.w - 2 * margin, height = std::max(4, bottom - top);
  for (size_t i = 0; i < kPads.size(); ++i) {
    const int row = int(i) / 4, col = int(i) % 4;
    const Rect cell{x + col * width / 4, top + row * height / 2,
                    (col + 1) * width / 4 - col * width / 4 - gap, height / 2 - gap};
    const auto& held = performance_.pads[i];
    const bool enabled = !slice || slice_start + int(i) < slices;
    const int pitch = held.down ? held.pitch
                    : slice ? focus.sampler.root + slice_start + int(i) : performance_pitch(track, i);
    const Color ink = held.down ? th.chip_active_text : enabled ? th.text : th.text_secondary;
    c.fill(cell, held.down ? th.chip_active : th.chip);
    const std::string key = std::to_string(i + 1) + "  " + kPads[i].name;
    const std::string note = kit ? std::string("PAD ") + std::to_string(pitch - kKitFirstNote + 1)
                                 : slice ? (held.down || enabled ? "SLICE " + std::to_string(pitch - focus.sampler.root + 1) : "--")
                                         : pitch_name(pitch);
    c.text(body, cell.x + gap, body.baseline_in(cell.y, cell.h / 2), key.c_str(), ink);
    c.text(padtext, cell.x + gap, padtext.baseline_in(cell.y + cell.h / 2, cell.h / 2), note.c_str(), ink);
  }
  const std::string controls = std::string(kit ? "R1+UP/DOWN: KIT BANK     "
                                         : slice ? (slices > kSliceBankSize ? "R1+UP/DOWN: SLICE BANK     " : "")
                                                 : "R1+UP/DOWN: OCTAVE     ") +
      (arp_matches_input(performance_.focus) ? "L1+A: ARM ARP TAKE" : "L1+A: REC ARM");
  c.text(body, x, bottom + u(15), controls.c_str(), th.text);
  c.text(body, x, bottom + u(31), view_ == View::Arrangement ? "L1+B: CONTROL     L1+Y: BACK TO ARRANGE"
                                                           : "L1+B: CONTROL     L1+Y: BROWSE", th.text);
  c.text(body, x, bottom + u(47), "L1 TAP: LAUNCH TARGET     R1+START: STOP ALL", th.text_secondary);
}
}  // namespace twill
