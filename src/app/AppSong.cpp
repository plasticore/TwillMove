// Song is a list editor inside Session. The audio callback advances the chain; this screen
// never launches a scene from a frame timer and never owns a second copy of Clip data.
#include "app/App.h"

#include <algorithm>
#include <utility>

#include "model/SongExport.h"
#include "model/SongPlan.h"

namespace twill {
namespace {
std::string none() { return {}; }
std::string scene_label(int row) {
  return row >= 0 ? "Scene " + std::to_string(row + 1) : "Missing scene";
}
}  // namespace

bool App::song_busy() const {
  return engine_ && (engine_->song_state().active ||
         Engine::reply_sequence(engine_->session_reply()) < song_start_request_);
}

bool App::song_editable() {
  if (song_open_ && !song_busy() && !engine_->playing() &&
      Engine::reply_sequence(engine_->session_reply()) >= session_request_) return true;
  message("Stop playback before editing Song", 3);
  return false;
}

bool App::song_selection_current(uint64_t revision, uint64_t epoch) {
  if (!song_editable()) return false;
  // The index identifies an entry only within this revision (the same Scene may occur twice).
  if (revision == history_.revision() && epoch == session_grid_.epoch) return true;
  close_inspector();
  message("Song changed; select the section again", 3);
  return false;
}

bool App::commit_song_sections(const std::vector<SongSection>& sections, int selection) {
  if (!song_editable()) return false;
  if (!history_.set_song(session_grid_.epoch, sections)) {
    message("Section not changed; check its Scene, repeats and name", 3);
    return false;
  }
  song_cursor_ = std::clamp(selection, 0, std::max(0, int(sections.size()) - 1));
  invalidate_all();
  return true;
}

void App::open_song() {
  close_inspector();
  session_launch_press_ = {};
  song_open_ = true;
  history_.end_gesture();
  input_.wait_for_neutral();
  invalidate_all();
}

void App::refresh_song_view() {
  const auto bar = project_.bar_ticks();
  if (song_view_revision_ != history_.revision() || song_view_generation_ != session_grid_.generation ||
      song_view_epoch_ != session_grid_.epoch || song_view_bar_ != bar) {
    song_view_revision_ = history_.revision();
    song_view_generation_ = session_grid_.generation;
    song_view_epoch_ = session_grid_.epoch;
    song_view_bar_ = bar;
    SongPlan plan{};
    song_plan_error_.clear();
    song_entry_bars_.clear();
    song_total_bars_ = 0;
    if (!session_grid_.song.empty() && plan_song(project_, session_grid_, plan, song_plan_error_)) {
      for (int i = 0; i < plan.count; ++i) song_entry_bars_.push_back(plan.entries[size_t(i)].duration / plan.bar_ticks);
      song_total_bars_ = plan.total_ticks / plan.bar_ticks;
    }
  }
  const int n = int(session_grid_.song.size());
  song_cursor_ = std::clamp(song_cursor_, 0, std::max(0, n - 1));
  const int visible = std::max(1, song_list_rect().h / song_row_height());
  song_scroll_ = std::clamp(song_scroll_, std::max(0, song_cursor_ - visible + 1),
                            std::min(song_cursor_, std::max(0, n - visible)));
}

void App::change_song_repeats(int delta) {
  if (!song_editable() || session_grid_.song.empty()) return;
  auto sections = session_grid_.song;
  auto& section = sections[size_t(song_cursor_)];
  const int repeats = std::clamp(section.repeats + delta, 1, kMaxSongRepeats);
  if (repeats == section.repeats) return;
  section.repeats = repeats;
  commit_song_sections(sections, song_cursor_);
}

void App::choose_song_scene(bool replace) {
  if (!song_editable()) return;
  if (!replace && int(session_grid_.song.size()) >= kMaxSongSections) {
    message("Song is full: remove a section first", 3);
    return;
  }
  if (replace && session_grid_.song.empty()) return;
  const int at = replace ? song_cursor_ : std::min(song_cursor_ + 1, int(session_grid_.song.size()));
  const auto epoch = session_grid_.epoch, revision = history_.revision();
  std::vector<InspectorField> choices;
  for (int row = 0; row < SessionGrid::kScenes; ++row) {
    const auto scene = session_grid_.scenes[size_t(row)];
    int clips = 0, stops = 0;
    for (const auto& column : session_grid_.columns) {
      clips += column.track != 0 && column.clips[size_t(row)] != 0;
      stops += column.track != 0 && column.stops[size_t(row)];
    }
    std::string summary = clips ? std::to_string(clips) + (clips == 1 ? " clip" : " clips") : "No clips";
    if (stops) summary += " / " + std::to_string(stops) + " STOP";
    choices.push_back({scene_label(row), [summary] { return summary; }, nullptr, [this, at, replace, epoch, revision, scene] {
      if (!song_selection_current(revision, epoch)) return;
      auto sections = session_grid_.song;
      if (replace) sections[size_t(at)].scene = scene;
      else sections.insert(sections.begin() + at, {scene, 1, {}});
      if (commit_song_sections(sections, at)) close_inspector();
    }});
  }
  open_inspector(replace ? "Replace scene" : "Insert scene", std::move(choices));
  const int current = replace ? session_grid_.row_for_scene(session_grid_.song[size_t(at)].scene) : session_row_;
  select_inspector_row(std::max(0, current));
}

void App::rename_song_entry() {
  if (!song_editable() || session_grid_.song.empty()) return;
  close_inspector();
  song_name_entry_ = song_cursor_;
  song_name_epoch_ = session_grid_.epoch;
  song_name_revision_ = history_.revision();
  name_edit_ = true;
  name_sound_ = false;
  name_track_ = -1;
  name_draft_ = session_grid_.song[size_t(song_cursor_)].caption;
  name_cursor_ = std::min(int(name_draft_.size()), kMaxSongCaptionBytes - 1);
  input_.wait_for_neutral();
  invalidate_all();
}

void App::open_song_entry() {
  if (!song_editable()) return;
  if (session_grid_.song.empty()) { choose_song_scene(false); return; }
  const auto rev = history_.revision(), epoch = session_grid_.epoch;
  const int at = song_cursor_;
  const auto move = [this, at, rev, epoch](int d) {
    if (!song_selection_current(rev, epoch)) return;
    auto sections = session_grid_.song;
    if (at + d < 0 || at + d >= int(sections.size())) return;
    std::swap(sections[size_t(at)], sections[size_t(at + d)]);
    if (commit_song_sections(sections, at + d)) close_inspector();
  };
  std::vector<InspectorField> items{
      {"Rename section", none, nullptr, [this, rev, epoch] { if (song_selection_current(rev, epoch)) rename_song_entry(); }},
      {"Choose another scene", none, nullptr, [this, rev, epoch] { if (song_selection_current(rev, epoch)) choose_song_scene(true); }},
  };
  if (at > 0) items.push_back({"Move earlier", none, nullptr, [move] { move(-1); }});
  if (at + 1 < int(session_grid_.song.size())) items.push_back({"Move later", none, nullptr, [move] { move(1); }});
  items.push_back({"Remove section", [] { return std::string("Keep scene"); }, nullptr, [this, at, rev, epoch] {
    if (!song_selection_current(rev, epoch)) return;
    auto sections = session_grid_.song;
    sections.erase(sections.begin() + at);
    if (commit_song_sections(sections, at)) close_inspector();
  }});
  open_inspector("Section " + std::to_string(at + 1), std::move(items));
}

void App::toggle_song_transport() {
  if (song_busy()) {
    engine_->stop_song();  // scoped cancellation, including a Start still awaiting the audio callback
    invalidate_all();
    return;
  }
  if (engine_->playing() || Engine::reply_sequence(engine_->session_reply()) < session_request_) {
    show_notice("Song not started", "Stop the current transport first. Song starts from the beginning, not on top of a running transport.");
    return;
  }
  if (pick_.track >= 0) { message("Wait for the pending instrument change before starting Song", 4); return; }
  refresh_song_view();
  if (session_grid_.song.empty()) { message("Add a scene to Song first", 3); return; }
  if (!song_plan_error_.empty()) { show_notice("Song not started", song_plan_error_); return; }
  sync_engine();
  if (synced_revision_ != history_.revision() || synced_session_ != session_grid_.generation ||
      synced_transport_ != transport_changes_ || synced_loads_ != loads_done_) {
    message("Waiting for the audio snapshot", 2);
    return;
  }
  if (send_session_at({session_grid_.epoch, 0, 0}, Engine::SessionAction::StartSong))
    song_start_request_ = session_request_;
  invalidate_all();
}

void App::preview_song_append() {
  if (!song_editable()) return;
  close_inspector();
  SongExportPreview preview;
  std::string error;
  static_assert(Engine::kSampleRate == 48000 && Engine::kSubBlock <= 12, "Recheck Song Kit tail bounds");
  const auto sample_frames = [this](const std::string& path) {
    const auto it = samples_.find(sample_key(path));
    return it == samples_.end() || !it->second ? 0 : it->second->frames;
  };
  if (!preview_song_export(project_, session_grid_, history_, preview, error, sample_frames)) {
    show_notice("Cannot append Song", std::move(error));
    return;
  }
  // Bars displayed one-based; preview/end remains exclusive in the model.
  const auto start_bar = int64_t(preview.start) / preview.bar_ticks + 1;
  const auto count = (int64_t(preview.end) - preview.start) / preview.bar_ticks;
  const std::string range = std::to_string(start_bar) + " to " + std::to_string(start_bar + count - 1);
  open_inspector("Append to Arrange", {
    {"Target bars: " + range, none, nullptr, nullptr, true},
    {"Length: " + std::to_string(count) + (count == 1 ? " bar" : " bars"), none, nullptr, nullptr, true},
    {std::to_string(preview.placements) + (preview.placements == 1 ? " new placement" : " new placements"),
     none, nullptr, nullptr, true},
    {"Cancel", none, nullptr, [this] { close_inspector(); }},
    {"Confirm append", [] { return std::string("One undo"); }, nullptr, [this, preview, sample_frames] {
      close_inspector();
      if (!song_editable()) return;
      std::string reason;
      if (!append_song_export(project_, session_grid_, history_, preview, reason, sample_frames))
        show_notice("Not appended", std::move(reason));
      else message("Appended to Arrangement. Select+B undoes it.", 4);
    }}
  });
}

void App::open_song_actions() {
  const bool active = song_busy();
  std::vector<InspectorField> items;
  if (!active && !engine_->playing()) {
    items.push_back({"Insert scene", [] { return std::string("After selection"); }, nullptr, [this] { choose_song_scene(false); }});
    if (!session_grid_.song.empty()) {
      items.push_back({"Edit section", none, nullptr, [this] { open_song_entry(); }});
      items.push_back({"Append to Arrangement", [] { return std::string("Preview"); }, nullptr, [this] { preview_song_append(); }});
    }
    if (!song_plan_error_.empty())
      items.push_back({"Why Song cannot play", none, nullptr, [this] { close_inspector(); show_notice("Song", song_plan_error_); }});
  }
  items.push_back({active ? "Stop Song" : "Start Song", none, nullptr, [this, active] {
    close_inspector();
    // The chain may have ended while the menu was open. A labelled Stop can never start it again.
    if (active) engine_->stop_song();
    else if (!song_busy()) toggle_song_transport();
  }});
  items.push_back({"Back to Session", none, nullptr, [this] {
    close_inspector(); song_open_ = false; session_launch_press_ = {}; invalidate_all();
  }});
  if (!active && !engine_->playing() && !session_grid_.song.empty()) {
    items.push_back({"Render Song WAV", [this] { return std::to_string(song_total_bars_) + " bars"; },
                     nullptr, [this] { review_song_render(); }});
  }
  open_inspector("Song actions", std::move(items));
  session_route_panel_ = active || engine_->playing();  // these panels contain no chain edit actions
}

void App::handle_song() {
  refresh_song_view();
  if (input_.pressed(kStart)) {
    if (input_.held(kR)) engine_->stop();  // global Stop, not the Song-only stop on plain Start
    else toggle_song_transport();
    return;
  }
  if (input_.held(kL)) {
    if (input_.pressed(kY)) {
      open_performance(session_grid_.slot_key(session_row_, session_column_));
      if (performance_open()) song_open_ = false;
    }
    return;  // a Performance chord is never a plain Song key
  }
  if (input_.pressed(kB)) {
    song_open_ = false; session_launch_press_ = {};
    input_.wait_for_neutral(); invalidate_all(); return;
  }
  const int delta = int(input_.pressed_or_repeat(kDown)) - int(input_.pressed_or_repeat(kUp));
  if (delta) {
    song_cursor_ = std::clamp(song_cursor_ + delta, 0, std::max(0, int(session_grid_.song.size()) - 1));
    invalidate(content_);
  }
  if (input_.pressed(kX)) { open_song_actions(); return; }
  if (song_busy() || engine_->playing()) {
    if (input_.pressed(kY)) {
      const auto st = engine_->song_state();
      if (st.active && st.entry >= 0) { song_cursor_ = st.entry; invalidate(content_); }
    }
    return;
  }
  if (input_.pressed(kY)) choose_song_scene(false);
  else if (input_.pressed(kA)) open_song_entry();
  else if (input_.pressed_or_repeat(kLeft | kRight))
    change_song_repeats((input_.pressed_or_repeat(kRight) ? 1 : -1) * (input_.held(kR) ? 4 : 1));
}

Rect App::song_list_rect() const {
  const int inset = int(u(8)), top = int(u(60));
  return {content_.x + inset, content_.y + top, std::max(1, content_.w - 2 * inset),
          std::max(1, content_.h - top - int(u(4)))};
}
int App::song_row_height() const { return std::max(1, int(u(22))); }

void App::pointer_song(const Gesture& g) {
  if (g.kind == Gesture::Press && g.button == 2) { open_song_actions(); return; }
  const auto list = song_list_rect();
  if (!list.contains(g.x, g.y)) return;
  if (g.kind == Gesture::Press && g.button == 1) {
    const int i = song_scroll_ + (g.y - list.y) / song_row_height();
    if (i < int(session_grid_.song.size())) {
      song_cursor_ = i;
      if (g.taps >= 2) open_song_entry();
    } else if (session_grid_.song.empty()) choose_song_scene(false);
  } else if (g.kind == Gesture::Wheel && g.wheel_y != 0) {
    song_cursor_ = std::clamp(song_cursor_ + (g.wheel_y > 0 ? -1 : 1), 0,
                              std::max(0, int(session_grid_.song.size()) - 1));
  } else return;
  invalidate(content_);
}

void App::draw_song(Canvas& c) {
  refresh_song_view();
  const auto& th = theme_;
  const auto& title = Font::get(FontFace::CondensedBold, u(15));
  const auto& body = Font::get(FontFace::CondensedSemiBold, u(11));
  const auto& strong = Font::get(FontFace::CondensedBold, u(11));
  const int inset = int(u(5)), y = content_.y;
  const auto list = song_list_rect();
  const int right = list.right() - inset;
  c.fill(content_, th.header);
  c.text(title, list.x, y + u(17), "SESSION / SONG", th.text);
  std::string status;
  const auto st = engine_->song_state();
  if (st.active) {
    status = st.entry >= 0 ? "PLAYING " + std::to_string(st.entry + 1) : "STARTING";
    if (st.queued >= 0) status += " / NEXT " + std::to_string(st.queued + 1);
  } else if (song_busy()) status = "START REQUESTED";
  else if (engine_->playing()) status = "OTHER TRANSPORT PLAYING";
  else if (!song_plan_error_.empty()) status = "CHECK CHAIN";
  else status = std::to_string(song_total_bars_) + " BARS / " + std::to_string(session_grid_.song.size()) + " SECTIONS";
  c.text(body, right - body.measure(status.c_str()), y + u(17), status.c_str(), st.active ? th.note : th.text_secondary);
  const char* help = song_busy() ? "READ ONLY    Y: FIND PLAYING SECTION    B: SESSION"
                     : engine_->playing() ? "READ ONLY    R1+START: STOP TRANSPORT    B: SESSION"
                                                      : "Y: INSERT SCENE    A: EDIT    LEFT/RIGHT: REPEATS";
  c.text(body, list.x, y + u(33), help, th.text_secondary);
  const int name_x = list.x + list.w / 3;
  const int repeat_x = list.x + list.w * 68 / 100;
  const int bars_x = list.x + list.w * 87 / 100;
  c.text(strong, list.x + inset, y + u(54), "#   SOURCE", th.text_secondary);
  c.text(strong, name_x, y + u(54), "SECTION", th.text_secondary);
  c.text(strong, repeat_x, y + u(54), "REPEAT", th.text_secondary);
  c.text(strong, bars_x, y + u(54), "BARS", th.text_secondary);
  if (session_grid_.song.empty()) {
    c.text(body, list.x + inset, list.y + u(22), "No sections yet. Press Y to insert a Scene.", th.text);
    return;
  }
  const int h = song_row_height();
  for (int i = song_scroll_; i < int(session_grid_.song.size()); ++i) {
    const int top = list.y + (i - song_scroll_) * h;
    if (top + h > list.bottom()) break;
    const Rect row{list.x, top, list.w, h - 1};
    const bool selected = i == song_cursor_, playing = st.active && st.entry == i;
    c.fill(row, selected ? th.selection_fill : i % 2 ? th.row_black : th.panel);
    if (selected) c.stroke_rect(row, std::max(1, int(u(1))), th.cursor);
    const auto& section = session_grid_.song[size_t(i)];
    const int src = session_grid_.row_for_scene(section.scene);
    const auto color = src < 0 ? th.warning : playing ? th.note : th.text;
    const int base = body.baseline_in(top, row.h);
    const auto label = std::string(playing ? "> " : "") + std::to_string(i + 1) + "   " + scene_label(src);
    c.text(strong, list.x + inset, base, label.c_str(), color);
    const Rect old = c.clip();
    c.set_clip(old.intersect({name_x, top, repeat_x - inset - name_x, h}));
    c.text(body, name_x, base, section.caption.empty() ? "-" : section.caption.c_str(), th.text);
    c.set_clip(old);
    c.text(strong, repeat_x, base, ("x" + std::to_string(section.repeats)).c_str(), th.text);
    const auto bars = i < int(song_entry_bars_.size()) ? std::to_string(song_entry_bars_[size_t(i)]) : "?";
    c.text(body, bars_x, base, bars.c_str(), th.text);
  }
}
}  // namespace twill
