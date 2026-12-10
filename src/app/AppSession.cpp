#include "app/App.h"

#include <algorithm>

namespace twill {

bool App::session_locked() const {
  return session_prototype_ && (engine_->session_mode() ||
      Engine::reply_sequence(engine_->session_reply()) < session_request_);
}

void App::send_session(Engine::SessionAction action) {
  if (!audio_ok_) {
    message("Session audio callback unavailable", 3);
    return;
  }
  sync_engine();
  if (engine_->playing_revision() != snapshot_counter_ ||
      synced_session_ != session_grid_.generation) {
    message("Waiting for the audio snapshot", 2);
    return;
  }
  const uint64_t sequence = engine_->request_session({action, session_grid_.epoch, snapshot_counter_,
      session_grid_.generation, session_grid_.columns[session_column_].track, session_grid_.scenes[session_row_]});
  if (sequence) {
    session_request_ = sequence;
    message("Sent to audio", 2);
  } else {
    message("Audio queue full", 3);
  }
  invalidate(content_);
}

void App::handle_session() {
  using Action = Engine::SessionAction;
  const auto& input = input_;
  const int row_step = int(input.pressed_or_repeat(kDown)) - int(input.pressed_or_repeat(kUp));
  const int col_step = int(input.pressed_or_repeat(kRight)) - int(input.pressed_or_repeat(kLeft));
  if (row_step || col_step) {
    session_row_ = std::clamp(session_row_ + row_step, 0, SessionGrid::kScenes - 1);
    session_column_ = std::clamp(session_column_ + col_step, 0, SessionGrid::kColumns - 1);
    invalidate(content_);
  }
  if (input.pressed(kL)) send_session(engine_->session_mode() ? Action::Exit : Action::Enter);
  if (input.pressed(kA)) send_session(Action::LaunchSlot);
  if (input.pressed(kX)) send_session(Action::LaunchScene);
  if (input.pressed(kB)) send_session(Action::StopTrack);
  if (!input.pressed(kY)) return;
  if (engine_->playing() || Engine::reply_sequence(engine_->session_reply()) < session_request_) {
    message("Stop before changing a binding", 3);
    return;
  }
  if (input.held(kR)) {
    session_grid_.replace_scene(session_row_);
    invalidate(content_);
    return;
  }
  const int track = session_grid_.track_index(project_, session_column_);
  if (track < 0) return;
  const uint32_t current = session_grid_.columns[session_column_].clips[session_row_];
  std::vector<uint32_t> clips;
  for (const auto& placement : project_.tracks[track].arrangement) {
    const uint32_t id = placement.clip_id;
    if (id && std::find(clips.begin(), clips.end(), id) == clips.end()) clips.push_back(id);
  }
  auto found = std::find(clips.begin(), clips.end(), current);
  auto next = found == clips.end() ? clips.begin() : found + 1;
  if (!session_grid_.bind(project_, session_row_, session_column_, next == clips.end() ? 0 : *next)) {
    message("Clip unavailable or ambiguous", 3);
    return;
  }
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
    case Result::Busy: message(engine_->session_mode() ? "Stop before leaving Session" : "Stop Arrangement and enter Session with L", 4); break;
    case Result::Invalid: message("Invalid binding or track", 3); break;
    case Result::Conflict: message("MIDI controllers conflict", 3); break;
    case Result::Unavailable: message("Session requires the serial offline prototype", 4); break;
    case Result::Idle: break;
  }
  if (view_ == View::Session) invalidate(content_);
}

Rect App::session_cell(int row, int column) const {
  const int margin = int(u(12)), labels = int(u(61)), top = int(u(65));
  const int grid_x = content_.x + margin + labels;
  const int width = (content_.w - margin * 2 - labels) / SessionGrid::kColumns;
  const int height = (content_.h - top - margin) / SessionGrid::kScenes;
  return Rect{grid_x + column * width + 2, content_.y + top + row * height + 2, width - 4, height - 4};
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
  const auto& body = Font::get(FontFace::CondensedSemiBold, u(12));
  const int x = content_.x + int(u(12));
  const int y = content_.y;
  c.text(title, x, y + int(u(18)), "TEMPORARY SESSION", th.text);
  c.text(body, x, y + int(u(33)), "Not saved with the project", th.text_secondary);
  const char* mode = engine_->session_mode() ? "PLAYBACK: SESSION" : "PLAYBACK: ARRANGEMENT";
  c.text(body, content_.right() - u(12) - body.measure(mode), y + int(u(18)), mode, th.text);
  const char* stop = "START: STOP ALL";
  c.text(body, content_.right() - u(12) - body.measure(stop), y + int(u(33)), stop, th.text_secondary);
  for (int col = 0; col < SessionGrid::kColumns; ++col) {
    const Rect heading = session_cell(0, col);
    const int track = session_grid_.track_index(project_, col);
    const auto state = engine_->session_state(col);
    std::string name = track >= 0 ? project_.tracks[track].name : "No track";
    int tx = heading.x + int(u(8));
    if (track >= 0) {
      c.fill(Rect{tx, y + int(u(48)), int(u(8)), int(u(8))}, track_colour(track));
      tx += int(u(13));
    }
    while (name.size() > 1 && body.measure(name.c_str()) > heading.right() - tx - int(u(6))) name.pop_back();
    c.text(body, tx, y + int(u(56)), name.c_str(), th.text);
    for (int row = 0; row < SessionGrid::kScenes; ++row) {
      const Rect cell = session_cell(row, col);
      if (!col) {
        const char* label = row == 0 ? "SCENE 1" : "SCENE 2";
        c.text(body, x, body.baseline_in(cell.y, cell.h), label, th.text_secondary);
      }
      const bool focus = row == session_row_ && col == session_column_;
      const bool active = state.active == row;
      const bool queued = state.queued == row;
      const uint32_t id = session_grid_.columns[col].clips[row];
      const Clip* clip = id ? project_.find_clip(id) : nullptr;
      c.fill(cell, focus ? th.cursor : th.text_secondary);
      c.fill(Rect{cell.x + 2, cell.y + 2, cell.w - 4, cell.h - 4},
             active ? th.chip_active : th.header);
      const auto ink = active ? th.chip_active_text : th.text;
      std::string label = clip ? (clip->name.empty() ? "Clip " + std::to_string(id) : clip->name)
                               : (id ? "Missing clip" : "Empty");
      while (label.size() > 1 && title.measure(label.c_str()) > cell.w - u(16)) label.pop_back();
      c.text(title, cell.x + u(8), title.baseline_in(cell.y, cell.h) - int(u(7)), label.c_str(), ink);
      const char* sub = queued ? "QUEUED" : active && state.queued == SessionGrid::kScenes ? "STOP QUEUED" :
          active ? "PLAYING" : focus ? "SELECTED" : "";
      c.text(body, cell.x + u(8), body.baseline_in(cell.y, cell.h) + int(u(11)), sub, ink);
    }
  }
}

}  // namespace twill
