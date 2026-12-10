#include "app/App.h"

#include <algorithm>

namespace twill {

bool App::session_locked() const {
  return session_prototype_ && ((engine_->session_mode() && engine_->playing()) ||
      Engine::reply_sequence(engine_->session_reply()) < session_request_);
}

bool App::send_session(Engine::SessionAction action, bool immediate, bool cancel_cue) {
  if (!audio_ok_) {
    message("Session audio callback unavailable", 3);
    return false;
  }
  sync_engine();
  if (synced_session_ != session_grid_.generation) {
    message("Waiting for the audio snapshot", 2);
    return false;
  }
  const uint64_t sequence = engine_->request_session({action, session_grid_.epoch, snapshot_counter_,
      session_grid_.generation, session_grid_.columns[session_column_].track, session_grid_.scenes[session_row_],
      immediate, cancel_cue});
  if (sequence) session_request_ = sequence;
  else message("Audio queue full", 3);
  invalidate(content_);
  return sequence != 0;
}

void App::handle_session() {
  using Action = Engine::SessionAction;
  const auto& input = input_;
  const bool shift = input.held(kR);
  if (input.pressed(kStart)) {
    if (shift) engine_->stop();
    else send_session(Action::LaunchScene);
    return;
  }
  if (input.pressed(kL)) {
    if (shift) send_session(Action::StopTrack, true);
    else send_session(Action::LaunchSlot, false, true);
    return;
  }
  if (shift && input.pressed(kR2)) {
    send_session(Action::LaunchSlot, true);
    return;
  }

  const int row_step = int(input.pressed_or_repeat(kDown)) - int(input.pressed_or_repeat(kUp));
  const int col_step = int(input.pressed_or_repeat(kRight)) - int(input.pressed_or_repeat(kLeft));
  if (!input.held(kA) && (row_step || col_step)) {
    session_row_ = std::clamp(session_row_ + row_step, 0, SessionGrid::kScenes - 1);
    session_column_ = std::clamp(session_column_ + col_step, 0, SessionGrid::kColumns - 1);
    invalidate(content_);
  }

  const int track = session_grid_.track_index(project_, session_column_);
  if (track < 0) return;
  const auto& column = session_grid_.columns[session_column_];
  const uint32_t current = column.clips[session_row_];
  const bool stopped_cell = column.stops[session_row_];
  if (input.pressed(kY) && !engine_->playing()) {
    const Clip* clip = project_.find_clip(current);
    if (clip && !clip->notes.empty()) engine_->audition(track, clip->notes.front().pitch, 0.25f);
  }

  const bool clear = input.held(kA | kB) && input.pressed(kA | kB);
  const int edit_step = input.held(kA) && !clear ? col_step + row_step : 0;
  const bool assign = input.pressed(kA) || edit_step;
  const bool stop_cell = input.pressed(kX);
  if (!assign && !clear && !stop_cell) return;
  if (engine_->playing() || Engine::reply_sequence(engine_->session_reply()) < session_request_) {
    message("Stop before changing a cell", 3);
    return;
  }
  if (clear || (stop_cell && stopped_cell)) {
    session_grid_.bind(project_, session_row_, session_column_, 0);
  } else if (stop_cell) {
    session_grid_.set_stop(project_, session_row_, session_column_);
  } else {
    std::vector<uint32_t> clips;
    for (const auto& placement : project_.tracks[track].arrangement) {
      const uint32_t id = placement.clip_id;
      if (id && std::find(clips.begin(), clips.end(), id) == clips.end()) clips.push_back(id);
    }
    if (clips.empty()) {
      message("This track has no Arrangement clips", 3);
      return;
    }
    const auto found = std::find(clips.begin(), clips.end(), current);
    const int count = int(clips.size());
    const int step = edit_step < 0 ? -1 : 1;
    const int index = found == clips.end() ? (step > 0 ? 0 : count - 1) :
        (int(found - clips.begin()) + count + step) % count;
    if (!session_grid_.bind(project_, session_row_, session_column_, clips[index])) {
      message("Clip unavailable or ambiguous", 3);
      return;
    }
  }
  sync_engine();
  invalidate(content_);
}

void App::update_session_notice() {
  const auto reply = engine_->session_reply();
  if (reply == session_seen_reply_) return;
  session_seen_reply_ = reply;
  using Result = Engine::SessionResult;
  switch (Engine::reply_result(reply)) {
    case Result::Queued: message("Queued", 2); break;
    case Result::Applied: message("Applied", 2); break;
    case Result::Empty: message("Empty slot / scene", 2); break;
    case Result::Stale: message("Snapshot changed; try again", 3); break;
    case Result::Busy: message("Stop the current playback with R1+Start", 4); break;
    case Result::Invalid: message("Invalid binding or track", 3); break;
    case Result::Conflict: message("MIDI controllers conflict", 3); break;
    case Result::Unavailable: message("Session requires the serial offline prototype", 4); break;
    case Result::Idle: break;
  }
  if (view_ == View::Session) invalidate(content_);
}

Rect App::session_cell(int row, int column) const {
  const int margin = int(u(8)), labels = int(u(35)), top = int(u(54));
  const int grid_x = content_.x + margin + labels, grid_y = content_.y + top;
  const int width = content_.w - margin * 2 - labels;
  const int height = content_.h - top - margin;
  const int left = width * column / SessionGrid::kColumns;
  const int right = width * (column + 1) / SessionGrid::kColumns;
  const int upper = height * row / SessionGrid::kScenes;
  const int lower = height * (row + 1) / SessionGrid::kScenes;
  return Rect{grid_x + left + 1, grid_y + upper + 1, right - left - 2, lower - upper - 2};
}

void App::pointer_session(const Gesture& g) {
  if (g.kind != Gesture::Press || g.button != 1) return;
  for (int row = 0; row < SessionGrid::kScenes; ++row)
    for (int col = 0; col < SessionGrid::kColumns; ++col)
      if (session_cell(row, col).contains(g.x, g.y)) {
        session_row_ = row;
        session_column_ = col;
        invalidate(content_);
        return;
      }
}

void App::draw_session(Canvas& c) {
  const auto& th = theme_;
  c.fill(content_, th.header);
  const auto& title = Font::get(FontFace::CondensedBold, u(15));
  const auto& body = Font::get(FontFace::CondensedSemiBold, u(11));
  const auto& cell_font = Font::get(FontFace::CondensedBold, u(11));
  const auto& status_font = Font::get(FontFace::CondensedSemiBold, u(9));
  const int x = content_.x + int(u(8));
  const int y = content_.y;
  c.text(title, x, y + int(u(17)), "TEMPORARY SESSION", th.text);
  c.text(body, x, y + int(u(30)), "Not saved with the project", th.text_secondary);
  const char* mode = engine_->session_mode() ? "PLAYBACK: SESSION" : "PLAYBACK: ARRANGEMENT";
  c.text(body, content_.right() - u(8) - body.measure(mode), y + int(u(17)), mode, th.text);
  const char* keys = "L2/R2: PAGES   R1+START: STOP ALL";
  c.text(body, content_.right() - u(8) - body.measure(keys), y + int(u(30)), keys, th.text_secondary);
  c.text(status_font, x, y + int(u(47)), "SCENE", th.text_secondary);

  const auto states = engine_->session_states();
  const auto fitted = [](std::string label, const Font& font, int width) {
    while (!label.empty() && font.measure(label.c_str()) > width) label.pop_back();
    return label;
  };
  const int inset = int(u(4));
  for (int col = 0; col < SessionGrid::kColumns; ++col) {
    const Rect heading = session_cell(0, col);
    const int track = session_grid_.track_index(project_, col);
    const auto state = states[col];
    std::string name = std::to_string(col + 1);
    int tx = heading.x + inset;
    if (track >= 0) {
      name += " " + project_.tracks[track].name;
      const int swatch = int(u(5));
      c.fill(Rect{tx, y + int(u(43)), swatch, swatch}, track_colour(track));
      tx += swatch + inset;
    }
    name = fitted(name, body, heading.right() - tx - inset);
    c.text(body, tx, y + int(u(48)), name.c_str(), th.text);

    for (int row = 0; row < SessionGrid::kScenes; ++row) {
      const Rect cell = session_cell(row, col);
      if (!col) {
        const auto label = std::to_string(row + 1);
        c.text(body, x, body.baseline_in(cell.y, cell.h), label.c_str(),
               row == session_row_ ? th.cursor : th.text_secondary);
      }
      const bool focus = row == session_row_ && col == session_column_;
      const bool active = state.active == row;
      const bool queued = state.queued == row;
      const auto& column = session_grid_.columns[col];
      const uint32_t id = column.clips[row];
      const Clip* clip = id ? project_.find_clip(id) : nullptr;
      c.fill(cell, focus ? th.cursor : queued ? th.warning : th.text_secondary);
      c.fill(Rect{cell.x + 1, cell.y + 1, cell.w - 2, cell.h - 2},
             active ? th.chip_active : th.header);
      const auto ink = active ? th.chip_active_text : th.text;
      const auto label = fitted(clip ? (clip->name.empty() ? "Clip " + std::to_string(id) : clip->name)
                                     : id ? "Missing" : column.stops[row] ? "STOP" : "--",
                                cell_font, cell.w - 2 * inset);
      const bool stop_queued = active && state.queued == SessionGrid::kScenes;
      const char* sub = queued ? "QUEUED" : stop_queued ? "STOP NEXT" : active ? "PLAYING" : "";
      const bool show_status = *sub && cell.h >= int(u(22));
      const int label_height = show_status ? cell.h / 2 : cell.h;
      c.text(cell_font, cell.x + inset, cell_font.baseline_in(cell.y, label_height), label.c_str(), ink);
      if (show_status) {
        const auto status = fitted(sub, status_font, cell.w - 2 * inset);
        c.text(status_font, cell.x + inset,
               status_font.baseline_in(cell.y + label_height, cell.h - label_height),
               status.c_str(), ink);
      }
    }
  }
}

}  // namespace twill
