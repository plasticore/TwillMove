// Keep last: bounded, project-local PLAY history. Everything except the immutable audition
// projection and its clock observation belongs to the UI thread.
#include "app/App.h"
#include "app/AppCapture.h"

#include <algorithm>
#include <cmath>
#include <iterator>

namespace twill {
namespace {
constexpr size_t kPressLimit = 512;
constexpr Tick kNudge = kTicksPerQuarter / 16;
}

bool App::RecallTake::matches(const Track& t, const Project& p, uint64_t current_epoch) const {
  return epoch == current_epoch && track == t.session_id && reset == t.session_reset &&
      source == t.mix_source_reset && instrument == t.instrument &&
      (instrument == InstrumentType::Macro ? macro == t.macro : sampler == t.sampler) &&
      tempo == p.tempo && num == p.time_sig_num && den == p.time_sig_den;
}

const char* App::recall_blocker(int track, bool capture) const {
  if (track < 0 || track >= int(project_.tracks.size())) return "Select a PLAY track";
  if (project_.midi_clock == MidiClock::Follow) return "Keep last needs internal clock";
  if (arp_matches_input(performance_.focus)) return "Use ARP take for generated notes";
  const auto& t = project_.tracks[track];
  if (t.instrument != InstrumentType::Macro && t.instrument != InstrumentType::Sampler)
    return "Keep last: internal sounds only";
  if (t.instrument == InstrumentType::Sampler && !is_kit(t) &&
      t.sampler.mode != SamplerMode::Single && t.sampler.mode != SamplerMode::Grain)
    return "Keep last: synth, single/grain sample or kit";
  if (!capture && performance_.armed) return "Disarm first: L1+A, then L1+Start";
  if (!audio_ok_) return "Audio unavailable";
  return nullptr;
}

const App::RecallTake* App::recall_take(int track) const {
  if (track < 0 || track >= int(project_.tracks.size())) return nullptr;
  for (const auto& t : recall_takes_)
    if (!t.notes.empty() && t.matches(project_.tracks[track], project_, session_grid_.epoch)) return &t;
  return nullptr;
}

App::RecallTake* App::recall_slot(uint64_t track) {
  for (auto& take : recall_takes_) if (take.track == track) return &take;
  if (recall_takes_.size() < kMaxTracks) {
    recall_takes_.emplace_back();
    return &recall_takes_.back();
  }
  // Only evict a removed track, never the held performance of another live track.
  for (auto& take : recall_takes_) if (session_grid_.column_for_track(take.track) < 0) return &take;
  message("PLAY history full");
  return nullptr;
}

void App::retain_armed_recall() {
  if (!armed_recall_) return;
  if (!armed_recall_->notes.empty()) {
    if (auto* slot = recall_slot(armed_recall_->track)) *slot = std::move(*armed_recall_);
  }
  armed_recall_.reset();
}

void App::recall_on(size_t pad, int track, uint8_t pitch, uint8_t velocity, Engine::RecallClock clock) {
  const auto& t = project_.tracks[track];
  // Keep an unrecorded pickup across the first launch, even if every note after
  // that launch is successfully written. Never splice two transport clocks.
  if (performance_.armed && armed_recall_ &&
      (!armed_recall_->matches(t, project_, session_grid_.epoch) ||
       armed_recall_->generation != clock.generation || armed_recall_->running != clock.playing))
    retain_armed_recall();
  if (performance_.armed && !armed_recall_) armed_recall_.emplace();
  auto* slot = performance_.armed ? &*armed_recall_ : recall_slot(t.session_id);
  if (!slot) return;
  auto& take = *slot;
  const int64_t bar = project_.bar_ticks();
  // A silent pause between free phrases is not a recording full of empty bars. Merely
  // opening the menu (or going away for coffee) never advances the retained window.
  const bool new_phrase = !clock.playing && !take.notes.empty() &&
      std::all_of(take.notes.begin(), take.notes.end(), [&](const auto& n) {
        return n.end && clock.tick - n.end >= 2 * bar;
      });
  if (!take.matches(t, project_, session_grid_.epoch) || take.generation != clock.generation ||
      clock.playing != take.running || new_phrase) {
    take = {};
    take.track = t.session_id;
    take.reset = t.session_reset;
    take.source = t.mix_source_reset;
    take.epoch = session_grid_.epoch;
    take.instrument = t.instrument;
    if (t.instrument == InstrumentType::Macro) take.macro = t.macro;
    else take.sampler = t.sampler;
    take.num = project_.time_sig_num;
    take.den = project_.time_sig_den;
    take.tempo = project_.tempo;
    take.running = clock.playing;
    take.generation = clock.generation;
  }
  auto& notes = take.notes;
  while (!notes.empty() && notes.front().start <= clock.tick - 8 * bar) notes.pop_front();
  if (notes.size() == kPressLimit) {
    notes.pop_front();
    take.limited = true;
  }
  recall_held_[pad] = ++recall_press_;
  notes.push_back({recall_press_, clock.tick, 0, pitch, velocity, engine_->frames()});
}

void App::recall_off(size_t pad, bool written) {
  const auto id = recall_held_[pad];
  recall_held_[pad] = 0;
  if (!id) return;
  const auto finish = [&](RecallTake& take) {
    if (take.track != performance_.focus.track) return false;
    auto& notes = take.notes;
    for (auto it = notes.rbegin(); it != notes.rend(); ++it) {
      if (it->press != id) continue;
      if (written) {
        notes.erase(std::prev(it.base()));
        return true;
      }
      const auto clock = engine_->recall_clock();
      if (clock.generation == take.generation && clock.playing == take.running) {
        it->end = std::max(it->start + 1, clock.tick);
      } else if (!take.running && clock.playing && take.tempo == project_.tempo) {
        // A held pickup can span the launch. The transport changed origin,
        // but the audio sample clock did not; preserve its physical duration.
        const auto frames = engine_->frames() - it->frame;
        const auto gate = std::llround(double(frames) * take.tempo * kTicksPerQuarter /
                                       (60.0 * Engine::kSampleRate));
        it->end = it->start + std::max<int64_t>(1, gate);
      } else {
        it->end = it->start + 1;
        take.limited = true;  // no extrapolation over Stop, Locate or a lost endpoint
      }
      return true;
    }
    return false;
  };
  if (armed_recall_ && finish(*armed_recall_)) return;
  for (auto& take : recall_takes_) if (finish(take)) return;
}

std::string App::recall_hint(int track) const {
  if (const auto* reason = recall_blocker(track, true)) return reason;
  if (performance_.armed)
    return armed_recall_ && !armed_recall_->notes.empty()
        ? "UNWRITTEN PLAY: L1+A DISARM, THEN L1+START"
        : "L1+A: DISARM     /     L1+START: KEEP UNWRITTEN";
  const auto* t = recall_take(track);
  if (!t) return "L1+START: KEEP LAST     /     PLAY PADS FIRST";
  int64_t end = t->notes.back().start + 1;
  for (const auto& n : t->notes) end = std::max(end, n.end);
  const auto beats = std::min<int64_t>(8 * project_.bar_ticks(), end - t->notes.front().start);
  return "L1+START: KEEP LAST    " + std::to_string((beats + project_.bar_ticks() - 1) / project_.bar_ticks()) +
      (t->limited ? " BAR(S) / PARTIAL" : " BAR(S) / TEMP");
}

void App::open_recall() {
  const int track = performance_track();
  if (const auto* why = recall_blocker(track)) { message(why, 3); return; }
  if (!recall_take(track)) { message("No PLAY notes on this track yet", 3); return; }
  if ((capture_ && capture_->work) || tape_main_ || recording_ || sampling_ || song_busy() ||
      portable_busy() || arp_.take) {
    message("Finish recording, Tape or file operation first", 3); return;
  }
  const auto clock = engine_->recall_clock();
  if (!clock.generation || engine_->play_start_pending() ||
      Engine::reply_sequence(engine_->session_reply()) < session_request_) {
    message("Wait for transport, then press L1+Start again"); return;
  }
  release_performance(true);
  performance_.launch_press = {};
  recall_ = {};
  recall_.open = true;
  recall_.clock = clock.generation;
  const int col = session_grid_.column_for_track(performance_.focus.track);
  const int row = session_grid_.row_for_scene(performance_.focus.scene);
  for (int delta = 0; row >= 0 && delta < SessionGrid::kScenes; ++delta) {
    auto key = session_grid_.slot_key((row + delta) % SessionGrid::kScenes, col);
    const auto slot = session_grid_.slot(key);
    if (slot && !slot->clip && !slot->stop) { recall_.target = key; break; }
  }
  input_.wait_for_neutral();
  update_recall_candidate();
}

void App::update_recall_candidate() {
  auto& p = recall_;
  const int track = performance_track();
  const auto* t = recall_take(track);
  if (!t) { close_recall(); message("Track changed; no Clip added"); return; }
  const int64_t bar = project_.bar_ticks(), length = p.bars * bar;
  const auto first = t->notes.front().start;
  const auto last = t->notes.back().start;
  // Free time is relative to the first retained attack. Running takes keep the real bar phase.
  const int64_t anchor = t->running ? 0 : first;
  const int64_t recent = anchor + (last - anchor) / bar * bar;
  p.origin = std::max(t->running ? first / bar * bar : first, recent + bar - length);
  p.offset = std::clamp(p.offset, first - p.origin - length + 1, last - p.origin);
  const auto begin = p.origin + p.offset;
  p.clip = {};
  p.clip.track = track;
  p.clip.length = Tick(length);
  p.clipped = false;
  for (const auto& press : t->notes) {
    if (press.start < begin || press.start >= begin + length) { p.clipped = true; continue; }
    Note n;
    n.id = p.clip.next_note_id++;
    n.pitch = press.pitch;
    n.velocity = press.velocity;
    n.start = Tick(press.start - begin);
    n.start = performance_onset(n.start, p.clip.length, p.strength);
    const auto gate = std::max<int64_t>(1, press.end - press.start);
    if (gate > length - n.start) p.clipped = true;
    n.length = Tick(std::min<int64_t>(gate, length - n.start));
    p.clip.notes.push_back(n);
  }
  p.clip.sort();
  p.ticket = p.clip.notes.empty() ? 0 : ++recall_serial_;
  engine_->request_recall(p.ticket);
  sync_engine();  // retries on later frames if the snapshot queue was full
  if (synced_recall_ != p.ticket) message("Audio queue busy; waiting for preview", 3);
  invalidate_all();
}

void App::close_recall() {
  engine_->request_recall(0);  // no queue slot needed to cancel even under pressure
  recall_ = {};
  input_.wait_for_neutral();
  invalidate_all();
}

void App::handle_recall(const InputState& state) {
  const int track = performance_track();
  const auto clock = engine_->recall_clock();
  if (state.input_discontinuity || (clock.generation && clock.generation != recall_.clock) ||
      !recall_take(track) || recall_blocker(track)) {
    close_recall();
    message("Input, clock or track changed; no Clip added", 3);
    return;
  }
  auto& in = input_;
  if (in.held(kR) && in.pressed(kStart)) { close_recall(); stop_performance_transport(); return; }
  if ((in.pressed(kB) && in.raw() == kB) || (in.held(kL) && in.pressed(kY))) {
    close_recall(); message("Preview cancelled; PLAY history still temporary"); return;
  }
  if (in.raw() == (kL | kStart) && in.held(kL | kStart) && in.pressed(kL | kStart)) {
    update_recall_candidate();
    in.wait_for_neutral();
    return;
  }
  if (in.raw() == (kR | kL2) && in.pressed(kR | kL2)) {
    recall_.strength = uint8_t((recall_.strength + 25) % 125);
    update_recall_candidate();
    return;
  }
  if (in.raw() & (kL | kStart | kSelect | kMenu | kR2 | kL2)) return;
  auto& p = recall_;
  if (in.pressed(kA)) {
    const auto target = p.target;
    if (!target.epoch) { message("Column full: B, free a Session cell, then retry L1+Start", 4); return; }
    const auto slot = session_grid_.slot(target);
    if (!slot || slot->clip || slot->stop || target.track != performance_.focus.track ||
        session_grid_.track_index(project_, session_grid_.column_for_track(target.track)) != track) {
      message("Cell changed: B, then L1+Start to find a new empty cell", 4); return;
    }
    if (p.clip.notes.empty()) { message("No notes in range; shift or extend it"); return; }
    // A layout mutation invalidates queued launch groups. Leave them alone until they settle.
    for (const auto& col : engine_->session_states()) if (col.queued >= 0) {
      message("Wait for queued launches to finish"); return;
    }
    if (portable_busy() || song_busy() || !clock.generation || !engine_->snapshot_space() ||
        synced_recall_ != p.ticket || synced_revision_ != history_.revision() ||
        engine_->playing_revision() < snapshot_counter_ || !valid_mix_routing(project_) ||
        !valid_insert_fx(project_) || Engine::reply_sequence(engine_->session_reply()) < session_request_) {
      message("Project or audio busy; retry A"); return;
    }
    history_.end_gesture();
    const ClipId id = history_.write_session_clip(target, {}, p.clip);
    if (!id) { message("Could not add Clip; preview retained", 3); return; }
    close_recall();
    set_performance_focus(target);
    sync_engine();
    message(synced_revision_ == history_.revision() ? "Clip added to project; not saved yet"
                                                    : "Clip added; audio update pending, not saved", 4);
    return;
  }
  const int bars = int(in.pressed(kUp)) - int(in.pressed(kDown));
  const int move = int(in.pressed_or_repeat(kRight)) - int(in.pressed_or_repeat(kLeft));
  if (bars) { p.bars = std::clamp(bars > 0 ? p.bars * 2 : p.bars / 2, 1, 8); p.offset = 0; }
  if (move) p.offset += move * (in.held(kR) ? project_.beat_ticks() : kNudge);
  if (in.pressed(kX)) p.strength = p.strength ? 0 : 100;
  if (bars || move || in.pressed(kX)) update_recall_candidate();
}

void App::draw_recall(Canvas& c) {
  const auto& p = recall_;
  const auto& th = theme_;
  const auto& title = Font::get(FontFace::CondensedBold, u(18));
  const auto& body = Font::get(FontFace::CondensedSemiBold, u(13));
  const int x = content_.x + int(u(12)), y = content_.y, w = content_.w - int(u(24));
  c.fill(content_, th.header);
  const auto text = [&](float dy, const std::string& s, Color ink) { c.text(body, x, y + u(dy), s.c_str(), ink); };
  c.text(title, x, y + u(23), "KEEP LAST   /   PLAY", th.text);
  const auto* take = recall_take(performance_track());
  text(44, "TR " + std::to_string(performance_track() + 1) + "     " + std::to_string(p.bars) +
       " BAR(S)     " + (p.strength ? "1/16 " + std::to_string(p.strength) + "%" : "RAW") + "     START " +
       (p.offset >= 0 ? "+" : "") + std::to_string(p.offset) + " ticks", th.note);
  text(64, !p.target.epoch ? "COLUMN FULL: B, free a cell, retry L1+Start" :
       "NEW CLIP  >  SCENE " + std::to_string(session_grid_.row_for_scene(p.target.scene) + 1) +
       "    /    " + std::to_string(p.clip.notes.size()) + " NOTES", th.text);
  const int top = y + int(u(75)), bottom = std::max(top + 8, content_.bottom() - int(u(109)));
  c.fill({x, top, w, bottom - top}, th.chip);
  for (int i = 0; i < p.bars; ++i)
    c.fill({x + w * i / p.bars, top, 1, bottom - top}, th.text_secondary);
  int low = 127, high = 0;
  for (const auto& n : p.clip.notes) { low = std::min(low, int(n.pitch)); high = std::max(high, int(n.pitch)); }
  for (const auto& n : p.clip.notes) {
    const int dx = int(int64_t(n.start) * w / p.clip.length);
    const int py = top + (high - n.pitch + 1) * (bottom - top - 3) / (high - low + 2);
    c.fill({x + dx, py, std::min(w - dx, std::max(2, int(int64_t(n.length) * w / p.clip.length))), 3}, th.note);
  }
  const int base = bottom - y;
  const auto line = [&](float n, const std::string& s, Color ink) { c.text(body, x, y + base + u(n), s.c_str(), ink); };
  line(18, (take && take->limited ? "PARTIAL HISTORY    " : "") +
      std::string(p.clipped ? "Trimmed to range: shift or extend" : "Temporary: not saved to project"), th.text_secondary);
  line(37, p.clip.notes.empty() ? "EMPTY RANGE" : synced_recall_ != p.ticket ? "Waiting for audio queue" :
       engine_->playing() ? "Sync: next bar  /  L1+Start: replay" : "Loop preview  /  L1+Start: replay", th.note);
  line(57, "UP / DOWN: Bars      LEFT / RIGHT: Start      R1: Beat", th.text);
  line(77, "X: Raw / Snap    R1+L2: Amount    A: Add    B: Cancel", th.text);
  line(96, "Only PLAY notes; no MIDI, ARP or stick moves", th.text_secondary);
}

}  // namespace twill
