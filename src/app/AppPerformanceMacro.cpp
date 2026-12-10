// R2 arbitration is shared between Session Browse and the existing Play Mode, but takes no
// tab or button away from modal screens and does not delay a bare performance Y.
#include "app/App.h"

#include <algorithm>
#include <string>

namespace twill {

void App::publish_performance_macro(bool releasing) {
  const auto& m = perf_macro_;
  const uint64_t solo = m.solo && m.target.epoch == session_grid_.epoch ? m.target.track : 0;
  engine_->set_performance_macro({mix_project_generation_, m.stop, solo, m.groups, m.filter, releasing});
}

void App::close_performance_macro() {
  if (!perf_macro_.open) return;
  const uint32_t previous = perf_macro_.raw;  // raw input is consumed separately by the arbiter
  perf_macro_ = {};
  perf_macro_.raw = previous;
  engine_->set_performance_macro({});
  session_launch_press_ = {};
  performance_.launch_press = {};
  input_.wait_for_neutral();
  invalidate_all();
}

bool App::handle_performance_macro_input(const InputState& state, bool app_has_buttons) {
  auto& m = perf_macro_;
  const uint32_t raw = state.held, previous = m.raw, down = raw & ~previous, up = previous & ~raw;
  m.raw = raw;
  const bool eligible = session_prototype_ && (view_ == View::Session || performance_open()) &&
                        !song_open_ && !song_busy();
  const bool modal = inspector_open() || name_edit_ || notice_open();
  if (!app_has_buttons || !eligible || (modal && m.open) || state.input_discontinuity || state.quit_requested ||
      (raw & (kSelect | kMenu)) || (m.open && (m.stop != engine_->stop_generation() || session_loop_exporting()))) {
    const bool was_open = m.open;
    close_performance_macro();
    m.r2 = m.bare_r2 = false;
    // The save chord and modal UI still own their own frame. Do not let an ordinary
    // select/menu or a lost device split the release across two owners.
    return was_open && app_has_buttons && !notice_open() && !inspector_open() && !state.quit_requested;
  }
  if (raw && !input_.raw()) {
    m.r2 = m.bare_r2 = false;
    return m.open;  // inherited pressed keys are behind InputTracker's neutral barrier
  }

  const bool existing_immediate = !m.open && !performance_open() && view_ == View::Session &&
                                  (raw & (kR | kR2)) == (kR | kR2) && (down & kR2);
  constexpr uint32_t pads = kUp | kDown | kLeft | kRight | kA | kB | kX | kY;
  if (down & kR2) {
    // A pad already sounding is allowed to finish at the modal handoff. A genuinely
    // simultaneous third press is not part of this chord (nor are other modifiers).
    m.carried = m.open || performance_open() ? previous & (pads & ~uint32_t(kY)) : 0;
    m.r2 = !existing_immediate;
    m.bare_r2 = raw == kR2;
  }
  m.carried &= raw;
  const uint32_t chord = kR2 | kY;
  if ((raw & kR2) && (raw & ~(chord | m.carried))) m.r2 = m.bare_r2 = false;
  if (!existing_immediate) input_.mask_edges(kR2);  // eligible R2 pages only on an uncontested release
  if (m.r2 && (raw & chord) == chord && (down & kY)) {
    if (modal) {
      // No overlay and no tab change from the chord while an inspector/name/notice owns input.
      m.r2 = m.bare_r2 = false;
      input_.wait_for_neutral();
      return false;
    }
    if (m.open) {
      close_performance_macro();
    } else if (session_loop_exporting()) {
      message("Finish the loop WAV before using performance macros", 4);
    } else {
      session_launch_press_ = {};
      // End only Play Mode's original pad and axis owners; external and scheduled notes are untouched.
      if (performance_open()) release_performance(true);
      performance_.launch_press = {};
      m.open = true;
      m.target = performance_open() ? performance_.focus :
          SessionSlotKey{session_grid_.epoch, session_grid_.scenes[session_row_],
                         session_grid_.columns[session_column_].track};
      m.stop = engine_->stop_generation();
      invalidate_all();
    }
    m.r2 = m.bare_r2 = false;
    input_.wait_for_neutral();  // includes the chord's Y release, never a pad/filter edge
    return true;
  }
  if (up & kR2) {
    const bool page = m.r2 && m.bare_r2 && !raw && !name_edit_ && (m.open || !performance_open());
    m.r2 = m.bare_r2 = false;
    if (page) {
      close_performance_macro();
      step_view(1);
      return true;
    }
  }
  if (!m.open) return false;
  if (input_.pressed(kL2)) {
    close_performance_macro();
    step_view(-1);
    return true;
  }
  if (input_.held(kR) && input_.pressed(kStart)) {
    engine_->stop();  // the engine has an urgent Stop slot independent of FIFO space
    close_performance_macro();
    return true;
  }
  if (raw & ~uint32_t(kL)) m.launch = false;
  else if (input_.pressed(kL)) m.launch = true;
  if (input_.released(kL) && m.launch) {
    m.launch = false;
    if (performance_open()) launch_performance_target(true);
    else if (session_grid_.slot(m.target)) send_session_at(m.target, Engine::SessionAction::LaunchSlot, false, true);
    return true;
  }
  if (raw == kStart && input_.pressed(kStart)) {
    send_session_at(m.target, Engine::SessionAction::LaunchScene);
    return true;
  }

  // L1 chords aren't gestures in this layer. Still release effects that began earlier.
  m.inhibited &= raw;
  if (raw & kL) m.inhibited |= down & pads;
  const uint32_t usable = raw & ~m.inhibited;
  bool changed = false;
  if ((usable & kDown) && input_.pressed(kDown)) { m.groups ^= 1; changed = true; }
  if ((usable & kLeft) && input_.pressed(kLeft)) { m.groups ^= 2; changed = true; }
  const bool solo = (usable & kUp) && m.target.epoch == session_grid_.epoch &&
                    session_grid_.track_index(project_, session_grid_.column_for_track(m.target.track)) >= 0;
  changed |= solo != m.solo;
  m.solo = solo;
  auto filter = PerformanceFilter::Off;
  if ((usable & (kY | kA)) == (kY | kA)) {
    // If both go down in a single sample it has no temporal ordering: choose A deterministically.
    filter = (down & kA) ? PerformanceFilter::LowPass : (down & kY) ? PerformanceFilter::HighPass : m.filter;
  } else if (usable & kY) filter = PerformanceFilter::HighPass;
  else if (usable & kA) filter = PerformanceFilter::LowPass;
  const bool releasing = filter != m.filter && (up & (kY | kA));
  changed |= filter != m.filter;
  m.filter = filter;
  if (changed) {
    publish_performance_macro(releasing);
    invalidate(content_);
  }
  return true;
}

void App::draw_performance_macro(Canvas& c) {
  const auto& m = perf_macro_;
  const auto& title = Font::get(FontFace::CondensedBold, u(17));
  const auto& body = Font::get(FontFace::CondensedSemiBold, u(12));
  const auto& key = Font::get(FontFace::CondensedBold, u(12));
  const auto& text = Font::get(FontFace::CondensedBold, u(14));
  const Color amber = Color::rgb(0xffb653), dark = Color::rgb(0x231707);
  const auto& r = content_;
  const Color amber_ink = theme_.dark ? amber : Color::rgb(0x754408);
  const int margin = std::max(4, int(u(8))), frame = std::max(2, int(u(2)));
  const int x = r.x + margin + frame, y = r.y + margin, w = r.w - 2 * (margin + frame);
  c.fill(r, theme_.header);
  c.fill({r.x, r.y, r.w, frame}, amber);
  c.fill({r.x, r.bottom() - frame, r.w, frame}, amber);
  c.fill({r.x, r.y, frame, r.h}, amber);
  c.fill({r.right() - frame, r.y, frame, r.h}, amber);
  c.text(title, x, y + u(17), "PERF MACRO", amber_ink);
  const char* exit = "R2+Y EXIT";
  c.text(body, x + w - body.measure(exit), y + u(17), exit, theme_.text);
  const int track = session_grid_.track_index(project_, session_grid_.column_for_track(m.target.track));
  const auto stat = (track >= 0 ? "TR " + std::to_string(track + 1) : std::string("NO TRACK")) +
                    "  /  FILL --";
  c.text(body, x, y + u(34), stat.c_str(), theme_.text_secondary);

  const int roof = y + u(49), height = std::max(3, (r.bottom() - roof - margin * 2) / 3);
  const int half = w / 2, gap = std::max(2, int(u(4))), cw = std::max(1, (half - gap * 3) / 3);
  const auto card = [&](int hand, int col, int row, const char* button, const char* label,
                        const char* kind, bool on, bool mapped = true) {
    const Rect box{x + hand * half + col * (cw + gap), roof + row * height, cw, std::max(1, height - gap)};
    c.fill(box, !mapped ? theme_.header : on ? amber : theme_.chip);
    c.fill({box.x, box.bottom() - frame, box.w, frame}, mapped ? amber : theme_.chip);
    const Color ink = !mapped ? theme_.text_secondary : on ? dark : theme_.text;
    c.set_clip(c.clip().intersect(box));  // never overlap neighboring pads on a narrow display
    c.text(key, box.x + gap, box.y + u(13), button, ink);
    c.text(text, box.x + gap, box.y + u(30), label, ink);
    if (height > int(u(51))) c.text(body, box.x + gap, box.bottom() - gap, kind, ink);
  };
  // The text renderer clips each tile with the enclosing draw strip; keep that clip for all pads.
  const auto strip = c.clip();
  const auto tile = [&](int hand, int col, int row, const char* key, const char* name,
                        const char* kind, bool on, bool mapped = true) {
    card(hand, col, row, key, name, kind, on, mapped);
    c.set_clip(strip);
  };
  tile(0, 1, 0, "UP", "SOLO TRK", "HOLD", m.solo);
  tile(0, 0, 1, "LEFT", "MUTE B", "TGL", bool(m.groups & 2));
  tile(0, 2, 1, "RIGHT", "FILL", "", false, false);
  tile(0, 1, 2, "DOWN", "MUTE A", "TGL", bool(m.groups & 1));
  tile(1, 1, 0, "Y", "HIGH PASS", "HOLD", m.filter == PerformanceFilter::HighPass);
  tile(1, 0, 1, "X", "", "", false, false);
  tile(1, 2, 1, "B", "", "", false, false);
  tile(1, 1, 2, "A", "LOW PASS", "HOLD", m.filter == PerformanceFilter::LowPass);
}

}  // namespace twill
