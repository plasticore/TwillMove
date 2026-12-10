#include "app/App.h"
#include "app/PianoRollView.h"

#include <algorithm>
#include <array>

namespace twill {

namespace {
constexpr const char* kLaunchBarsSetting = "session.launch_bars";
using Quantization = Engine::SessionQuantization;
constexpr std::array<Quantization, 3> kLaunchQuantizations{Quantization::OneBar, Quantization::TwoBars, Quantization::FourBars};

int launch_quantization_index(const App& app) {
  const auto value = app.setting(kLaunchBarsSetting);
  return value == "4" ? 2 : value == "2" ? 1 : 0;
}

const char* launch_quantization_text(const App& app) {
  constexpr const char* labels[] = {"1 bar", "2 bars", "4 bars"};
  return labels[launch_quantization_index(app)];
}

void set_launch_quantization(App& app, int index) {
  app.set_setting(kLaunchBarsSetting, std::to_string(int(kLaunchQuantizations[size_t(index)])));
}

const char* route_name(const Engine::SessionState& state) {
  return state.muted ? "MUTE" : state.active >= 0 ? "CLIP" : "ARR";
}

const char* queued_route_name(const Engine::SessionState& state) {
  if (state.queued == SessionGrid::kScenes + 1) return "ARR";
  if (state.queued == SessionGrid::kScenes) return "MUTE";
  return state.queued >= 0 ? "CLIP" : "";
}
}

bool App::session_locked() const {
  return session_prototype_ && (song_busy() || (engine_->session_mode() && engine_->playing()) ||
      Engine::reply_sequence(engine_->session_reply()) < session_request_);
}

bool App::send_session(Engine::SessionAction action, bool immediate, bool cancel_cue) {
  // Scene launch also works when the cursor is on an unbound track column.
  return send_session_at({session_grid_.epoch, session_grid_.scenes[session_row_],
                           session_grid_.columns[session_column_].track}, action, immediate, cancel_cue);
}

bool App::send_session_at(SessionSlotKey target, Engine::SessionAction action, bool immediate, bool cancel_cue) {
  if (action != Engine::SessionAction::StartSong && song_busy()) {
    message("Stop Song before changing Session routes", 3);
    return false;
  }
  if (!audio_ok_) {
    message("Session audio callback unavailable", 3);
    return false;
  }
  sync_engine();
  if (synced_session_ != session_grid_.generation) {
    message("Waiting for the audio snapshot", 2);
    return false;
  }
  const uint64_t sequence = engine_->request_session({action, target.epoch, snapshot_counter_,
      session_grid_.generation, target.track, target.scene, immediate, cancel_cue,
      kLaunchQuantizations[size_t(launch_quantization_index(*this))]});
  if (sequence) session_request_ = sequence;
  else {
    if (arp_matches_input(target)) engine_->reset_arp_input();
    message("Audio queue full", 3);
  }
  invalidate(content_);
  return sequence != 0;
}

void App::handle_session() {
  using Action = Engine::SessionAction;
  const auto& input = input_;
  const bool shift = input.held(kR);
  if (input.pressed(kStart)) {
    session_launch_press_ = {};
    if (shift) engine_->stop();
    else send_session(Action::LaunchScene);
    return;
  }
  if (input.held(kL) && input.pressed(kY)) {
    session_launch_press_ = {};
    open_performance(session_grid_.slot_key(session_row_, session_column_));
    return;
  }
  if (input.held(kL | kR) && input.pressed(kL | kR)) {
    session_launch_press_ = {};
    send_session(Action::StopTrack);  // track mute at the next bar, not a transport stop
    return;
  }
  if (shift && input.pressed(kR2)) {
    session_launch_press_ = {};
    send_session(Action::LaunchSlot, true);
    return;
  }
  if (input.pressed(kL)) {
    session_launch_press_ = session_grid_.slot_key(session_row_, session_column_);
    return;  // L1 must not launch until we know this is not a keyboard shortcut
  }
  if (input.released(kL)) {
    const auto target = session_launch_press_;
    session_launch_press_ = {};
    if (target.epoch) {
      if (session_grid_.slot(target)) send_session_at(target, Action::LaunchSlot, false, true);
      return;
    }
  }
  if (input.held(kL)) return;

  move_session_cursor(int(input.pressed_or_repeat(kDown)) - int(input.pressed_or_repeat(kUp)),
                      int(input.pressed_or_repeat(kRight)) - int(input.pressed_or_repeat(kLeft)));
  const auto key = session_grid_.slot_key(session_row_, session_column_);
  const auto slot = session_grid_.slot(key);
  if (!slot) {
    if (input.pressed(kX)) open_session_cell_menu();  // Song is not tied to a bound track.
    return;
  }
  const int track = session_grid_.track_index(project_, session_column_);
  if (input.pressed(kY) && !engine_->playing()) {
    const Clip* clip = project_.find_clip(slot->clip);
    if (clip && !clip->notes.empty())
      engine_->audition(track, clip->notes.front().pitch, 0.25f, mix_input_target(track));
  }

  const bool clear = input.held(kA | kB) && input.pressed(kA | kB);
  if (clear) {
    if (!edit_session_cell_allowed()) return;
    history_.set_session_slot(key, SessionSlot{});
    return;
  }
  if (input.pressed(kX)) {
    open_session_cell_menu();
  } else if (input.pressed(kA) && edit_session_cell_allowed()) {
    if (slot->clip || history_.create_session_clip(key, project_.bar_ticks()))
      open_session_editor(key);
    else message("Could not create the Session clip", 3);
  }
}

void App::move_session_cursor(int rows, int columns) {
  if (!rows && !columns) return;
  const int row = std::clamp(session_row_ + rows, 0, SessionGrid::kScenes - 1);
  const int col = std::clamp(session_column_ + columns, 0, SessionGrid::kColumns - 1);
  if (row == session_row_ && col == session_column_) return;
  // In Control, only A confirms a new playable target. In Browse the cursor itself selects MIDI input.
  if (view_ == View::Session && !performance_open() &&
      arp_matches_input(session_grid_.slot_key(session_row_, session_column_)))
    engine_->reset_arp_input();
  session_row_ = row;
  session_column_ = col;
  invalidate(content_);
}

bool App::edit_session_cell_allowed() {
  if (!song_busy() && !engine_->playing() && Engine::reply_sequence(engine_->session_reply()) >= session_request_) return true;
  message("Stop before editing Session clips", 3);
  return false;
}

bool App::focus_session_slot(SessionSlotKey key) {
  if (key.epoch != session_grid_.epoch) return false;
  const int row = session_grid_.row_for_scene(key.scene);
  const int column = session_grid_.column_for_track(key.track);
  if (row < 0 || session_grid_.track_index(project_, column) < 0) return false;
  move_session_cursor(row - session_row_, column - session_column_);
  return true;
}

void App::open_session_editor(SessionSlotKey key) {
  if (!focus_session_slot(key)) return;
  if (arp_.key.epoch && (key.epoch != arp_.key.epoch || key.track != arp_.key.track || key.scene != arp_.key.scene))
    clear_arp("ARP cell changed; audition cleared");
  const auto slot = session_grid_.slot(key);
  if (!slot || !slot->clip || !project_.find_clip(slot->clip)) {
    message("Session clip is unavailable", 3);
    return;
  }
  set_track(session_grid_.track_index(project_, session_column_));
  show(View::PianoRoll);
  session_editor_ = key;
  invalidate_all();
}

bool App::create_clip_in_session_roll() {
  if (!session_roll() || !edit_session_cell_allowed()) return false;
  return history_.create_session_clip(session_editor_, project_.bar_ticks()) != 0;
}

void App::play_session_editor() {
  if (!open_clip() || !focus_session_slot(session_editor_)) return;
  roll_->finish_edit();
  close_inspector();
  send_session(Engine::SessionAction::LaunchSlot, true);
}

void App::open_session_reference_menu(SessionSlotKey key) {
  std::vector<InspectorField> choices;
  for (const Clip& clip : project_.clips) {
    if (!clip.id || clip.loopLengthTicks() <= 0) continue;
    const ClipId id = clip.id;
    const std::string label = clip.name.empty() ? "Clip " + std::to_string(id)
                                                  : clip.name + "  #" + std::to_string(id);
    choices.push_back({label, [] { return std::string("Shared"); }, nullptr, [this, key, id] {
      if (!edit_session_cell_allowed() || !focus_session_slot(key)) return;
      if (!history_.set_session_slot(key, {id, false})) {
        message("Clip unavailable or ambiguous", 3);
        return;
      }
      close_inspector();
      invalidate(content_);
    }});
  }
  if (choices.empty()) {
    message("No clips yet. Press A on an empty cell", 3);
    return;
  }
  open_inspector("Reference clip", std::move(choices), "Edits affect all references");
}

void App::duplicate_session_clip(SessionSlotKey key, bool in_place) {
  if (!edit_session_cell_allowed() || !focus_session_slot(key)) return;
  const auto source = session_grid_.slot(key);
  if (!source || !source->clip) return;
  auto destination = key;
  if (!in_place) {
    bool found = false;
    for (int offset = 1; offset < SessionGrid::kScenes; ++offset) {
      const int row = (session_row_ + offset) % SessionGrid::kScenes;
      const auto candidate = session_grid_.slot_key(row, session_column_);
      const auto slot = session_grid_.slot(candidate);
      if (!slot || slot->clip || slot->stop) continue;
      destination = candidate;
      found = true;
      break;
    }
    if (!found) {
      message("No empty cell on this track. Use Make independent", 3);
      return;
    }
  }
  if (history_.create_session_clip(destination, project_.bar_ticks(), source->clip)) {
    open_session_editor(destination);
  } else {
    message("Could not duplicate the Session clip", 3);
  }
}

void App::open_session_cell_menu() {
  const auto key = session_grid_.slot_key(session_row_, session_column_);
  const auto slot = session_grid_.slot(key);
  const InspectorField song_item{"Song", [] { return std::string("Scene chain"); }, nullptr, [this] { open_song(); }};
  const InspectorField quantization{
      "Launch quantization", [this] { return std::string(launch_quantization_text(*this)); },
      [this](int step, bool) { set_launch_quantization(*this, std::clamp(launch_quantization_index(*this) + step, 0, 2)); },
      [this] { set_launch_quantization(*this, (launch_quantization_index(*this) + 1) % int(kLaunchQuantizations.size())); }};
  if (song_busy() || !slot) {
    open_inspector("Session", {quantization, song_item}, "Clips and scenes use this grid. Song timing is unchanged.");
    session_route_panel_ = true;
    return;
  }
  const auto back_to_arrangement = [this, key] {
    if (focus_session_slot(key) && send_session(Engine::SessionAction::ReturnTrack))
      close_inspector();  // keep this view and the current transport position
  };
  std::vector<InspectorField> items;
  const auto add_keyboard = [&] {
    items.push_back({"Performance keyboard", [] { return std::string("8 pads"); }, nullptr,
                     [this, key] { open_performance(key); }});
  };
  const bool playing = engine_->playing();
  if (playing || session_locked()) {
    items.push_back({"Return track to Arrangement", [] { return std::string(); }, nullptr, back_to_arrangement});
    items.push_back({"Mute track (STOP)", [] { return std::string(); }, nullptr, [this, key] {
      if (focus_session_slot(key) && send_session(Engine::SessionAction::StopTrack)) close_inspector();
    }});
    items.push_back(quantization);
    items.push_back(song_item);
    add_keyboard();  // X, Up, A still wraps directly to the pads.
    open_inspector("Track " + std::to_string(session_column_ + 1) + " routing", std::move(items),
                   "Clips/scenes use the grid. Track STOP/return: next bar.");
    session_route_panel_ = true;
    return;
  }
  if (slot->clip) {
    items.push_back({"Edit clip", [] { return std::string("Piano Roll"); }, nullptr,
                     [this, key] { if (edit_session_cell_allowed()) open_session_editor(key); }});
    items.push_back({"Duplicate", [] { return std::string("Next empty scene"); }, nullptr,
                     [this, key] { duplicate_session_clip(key, false); }});
    items.push_back({"Make independent", [] { return std::string("This cell"); }, nullptr,
                     [this, key] { duplicate_session_clip(key, true); }});
  } else {
    items.push_back({"New clip", [] { return std::string("One bar"); }, nullptr, [this, key] {
      if (!edit_session_cell_allowed()) return;
      if (history_.create_session_clip(key, project_.bar_ticks())) open_session_editor(key);
      else message("Could not create the Session clip", 3);
    }});
  }
  items.push_back({"Reference existing clip", [] { return std::string("Shared"); }, nullptr,
                   [this, key] { if (edit_session_cell_allowed()) open_session_reference_menu(key); }});
  items.push_back({slot->stop ? "Clear STOP cell" : "Set STOP cell", [] { return std::string("On scene launch"); }, nullptr,
                   [this, key, stop = slot->stop] {
                     if (edit_session_cell_allowed() && history_.set_session_slot(key, {0, !stop})) close_inspector();
                   }});
  if (slot->clip) {
    items.push_back({"Remove reference", [] { return std::string("Keep clip"); }, nullptr, [this, key] {
      if (edit_session_cell_allowed() && history_.set_session_slot(key, {})) close_inspector();
    }});
  }
  if (arp_.key.epoch && (arp_.listening || arp_.take))
    items.push_back({"Return to ARP clip", [this] { return arp_take_text(); }, nullptr,
                     [this] { return_to_arp_clip(); }});
  items.push_back(quantization);
  items.push_back(song_item);
  add_keyboard();  // last while on clean Arrangement routes
  if (engine_->session_mode()) {
    items.push_back({"Return track to Arrangement", [] { return std::string(); }, nullptr, back_to_arrangement});
    // Keep Return all last for the original stopped-Session wrap shortcut.
    items.push_back({"Return all to Arrangement", [] { return std::string(); }, nullptr,
                     [this] {
                       if (edit_session_cell_allowed() && send_session(Engine::SessionAction::Exit))
                         show(View::Arrangement);
                     }});
  }
  open_inspector("Session cell", std::move(items), "Stopped mid-grid: clock starts; launch waits for the next edge.");
}

void App::update_session_notice() {
  const auto song = engine_->song_state();
  if (song.result != song_last_result_) {
    song_last_result_ = song.result;
    if (song.result == Engine::SessionResult::Stale) message("Song stopped: its source or snapshot changed", 4);
    if (song.result == Engine::SessionResult::Conflict) message("Song stopped: conflicting MIDI controllers", 4);
    if (song.result == Engine::SessionResult::Unsupported)
      message("Song unavailable: source or MIDI clock not supported", 4);
  }
  if (song.active != song_last_active_ || song.entry != song_last_entry_ || song.queued != song_last_queued_) {
    song_last_active_ = song.active;
    song_last_entry_ = song.entry;
    song_last_queued_ = song.queued;
    if (view_ == View::Session || performance_open()) invalidate(content_);
    invalidate(hint_bar_);
  }
  // A prior column can reach its boundary after a newer global reply, so the reply
  // sequence alone is not a reliable signal that the visible route badges changed.
  if (view_ == View::Session || performance_open()) {
    const auto states = engine_->session_states();
    std::array<uint16_t, SessionGrid::kColumns> routes{};
    for (size_t i = 0; i < states.size(); ++i) {
      const auto& s = states[i];
      routes[i] = uint16_t((s.active + 1) | ((s.queued + 1) << 4) | (int(s.muted) << 8));
    }
    const bool playing = engine_->playing();
    if (routes != session_seen_routes_ || playing != session_seen_playing_) {
      session_seen_routes_ = routes;
      session_seen_playing_ = playing;
      invalidate(content_);
    }
  }
  const auto reply = engine_->session_reply();
  if (reply == session_seen_reply_) return;
  session_seen_reply_ = reply;
  using Result = Engine::SessionResult;
  if (song_start_request_ && Engine::reply_sequence(reply) == song_start_request_) {
    if (Engine::reply_result(reply) == Result::Busy) {
      show_notice("Song not started", "Stop playback and use Return all to Arrangement in the Session menu before starting Song.");
      return;
    }
  }
  switch (Engine::reply_result(reply)) {
    case Result::Queued: message("Queued", 2); break;
    case Result::Applied: message("Applied", 2); break;
    case Result::Empty: message("Empty slot / scene", 2); break;
    case Result::Stale: message("Snapshot changed; try again", 3); break;
    case Result::Busy: message("Stop the current playback with R1+Start", 4); break;
    case Result::Invalid: message("Invalid binding or track", 3); break;
    case Result::Conflict: message("MIDI controllers conflict", 3); break;
    case Result::Unavailable: message("Session needs serial audio rendering", 4); break;
    case Result::Unsupported:
      show_notice("Song unavailable", "Song requires an internal transport and supported serial Session sources. External clock follow and unsupported track sources cannot be scheduled.");
      break;
    case Result::Idle: break;
  }
  if (view_ == View::Session || performance_open()) invalidate(content_);
}

Rect App::session_cell(int row, int column) const {
  const int margin = int(u(8)), labels = int(u(35)), top = int(u(65));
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
  if (g.kind != Gesture::Press || (g.button != 1 && g.button != 2)) return;
  for (int row = 0; row < SessionGrid::kScenes; ++row)
    for (int col = 0; col < SessionGrid::kColumns; ++col)
      if (session_cell(row, col).contains(g.x, g.y)) {
        move_session_cursor(row - session_row_, col - session_column_);
        session_launch_press_ = {};
        if (performance_open()) {
          if (performance_.control && g.button == 1 && g.taps >= 2)
            set_performance_focus(session_grid_.slot_key(row, col));
          return;  // performance Control never edits Clips or invokes the Browse menu
        }
        if (g.button == 2 || (g.taps >= 2 && (engine_->playing() || session_locked()))) {
          open_session_cell_menu();
        } else if (g.taps >= 2 && edit_session_cell_allowed()) {
          const auto key = session_grid_.slot_key(row, col);
          const auto slot = session_grid_.slot(key);
          if (slot && (slot->clip || history_.create_session_clip(key, project_.bar_ticks())))
            open_session_editor(key);
        }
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
  const bool control = performance_open() && performance_.control;
  c.text(title, x, y + int(u(17)), control ? "PERFORMANCE / CONTROL" : "SESSION", th.text);
  c.text(body, x, y + int(u(30)), control ? "DPAD: SELECT   A: TARGET   X: STICKS   B: PADS" : "X: TRACK / CLIP MENU",
         th.text_secondary);
  const auto song = engine_->song_state();
  const std::string mode = song.active ? (song.entry >= 0 ? "SONG: SECTION " + std::to_string(song.entry + 1) : "SONG: STARTING")
                                       : engine_->playing() ? "TRANSPORT: PLAYING" : "TRANSPORT: STOPPED";
  c.text(body, content_.right() - u(8) - body.measure(mode.c_str()), y + int(u(17)), mode.c_str(), th.text);
  const char* keys = control && arp_matches_input(performance_.focus)
      ? (arp_.latch ? (arp_.retained ? "Y: LATCH (HELD)" : "Y: LATCH (ON)") : "Y: LATCH (OFF)")
      : control ? "L1+A: REC ARM   L1 TAP: LAUNCH" : "L1+Y: PLAY PADS   R1+START: STOP ALL";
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
    if (track >= 0) {
      std::string route = route_name(state);
      if (state.queued >= 0) route += std::string(">") + queued_route_name(state);
      route = fitted(route, status_font, heading.w - 2 * inset);
      c.text(status_font, heading.x + inset, y + int(u(60)), route.c_str(),
             state.queued >= 0 ? th.warning : state.muted ? th.text_secondary : th.text);
    }

    for (int row = 0; row < SessionGrid::kScenes; ++row) {
      const Rect cell = session_cell(row, col);
      if (!col) {
        const auto label = std::to_string(row + 1);
        c.text(body, x, body.baseline_in(cell.y, cell.h), label.c_str(),
               row == session_row_ ? th.cursor : th.text_secondary);
      }
      const bool focus = row == session_row_ && col == session_column_;
      const bool target = control && session_grid_.scenes[row] == performance_.focus.scene &&
                          session_grid_.columns[col].track == performance_.focus.track;
      const bool active = state.active == row;
      const bool queued = state.queued == row;
      const auto& column = session_grid_.columns[col];
      const uint32_t id = column.clips[row];
      const Clip* clip = id ? project_.find_clip(id) : nullptr;
      c.fill(cell, focus ? th.cursor : target ? th.note : queued ? th.warning : th.text_secondary);
      c.fill(Rect{cell.x + 1, cell.y + 1, cell.w - 2, cell.h - 2},
             active ? th.chip_active : th.header);
      const auto ink = active ? th.chip_active_text : th.text;
      const auto label = fitted(clip ? (clip->name.empty() ? "Clip " + std::to_string(id) : clip->name)
                                     : id ? "Missing" : column.stops[row] ? "STOP" : "--",
                                cell_font, cell.w - 2 * inset);
      const bool stop_queued = active && state.queued == SessionGrid::kScenes;
      const bool return_queued = active && state.queued == SessionGrid::kScenes + 1;
      const char* sub = queued ? "QUEUED" : stop_queued ? "STOP NEXT" : return_queued ? "ARR NEXT" :
                        target ? (active ? "TARGET / PLAYING" : "TARGET") : active ? "PLAYING" : "";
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
