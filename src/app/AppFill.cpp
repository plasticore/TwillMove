// A stopped authoring view over a separate 8 x 3 cell address space. It never launches
// the main grid. Live Fill requests originate exclusively from the Macro layer.
#include "app/App.h"
#include "app/PianoRollView.h"

#include <algorithm>
#include <string>

namespace twill {

bool App::fill_edit_allowed() {
  if (!engine_->playing() && !session_locked() && !song_busy()) return true;
  message("Stop playback before editing fills", 4);
  return false;
}

void App::open_fill_scenes() {
  if (!fill_edit_allowed()) return;
  close_inspector();
  session_launch_press_ = {};
  fill_edit_ = true;
  input_.wait_for_neutral();
  invalidate_all();
}

void App::return_fill_scenes() {
  show(View::Session);
  fill_edit_ = true;
  input_.wait_for_neutral();
  invalidate_all();
}

void App::open_fill_clip(SessionSlotKey key) {
  if (!fill_edit_allowed()) return;
  const int row = fill_row_for_scene(key.scene);
  const int track = session_grid_.track_index(project_, session_grid_.column_for_track(key.track));
  const auto slot = session_grid_.slot(key);
  if (row < 0 || track < 0 || !slot || !slot->clip || !project_.find_clip(slot->clip)) return;
  const auto instrument = project_.tracks[track].instrument;
  if (instrument != InstrumentType::Macro && instrument != InstrumentType::Sampler) {
    message("Fill needs an internal synth or sampler track", 4); return;
  }
  set_track(track);
  show(View::PianoRoll);
  fill_edit_ = true;
  session_editor_ = key;
  session_editor_clip_ = slot->clip;
  input_.wait_for_neutral();
  invalidate_all();
}

void App::use_fill_cell() {
  if (!fill_edit_allowed()) return;
  const int track = session_grid_.track_index(project_, fill_column_);
  if (track < 0) { message("No track in this column", 3); return; }
  const auto instrument = project_.tracks[track].instrument;
  if (instrument != InstrumentType::Macro && instrument != InstrumentType::Sampler) {
    message("Fill needs an internal synth or sampler track", 4); return;
  }
  const auto key = session_grid_.fill_key(fill_row_, fill_column_);
  const auto slot = session_grid_.slot(key);
  if (!slot) return;
  if (slot->clip) { open_fill_clip(key); return; }
  if (history_.create_session_clip(key, session_grid_.fill_length(project_, fill_row_)))
    message("Fill clip created. Press A to edit.", 3);
  else message("Could not create this Fill clip", 4);
}

bool App::fill_row_used(int row) const {
  return std::any_of(project_.tracks.begin(), project_.tracks.end(), [&](const Track& track) {
    const auto slot = session_grid_.slot({session_grid_.epoch, fill_scene_id(row), track.session_id});
    return slot && slot->clip != 0;
  });
}

bool App::fill_row_timing_ok(int row) const {
  const Tick expected = session_grid_.fill_length(project_, row);
  if (expected <= 0) return false;
  return std::none_of(project_.tracks.begin(), project_.tracks.end(), [&](const Track& track) {
    const auto slot = session_grid_.slot({session_grid_.epoch, fill_scene_id(row), track.session_id});
    if (!slot || !slot->clip) return false;
    const auto* clip = project_.find_clip(slot->clip);
    return !clip || clip->length != expected;
  });
}

void App::open_fill_menu() {
  if (!fill_edit_allowed()) return;
  const int row = fill_row_;
  const uint64_t epoch = session_grid_.epoch;
  const auto key = session_grid_.fill_key(row, fill_column_);
  const auto slot = session_grid_.slot(key);
  std::vector<InspectorField> fields;
  fields.push_back({"Arm Fill " + std::to_string(row+1),
      [this, row] { return std::string(armed_fill_ == row ? "Armed" : "Select for Macro"); }, nullptr,
      [this, row, epoch] {
        if (epoch != session_grid_.epoch || !fill_edit_allowed()) return;
        if (!fill_row_timing_ok(row)) { message("Repair the Fill length for this project meter first", 5); return; }
        armed_fill_ = row;
        close_inspector();
        invalidate_all();
      }});
  for (uint8_t bars : {1, 2}) {
    fields.push_back({std::to_string(bars) + (bars == 1 ? " bar" : " bars"),
       [this, row, bars] { return std::string(bars == session_grid_.fill_bars[row] ?
           fill_row_timing_ok(row) ? "Current" : "Repair meter" : "Set row length"); }, nullptr,
       [this, row, epoch, bars] {
         if (epoch != session_grid_.epoch || !fill_edit_allowed()) return;
         if (bars == session_grid_.fill_bars[row] && fill_row_timing_ok(row)) return;
         const std::string confirm = "fill length " + std::to_string(row) + ":" + std::to_string(bars);
         if (fill_row_used(row) && !confirm_twice(confirm.c_str(),
               "Press A again to resize. Later notes are kept outside the shorter loop.")) return;
         if (!history_.resize_fill_row(row, bars)) { message("Could not resize the Fill row", 4); return; }
         close_inspector();
         invalidate_all();
       }});
  }
  if (slot && slot->clip)
    fields.push_back({"Clear Fill clip", [] { return std::string("Undoable"); }, nullptr,
         [this, key, id = slot->clip] {
           const auto value = session_grid_.slot(key);
           if (!fill_edit_allowed() || !value || value->clip != id) return;
           const auto confirm = "clear Fill clip " + std::to_string(id);
           if (confirm_twice(confirm.c_str(), "Press A again to remove this independent Fill clip.") &&
               history_.erase_fill_clip(key)) close_inspector();
         }});
  open_inspector("Fill " + std::to_string(row+1), std::move(fields),
                 "Arm selects the live row. Moving the cursor does not change it.");
}

void App::handle_fill_scenes() {
  if (!fill_edit_allowed()) return;
  if (input_.pressed(kB)) {
    fill_edit_ = false;
    input_.wait_for_neutral();
    invalidate_all();
    return;
  }
  if (input_.pressed(kStart | kL)) return;  // author keys never launch real Session content
  const int row = std::clamp(fill_row_ + int(input_.pressed_or_repeat(kDown)) -
                         int(input_.pressed_or_repeat(kUp)), 0, kFillRows - 1);
  const int col = std::clamp(fill_column_ + int(input_.pressed_or_repeat(kRight)) -
                            int(input_.pressed_or_repeat(kLeft)), 0, SessionGrid::kColumns - 1);
  if (row != fill_row_ || col != fill_column_) {
    fill_row_ = row;
    fill_column_ = col;
    invalidate(content_);
  }
  if (input_.pressed(kX)) open_fill_menu();
  else if (input_.pressed(kA)) use_fill_cell();
}

Rect App::fill_cell(int row, int col) const {
  const int margin = int(u(8)), names = int(u(57)), top = int(u(66));
  const int w = content_.w - margin * 2 - names, h = content_.h - top - margin;
  return {content_.x + margin + names + w * col / SessionGrid::kColumns + 1,
          content_.y + top + h * row / kFillRows + 1,
          w * (col+1) / SessionGrid::kColumns - w * col / SessionGrid::kColumns - 2,
          h * (row+1) / kFillRows - h * row / kFillRows - 2};
}

void App::pointer_fill_scenes(const Gesture& g) {
  if (g.kind != Gesture::Press || (g.button != 1 && g.button != 2)) return;
  for (int row = 0; row < kFillRows; ++row) for (int col = 0; col < SessionGrid::kColumns; ++col)
    if (fill_cell(row, col).contains(g.x, g.y)) {
      fill_row_ = row; fill_column_ = col;
      invalidate(content_);
      if (g.button == 2) open_fill_menu();
      else if (g.taps >= 2) use_fill_cell();
      return;
    }
}

void App::draw_fill_scenes(Canvas& c) {
  const auto& title = Font::get(FontFace::CondensedBold, u(16));
  const auto& body = Font::get(FontFace::CondensedSemiBold, u(11));
  const auto& label = Font::get(FontFace::CondensedBold, u(12));
  const auto& r = content_;
  const Color amber = Color::rgb(0xffb653);
  const int x = r.x + u(8), y = r.y;
  c.fill(r, theme_.header);
  c.fill({r.x, r.y, r.w, std::max(2, int(u(2)))}, amber);
  c.text(title, x, y + u(20), "FILL EDIT", theme_.dark ? amber : Color::rgb(0x754408));
  const std::string armed = armed_fill_ < 0 ? "NO FILL ARMED" : "ARMED: FILL " + std::to_string(armed_fill_+1);
  c.text(body, r.right()-u(8)-body.measure(armed.c_str()), y + u(20), armed.c_str(), theme_.text);
  c.text(body, x, y + u(37), "A: NEW/EDIT   X: ARM/LENGTH   B: SESSION", theme_.text_secondary);
  for (int col = 0; col < SessionGrid::kColumns; ++col) {
    const int t = session_grid_.track_index(project_, col);
    const auto box = fill_cell(0, col);
    const std::string number = t >= 0 ? "TR " + std::to_string(t+1) : "--";
    c.text(body, box.x + u(3), box.y - u(6), number.c_str(), theme_.text_secondary);
  }
  for (int row = 0; row < kFillRows; ++row) {
    const auto line = fill_cell(row, 0);
    const auto name = "FILL " + std::to_string(row+1);
    const bool valid = fill_row_timing_ok(row);
    const auto length = valid ? std::to_string(session_grid_.fill_bars[row]) + " BAR" : std::string("METER!");
    c.text(label, x, line.y + u(16), name.c_str(), theme_.text);
    c.text(body, x, line.y + u(30), length.c_str(), valid ? theme_.text_secondary : theme_.warning);
    if (armed_fill_ == row) c.fill({x, line.y + int(u(36)), int(u(15)), std::max(2, int(u(2)))}, amber);
    for (int col = 0; col < SessionGrid::kColumns; ++col) {
      const auto box = fill_cell(row, col);
      const int t = session_grid_.track_index(project_, col);
      const auto slot = session_grid_.slot(session_grid_.fill_key(row, col));
      const auto* clip = slot && slot->clip ? project_.find_clip(slot->clip) : nullptr;
      const int colour = t >= 0 ? int(project_.tracks[t].colour) : 0;
      const bool supported = t >= 0 && (project_.tracks[t].instrument == InstrumentType::Macro ||
                                       project_.tracks[t].instrument == InstrumentType::Sampler);
      c.fill(box, clip ? theme_.track_fill(colour) : supported ? theme_.row_black : theme_.divider);
      if (clip || (t >= 0 && !supported)) {
        std::string desc = !supported ? "N/A" : clip && !clip->name.empty() ? clip->name : "CLIP";
        const auto old = c.clip();
        c.set_clip(old.intersect(box.inset(std::max(2, int(u(3))))));
        c.text(body, box.x+u(5), body.baseline_in(box.y, box.h),
               desc.c_str(), supported ? theme_.track_ink(colour) : theme_.text_secondary);
        c.set_clip(old);
      }
      if (row == fill_row_ && col == fill_column_) {
        c.stroke_rect(box, std::max(3, int(u(3))), theme_.text);
        c.stroke_rect(box.inset(std::max(3, int(u(3)))), std::max(1, int(u(1))), theme_.header);
      }
    }
  }
}

}  // namespace twill
