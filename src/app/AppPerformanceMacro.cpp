// R2 arbitration is shared between Session Browse and the existing Play Mode, but takes no
// tab or button away from modal screens and does not delay a bare performance Y.
#include "app/App.h"

#include <algorithm>
#include <string>

namespace twill {

static void close_open_rec(std::vector<PerformanceAction>& buf, PerformanceAction& open,
                           bool& has_open, Tick now) {
  if (!has_open) return;
  if (now > open.start && buf.size() < size_t(kMaxActions)) {
    open.end = now;
    buf.push_back(open);
  }
  has_open = false;
}

bool App::set_perform_action_recording(bool on) {
  auto& m = perf_macro_;
  if (on == m.rec_actions) return true;
  if (on) {
    if (!engine_ || !engine_->playing()) {
      message("Play arrangement to record FX", 3);
      return false;
    }
    m.rec_buf.clear();
    m.rec_open = {};
    m.rec_has_open = false;
    m.rec_actions = true;
    const Tick now = std::clamp(engine_->position(), Tick(0), kMaxActionTick);
    if (m.filter != PerformanceFilter::Off || m.groups != 0) {
      m.rec_open = {now, now, m.filter, m.groups, false};
      m.rec_has_open = true;
    }
    message("Recording perform FX / R1+X stops", 3);
    invalidate(content_);
    return true;
  }
  commit_perform_action_recording();
  return true;
}

void App::commit_perform_action_recording() {
  auto& m = perf_macro_;
  if (!m.rec_actions && m.rec_buf.empty() && !m.rec_has_open) return;
  const Tick now = engine_ ? std::clamp(engine_->position(), Tick(0), kMaxActionTick) : m.rec_open.start;
  close_open_rec(m.rec_buf, m.rec_open, m.rec_has_open, now);
  if (!m.rec_buf.empty()) {
    std::vector<PerformanceAction> merged = project_.actions;
    for (const auto& rec : m.rec_buf) {
      if (rec.end <= rec.start) continue;
      std::vector<PerformanceAction> next_merged;
      next_merged.reserve(merged.size() + 2);
      for (const auto& old : merged) {
        if (rec.end <= old.start || rec.start >= old.end) {
          next_merged.push_back(old);
          continue;
        }
        if (rec.start > old.start) {
          auto left = old;
          left.end = rec.start;
          next_merged.push_back(left);
        }
        if (rec.end < old.end) {
          auto right = old;
          right.start = rec.end;
          next_merged.push_back(right);
        }
      }
      next_merged.push_back(rec);
      std::sort(next_merged.begin(), next_merged.end(),
                [](const PerformanceAction& a, const PerformanceAction& b) { return a.start < b.start; });
      merged = std::move(next_merged);
    }
    bool truncated = false;
    if (merged.size() > size_t(kMaxActions)) {
      merged.resize(size_t(kMaxActions));
      truncated = true;
    }
    if (!merged.empty() && !valid_actions(merged)) {
      message("Perform FX recording skipped (invalid range)", 3);
    } else if (valid_actions(merged) && history_.set_actions(std::move(merged), "Record perform FX")) {
      sync_engine();
      message(truncated ? "Perform FX truncated at 1024 actions" : "Recorded perform FX / Select+B undo", 3);
    }
  }
  m.rec_buf.clear();
  m.rec_open = {};
  m.rec_has_open = false;
  m.rec_actions = false;
  invalidate(content_);
}

void App::publish_performance_macro(bool releasing) {
  auto& m = perf_macro_;
  const uint64_t solo = m.solo && m.target.epoch == session_grid_.epoch ? m.target.track : 0;
  engine_->set_performance_macro({mix_project_generation_, m.stop, solo, m.groups, m.filter, releasing,
                                   m.fill_token, m.fill_epoch, m.fill_layout, m.fill_row});
  if (m.rec_actions && engine_) {
    const Tick now = std::clamp(engine_->position(), Tick(0), kMaxActionTick);
    if (m.rec_has_open && (m.rec_open.filter != m.filter || m.rec_open.muted_groups != m.groups)) {
      close_open_rec(m.rec_buf, m.rec_open, m.rec_has_open, now);
    }
    if (!m.rec_has_open && (m.filter != PerformanceFilter::Off || m.groups != 0)) {
      m.rec_open = {now, now, m.filter, m.groups, releasing};
      m.rec_has_open = true;
    }
  }
}

void App::close_performance_macro() {
  if (!perf_macro_.open) return;
  if (perf_macro_.rec_actions) commit_perform_action_recording();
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
  const bool eligible = session_prototype_ &&
                        (view_ == View::Session || view_ == View::Arrangement || performance_open()) &&
                        !fill_edit_ && !song_open_ && !song_busy();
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
  if (m.r2) input_.mask_edges(kR2);  // eligible R2 pages only on an uncontested release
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
      m.shown_fill_missed = engine_->fill_missed_notes();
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
    m.r_chord = true;
    if (m.rec_actions) commit_perform_action_recording();
    engine_->stop();  // the engine has an urgent Stop slot independent of FIFO space
    close_performance_macro();
    return true;
  }
  if (input_.pressed(kR)) m.r_chord = false;
  if (input_.held(kR) && input_.pressed(kX)) {
    m.r_chord = true;
    set_perform_action_recording(!m.rec_actions);
    return true;
  }
  if (input_.released(kR) && !m.r_chord) {
    m.fx_bank = 1 - m.fx_bank;
    invalidate(content_);
  }
  if (m.rec_actions && !engine_->playing()) {
    commit_perform_action_recording();
  }
  if (raw & ~uint32_t(kL)) m.launch = false;
  else if (input_.pressed(kL)) m.launch = true;
  if (input_.released(kL) && m.launch) {
    m.launch = false;
    if (performance_open()) launch_performance_target(true);
    else if (session_grid_.slot(m.target)) send_session_at(m.target, Engine::SessionAction::LaunchSlot, false, true);
    return true;
  }
  if (input_.pressed(kStart) && !(raw & (kL | kR | kR2)))
    send_session_at(m.target, Engine::SessionAction::LaunchScene);

  // L1 chords aren't gestures in this layer. Still release effects that began earlier.
  m.inhibited &= raw;
  if (raw & kL) m.inhibited |= down & pads;
  const uint32_t usable = raw & ~m.inhibited;
  bool changed = false;
  if (!(usable & kRight) && m.fill_token) {
    m.fill_token = 0;
    changed = true;
  }
  if ((usable & kRight) && input_.pressed(kRight)) {
    if (armed_fill_ < 0) message("Arm a row in Session > Edit Fill Scenes", 4);
    else if (!engine_->playing()) message("Start Session or Arrangement before playing a Fill", 4);
    else if (project_.midi_clock == MidiClock::Follow)
      message("Fill is available with the internal clock only", 4);
    else if (!fill_row_timing_ok(armed_fill_))
      message("Fill length does not match the meter. Repair it in Fill Edit.", 5);
    else {
      sync_engine();
      if (synced_session_ != session_grid_.generation || engine_->playing_revision() < session_layout_snapshot_)
        message("Fill is waiting for the audio snapshot. Press again.", 4);
      else {
        if (++fill_press_serial_ == 0) ++fill_press_serial_;
        m.fill_token = fill_press_serial_;
        m.fill_epoch = session_grid_.epoch;
        m.fill_layout = session_grid_.generation;
        m.fill_row = armed_fill_;
        changed = true;
      }
    }
  }
  const auto status = engine_->fill_status();
  if (m.shown_fill.row != status.row || m.shown_fill.mask != status.mask || m.shown_fill.result != status.result) {
    m.shown_fill = status;
    invalidate(content_);
    if (m.fill_token && status.row == armed_fill_) {
      using R = Engine::FillResult;
      if (status.result == R::Empty) message("This Fill has no playable internal notes", 4);
      if (status.result == R::Timing) message("Repair the Fill length for the current meter", 4);
      if (status.result == R::Unsupported) message("Fill does not play P-Locks, automation or external clock", 5);
      if (status.result == R::Stale) message("Fill changed. Release and press Right again.", 4);
      if (status.result == R::Exporting) message("Finish the loop WAV before playing a Fill", 4);
    }
  }
  if (const auto missed = engine_->fill_missed_notes(); missed != m.shown_fill_missed) {
    m.shown_fill_missed = missed;
    if (m.fill_token) message("Fill voices full: held notes protected", 3);
  }
  if ((usable & kDown) && input_.pressed(kDown)) { m.groups ^= 1; changed = true; }
  if ((usable & kLeft) && input_.pressed(kLeft)) { m.groups ^= 2; changed = true; }
  const auto state_take = engine_->session_take().status.load();
  const bool taking = state_take > SessionTake::Idle && state_take < SessionTake::Ready;
  if (taking && (usable & kUp) && input_.pressed(kUp)) message("Solo unavailable during Arrangement recording", 3);
  const bool solo = !taking && (usable & kUp) && m.target.epoch == session_grid_.epoch &&
                    session_grid_.track_index(project_, session_grid_.column_for_track(m.target.track)) >= 0;
  changed |= solo != m.solo;
  m.solo = solo;
  const PerformanceFilter fx_y = m.fx_bank == 0 ? PerformanceFilter::HighPass : PerformanceFilter::HalfTime;
  const PerformanceFilter fx_a = m.fx_bank == 0 ? PerformanceFilter::LowPass : PerformanceFilter::Wash;
  constexpr PerformanceFilter fx_x = PerformanceFilter::Stutter;
  constexpr PerformanceFilter fx_b = PerformanceFilter::TapeStop;
  auto filter = PerformanceFilter::Off;
  if (usable & kX) filter = fx_x;
  else if (usable & kB) filter = fx_b;
  else if ((usable & (kY | kA)) == (kY | kA)) {
    // If both go down in a single sample it has no temporal ordering: choose A deterministically.
    filter = (down & kA) ? fx_a : (down & kY) ? fx_y : m.filter;
  } else if (usable & kY) filter = fx_y;
  else if (usable & kA) filter = fx_a;
  const bool releasing = filter != m.filter && (up & (kY | kA | kX | kB));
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
  const auto& r = content_;
  const auto& th = theme_;
  const int margin = std::max(6, int(u(10)));
  const Rect shell = r.inset(margin);
  c.fill(r, th.background);
  c.fill_rounded(shell, u(20), th.surface_low);
  c.stroke_rounded(shell, u(20), std::max(1, int(u(1.5f))), th.outline_var);

  const int x = shell.x + int(u(16)), y = shell.y + int(u(10)), w = shell.w - int(u(32));
  c.text(title, x, y + u(17), "PERF MACRO", th.primary);
  const char* exit = "R2+Y EXIT";
  const float ew = body.measure(exit) + u(14);
  const Rect exit_pill{x + w - int(ew), y + int(u(3)), int(ew), int(u(18))};
  c.fill_rounded(exit_pill, exit_pill.h * 0.5f, th.surface_high);
  c.text(body, exit_pill.x + u(7), body.baseline_in(exit_pill.y, exit_pill.h), exit, th.text);

  const std::string bank_hint = m.fx_bank == 0 ? "R1:FX 1/2" : "R1:FX 2/2";
  const char* rec_hint = m.rec_actions ? "REC FX" : "R1+X:REC";
  const int rec_w = int(body.measure(rec_hint) + u(14));
  const Rect rec_pill{x + w - rec_w, y + int(u(25)), rec_w, int(u(18))};
  c.fill_rounded(rec_pill, rec_pill.h * 0.5f, m.rec_actions ? th.error_container : th.surface_high);
  c.text(body, rec_pill.x + u(7), body.baseline_in(rec_pill.y, rec_pill.h), rec_hint,
         m.rec_actions ? th.error : th.text_secondary);
  const int bank_w = int(body.measure(bank_hint.c_str()) + u(14));
  const Rect bank_pill{rec_pill.x - int(u(6)) - bank_w, y + int(u(25)), bank_w, int(u(18))};
  c.fill_rounded(bank_pill, bank_pill.h * 0.5f, th.tertiary_container);
  c.text(body, bank_pill.x + u(7), body.baseline_in(bank_pill.y, bank_pill.h),
         bank_hint.c_str(), th.on_tertiary_container);

  const int track = session_grid_.track_index(project_, session_grid_.column_for_track(m.target.track));
  const auto fill_name = armed_fill_ < 0 ? std::string("FILL --") : "FILL " + std::to_string(armed_fill_ + 1);
  const auto stat = (track >= 0 ? "TR " + std::to_string(track + 1) : std::string("NO TRACK")) +
                    "  /  " + fill_name + (m.shown_fill.mask ? " PLAYING" : armed_fill_ < 0 ? "" : " ARMED");
  c.text(body, x, y + u(37), stat.c_str(), th.text_secondary);

  const int roof = y + int(u(54)), height = std::max(3, (shell.bottom() - roof - int(u(16))) / 3);
  const int half = w / 2, gap = std::max(4, int(u(6))), cw = std::max(1, (half - gap * 3) / 3);
  const auto card = [&](int hand, int col, int row, const char* button, const char* label,
                        const char* kind, bool on, Color bg_idle, Color fg_idle, bool mapped = true) {
    const Rect box{x + hand * half + col * (cw + gap), roof + row * height, cw, std::max(1, height - gap)};
    const float rad = on ? std::min(u(24), box.h * 0.48f) : std::min(u(14), box.h * 0.28f);
    const Color bg = !mapped ? th.surface_low : on ? th.primary : bg_idle;
    const Color ink = !mapped ? th.text_secondary : on ? th.on_primary : fg_idle;
    c.fill_rounded(box, rad, bg);
    if (mapped && !on) c.stroke_rounded(box, rad, std::max(1, int(u(1))), th.outline_var);
    c.set_clip(c.clip().intersect(box));
    c.text(key, box.x + u(10), box.y + u(16), button, ink);
    c.text(text, box.x + u(10), box.y + u(34), label, ink);
    if (height > int(u(51))) c.text(body, box.x + u(10), box.bottom() - u(8), kind, ink);
  };
  const auto strip = c.clip();
  const auto tile = [&](int hand, int col, int row, const char* k, const char* name,
                        const char* kind, bool on, Color bg_idle, Color fg_idle, bool mapped = true) {
    card(hand, col, row, k, name, kind, on, bg_idle, fg_idle, mapped);
    c.set_clip(strip);
  };
  tile(0, 1, 0, "UP", "SOLO TRK", "HOLD", m.solo, th.surface_high, th.text);
  tile(0, 0, 1, "LEFT", "MUTE B", "TGL", bool(m.groups & 2), th.surface_high, th.text);
  tile(0, 2, 1, "RIGHT", fill_name.c_str(), "HOLD", m.shown_fill.mask != 0, th.surface_high, th.text, armed_fill_ >= 0);
  tile(0, 1, 2, "DOWN", "MUTE A", "TGL", bool(m.groups & 1), th.surface_high, th.text);
  // Nintendo-style face-button diamond matching Brick Pro, colour-coded by FX family.
  const bool b0 = m.fx_bank == 0;
  tile(1, 1, 0, "X", "STUTTER", "HOLD", m.filter == PerformanceFilter::Stutter,
       th.primary_container, th.on_primary_container);
  tile(1, 0, 1, "Y", b0 ? "HIGH PASS" : "HALF TIME", "HOLD",
       m.filter == (b0 ? PerformanceFilter::HighPass : PerformanceFilter::HalfTime),
       th.secondary_container, th.on_secondary_container);
  tile(1, 2, 1, "A", b0 ? "LOW PASS" : "WASH", "HOLD",
       m.filter == (b0 ? PerformanceFilter::LowPass : PerformanceFilter::Wash),
       th.secondary_container, th.on_secondary_container);
  tile(1, 1, 2, "B", "TAPE STOP", "HOLD", m.filter == PerformanceFilter::TapeStop,
       th.tertiary_container, th.on_tertiary_container);
}

}  // namespace twill
