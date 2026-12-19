#include "app/App.h"
#include "app/PianoRollView.h"

#include <algorithm>
#include <array>
#include <limits>

namespace twill {

namespace {
constexpr const char* kLaunchBarsSetting = "session.launch_bars";
constexpr const char* kNewClipBarsSetting = "session.new_clip_bars";
constexpr std::array<int, 5> kNewClipBars{1, 2, 4, 8, 16};
static_assert(int64_t(kNewClipBars.back()) * kTimeSigNumMax * 4 * kTicksPerQuarter <=
              std::numeric_limits<Tick>::max(), "new Session clip length fits every supported meter");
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

int new_clip_bars_index(const App& app) {
  const auto stored = app.setting(kNewClipBarsSetting);
  const auto found = std::find_if(kNewClipBars.begin(), kNewClipBars.end(),
                                  [&stored](int bars) { return std::to_string(bars) == stored; });
  return found == kNewClipBars.end() ? 0 : int(found - kNewClipBars.begin());
}

void set_new_clip_bars(App& app, int index) {
  app.set_setting(kNewClipBarsSetting, std::to_string(kNewClipBars[size_t(index)]));
}

const char* route_name(const Engine::SessionState& state) {
  return state.muted ? "MUTE" : state.active >= 0 ? "CLIP" : "ARR";
}

const char* queued_route_name(const Engine::SessionState& state) {
  if (state.queued == SessionGrid::kScenes + 1) return "ARR";
  if (state.queued == SessionGrid::kScenes) return "MUTE";
  return state.queued >= 0 ? "CLIP" : "";
}

struct NumberedSessionClip {
  const Clip* clip = nullptr;
  int number = 0;
};
using NumberedSessionColumn = std::array<NumberedSessionClip, SessionGrid::kScenes>;

NumberedSessionColumn numbered_session_column(const Project& project, const SessionGrid::Column& col) {
  NumberedSessionColumn rows{};
  int count = 0;
  for (size_t row = 0; row < rows.size(); ++row) {
    if (!col.clips[row] || col.stops[row]) continue;
    const Clip* clip = project.find_clip(col.clips[row]);
    if (!clip || clip->loopLengthTicks() <= 0) continue;
    auto previous = std::find_if(rows.begin(), rows.begin() + row,
                                 [clip](const auto& item) { return item.clip == clip; });
    rows[row] = {clip, previous == rows.begin() + row ? ++count : previous->number};
  }
  return rows;
}

std::string numbered_session_label(const NumberedSessionClip& item) {
  const auto number = std::to_string(item.number);
  return item.clip->name.empty() ? "Clip " + number : number + "  " + item.clip->name;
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
  if (synced_session_ != session_grid_.generation || synced_revision_ != history_.revision()) {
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
  if (fill_edit_) { handle_fill_scenes(); return; }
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
    else if (input.pressed(kA)) message("No track in this column", 2);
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
  } else if (input.pressed(kA)) {
    if (slot->stop) {
      message("Clear the STOP cell with X first", 3);
      return;
    }
    if (slot->clip) { open_session_editor(key); return; }
    if (!edit_session_cell_allowed()) return;
    if (history_.create_session_clip(key, new_session_clip_length()))
      message("Clip created. Press A to edit.", 3);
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
  session_cursor_ = {session_grid_.epoch, session_grid_.scenes[row], session_grid_.columns[col].track};
  invalidate(content_);
}

void App::restore_session_cursor() {
  const bool same_grid = session_cursor_.epoch == session_grid_.epoch;
  int row = same_grid ? session_grid_.row_for_scene(session_cursor_.scene) : -1;
  int col = same_grid ? session_grid_.column_for_track(session_cursor_.track) : -1;
  if (row < 0) {
    const auto first = std::find_if(session_grid_.scenes.begin(), session_grid_.scenes.end(),
                                    [](uint64_t id) { return id != 0; });
    row = first == session_grid_.scenes.end() ? 0 : int(first - session_grid_.scenes.begin());
  }
  if (session_grid_.track_index(project_, col) < 0) {
    col = 0;
    for (int candidate = 0; candidate < SessionGrid::kColumns; ++candidate)
      if (session_grid_.track_index(project_, candidate) >= 0) { col = candidate; break; }
  }
  session_row_ = row;
  session_column_ = col;
  session_cursor_ = {session_grid_.epoch, session_grid_.scenes[row], session_grid_.columns[col].track};
}

Tick App::new_session_clip_length() const {
  return kNewClipBars[size_t(new_clip_bars_index(*this))] * project_.bar_ticks();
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
  if (view_ == View::PianoRoll) {
    roll_->finish_edit();
    close_inspector();
  }
  set_track(session_grid_.track_index(project_, session_column_));
  show(View::PianoRoll);
  session_editor_ = key;
  session_editor_clip_ = slot->clip;
  input_.wait_for_neutral();  // opening/selecting a clip is not an editor note press
  invalidate_all();
}

Engine::SessionCaptureStamp App::editor_session_capture() const {
  if (!session_roll() || !engine_->playing() || synced_session_ != session_grid_.generation ||
      engine_->playing_revision() < session_layout_snapshot_) return {};
  const int col = session_grid_.column_for_track(session_editor_.track);
  const auto stamp = engine_->session_capture(col);
  const Clip* clip = open_clip();
  if (!clip || !stamp.run || stamp.epoch != session_editor_.epoch || stamp.scene != session_editor_.scene ||
      stamp.track != session_editor_.track || stamp.clip != session_editor_clip_ ||
      stamp.length != clip->loopLengthTicks() || stamp.local < 0 || stamp.local >= stamp.length) return {};
  return stamp;
}

std::string App::editor_session_status(const Engine::SessionCaptureStamp& stamp) const {
  if (!session_roll()) return {};
  if (fill_roll()) return "FILL EDIT";
  const int col = session_grid_.column_for_track(session_editor_.track);
  const int row = session_grid_.row_for_scene(session_editor_.scene);
  if (col < 0 || row < 0) return "SESSION / STALE";
  const auto state = engine_->session_state(col);
  if (stamp.run) {
    if (std::any_of(session_note_edits_.begin(), session_note_edits_.end(), [&](const auto& edit) {
          return edit.run == stamp.run && edit.key.epoch == stamp.epoch && edit.key.scene == stamp.scene &&
                 edit.key.track == stamp.track && edit.clip == stamp.clip && edit.revision > stamp.note_revision;
        })) return "PLAYING / NEXT LOOP";
    return state.queued == row ? "PLAYING / QUEUED" : "EDIT / PLAYING";
  }
  if (state.queued == row) return "EDIT / QUEUED";
  if (state.active == row && engine_->playing()) return "EDIT / SILENT";
  return "EDIT / SESSION " + std::to_string(row + 1);
}

std::optional<SnapSession::NoteEdit> App::admit_editor_note(ClipId id, bool locked) {
  const auto refuse = [this](const char* why) -> std::optional<SnapSession::NoteEdit> {
    message(why, 2); return std::nullopt;
  };
  if (!session_roll()) return !session_locked() ? std::optional{SnapSession::NoteEdit{}} : std::nullopt;
  if (id != session_editor_clip_ || !open_clip()) return refuse("The Session clip changed. Open it again.");
  if (fill_roll()) {
    if (locked) return refuse("P-Locks are not available in Fill clips");
    if (!fill_edit_allowed()) return std::nullopt;
    return SnapSession::NoteEdit{};
  }
  if (!session_roll_live()) return SnapSession::NoteEdit{};
  if (!engine_->playing() || song_busy() || sampling_ || recording_ || music_capture_claimed() || arp_.take)
    return refuse("Finish transport or recording before editing notes");
  if (locked) return refuse("Stop playback to edit notes with parameter locks");
  if (synced_session_ != session_grid_.generation || engine_->playing_revision() < session_layout_snapshot_ ||
      Engine::reply_sequence(engine_->session_reply()) < session_request_)
    return refuse("Track layout or launch not yet confirmed. Retry.");
  const auto states = engine_->session_states();
  const int edit_col = session_grid_.column_for_track(session_editor_.track);
  const int edit_row = session_grid_.row_for_scene(session_editor_.scene);
  Engine::SessionCaptureStamp stamp{};
  for (int col = 0; col < SessionGrid::kColumns; ++col) {
    const auto& column = session_grid_.columns[col];
    const auto state = states[col];
    if (state.queued >= 0 && state.queued < SessionGrid::kScenes && column.clips[state.queued] == id)
      return refuse("That clip is queued. Wait or cancel its launch.");
    if (state.active >= 0 && state.active < SessionGrid::kScenes && column.clips[state.active] == id) {
      if (col != edit_col || state.active != edit_row)
        return refuse("This shared clip is playing in another Session cell");
      stamp = editor_session_capture();
      if (!stamp.run) return refuse("Wait for the active clip to settle before editing");
    }
  }
  for (const auto& track : project_.tracks) {
    const int col = session_grid_.column_for_track(track.session_id);
    const bool arrangement = col < 0 || (!states[col].muted && states[col].active < 0) ||
                             states[col].queued == SessionGrid::kScenes + 1;
    if (arrangement && std::any_of(track.arrangement.begin(), track.arrangement.end(),
                                  [id](const Placement& pl) { return pl.clip_id == id; }))
      return refuse("This shared clip can play in Arrangement. Stop or use an independent copy.");
  }
  return stamp.run ? SnapSession::NoteEdit{session_editor_, id, stamp.run, 0} : SnapSession::NoteEdit{};
}

void App::mark_editor_note(const SnapSession::NoteEdit& edit) {
  if (!edit.run) return;  // only the exact active loop needs an audio-side cutover
  const int col = session_grid_.column_for_track(edit.key.track);
  if (col >= 0) {
    session_note_edits_[col] = edit;
    session_note_edits_[col].revision = history_.revision();
  }
}

uint32_t App::add_editor_note(ClipId id, Note note) {
  const auto edit = admit_editor_note(id, bool(note.num_locks));
  if (!edit) return 0;
  const auto added = history_.add_note(id, note);
  if (added) mark_editor_note(*edit);
  return added;
}

bool App::change_editor_note(ClipId id, const Note& note) {
  const Clip* clip = project_.find_clip(id);
  const Note* old = clip ? clip->find(note.id) : nullptr;
  if (!old) return false;
  const auto edit = admit_editor_note(id, old->num_locks || note.num_locks);
  if (!edit || !history_.change_note(id, note)) return false;
  mark_editor_note(*edit);
  return true;
}

bool App::remove_editor_note(ClipId id, uint32_t note_id) {
  const Clip* clip = project_.find_clip(id);
  const Note* note = clip ? clip->find(note_id) : nullptr;
  if (!note) return false;
  const auto edit = admit_editor_note(id, bool(note->num_locks));
  if (!edit || !history_.remove_note(id, note_id)) return false;
  mark_editor_note(*edit);
  return true;
}

void App::undo_editor_notes(bool redo) {
  if (!history_.clip_notes_pending(session_editor_clip_, redo)) {
    message("Only this clip's note edits can be undone during playback", 3);
    return;
  }
  const auto edit = admit_editor_note(session_editor_clip_, false);
  if (edit && (redo ? history_.redo() : history_.undo())) {
    mark_editor_note(*edit);
    message(redo ? "Redone" : "Undone");
  }
}

bool App::create_clip_in_session_roll() {
  if (!session_roll() || fill_roll() || !edit_session_cell_allowed()) return false;
  const auto slot = session_grid_.slot(session_editor_);
  if (!slot || slot->clip || slot->stop || session_editor_clip_) return false;
  session_editor_clip_ = history_.create_session_clip(session_editor_, new_session_clip_length());
  return session_editor_clip_ != 0;
}

void App::play_session_editor(bool immediate) {
  if (fill_roll() || !open_clip() || !focus_session_slot(session_editor_)) return;
  roll_->finish_edit();
  close_inspector();
  send_session(Engine::SessionAction::LaunchSlot, immediate, !immediate);
}

void App::open_session_reference_menu(SessionSlotKey key) {
  std::vector<InspectorField> choices;
  const auto add = [&](ClipId id, std::string label, std::string origin) {
    choices.push_back({std::move(label), [origin = std::move(origin)] { return origin; }, nullptr, [this, key, id] {
      if (!edit_session_cell_allowed() || !focus_session_slot(key)) return;
      if (!history_.set_session_slot(key, {id, false})) {
        message("Clip unavailable or ambiguous", 3);
        return;
      }
      close_inspector();
      invalidate(content_);
    }});
  };
  NumberedSessionColumn local{};
  const int col = session_grid_.column_for_track(key.track);
  if (key.epoch == session_grid_.epoch && session_grid_.track_index(project_, col) >= 0)
    local = numbered_session_column(project_, session_grid_.columns[size_t(col)]);
  int last = 0;
  for (const auto& item : local) {
    if (item.number > last) {
      last = item.number;
      add(item.clip->id, numbered_session_label(item), "This track");
    }
  }
  int library = 0;
  for (const Clip& clip : project_.clips) {
    if (!clip.id || session_grid_.uses_fill_clip(clip.id) || clip.loopLengthTicks() <= 0 ||
        std::any_of(local.begin(), local.end(), [&clip](const auto& item) { return item.clip == &clip; }))
      continue;
    // Library entries do not yet have a Clip number on this track. Give them an
    // explicitly different list label, not the project's opaque allocation ID.
    std::string label = "Library " + std::to_string(++library);
    if (!clip.name.empty()) label += "  " + clip.name;
    const std::string origin = clip.track >= 0 && clip.track < int(project_.tracks.size())
        ? "Track " + std::to_string(clip.track + 1) : "Project";
    add(clip.id, std::move(label), origin);
  }
  if (choices.empty()) {
    message("No clips yet. Press A on an empty cell", 3);
    return;
  }
  open_inspector("Reference clip", std::move(choices), "Clip numbers are per track. Edits affect all references.");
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

bool App::can_duplicate_live_session_clip() {
  if (song_busy() || sampling_ || music_capture_claimed() || recording_ || arp_.take) {
    message("Finish Song or recording before making a variant", 3);
    return false;
  }
  const auto states = engine_->session_states();
  if (synced_session_ != session_grid_.generation || engine_->playing_revision() < session_layout_snapshot_ ||
      Engine::reply_sequence(engine_->session_reply()) < session_request_ ||
      std::any_of(states.begin(), states.end(), [](const auto& state) { return state.queued >= 0; })) {
    message("Wait for queued launches before making a variant", 3);
    return false;
  }
  return true;
}

void App::choose_session_variant(SessionSlotKey source) {
  const auto value = session_grid_.slot(source);
  const int col = session_grid_.column_for_track(source.track);
  if (!value || !value->clip || value->stop || session_grid_.track_index(project_, col) < 0 ||
      !can_duplicate_live_session_clip()) return;
  std::vector<InspectorField> choices;
  const auto revision = history_.revision();
  for (int row = 0; row < SessionGrid::kScenes; ++row) {
    const auto destination = session_grid_.slot_key(row, col);
    const auto vacant = session_grid_.slot(destination);
    if (!vacant || vacant->clip || vacant->stop) continue;
    choices.push_back({"Scene " + std::to_string(row + 1), [] { return std::string("Empty"); }, nullptr,
      [this, revision, source, destination, source_id = value->clip] {
        if (!can_duplicate_live_session_clip()) return;
        const auto current = session_grid_.slot(source);
        const Clip* original = current && !current->stop && current->clip == source_id
            ? project_.find_clip(source_id) : nullptr;
        if (revision != history_.revision() || !original || !focus_session_slot(destination) ||
            !history_.write_session_clip(destination, {}, *original)) {
          message("The source or destination changed. Choose the slot again.", 3);
          return;
        }
        close_inspector();
        message("Independent copy created. L1 launches it.", 3);
      }});
  }
  if (choices.empty()) { message("No empty cell on this track", 3); return; }
  open_inspector("Duplicate to empty slot", std::move(choices), "The original keeps playing. The copy has its own notes.");
  session_route_panel_ = true;
}

void App::collect_scene_menu() {
  if (engine_->session_take().status.load() != SessionTake::Idle) {
    message("Finish and review or discard the take first", 3); return;
  }
  if (!engine_->playing() || !engine_->session_mode() || !can_duplicate_live_session_clip()) return;
  struct ScenePick {
    uint64_t epoch, generation, revision, request, stop;
    std::array<SessionSlot, SessionGrid::kColumns> cells{};
    std::array<uint64_t, SessionGrid::kColumns> runs{};
    std::array<int, SessionGrid::kColumns> rows{};
    std::vector<int> free;
    int index = 0;
    bool linked = false, leave_empty = false;
  };
  auto pick = std::make_shared<ScenePick>();
  pick->epoch = session_grid_.epoch;
  pick->generation = session_grid_.generation;
  pick->revision = history_.revision();
  pick->request = session_request_;
  pick->stop = engine_->stop_generation();
  // The single packed route word is authoritative. Stamps only corroborate
  // ownership and note adoption; they are never used to assemble a row.
  auto validate = [this, pick](bool first) {
    if (!engine_->playing() || !engine_->session_mode() || engine_->stop_generation() != pick->stop ||
        session_grid_.epoch != pick->epoch || session_grid_.generation != pick->generation ||
        history_.revision() != pick->revision || synced_revision_ != pick->revision ||
        engine_->playing_revision() != snapshot_counter_ || session_request_ != pick->request ||
        engine_->fill_status().mask || !can_duplicate_live_session_clip()) {
      message("Wait for Session, Fill or edits to settle", 3); return false;
    }
    const auto states = engine_->session_states();
    bool any = false;
    for (int col = 0; col < SessionGrid::kColumns; ++col) {
      const int track = session_grid_.track_index(project_, col);
      if (track < 0) continue;
      const auto state = states[col];
      if (state.queued >= 0) return false;
      const int source = state.muted ? -2 : state.active;
      SessionSlot cell{0, true};  // unclaimed silence is explicit unless user chooses Continue
      uint64_t run = 0;
      if (state.active >= 0) {
        const auto key = session_grid_.slot_key(state.active, col);
        const auto slot = session_grid_.slot(key);
        const auto stamp = engine_->session_capture(col);
        if (!slot || !slot->clip || slot->stop || !stamp.run || stamp.epoch != key.epoch ||
            stamp.track != key.track || stamp.scene != key.scene || stamp.clip != slot->clip ||
            std::any_of(session_note_edits_.begin(), session_note_edits_.end(), [&](const auto& edit) {
              return edit.run == stamp.run && edit.clip == stamp.clip && edit.key.track == key.track &&
                     edit.revision > stamp.note_revision;
            })) {
          message("Wait for note edits or unmute the active track", 3); return false;
        }
        any = true;
        cell = *slot;
        run = stamp.run;
      }
      if (first) {
        pick->rows[col] = source;
        pick->cells[col] = cell;
        pick->runs[col] = run;
      } else if (pick->rows[col] != source || !(pick->cells[col] == cell) || pick->runs[col] != run) {
        message("Playback changed; collect again", 3); return false;
      }
    }
    // Never silently omit an Arrangement-owned part, including tracks beyond column eight.
    for (const auto& track : project_.tracks) {
      const int col = session_grid_.column_for_track(track.session_id);
      if (col >= 0 && (states[col].active >= 0 || states[col].muted)) continue;
      if (!track.arrangement.empty()) {
        message("Arrangement backing: STOP or launch that track first", 4); return false;
      }
    }
    if (!any) { message("Launch a Session clip first", 3); return false; }
    return true;
  };
  if (!validate(true)) return;
  const auto layout = session_grid_.file_layout(project_);
  for (int row = 0; row < SessionGrid::kScenes; ++row) {
    if (std::none_of(layout.tracks.begin(), layout.tracks.end(), [row](const auto& t) {
          return t[row].clip || t[row].stop;
        }) && std::none_of(session_grid_.song.begin(), session_grid_.song.end(), [&](const auto& part) {
          return part.scene == session_grid_.scenes[row];
        })) pick->free.push_back(row);
  }
  if (pick->free.empty()) { message("No free Scene. Clear an unused row first", 4); return; }
  std::string summary;
  for (int col = 0; col < SessionGrid::kColumns; ++col)
    if (pick->cells[col].clip) summary += "T" + std::to_string(col+1) + ":" + std::to_string(pick->rows[col]+1) + " ";
  std::vector<InspectorField> fields;
  fields.push_back({"Free row", [pick] { return std::to_string(pick->free[pick->index]+1) + " / empty"; },
      [pick](int d, bool) { pick->index = std::clamp(pick->index+d, 0, int(pick->free.size())-1); }});
  fields.push_back({"Source rows", [summary] { return summary; }, nullptr});
  fields.push_back({"Clips", [pick] { return std::string(pick->linked ? "Linked edits" : "Independent"); },
      [pick](int, bool) { pick->linked = !pick->linked; }});
  fields.push_back({"Silent columns", [pick] { return std::string(pick->leave_empty ? "Empty: continue" : "STOP"); },
      [pick](int, bool) { pick->leave_empty = !pick->leave_empty; }});
  fields.push_back({"Save Scene", [pick] { return "Row " + std::to_string(pick->free[pick->index]+1); }, nullptr,
      [this, pick, validate] {
        if (!validate(false)) return;
        auto cells = pick->cells;
        if (pick->leave_empty) for (auto& cell : cells) if (cell.stop) cell = {};
        const int row = pick->free[pick->index];
        if (!history_.collect_scene(row, cells, pick->linked, pick->epoch, pick->generation, pick->revision)) {
          message("Scene changed or full; collect again", 3); return;
        }
        close_inspector();
        message("Added Scene " + std::to_string(row+1) + " / playback unchanged", 3);
      }});
  open_inspector("Collect playing Scene", std::move(fields), "Relaunch starts at zero. No mixer, Fill or FX changes.");
  session_route_panel_ = true;
}

void App::open_session_cell_menu() {
  const auto key = session_grid_.slot_key(session_row_, session_column_);
  const auto slot = session_grid_.slot(key);
  const InspectorField song_item{"Song", [] { return std::string("Scene chain"); }, nullptr, [this] { open_song(); }};
  const InspectorField quantization{
      "Launch quantization", [this] { return std::string(launch_quantization_text(*this)); },
      [this](int step, bool) { set_launch_quantization(*this, std::clamp(launch_quantization_index(*this) + step, 0, 2)); },
      [this] { set_launch_quantization(*this, (launch_quantization_index(*this) + 1) % int(kLaunchQuantizations.size())); }};
  const InspectorField clip_length{
      "New clip length", [this] {
        const int bars = kNewClipBars[size_t(new_clip_bars_index(*this))];
        return std::to_string(bars) + (bars == 1 ? " bar" : " bars");
      },
      [this](int step, bool) {
        set_new_clip_bars(*this, std::clamp(new_clip_bars_index(*this) + step, 0, int(kNewClipBars.size()) - 1));
      },
      [this] { set_new_clip_bars(*this, (new_clip_bars_index(*this) + 1) % int(kNewClipBars.size())); }};
  const InspectorField defaults{"Launch & defaults", [this, clip_length] {
      return std::string(launch_quantization_text(*this)) + " / " + clip_length.value();
    }, nullptr, [this, quantization, clip_length] {
      open_inspector("Launch & defaults", {quantization, clip_length},
                     "Clip length and launch grid are independent.");
      session_route_panel_ = true;  // neither preference writes Session cells
      set_inspector_back([this] {
        open_session_cell_menu();
        for (int i = 0; i < int(inspector_fields_.size()); ++i)
          if (inspector_fields_[size_t(i)].label == "Launch & defaults") { select_inspector_row(i); break; }
      });
    }};
  const InspectorField project_item{"Main menu", [] { return std::string("Project / settings"); }, nullptr,
                                     [this] { open_main_menu(); }};
  auto organize = [](std::vector<InspectorField>& fields) {
    for (auto& f : fields) {
      const auto& n = f.label;
      if (n == "Edit track sound" || n == "Return track to Arrangement" || n == "Mute track (STOP)")
        f.menu_group = "Track";
      else if (n == "Export" || n == "Main menu") f.menu_group = "Project";
      else if (n == "Song" || n == "Collect Scene" || n == "Edit Fill Scenes" || n == "Record Arrangement")
        f.menu_group = "Scenes";
      else f.menu_group = "Cell";  // includes performance shortcut on the selected cell
    }
  };
  const InspectorField fill_item{"Edit Fill Scenes", [] { return std::string("8 x 3"); }, nullptr,
                                  [this] { open_fill_scenes(); }};
  if (song_busy() || !slot) {
    std::vector<InspectorField> items{defaults, song_item, take_field(), project_item};
    if (!engine_->playing() && !session_locked() && !song_busy()) items.push_back(fill_item);
    open_inspector("Session", std::move(items), "The launch grid and new clip length are independent.");
    session_route_panel_ = true;
    return;
  }
  const auto back_to_arrangement = [this, key] {
    if (focus_session_slot(key) && send_session(Engine::SessionAction::ReturnTrack))
      close_inspector();  // keep this view and the current transport position
  };
  std::vector<InspectorField> items;
  const auto add_keyboard = [&] {
    const int track = session_grid_.track_index(project_, session_column_);
    if (track >= 0 && has_sound_preset(project_.tracks[size_t(track)])) {
      items.push_back({"Edit track sound", [track] { return "T" + std::to_string(track + 1); }, nullptr,
                       [this, key] {
        if (!focus_session_slot(key)) { message("Track no longer available"); return; }
        set_track(session_grid_.track_index(project_, session_column_));
        show(View::Instrument);
        input_.wait_for_neutral();
      }});
    }
    items.push_back({"Performance keyboard", [] { return std::string("8 pads"); }, nullptr,
                     [this, key] { open_performance(key); }});
  };
  const bool playing = engine_->playing();
  if (playing || session_locked()) {
    if (slot->clip && !slot->stop) {
      items.push_back({"Edit clip", [] { return std::string("Piano Roll"); }, nullptr,
                       [this, key] { open_session_editor(key); }});
      items.push_back({"Duplicate to empty slot", [] { return std::string("Independent"); }, nullptr,
                       [this, key] { choose_session_variant(key); }});
    }
    if (items.empty()) items.push_back(defaults);
    items.push_back({"Return track to Arrangement", [] { return std::string(); }, nullptr, back_to_arrangement});
    items.push_back({"Mute track (STOP)", [] { return std::string(); }, nullptr, [this, key] {
      if (focus_session_slot(key) && send_session(Engine::SessionAction::StopTrack)) close_inspector();
    }});
    add_session_output_fields(items, key);
    items.push_back(take_field());
    if (slot->clip && !slot->stop) items.push_back(defaults);
    items.push_back(project_item);
    items.push_back(song_item);
    if (playing && engine_->session_mode())
      items.push_back({"Collect Scene", [] { return std::string("Playing cells"); }, nullptr,
                       [this] { collect_scene_menu(); }});
    add_keyboard();  // X, Up, A still wraps directly to the pads.
    organize(items);
    open_inspector("Track " + std::to_string(session_column_ + 1) + " routing", std::move(items),
                   "Clips/scenes use the grid. Track STOP/return: next bar.");
    session_route_panel_ = true;
    return;
  }
  if (slot->clip) {
    items.push_back({"Edit clip", [] { return std::string("Piano Roll"); }, nullptr,
                     [this, key] { if (edit_session_cell_allowed()) open_session_editor(key); }});
    items.push_back({"Copy clip", [] { return std::string("Clipboard"); }, nullptr, [this, key] {
      if (!focus_session_slot(key)) return;
      copy_clip(selected_clip_target(), true);
      close_inspector();
    }});
    items.push_back({"Duplicate", [] { return std::string("Next empty scene"); }, nullptr,
                     [this, key] { duplicate_session_clip(key, false); }});
    items.push_back({"Make independent", [] { return std::string("This cell"); }, nullptr,
                     [this, key] { duplicate_session_clip(key, true); }});
    add_bounce_field(items, slot->clip, session_grid_.track_index(project_, session_column_), key);
  } else {
    items.push_back({slot->stop ? "Replace STOP with clip" : "New clip", clip_length.value, nullptr, [this, key] {
      if (!edit_session_cell_allowed()) return;
      if (history_.create_session_clip(key, new_session_clip_length())) open_session_editor(key);
      else message("Could not create the Session clip", 3);
    }});
  }
  if (slot->clip) {
    items.push_back({"Remove reference", [] { return std::string("Keep clip"); }, nullptr, [this, key] {
      if (edit_session_cell_allowed() && history_.set_session_slot(key, {})) close_inspector();
    }});
  }
  items.push_back({"Reference existing clip", [] { return std::string("Shared"); }, nullptr,
                   [this, key] { if (edit_session_cell_allowed()) open_session_reference_menu(key); }});
  items.push_back({slot->stop ? "Clear STOP cell" : "Set STOP cell", [] { return std::string("On scene launch"); }, nullptr,
                   [this, key, stop = slot->stop] {
                     if (edit_session_cell_allowed() && history_.set_session_slot(key, {0, !stop})) close_inspector();
                   }});
  if (arp_.key.epoch && (arp_.listening || arp_.take))
    items.push_back({"Return to ARP clip", [this] { return arp_take_text(); }, nullptr,
                     [this] { return_to_arp_clip(); }});
  add_session_output_fields(items, key);
  items.push_back(take_field());
  items.insert(items.begin() + std::min<size_t>(items.size(), slot->clip ? 3 : 1), defaults);
  items.push_back(project_item);
  items.push_back(song_item);
  items.push_back(fill_item);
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
  organize(items);
  open_inspector("Session cell", std::move(items));
}

void App::update_session_notice() {
  update_take_notice();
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
  if (fill_edit_) { pointer_fill_scenes(g); return; }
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
        if (g.button == 2) open_session_cell_menu();
        else if (g.taps >= 2) {
          const auto key = session_grid_.slot_key(row, col);
          const auto slot = session_grid_.slot(key);
          if (slot && slot->clip && !slot->stop) open_session_editor(key);
          else if (slot && !slot->stop && edit_session_cell_allowed() &&
                   history_.create_session_clip(key, new_session_clip_length()))
            open_session_editor(key);
        }
        return;
      }
}

void App::draw_session(Canvas& c) {
  const auto& th = theme_;
  c.fill(content_, th.background);
  const auto& title = Font::get(FontFace::CondensedBold, u(15));
  const auto& body = Font::get(FontFace::CondensedSemiBold, u(11));
  const auto& cell_font = Font::get(FontFace::CondensedBold, u(11));
  const auto& status_font = Font::get(FontFace::CondensedSemiBold, u(9));
  const int x = content_.x + int(u(8));
  const int y = content_.y;
  const bool control = performance_open() && performance_.control;
  c.text(title, x, y + int(u(17)), control ? "PERFORMANCE / CONTROL" : "SESSION", th.text);
  c.text(body, x, y + int(u(30)), control ? "DPAD: SELECT   A: TARGET   X: STICKS   B: PADS"
                                           : "A: NEW / EDIT CLIP   X: CELL MENU",
         th.text_secondary);
  const auto song = engine_->song_state();
  const std::string mode = engine_->session_take().status.load() != SessionTake::Idle ?
      "TAKE: " + take_field().value() : song.active ? (song.entry >= 0 ? "SONG: SECTION " + std::to_string(song.entry + 1) : "SONG: STARTING")
                                       : engine_->playing() ? "PLAYING" : "STOPPED";
  const float mw = body.measure(mode.c_str()) + u(14);
  const Rect mp{content_.right() - int(u(8)) - int(mw), y + int(u(2)), int(mw), int(u(15))};
  c.fill_rounded(mp, mp.h * 0.5f, engine_->playing() ? th.primary_container : th.surface_high);
  c.text(body, mp.x + u(7), body.baseline_in(mp.y, mp.h), mode.c_str(),
         engine_->playing() ? th.on_primary_container : th.text_secondary);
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
  const int inset = int(u(5));
  const int focus_outer = std::max(2, int(u(2)));
  const int focus_thickness = focus_outer + std::max(1, int(u(1)));
  for (int col = 0; col < SessionGrid::kColumns; ++col) {
    const Rect heading = session_cell(0, col);
    const int track = session_grid_.track_index(project_, col);
    const auto state = states[col];
    const auto& column = session_grid_.columns[col];
    const auto clips = track >= 0 ? numbered_session_column(project_, column) : NumberedSessionColumn{};
    const int track_palette = track >= 0 ? int(project_.tracks[size_t(track)].colour) : 0;
    const Color tcol = track >= 0 ? track_colour(track) : th.text_secondary;
    std::string name = std::to_string(col + 1);
    int tx = heading.x + inset;
    if (track >= 0) {
      name += " " + project_.tracks[track].name;
      const float rdot = u(3.2f);
      c.fill_circle(float(tx) + rdot, float(y + int(u(44))), rdot, tcol);
      tx += int(rdot * 2) + int(u(4));
    }
    name = fitted(name, body, heading.right() - tx - inset);
    c.text(body, tx, y + int(u(48)), name.c_str(), col == session_column_ ? th.primary : th.text);
    if (track >= 0) {
      std::string route = route_name(state);
      if (state.queued >= 0) route += std::string(">") + queued_route_name(state);
      route = fitted(route, status_font, heading.w - 2 * inset);
      c.text(status_font, heading.x + inset, y + int(u(60)), route.c_str(),
             state.queued >= 0 ? th.warning : state.muted ? th.text_secondary : th.text_secondary);
    }
    if (col == session_column_)
      c.fill_rounded(Rect{heading.x + int(u(4)), heading.y - focus_outer - int(u(2)), heading.w - int(u(8)), focus_outer + 1},
                     focus_outer * 0.5f, th.primary);

    for (int row = 0; row < SessionGrid::kScenes; ++row) {
      const Rect raw_cell = session_cell(row, col);
      if (raw_cell.empty()) continue;
      if (!col) {
        const auto label = std::to_string(row + 1);
        const int tag_h = std::min(raw_cell.h, int(u(18)));
        const Rect tag{x, raw_cell.y + (raw_cell.h - tag_h) / 2, int(u(22)), tag_h};
        c.fill_rounded(tag, tag.h * 0.5f, row == session_row_ ? th.primary : th.surface_high);
        c.text(body, tag.x + (tag.w - body.measure(label.c_str())) / 2,
               body.baseline_in(tag.y, tag.h), label.c_str(),
               row == session_row_ ? th.on_primary : th.text_secondary);
      }
      if (raw_cell.intersect(c.clip()).empty()) continue;
      const Rect cell = raw_cell.inset(std::max(1, int(u(1.5f))));
      const bool focus = row == session_row_ && col == session_column_;
      const bool target = control && session_grid_.scenes[row] == performance_.focus.scene &&
                          session_grid_.columns[col].track == performance_.focus.track;
      const bool active = state.active == row;
      const bool queued = state.queued == row;
      const auto& item = clips[size_t(row)];
      const bool stop = column.stops[row], missing = column.clips[row] && !item.clip;
      // M3 Expressive shape morphing: idle=6u, queued=9u dashed, playing=12u solid accent border!
      const float rad = active ? std::min(u(12), cell.h * 0.42f)
                        : queued ? std::min(u(9), cell.h * 0.34f)
                                 : std::min(u(6), cell.h * 0.25f);
      const Color fill = item.clip ? (active ? th.surface_low.mix(tcol, 72) : th.track_fill(track_palette))
                         : track < 0 ? th.surface_low
                         : stop ? th.error_container.with_alpha(150) : th.surface_high;
      const Color ink = item.clip ? th.track_ink(track_palette)
                        : missing ? th.warning : stop ? th.error : th.text_secondary;
      c.fill_rounded(cell, rad, fill);
      if (active && item.clip) {
        c.stroke_rounded(cell, rad, std::max(2, int(u(2))), tcol);
      } else if (queued) {
        c.stroke_rounded_dashed(cell, rad, std::max(2, int(u(2))), item.clip ? tcol : th.warning, int(u(6)), int(u(5)));
      }
      const bool stop_queued = active && state.queued == SessionGrid::kScenes;
      const bool return_queued = active && state.queued == SessionGrid::kScenes + 1;
      const char* sub = queued ? (active ? "PLAY / QUEUE" : "QUEUED")
                              : stop_queued ? "STOP NEXT" : return_queued ? "ARR NEXT" :
                        active ? (target ? "PLAY / TARGET" : "PLAYING") : target ? "TARGET" : "";
      const Rect text_box = cell.inset(focus_thickness).inset(std::max(2, int(u(2))));
      if (!text_box.empty()) {
        const Rect saved_clip = c.clip();
        c.set_clip(text_box.intersect(saved_clip));
        const bool second_line = *sub && cell.h >= int(u(22));
        const char* mark = queued ? "Q" : stop_queued ? "S" : return_queued ? "A" :
                           active ? ">" : target ? "T" : "";
        const int mark_width = *sub && !second_line ? int(status_font.measure(mark) + u(2)) : 0;
        const int label_width = text_box.w - mark_width;
        auto label = item.clip ? numbered_session_label(item) : missing ? "Missing" : stop ? "STOP" : "--";
        if (item.clip && item.clip->name.empty() && cell_font.measure(label.c_str()) > label_width)
          label = std::to_string(item.number);
        label = fitted(std::move(label), cell_font, label_width);
        const int primary_height = second_line ? text_box.h / 2 : text_box.h;
        c.text(cell_font, text_box.x, cell_font.baseline_in(text_box.y, primary_height), label.c_str(), ink);
        if (second_line) {
          const auto status = fitted(sub, status_font, text_box.w);
          c.text(status_font, text_box.x,
                 status_font.baseline_in(text_box.y + primary_height, text_box.h - primary_height),
                 status.c_str(), active ? tcol : ink);
        } else if (mark_width) {
          c.text(status_font, text_box.x + label_width, status_font.baseline_in(text_box.y, text_box.h),
                 mark, ink);
        }
        c.set_clip(saved_clip);
      }
      if (focus) {
        c.stroke_rounded(cell, rad, focus_outer, th.text);
      }
    }
  }
}

}  // namespace twill
