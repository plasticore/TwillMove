#include "app/PianoRollView.h"
#include "app/Paper.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>

#include "app/PianoKeys.h"

namespace twill {

namespace {

struct Snap {
  Tick ticks;
  const char* name;
};
// Coarse to fine. Zooming steps through these. The first is the song's bar (snap()).
const Snap kSnaps[] = {{0, "1 bar"}, {1920, "1/2"},  {960, "1/4"},   {640, "1/4 T"},
                       {480, "1/8"},    {320, "1/8 T"}, {240, "1/16"},  {160, "1/16 T"},
                       {120, "1/32"},   {60, "1/64"}};
constexpr int kNumSnaps = int(sizeof kSnaps / sizeof kSnaps[0]);
constexpr Tick kSixteenth = kTicksPerQuarter / 4;
constexpr Snap kStepGrids[] = {{960, "1/4"}, {640, "1/4 T"}, {480, "1/8"}, {320, "1/8 T"},
                               {240, "1/16"}, {160, "1/16 T"}, {120, "1/32"}, {80, "1/32 T"}};
constexpr int kNumStepGrids = int(sizeof kStepGrids / sizeof kStepGrids[0]);

// Nearest editable step; ties belong to the later step. Clamp to the last real step for
// off-grid notes near the end of a partial bar. This is only used for display/selection.
Tick step_at(Tick tick, Tick grid, Tick len) {
  const int64_t last = std::max<Tick>(0, len - 1) / grid;
  return Tick(std::clamp<int64_t>((int64_t(tick) + grid / 2) / grid, 0, last) * grid);
}

std::string signed_ticks(Tick offset) {
  return (offset > 0 ? "+" : "") + std::to_string(offset) + " t";
}

// " +30 ticks" for whatever is left below a sixteenth, else nothing.
std::string tick_rest(Tick t) {
  const Tick rest = t % kSixteenth;
  return rest ? " +" + std::to_string(rest) + " ticks" : std::string();
}

// A position in a clip: bar.beat.sixteenth, all from 1 (beats of the song's time signature; a
// sixteenth within the beat), then any ticks off the sixteenth.
std::string format_position(const Project& p, Tick t) {
  const Tick bar = p.bar_ticks(), beat = p.beat_ticks();
  char b[32];
  std::snprintf(b, sizeof b, "%d.%d.%d", int(t / bar) + 1, int(t % bar / beat) + 1, int(t % beat / kSixteenth) + 1);
  return b + tick_rest(t);
}

// A length in sixteenths, then any ticks over.
std::string format_length(Tick t) { return std::to_string(t / kSixteenth) + "/16" + tick_rest(t); }

// To the nearest multiple of `grid`.
Tick round_to(Tick t, Tick grid) { return (t + grid / 2) / grid * grid; }

// Snaps a note's start and length to the grid, keeping it inside the clip.
void snap_note(Note& n, Tick grid, Tick clip_length) {
  n.start = std::min(round_to(n.start, grid), std::max<Tick>(0, (clip_length - 1) / grid * grid));
  n.length = std::max(grid, round_to(n.length, grid));
  n.length = std::min(n.length, clip_length - n.start);
}

// Share spellings with the root selector: e.g. an Eb root is also labelled Eb in the step grid.
std::string note_name(int pitch) { return std::string(key_name(pitch)) + std::to_string(pitch / 12 - 1); }

// Rows run from high to low. A pitch folded away starts at the closest displayed row below it.
int move_on_rows(const std::vector<int>& pitches, int pitch, int steps) {
  if (pitches.empty()) return std::clamp(pitch, 0, 127);
  const int last = int(pitches.size()) - 1;
  const auto pos = std::lower_bound(pitches.begin(), pitches.end(), pitch,
                                    [](int row, int target) { return row > target; });
  const int row = std::min(last, int(pos - pitches.begin()));
  return pitches[size_t(std::clamp(row - steps, 0, last))];
}

bool contains(const std::vector<uint32_t>& v, uint32_t id) {
  return std::find(v.begin(), v.end(), id) != v.end();
}

}  // namespace

Tick PianoRollView::snap() const {
  if (step_mode_) return kStepGrids[step_grid_].ticks;
  return kSnaps[snap_index_].ticks ? kSnaps[snap_index_].ticks : app_.project().bar_ticks();
}

PianoRollView::Layout PianoRollView::layout() const {
  const Rect c = app_.content_rect();
  Layout l;
  const Track& tr = app_.project().tracks[size_t(app_.track())];
  const bool kit = tr.instrument == InstrumentType::Sampler && tr.sampler.mode == SamplerMode::Kit;
  const int ruler_h = int(app_.u(step_mode_ ? 25 : 22)), keys_w = int(app_.u(kit ? 92 : step_mode_ ? 64 : 52));
  const int lane_h = step_mode_ ? int(app_.u(50)) : lane_ >= 0 ? int(app_.u(70)) : 0;
  l.ruler = Rect{c.x + keys_w, c.y, c.w - keys_w, ruler_h};
  l.keys = Rect{c.x, c.y + ruler_h, keys_w, c.h - ruler_h - lane_h};
  l.grid = Rect{c.x + keys_w, c.y + ruler_h, c.w - keys_w, c.h - ruler_h - lane_h};
  if (lane_h) {
    l.lane = Rect{l.grid.x, l.grid.bottom(), l.grid.w, lane_h};
    l.lane_label = Rect{c.x, l.grid.bottom(), keys_w, lane_h};
  }
  l.row_h = int(app_.u(step_mode_ ? 22 : kit ? 16 : 13));  // a kit's rows are taller, for its names
  l.cell_w = step_mode_ ? std::max(int(app_.u(24)), l.grid.w / 16) : int(app_.u(22));
  return l;
}

int PianoRollView::tick_x(const Layout& l, Tick t) const {
  return l.grid.x + int(int64_t(t - scroll_) * l.cell_w / snap());
}

namespace {
bool kit_track(const Track& t) {
  return t.instrument == InstrumentType::Sampler && t.sampler.mode == SamplerMode::Kit;
}
std::string slot_label(const Track& t, int pitch) {
  const int i = pitch - kKitFirstNote;
  if (i < 0 || i >= kKitSlots || t.sampler.kit[i].sample.empty()) return std::to_string(i + 1);
  std::string name = t.sampler.kit[i].sample;
  name = name.substr(name.find_last_of('/') + 1);
  name = name.substr(0, name.find_last_of('.'));
  // Factory names start with a number ("05 Hat closed"); the row shows the name.
  if (name.size() > 3 && std::isdigit(static_cast<unsigned char>(name[0])) && name[2] == ' ') name = name.substr(3);
  return name;
}
}  // namespace

void PianoRollView::rebuild_rows() {
  const Project& p = app_.project();
  const Clip* clip = app_.open_clip();
  rows_.clear();
  // Kits: one row per slot (drum mode), first slot at the bottom.
  if (kit_track(p.tracks[size_t(app_.track())])) {
    for (int pitch = kKitFirstNote + kKitSlots - 1; pitch >= kKitFirstNote; --pitch) rows_.push_back(pitch);
    return;
  }
  occupied_.reset();
  if (clip && (fold_ || p.scale_lock))
    for (const auto& n : clip->notes)
      if (n.pitch < 128) occupied_.set(n.pitch);
  const auto scale = p.scale_context();
  for (int pitch = 127; pitch >= 0; --pitch)
    if (!fold_ || scale.contains(pitch) || occupied_[size_t(pitch)]) rows_.push_back(pitch);
}

int PianoRollView::row_of(int pitch) const {
  for (size_t i = 0; i < rows_.size(); ++i)
    if (rows_[i] == pitch) return int(i);
  return -1;
}

int PianoRollView::shifted_pitch(int pitch, int rows, bool octave) const {
  if (octave) return std::max(0, std::min(127, pitch + 12 * rows));
  return move_on_rows(rows_, pitch, rows);
}

int PianoRollView::input_pitch(int pitch) const {
  const auto& p = app_.project();
  return kit_track(p.tracks[size_t(app_.track())]) ? pitch : p.scale_context().input_pitch(pitch);
}

int PianoRollView::cursor_by(int pitch, int rows) const {
  const auto& p = app_.project();
  const auto scale = p.scale_context();
  if (!rows || !scale.locked || kit_track(p.tracks[size_t(app_.track())]))
    return shifted_pitch(pitch, rows, false);
  // Keep borrowed notes reachable by D-pad for inspecting, muting, velocity and time edits.
  const int dir = rows > 0 ? 1 : -1;
  int result = pitch;
  for (int next = pitch + dir; next >= 0 && next < 128; next += dir) {
    if (!scale.contains(next) && !occupied_[size_t(next)]) continue;
    result = next;
    if ((rows -= dir) == 0) break;
  }
  return result;
}

int PianoRollView::edit_pitch(int pitch, int steps, bool octave) const {
  if (!steps) return pitch;  // moving in time must not quantize a borrowed note
  const auto& p = app_.project();
  const auto scale = p.scale_context();
  if (kit_track(p.tracks[size_t(app_.track())]))
    return std::clamp(pitch + (octave ? 12 : 1) * steps, kKitFirstNote, kKitFirstNote + kKitSlots - 1);
  if (!scale.locked) return shifted_pitch(pitch, steps, octave);
  return octave ? scale.input_pitch(pitch + steps * 12) : scale.step(pitch, steps);
}

const Note* PianoRollView::snap_empty_cell() {
  const int mapped = input_pitch(cursor_pitch_);
  if (mapped == cursor_pitch_) return nullptr;
  cursor_pitch_ = mapped;
  step_focus_ = 0;
  return note_under_cursor();
}

const Note* PianoRollView::note_under_cursor() const {
  const Clip* clip = app_.open_clip();
  if (!clip) return nullptr;
  if (step_mode_) return step_note(*clip);
  // Any note overlapping the cursor's grid cell (notes nudged off the grid still count), preferring
  // the one that starts latest within or before the cell.
  const Tick cell_end = cursor_ + snap();
  const Note* best = nullptr;
  for (const Note& n : clip->notes)
    if (n.pitch == cursor_pitch_ && n.start < cell_end && cursor_ < n.start + n.length)
      if (!best || n.start > best->start) best = &n;
  return best;
}

std::vector<uint32_t> PianoRollView::targets() {
  const Clip* clip = app_.open_clip();
  if (!clip) return {};
  if (step_mode_) {
    if (const Note* n = step_note(*clip)) return {n->id};
    return {};
  }
  std::vector<uint32_t> sel;
  for (uint32_t id : selection_)
    if (clip->find(id)) sel.push_back(id);
  selection_ = sel;
  const Note* n = note_under_cursor();
  if (!sel.empty() && (!n || contains(sel, n->id))) return sel;
  if (n) return {n->id};
  return {};
}

void PianoRollView::keep_cursor_visible(const Layout& l) {
  const Tick s = snap();
  const Tick visible = std::max<Tick>(s, Tick(int64_t(l.grid.w / l.cell_w) * s));
  if (cursor_ < scroll_) scroll_ = cursor_ / s * s;
  if (cursor_ + s > scroll_ + visible) scroll_ = (cursor_ + s - visible + s - 1) / s * s;
  if (scroll_ < 0) scroll_ = 0;
  const int visible_rows = std::max(1, l.grid.h / l.row_h);
  int r = row_of(cursor_pitch_);
  if (r < 0) {
    cursor_pitch_ = shifted_pitch(cursor_pitch_, 0, false);
    r = row_of(cursor_pitch_);
  }
  if (r < top_row_) top_row_ = r;
  if (r >= top_row_ + visible_rows) top_row_ = r - visible_rows + 1;
  top_row_ = std::max(0, std::min(top_row_, int(rows_.size()) - visible_rows));
}

void PianoRollView::set_lane_focus(bool on) {
  if (step_mode_) return;  // the Step inspector edits the trigger, not an automation lane
  if (on && lane_ < 0) lane_ = 0;  // show the velocity lane if none is shown
  lane_focus_ = on;
  app_.invalidate(app_.content_rect());
}

std::string PianoRollView::lane_name() const {
  if (lane_ == 0) return "Velocity";
  return param_name(app_.project().tracks[size_t(app_.track())], ParamId(lane_));
}

void PianoRollView::lane_range(float& lo, float& hi) const {
  if (lane_ == 0) {
    lo = 1, hi = 127;
    return;
  }
  const ParamInfo* info = param_info(ParamId(lane_));
  lo = info ? info->min : 0;
  hi = info ? info->max : 1;
}

void PianoRollView::lane_input() {
  const InputTracker& in = app_.input();
  EditHistory& h = app_.history();
  Clip* clip = app_.open_clip();
  if (!clip) return;
  const Tick s = snap();
  const Layout l = layout();
  bool changed = false;
  const Tick last = std::max<Tick>(0, (clip->length - 1) / s * s);
  if (in.pressed_or_repeat(kLeft)) cursor_ = std::max<Tick>(0, cursor_ - s), changed = true;
  if (in.pressed_or_repeat(kRight)) cursor_ = std::min(last, cursor_ + s), changed = true;

  const int step = in.pressed_or_repeat(kUp) ? 1 : in.pressed_or_repeat(kDown) ? -1 : 0;
  // A run of up/down presses is one undo step.
  if ((in.pressed(kUp) || in.pressed(kDown)) && !lane_group_open_) {
    h.begin_group();
    lane_group_open_ = true;
  }
  if (lane_group_open_ && !in.held(kUp) && !in.held(kDown)) {
    h.end_group();
    lane_group_open_ = false;
  }
  const bool coarse = in.held(kR);
  if (lane_ == 0) {
    // Velocity of the notes that start in the cursor's cell.
    if (step || in.pressed(kB))
      for (const Note& n : std::vector<Note>(clip->notes))
        if (n.start >= cursor_ && n.start < cursor_ + s) {
          Note copy = n;
          copy.velocity = in.pressed(kB) ? 100 : uint8_t(std::max(1, std::min(127, n.velocity + step * (coarse ? 16 : 4))));
          change_editor_note(clip->id, copy);
          changed = true;
        }
  } else if ((step || in.pressed(kB)) && !app_.session_roll_live() && !app_.fill_roll()) {
    const ParamId id = ParamId(lane_);
    float lo, hi;
    lane_range(lo, hi);
    Clip copy = *clip;
    Lane* lane = copy.lane(id);
    if (!lane && step) {
      if (copy.lanes.size() >= size_t(kMaxLanesPerClip)) {
        app_.message("Up to 8 lanes per clip");
        return;
      }
      copy.lanes.push_back(Lane{id, {}});
      lane = &copy.lanes.back();
    }
    if (lane) {
      if (in.pressed(kB)) {
        lane->remove_point(cursor_);
        if (lane->points.empty()) copy.lanes.erase(copy.lanes.begin() + (lane - copy.lanes.data()));
      } else {
        const float current = lane->points.empty() ? app_.project().track_param(app_.track(), id) : lane->value_at(cursor_);
        const float next = step_track_param(app_.project().tracks[size_t(app_.track())], id, current, step, coarse, 0.02f);
        lane->set_point(cursor_, std::max(lo, std::min(hi, next)));
      }
      h.change_clip(copy);
      changed = true;
    }
  }
  if (changed || in.pressed(~0u)) {
    keep_cursor_visible(l);
    app_.invalidate(app_.content_rect());
  }
}

Tick PianoRollView::cursor_song_position() const {
  const Placement* pl = app_.open_placement();
  if (!pl) return 0;
  return std::max<Tick>(pl->start, pl->start + cursor_ - pl->offset);
}

void PianoRollView::select_all() {
  const Clip* clip = app_.open_clip();
  if (!clip) return;
  selection_.clear();
  for (const Note& n : clip->notes) selection_.push_back(n.id);
  app_.message(clip->notes.empty() ? "No notes to select"
                                   : clip->notes.size() == 1 ? "1 note selected"
                                                             : std::to_string(clip->notes.size()) + " notes selected");
  app_.invalidate(app_.content_rect());
}

void PianoRollView::copy() {
  const Clip* clip = app_.open_clip();
  const std::vector<uint32_t> ids = targets();
  if (!clip || ids.empty()) {
    app_.message("Nothing to copy: select notes, or put the cursor on one");
    return;
  }
  std::vector<Note>& board = app_.note_clipboard();
  board.clear();
  Tick first = clip->length;
  for (uint32_t id : ids)
    if (const Note* n = clip->find(id)) {
      board.push_back(*n);
      first = std::min(first, n->start);
    }
  for (Note& n : board) n.start -= first;
  app_.message(board.size() == 1 ? "Copied 1 note" : "Copied " + std::to_string(board.size()) + " notes");
}

void PianoRollView::paste() {
  const Clip* clip = app_.open_clip();
  const std::vector<Note>& board = app_.note_clipboard();
  if (!clip) return;
  if (board.empty()) {
    app_.message("Nothing to paste: copy notes first (Select + Y)");
    return;
  }
  const uint32_t cid = clip->id;
  const Tick clip_len = clip->length;
  EditHistory& h = app_.history();
  h.begin_group();
  std::vector<uint32_t> pasted;
  int missed = 0;
  // Clipboard paste is a transfer, not a pitch gesture. Preserve intentional borrowed notes.
  for (Note n : board) {
    n.start += cursor_;
    if (n.start >= clip_len) {
      ++missed;
      continue;
    }
    n.length = std::min(n.length, clip_len - n.start);
    if (uint32_t id = add_editor_note(cid, n)) pasted.push_back(id);
  }
  h.end_group();
  selection_ = pasted;
  rebuild_rows();
  std::string msg = pasted.size() == 1 ? "Pasted 1 note" : "Pasted " + std::to_string(pasted.size()) + " notes";
  if (missed) msg += " (" + std::to_string(missed) + " past the clip's end left out)";
  app_.message(msg);
  app_.invalidate_all();
}

void PianoRollView::open_settings() {
  App& app = app_;
  const bool live = app.session_roll_live();
  Clip* clip = app.open_clip();
  if (!clip) return;
  const uint32_t cid = clip->id;
  std::vector<InspectorField> fields;
  std::vector<uint32_t> ids = targets();

  if (!ids.empty()) {
    // The selected notes: values shown are the first note's; changes apply to all.
    auto first = [&app, cid, ids]() -> const Note* {
      const Clip* c = app.project().find_clip(cid);
      return c ? c->find(ids.front()) : nullptr;
    };
    auto change_all = [&app, cid, ids](const std::function<void(Note&)>& f) {
      Clip* c = app.project().find_clip(cid);
      if (!c) return;
      app.history().begin_group();
      for (uint32_t id : ids)
        if (const Note* n = c->find(id)) {
          Note copy = *n;
          f(copy);
          app.change_editor_note(cid, copy);
        }
      app.history().end_group();
    };
    fields.push_back({"Velocity", [first] { const Note* n = first(); return n ? std::to_string(n->velocity) : std::string("-"); },
                      [change_all](int step, bool coarse) {
                        change_all([&](Note& n) { n.velocity = uint8_t(std::max(1, std::min(127, n.velocity + step * (coarse ? 10 : 1)))); });
                      }});
    fields.push_back({"Probability", [first] { const Note* n = first(); return n ? std::to_string(n->probability) + "%" : std::string("-"); },
                      [change_all](int step, bool coarse) {
                        change_all([&](Note& n) { n.probability = uint8_t(std::max(0, std::min(100, n.probability + step * (coarse ? 10 : 1)))); });
                      }});
    fields.push_back({"Enabled", [first] { const Note* n = first(); return std::string(n && n->enabled ? "On" : "Off"); },
                      [change_all](int step, bool) { change_all([&](Note& n) { n.enabled = step > 0; }); }});
    fields.push_back({"Glide", [first] { const Note* n = first(); return std::string(n && n->glide ? "On" : "Off"); },
                      [change_all](int, bool) { change_all([](Note& n) { n.glide = !n.glide; }); }});
    // Start and length: an eighth of the grid per step (off the grid), with R a whole grid step.
    const Tick s = snap(), clip_len = clip->length, fine = std::max<Tick>(1, s / 8);
    fields.push_back({"Start", [&app, first] { const Note* n = first(); return n ? format_position(app.project(), n->start) : std::string("-"); },
                      [&app, cid, ids, change_all, s, fine, clip_len](int step, bool coarse) {
                        const Tick by = step * (coarse ? s : fine);
                        // Only if every selected note stays inside the clip.
                        const Clip* c = app.project().find_clip(cid);
                        if (!c) return;
                        for (uint32_t id : ids)
                          if (const Note* n = c->find(id))
                            if (n->start + by < 0 || n->start + n->length + by > clip_len) return;
                        change_all([&](Note& n) { n.start += by; });
                      }});
    fields.push_back({"Length", [first] { const Note* n = first(); return n ? format_length(n->length) : std::string("-"); },
                      [change_all, s, fine, clip_len](int step, bool coarse) {
                        const Tick by = step * (coarse ? s : fine);
                        change_all([&](Note& n) { n.length = std::max(fine, std::min<Tick>(clip_len - n.start, n.length + by)); });
                      }});
    fields.push_back({"Snap to grid", [] { return std::string("press A"); }, nullptr,
                      [change_all, s, clip_len, &app] {
                        change_all([&](Note& n) { snap_note(n, s, clip_len); });
                        app.message("Snapped to the grid");
                      }});
    fields.push_back({"Copy", [] { return std::string("press A (or Select + Y)"); }, nullptr, [this, &app] {
                        copy();
                        app.close_inspector();
                      }});
    fields.push_back({"Cut", [] { return std::string("press A"); }, nullptr, [this, &app, cid, ids] {
                        copy();
                        app.history().begin_group();
                        for (uint32_t id : ids) app.remove_editor_note(cid, id);
                        app.history().end_group();
                        selection_.clear();
                        app.close_inspector();
                      }});
    // Parameter locks: this note's own value for a setting ("-" when it follows the track).
    const int track = app.track();
    const Track& tr = app.project().tracks[size_t(track)];
    // MIDI CC A/B keep the original Piano Roll's explicit external-controller behavior.
    const auto lock_params = live || app.fill_roll() ? std::vector<ParamId>{} : tr.instrument == InstrumentType::MidiOut
        ? std::vector<ParamId>{kParamMidiCcA, kParamMidiCcB} : lockable_params(tr);
    for (ParamId pid : lock_params) {
      fields.push_back({"Lock: " + param_name(app.project().tracks[size_t(track)], pid),
                        [first, pid, &app, track] {
                          const Note* n = first();
                          const ParamLock* lk = n ? n->lock(pid) : nullptr;
                          return lk ? format_track_param(app.project().tracks[size_t(track)], pid, lk->value) : std::string("-");
                        },
                        [&app, cid, ids, pid, track](int step, bool coarse) {
                          Clip* c = app.project().find_clip(cid);
                          if (!c) return;
                          app.history().begin_group();
                          bool full = false;
                          for (uint32_t id : ids)
                            if (const Note* n = c->find(id)) {
                              Note copy = *n;
                              const ParamLock* lk = copy.lock(pid);
                              const float from = lk ? lk->value : app.project().track_param(track, pid);
                              const float v = step_track_param(app.project().tracks[size_t(track)], pid, from, step, coarse, 0.01f);
                              if (!copy.set_lock(pid, v)) full = true;
                              else app.change_editor_note(cid, copy);
                            }
                          app.history().end_group();
                          if (full) app.message("Up to 4 locks per note");
                        }});
    }
    if (!live && !app.fill_roll()) fields.push_back({"Clear locks", [] { return std::string("press A"); }, nullptr,
                      [change_all, &app] {
                        change_all([](Note& n) {
                          while (n.num_locks) n.clear_lock(n.locks[0].id);
                        });
                        app.message("Locks cleared");
                      }});
    char title[32];
    std::snprintf(title, sizeof title, ids.size() == 1 ? "1 note" : "%zu notes", ids.size());
    app.open_inspector(title, std::move(fields));
    if (live) app.set_session_edit_panel();
    return;
  }
  open_clip_settings();
}

void PianoRollView::open_clip_settings() {
  App& app = app_;
  const bool live = app.session_roll_live();
  Clip* clip = app.open_clip();
  if (!clip) return;
  const uint32_t cid = clip->id;
  std::vector<InspectorField> fields;
  // The clip's loop first (what a placement in the arrangement repeats), then the grid and the rest.
  if (!live && !app.fill_roll()) fields.push_back({"Loop length", [&app, cid] {
                      const Clip* c = app.project().find_clip(cid);
                      char b[24];
                      std::snprintf(b, sizeof b, "%.2f bars", c ? double(c->loopLengthTicks()) / app.project().bar_ticks() : 0.0);
                      return std::string(b);
                    },
                    [&app, cid](int step, bool coarse) {
                      const Clip* c = app.project().find_clip(cid);
                      if (!c) return;
                      const Tick unit = coarse ? app.project().bar_ticks() : app.project().beat_ticks();
                      const int64_t steps = std::clamp<int64_t>(
                          (int64_t(c->loopLengthTicks()) + int64_t(step) * unit) / unit, 1, INT32_MAX / unit);
                      app.history().set_clip_loop_length(cid, Tick(steps * unit));
                    }});
  fields.push_back({"Editor mode", [this] { return std::string(step_mode_ ? "Step Sequencer" : "Piano Roll"); },
                    nullptr, [this] { app_.close_inspector(); set_step_mode(!step_mode_); }});
  // Bounce renders this clip alone; an empty clip has nothing to render.
  if (!live && !app.mix_transport_busy() && !clip->notes.empty()) app.add_bounce_field(fields, cid, app.track());
  if (!live) fields.push_back({"Scale setup", [&app] {
      const auto& p = app.project();
      return std::string(key_name(p.key)) + " " + scale_name(p.scale) + (p.scale_lock ? " / Lock" : "");
    }, nullptr, [this] { open_scale_settings(); }});
  // The loop made as long as the arrangement plays this clip where it was opened from: after
  // shrinking a clip there, or to stop one repeating.
  if (app.open_placement())
    fields.push_back({"Fit loop",
                      [&app, cid] {
                        const Placement* pl = app.open_placement();
                        const Clip* c = app.project().find_clip(cid);
                        if (!pl || !c) return std::string("-");
                        const Tick fit = pl->offset + pl->length;
                        if (c->length == fit) return std::string("fits");
                        char b[32];
                        const Tick bar = app.project().bar_ticks();
                        std::snprintf(b, sizeof b, "to %g bar%s", double(fit) / bar, fit == bar ? "" : "s");
                        return std::string(b);
                      },
                      nullptr,
                      [&app, cid] {
                        const Placement* pl = app.open_placement();
                        const Clip* c = app.project().find_clip(cid);
                        if (!pl || !c || c->length == pl->offset + pl->length) return;
                        app.history().set_clip_loop_length(cid, pl->offset + pl->length);
                      }});
  if (step_mode_)
    fields.push_back({"Step division", [this] { return std::string(kStepGrids[step_grid_].name); },
                      [this](int dir, bool) { step_division(dir); }});
  else fields.push_back({"Grid", [this] { return std::string(kSnaps[snap_index_].name); },
                    [this](int step, bool) {
                      snap_index_ = std::max(0, std::min(kNumSnaps - 1, snap_index_ + step));
                      cursor_ = cursor_ / snap() * snap();
                      keep_cursor_visible(layout());
                    }});
  if (!step_mode_) fields.push_back({"Lane", [this] { return lane_ < 0 ? std::string("Off") : lane_name(); },
                    [this, &app, live](int step, bool) {
                      // Off, Velocity, then each automatable setting.
                      std::vector<int> options = {-1, 0};
                      if (!live && !app.fill_roll()) for (ParamId pid : automatable_params(app.project().tracks[size_t(app.track())].instrument))
                          options.push_back(int(pid));
                      auto it = std::find(options.begin(), options.end(), lane_);
                      int idx = it == options.end() ? 1 : int(it - options.begin());
                      lane_ = options[size_t((idx + step + int(options.size())) % int(options.size()))];
                      if (lane_ < 0) lane_focus_ = false;
                    }});
  if (!app.note_clipboard().empty())
    fields.push_back({"Paste at cursor", [&app] {
                        const size_t n = app.note_clipboard().size();
                        return std::to_string(n) + (n == 1 ? " note: press A" : " notes: press A");
                      },
                      nullptr, [this, &app] {
                        app.close_inspector();
                        paste();
                      }});
  if (!step_mode_) fields.push_back({"Select all", [] { return std::string("press A (or Y + A)"); }, nullptr, [this, &app] {
                      app.close_inspector();
                      select_all();
                    }});
  if (!live && !step_mode_) fields.push_back({"Snap all notes to grid", [] { return std::string("press A"); }, nullptr,
                    [this, &app, cid] {
                      const Clip* c = app.project().find_clip(cid);
                      if (!c) return;
                      Clip copy = *c;
                      for (Note& n : copy.notes) snap_note(n, snap(), copy.length);
                      copy.sort();
                      app.history().change_clip(copy);
                      app.message("Snapped to the grid");
                    }});
  if (!live && !app.fill_roll() && !step_mode_) fields.push_back({"Remove automation lane", [this] {
                      return lane_ > 0 ? lane_name() : std::string("Select automation");
                    }, nullptr, [this, &app, cid] {
                      const Clip* source = app.project().find_clip(cid);
                      if (!source || lane_ <= 0 || !source->lane(ParamId(lane_))) return;
                      Clip updated = *source;
                      const auto lane = std::find_if(updated.lanes.begin(), updated.lanes.end(),
                          [&](const Lane& item) { return item.param == ParamId(lane_); });
                      updated.lanes.erase(lane);
                      app.history().change_clip(updated);
                      app.message("Automation lane removed");
                    }});
  if (!live && !app.fill_roll()) fields.push_back({"Arpeggiator", [&app] { return app.arp_mode_text(); }, nullptr,
                    [&app] { app.open_arpeggiator(); }});
  if (app.fill_roll())
    fields.push_back({"Back to Fill grid", [] { return std::string("press A"); }, nullptr,
                      [&app] { app.return_fill_scenes(); }});
  else if (app.session_roll())
    fields.push_back({"Back to Session", [] { return std::string("press A"); }, nullptr, [&app] { app.show(App::View::Session); }});
  else
    fields.push_back({"Main menu", [] { return std::string("press A"); }, nullptr, [&app] { app.open_main_menu(); }});
  app.open_inspector(app.fill_roll() ? "Fill clip" : app.session_roll() ? "Session clip" : "Clip", std::move(fields));
  if (live) app.set_session_edit_panel();
}

void PianoRollView::open_scale_settings() {
  if (app_.session_roll_live()) { app_.message("Stop playback to change the Project scale", 3); return; }
  finish_edit();  // menu and shortcut entry both release any held keyboard/drag first
  auto& app = app_;
  std::vector<InspectorField> fields;
  auto refresh = [this] {
    rebuild_rows();
    keep_cursor_visible(layout());
    app_.invalidate_all();
  };
  fields.push_back({"Root", [&app] { return std::string(key_name(app.project().key)); },
    [&app, refresh](int dir, bool) {
      app.history().set_key_scale(app.project().key + dir, app.project().scale);
      refresh();
    }});
  fields.push_back({"Scale / mode", [&app] { return std::string(scale_name(app.project().scale)); },
    [&app, refresh](int dir, bool) {
      app.history().set_key_scale(app.project().key, cycle_scale(app.project().scale, dir));
      refresh();
    }});
  auto set_lock = [&app, refresh](bool on) { app.history().set_scale_lock(on); refresh(); };
  fields.push_back({"Scale lock", [&app] { return std::string(app.project().scale_lock ? "On" : "Off"); },
    [set_lock](int dir, bool) { set_lock(dir > 0); },
    [&app, set_lock] { set_lock(!app.project().scale_lock); }});
  const bool kit = kit_track(app.project().tracks[size_t(app.track())]);
  if (!kit) {
    auto set_fold = [this, refresh](bool on) { fold_ = on; refresh(); };
    fields.push_back({"Fold rows", [this] { return std::string(fold_ ? "On" : "Off"); },
      [set_fold](int dir, bool) { set_fold(dir > 0); }, [this, set_fold] { set_fold(!fold_); }});
  }
  if (!app.open_clip() && !app.session_roll())
    fields.push_back({"Song settings", [] { return std::string("press A"); }, nullptr, [&app] { app.open_main_menu(); }});
  app.open_inspector("Project scale", std::move(fields),
    kit ? "Drum slots ignore pitch lock. These settings apply to melodic tracks."
        : "Lock shapes pitch entry, not existing notes. Fold changes only the view.");
}

void PianoRollView::handle_input() {
  const InputTracker& in = app_.input();
  EditHistory& h = app_.history();
  Clip* clip = app_.open_clip();
  const int track = app_.track();
  if (app_.fill_roll() && lane_ > 0) { lane_ = -1; lane_focus_ = false; }
  const Layout l = layout();
  rebuild_rows();

  // A new clip (or a different one) resets the cursor and selection.
  if (clip && clip->id != shown_clip_) {
    shown_clip_ = clip->id;
    step_focus_ = 0;
    selection_.clear();
    cursor_ = scroll_ = 0;
    if (!clip->notes.empty()) cursor_pitch_ = clip->notes.front().pitch;
    top_row_ = std::max(0, row_of(cursor_pitch_) - 10);
    keep_cursor_visible(l);
  }

  if (clip && cursor_ >= clip->loopLengthTicks()) {
    cursor_ = std::max<Tick>(0, (clip->loopLengthTicks() - 1) / snap() * snap());
    keep_cursor_visible(l);
  }

  // L+X stays inside the existing tab. R+X is reserved for the shared Clip Clipboard.
  if (in.held(kL) && !in.held(kR) && in.pressed(kY) && !in.held(kA) && !in.held(kB)) {
    open_scale_settings();
    return;
  }
  if (clip && in.held(kL) && !in.held(kR) && in.pressed(kX)) {
    set_step_mode(!step_mode_);
    return;
  }
  if (step_mode_ && clip) {
    step_input(l, *clip);
    return;
  }

  // L/R held with the d-pad: the grid and paging.
  // The lane strip has its own d-pad meanings; there R means bigger steps.
  if (lane_focus_ && lane_ >= 0 && clip) {
    if (in.pressed(kX)) {
      open_settings();
      return;
    }
    lane_input();
    return;
  }
  const bool lr = in.held(kL) || in.held(kR);
  if (lr && !in.held(kA) && !in.held(kB) && !in.held(kY)) {
    bool used = false;
    const int snap_was = snap_index_;
    if (in.pressed_or_repeat(kLeft)) snap_index_ = std::max(0, snap_index_ - 1), used = true;
    if (in.pressed_or_repeat(kRight)) snap_index_ = std::min(kNumSnaps - 1, snap_index_ + 1), used = true;
    if (snap_index_ != snap_was) app_.message(std::string("Grid: ") + kSnaps[snap_index_].name);
    const int page = std::max(1, l.grid.h / l.row_h - 2);
    if (in.pressed_or_repeat(kUp)) cursor_pitch_ = cursor_by(cursor_pitch_, page), used = true;
    if (in.pressed_or_repeat(kDown)) cursor_pitch_ = cursor_by(cursor_pitch_, -page), used = true;
    if (used) {
      cursor_ = cursor_ / snap() * snap();
      keep_cursor_visible(l);
      app_.invalidate(app_.content_rect());
    }
    return;
  }
  if (!clip) {
    // Nothing to edit yet: A makes a one-bar clip after the track's last one.
    if (in.pressed(kA)) {
      if (app_.session_roll()) {
        if (app_.create_clip_in_session_roll()) app_.message("New Session clip");
        return;
      }
      Tick at = 0;
      for (const Placement& pl : app_.project().tracks[size_t(track)].arrangement) at = std::max(at, pl.start + pl.length);
      h.add_clip(track, app_.project().bar_ticks(), app_.project().round_up_to_bar(at));
      app_.message("New clip");
    }
    return;
  }
  const uint32_t cid = clip->id;
  const Tick s = snap();
  // L held with A or B: fine steps, an eighth of the grid, for notes off the grid.
  const bool fine = in.held(kL) && (in.held(kA) || in.held(kB));
  const Tick f = std::max<Tick>(1, s / 8);
  bool moved = false;

  // A: add or select; held: resize (left/right) or transpose (up/down). With Y held: select every
  // note in the clip.
  if (in.held(kY) && in.pressed(kA)) {
    y_selected_all_ = true;  // releasing Y mustn't toggle a note or select an area
    a_used_ = true;
    h.begin_gesture();  // the release of A ends it
    select_all();
    moved = true;
  } else if (in.pressed(kA)) {
    a_used_ = false;
    h.begin_gesture();
    const Note* existing = note_under_cursor();
    if (!existing) existing = snap_empty_cell();
    if (existing) {
      if (!contains(selection_, existing->id)) selection_ = {existing->id};
      last_length_ = existing->length;
      audition(existing->pitch);
    } else {
      Note n;
      n.start = cursor_;
      n.length = std::max<Tick>(1, std::min(last_length_, clip->length - cursor_));
      n.pitch = uint8_t(cursor_pitch_);
      if (uint32_t id = add_editor_note(cid, n)) {
        selection_ = {id};
        audition(cursor_pitch_);
      }
    }
    moved = true;
  }
  if (in.held(kA) && !in.pressed(kA)) {
    const int dt = in.pressed_or_repeat(kRight) ? 1 : in.pressed_or_repeat(kLeft) ? -1 : 0;
    const int dp = in.pressed_or_repeat(kUp) ? 1 : in.pressed_or_repeat(kDown) ? -1 : 0;
    if (dt || dp) {
      std::vector<uint32_t> ids = targets();
      const bool octave = in.held(kR);
      for (uint32_t id : ids) {
        Note n = *clip->find(id);
        if (dt && fine) {
          n.length = std::max(f, std::min(n.length + dt * f, clip->length - n.start));
          last_length_ = n.length;
        } else if (dt) {
          Tick len = n.length + dt * s;
          if (len < s) len = dt < 0 ? std::min(n.length, s) : s;
          n.length = std::min(len, clip->length - n.start);
          last_length_ = n.length;
        }
        if (dp) n.pitch = uint8_t(edit_pitch(n.pitch, dp, octave));
        change_editor_note(cid, n);
        clip = app_.open_clip();
      }
      if (dp) {
        cursor_pitch_ = edit_pitch(cursor_pitch_, dp, octave);
        audition(cursor_pitch_);
      }
      a_used_ = moved = true;
    }
  }
  if (in.released(kA)) h.end_gesture();

  // B: delete; held: move.
  if (in.pressed(kB)) {
    b_used_ = false;
    h.begin_gesture();
  }
  if (in.held(kB) && !in.pressed(kB)) {
    const int dt = in.pressed_or_repeat(kRight) ? 1 : in.pressed_or_repeat(kLeft) ? -1 : 0;
    const int dp = in.pressed_or_repeat(kUp) ? 1 : in.pressed_or_repeat(kDown) ? -1 : 0;
    if (dt || dp) {
      std::vector<uint32_t> ids = targets();
      selection_ = ids;
      const bool octave = in.held(kR);
      // Move in time only if every note stays inside the clip. Fine moves leave the cursor where it
      // is, on the grid.
      const Tick by = dt * (fine ? f : s);
      bool time_ok = dt != 0;
      for (uint32_t id : ids) {
        const Note& n = *clip->find(id);
        if (n.start + by < 0 || n.start + n.length + by > clip->length) time_ok = false;
      }
      for (uint32_t id : ids) {
        Note n = *clip->find(id);
        if (time_ok) n.start += by;
        if (dp) n.pitch = uint8_t(edit_pitch(n.pitch, dp, octave));
        change_editor_note(cid, n);
        clip = app_.open_clip();
      }
      if (time_ok && !fine) cursor_ = std::max<Tick>(0, cursor_ + by);
      if (dp) cursor_pitch_ = edit_pitch(cursor_pitch_, dp, octave);
      if (!ids.empty()) audition(cursor_pitch_);
      b_used_ = moved = true;
    }
  }
  if (in.released(kB)) {
    if (!b_used_) {
      std::vector<uint32_t> ids = targets();
      for (uint32_t id : ids) {
        if (remove_editor_note(cid, id))
          selection_.erase(std::remove(selection_.begin(), selection_.end(), id), selection_.end());
      }
      if (ids.size() > 1) app_.message("Deleted " + std::to_string(ids.size()) + " notes");
      moved = true;
    }
    h.end_gesture();
  }

  // Y: rectangle selection while held; alone, toggle the note under the cursor.
  if (in.pressed(kY)) {
    y_used_ = false;
    y_selected_all_ = false;
    y_anchor_tick_ = cursor_;
    y_anchor_pitch_ = cursor_pitch_;
  }

  // X: settings for the selection, or the clip.
  if (in.pressed(kX)) {
    open_settings();
    return;
  }

  // Plain d-pad (also while Y is held, to stretch the selection).
  if (!in.held(kA) && !in.held(kB)) {
    const Tick last = std::max<Tick>(0, (clip->length - 1) / s * s);
    if (in.pressed_or_repeat(kLeft)) cursor_ = std::max<Tick>(0, cursor_ - s), moved = true;
    if (in.pressed_or_repeat(kRight)) cursor_ = std::min(last, cursor_ + s), moved = true;
    if (in.pressed_or_repeat(kUp)) cursor_pitch_ = cursor_by(cursor_pitch_, 1), moved = true;
    if (in.pressed_or_repeat(kDown)) cursor_pitch_ = cursor_by(cursor_pitch_, -1), moved = true;
    if (moved && in.held(kY)) y_used_ = true;
  }

  if (in.released(kY) && y_selected_all_) {
    y_selected_all_ = false;
  } else if (in.released(kY)) {
    if (y_used_) {
      const Tick t0 = std::min(y_anchor_tick_, cursor_), t1 = std::max(y_anchor_tick_, cursor_) + s;
      const int p0 = std::min(y_anchor_pitch_, cursor_pitch_), p1 = std::max(y_anchor_pitch_, cursor_pitch_);
      selection_.clear();
      for (const Note& n : clip->notes)
        if (n.pitch >= p0 && n.pitch <= p1 && n.start < t1 && n.start + n.length > t0) selection_.push_back(n.id);
      app_.message(std::to_string(selection_.size()) + " selected");
    } else if (const Note* n = note_under_cursor()) {
      if (contains(selection_, n->id)) selection_.erase(std::find(selection_.begin(), selection_.end(), n->id));
      else selection_.push_back(n->id);
    } else {
      selection_.clear();
    }
    moved = true;
  }

  if (moved || in.pressed(~0u) || in.released(~0u)) {
    rebuild_rows();
    keep_cursor_visible(l);
    app_.invalidate(app_.content_rect());
  }
}

const Note* PianoRollView::step_note(const Clip& clip) const {
  const Tick grid = snap();
  const Note* best = nullptr;
  const Tick first = std::max<Tick>(0, cursor_ - grid / 2);
  auto it = std::lower_bound(clip.notes.begin(), clip.notes.end(), first,
                             [](const Note& n, Tick t) { return n.start < t; });
  for (; it != clip.notes.end() && it->start < clip.length; ++it) {
    const Note& n = *it;
    const Tick at = step_at(n.start, grid, clip.length);
    if (at > cursor_) break;  // canonical notes are ordered by onset
    if (at != cursor_ || n.pitch != cursor_pitch_) continue;
    if (n.id == step_focus_) return &n;
    const Tick distance = std::abs(n.start - cursor_);
    if (!best || distance < std::abs(best->start - cursor_) ||
        (distance == std::abs(best->start - cursor_) && n.id < best->id)) best = &n;
  }
  return best;
}

std::vector<uint32_t> PianoRollView::step_hits(const Clip& clip) const {
  std::vector<uint32_t> ids;
  const Tick grid = snap(), first = std::max<Tick>(0, cursor_ - grid / 2);
  auto it = std::lower_bound(clip.notes.begin(), clip.notes.end(), first,
                             [](const Note& n, Tick t) { return n.start < t; });
  for (; it != clip.notes.end() && it->start < clip.length; ++it) {
    const Note& n = *it;
    const Tick at = step_at(n.start, grid, clip.length);
    if (at > cursor_) break;
    if (at == cursor_ && n.pitch == cursor_pitch_) ids.push_back(n.id);
  }
  return ids;
}

void PianoRollView::cycle_step_hit(int delta) {
  const Clip* clip = app_.open_clip();
  if (!clip) return;
  const Note* n = step_note(*clip);
  if (!n) return;
  const auto hits = step_hits(*clip);
  const int count = int(hits.size());
  if (count < 2) return;
  const int i = int(std::find(hits.begin(), hits.end(), n->id) - hits.begin());
  step_focus_ = hits[size_t((i + delta + count) % count)];
  app_.invalidate(app_.content_rect());
}

void PianoRollView::set_step_mode(bool on) {
  const Clip* clip = app_.open_clip();
  if (!clip || on == step_mode_) return;
  const Note* n = note_under_cursor();  // in the old view's coordinate system
  if (n && (n->start < 0 || n->start >= clip->length)) n = nullptr;
  const Tick at = n ? n->start : cursor_;
  const uint32_t id = n ? n->id : 0;
  finish_edit();
  step_mode_ = on;
  lane_focus_ = false;
  step_focus_ = id;
  cursor_ = on ? step_at(at, snap(), clip->length) : at / snap() * snap();
  scroll_ = scroll_ / snap() * snap();
  last_playhead_x_ = -1;
  rebuild_rows();
  keep_cursor_visible(layout());
  app_.message(on ? "Step Sequencer" : "Piano Roll");
  app_.invalidate_all();  // the hint bar changes as well as the editor
}

void PianoRollView::step_division(int delta) {
  const Clip* clip = app_.open_clip();
  const int next = std::clamp(step_grid_ + delta, 0, kNumStepGrids - 1);
  if (!clip || next == step_grid_) return;
  const Note* n = step_note(*clip);
  const Tick at = n ? n->start : cursor_;
  step_focus_ = n ? n->id : 0;
  step_grid_ = next;
  cursor_ = step_at(at, snap(), clip->length);
  scroll_ = scroll_ / snap() * snap();
  keep_cursor_visible(layout());
  app_.invalidate(app_.content_rect());
}

void PianoRollView::toggle_step() {
  const Clip* clip = app_.open_clip();
  if (!clip || cursor_ < 0 || cursor_ >= clip->length) return;
  if (const Note* n = step_note(*clip)) {
    Note edit = *n;
    edit.enabled = !edit.enabled;  // keep locks, probability, exact onset, length and identity
    if (change_editor_note(clip->id, edit)) step_focus_ = edit.id;
  } else if (const Note* overlap = snap_empty_cell()) {
    step_focus_ = overlap->id;  // an empty off-scale hit should not silently mute another trigger
  } else {
    Note fresh;
    fresh.start = cursor_;
    fresh.pitch = uint8_t(cursor_pitch_);
    fresh.length = std::min(snap(), clip->length - cursor_);
    if (uint32_t id = add_editor_note(clip->id, fresh)) step_focus_ = id;
  }
  app_.invalidate(app_.content_rect());
}

void PianoRollView::step_input(const Layout& l, const Clip& clip) {
  const InputTracker& in = app_.input();
  const int dx = in.pressed_or_repeat(kRight) ? 1 : in.pressed_or_repeat(kLeft) ? -1 : 0;
  const int dy = in.pressed_or_repeat(kUp) ? 1 : in.pressed_or_repeat(kDown) ? -1 : 0;
  if (drum_quick_input(l, clip, dx, dy)) return;
  const bool shoulder = in.held(kL) || in.held(kR);
  if (dx && shoulder) step_division(dx);
  else if (dx) {
    const int64_t last = std::max<Tick>(0, clip.length - 1) / snap() * snap();
    cursor_ = Tick(std::clamp<int64_t>(int64_t(cursor_) + dx * snap(), 0, last));
    step_focus_ = 0;
  }
  if (dy) {
    cursor_pitch_ = cursor_by(cursor_pitch_, dy * (shoulder ? std::max(1, l.grid.h / l.row_h - 2) : 1));
    step_focus_ = 0;
  }
  if (dx || dy) keep_cursor_visible(l);
  if (!shoulder && in.pressed(kA)) toggle_step();
  if (!shoulder && in.pressed(kB)) {
    if (const Note* n = step_note(clip))
      if (remove_editor_note(clip.id, n->id)) step_focus_ = 0;
  }
  if (!shoulder && !kit_track(app_.project().tracks[size_t(app_.track())]) && in.pressed(kY)) cycle_step_hit(1);  // flam/ratchet, same pitch and displayed cell
  if (!shoulder && in.pressed(kX)) open_step_settings();
  if (dx || dy || in.pressed(~0u)) app_.invalidate(app_.content_rect());
}

void PianoRollView::open_step_settings() {
  const Clip* clip = app_.open_clip();
  if (!clip) return;
  const ClipId cid = clip->id;
  auto get = [this, cid]() -> const Note* {
    const Clip* c = app_.open_clip();
    return c && c->id == cid ? step_note(*c) : nullptr;
  };
  auto edit = [this, cid, get](const std::function<void(Note&, const Clip&)>& f) {
    const Note* hit = get();
    if (!hit) return;
    Note n = *hit;
    f(n, *app_.open_clip());
    if (change_editor_note(cid, n)) step_focus_ = n.id;
  };
  std::vector<InspectorField> fields;
  fields.push_back({"Step division", [this] { return std::string(kStepGrids[step_grid_].name); },
                    [this](int dir, bool) { step_division(dir); }});
  fields.push_back({"Trigger", [get] {
                      const Note* n = get();
                      return std::string(!n ? "Empty" : n->enabled ? "On" : "Off");
                    }, [this, get](int dir, bool) {
                      const Note* n = get();
                      if ((dir > 0) != (n && n->enabled)) toggle_step();
                    }, [this] { toggle_step(); }});
  const Track& tr = app_.project().tracks[size_t(app_.track())];
  const bool live = app_.session_roll_live();
  const auto options = live || app_.fill_roll() ? std::vector<ParamId>{} : lockable_params(tr);
  if (!options.empty()) {
    if (std::find(options.begin(), options.end(), step_param_) == options.end()) step_param_ = options.front();
    // One compact picker, not a separate panel for every parameter. A toggles just this lock;
    // left/right adds or adjusts it. New locks start from the underlying lane at the real onset.
    fields.push_back({"P-Lock target", [this, get] {
      const Note* n = get();
      return param_name(app_.project().tracks[size_t(app_.track())], step_param_) + (n && n->lock(step_param_) ? " *" : "");
    }, [this, options](int dir, bool) {
      const int i = int(std::find(options.begin(), options.end(), step_param_) - options.begin());
      const int count = int(options.size());
      step_param_ = options[size_t((i + dir + count) % count)];
    }});
    auto lock = [this, edit](int dir, bool coarse, bool toggle) {
      edit([&](Note& n, const Clip& c) {
        const ParamId id = step_param_;
        const ParamLock* l = n.lock(id);
        if (toggle && l) { n.clear_lock(id); return; }
        const Lane* lane = c.lane(id);
        const int track = app_.track();
        const float underlying = lane && !lane->points.empty() ? lane->value_at(n.start) : app_.project().track_param(track, id);
        float value = l ? l->value : underlying;
        if (!toggle) value = step_track_param(app_.project().tracks[size_t(track)], id, value, dir, coarse, 0.01f);
        if (!n.set_lock(id, value)) app_.message("Lock slots full: remove a lock first");
      });
    };
    fields.push_back({"P-Lock value", [this, get] {
      const Note* n = get();
      if (!n) return std::string("No trigger");
      const ParamLock* l = n->lock(step_param_);
      return l ? format_track_param(app_.project().tracks[size_t(app_.track())], step_param_, l->value) : std::string("Unlocked");
    }, [lock](int dir, bool coarse) { lock(dir, coarse, false); }, [lock] { lock(0, false, true); }});
  }
  fields.push_back({"Velocity", [get] { const Note* n = get(); return n ? std::to_string(n->velocity) : "-"; },
                    [edit](int dir, bool coarse) { edit([&](Note& n, const Clip&) {
                      n.velocity = uint8_t(std::clamp(int(n.velocity) + dir * (coarse ? 10 : 1), 1, 127));
                    }); }});
  fields.push_back({"Pitch", [get] { const Note* n = get(); return n ? note_name(n->pitch) : std::string("-"); },
    [this, cid, get](int dir, bool coarse) {
      const Note* n = get();
      if (!n) return;
      Note moved = *n;
      moved.pitch = uint8_t(edit_pitch(n->pitch, dir, coarse));
      if (change_editor_note(cid, moved)) {
        cursor_pitch_ = moved.pitch;
        step_focus_ = moved.id;
        rebuild_rows();
        keep_cursor_visible(layout());
      }
    }});
  fields.push_back({"Micro-timing", [this, get] { const Note* n = get(); return n ? signed_ticks(n->start - cursor_) : "-"; },
                    [this, edit](int dir, bool coarse) { edit([&](Note& n, const Clip& c) {
                      const Tick g = snap(), last = (c.length - 1) / g * g;
                      const Tick lo = std::max<Tick>(0, cursor_ - g / 2);
                      // Timing moves the onset, not the gate. A late last step may ring past the
                      // loop, like any other existing long note; never move the loop or shorten it.
                      const Tick hi = std::min<Tick>(INT32_MAX - n.length,
                          cursor_ == last ? c.length - 1 : cursor_ + (g - 1) / 2);
                      if (lo <= hi)
                        n.start = Tick(std::clamp<int64_t>(int64_t(n.start) + dir * (coarse ? std::max(1, g / 8) : 1), lo, hi));
                    }); }});
  fields.push_back({"Gate / length", [get] { const Note* n = get(); return n ? std::to_string(n->length) + " t" : "-"; },
                    [this, edit](int dir, bool coarse) { edit([&](Note& n, const Clip& c) {
                      n.length = Tick(std::clamp<int64_t>(int64_t(n.length) + dir * (coarse ? snap() : std::max(1, snap() / 16)),
                                                          1, c.length - n.start));
                    }); }});
  fields.push_back({"Probability", [get] { const Note* n = get(); return n ? std::to_string(n->probability) + "%" : "-"; },
                    [edit](int dir, bool coarse) { edit([&](Note& n, const Clip&) {
                      n.probability = uint8_t(std::clamp(int(n.probability) + dir * (coarse ? 10 : 1), 0, 100));
                    }); }});
  fields.push_back({"Hit in cell", [this, get] {
    const Note* n = get();
    if (!n) return std::string("-");
    const auto hits = step_hits(*app_.open_clip());
    const int i = int(std::find(hits.begin(), hits.end(), n->id) - hits.begin());
    return std::to_string(i + 1) + " / " + std::to_string(hits.size());
  }, [this](int dir, bool) { cycle_step_hit(dir); }});
  step_pin_field(fields);
  app_.open_inspector("Step settings", std::move(fields),  // the Pitch row stays live when transposing
                      app_.fill_roll() ? "P-Locks and automation are not available in Fill clips."
                           : live ? "Existing locks are read-only while playing."
                           : options.empty() ? "Instrument P-Locks are available on built-in synth and sampler tracks."
                                             : "A on P-Lock value adds or clears that lock.");
  if (live) app_.set_session_edit_panel();
}

void PianoRollView::tick() {
  const Layout l = layout();
  int x = -1;
  const Placement* pl = app_.open_placement();
  const Clip* clip = app_.open_clip();
  const auto session_stamp = app_.editor_session_capture();
  if (session_stamp.run) {
    x = tick_x(l, session_stamp.local);
    if (x < l.grid.x || x >= l.grid.right()) x = -1;
  } else if (app_.engine().playing() && pl && clip && clip->length > 0) {
    const Tick pos = app_.engine().position();
    if (pos >= pl->start && pos < pl->start + pl->length) {
      const Tick ct = (pos - pl->start + pl->offset) % clip->length;
      x = tick_x(l, ct);
      if (x < l.grid.x || x >= l.grid.right()) x = -1;
    }
  }
  const std::string status = app_.editor_session_status(session_stamp);
  if (status != session_status_) {
    session_status_ = status;
    app_.invalidate(l.ruler);
  }
  if (x != last_playhead_x_) {
    const int w = int(app_.u(6)) + 2;  // the line, and the marker in the ruler (5 points each side)
    if (last_playhead_x_ >= 0) app_.invalidate(Rect{last_playhead_x_ - w, l.ruler.y, 2 * w + 1, l.ruler.h + l.grid.h + l.lane.h});
    if (x >= 0) app_.invalidate(Rect{x - w, l.ruler.y, 2 * w + 1, l.ruler.h + l.grid.h + l.lane.h});
    last_playhead_x_ = x;
  }
}

std::vector<Hint> PianoRollView::hints() const {
  const InputTracker& in = app_.input();
  if (app_.session_roll_live() && !in.any_held()) {
    if (step_mode_) return {{"L2", "Session"}, {"A", "trigger"}, {"X", "step notes"}, {"L+X", "piano roll"}};
    return {{"L2", "Session"}, {"A", "add"}, {"B", "delete"}, {"X", "notes"}, {"L+X", "steps"}};
  }
  if (step_mode_ && app_.open_clip()) {
    if (kit_track(app_.project().tracks[size_t(app_.track())])) {
      if (in.held(kY))
        return {{"Up/Down", "velocity"}, {"Left/Right", "bar"}, {"R1+Y", "next pin"}, {"tap Y", "next hit"}};
      if (in.held(kR) && !in.held(kL))
        return {{"Y", "next pin"}, {"Left/Right", "division"}, {"Up/Down", "page"}, {"X", "clipboard"}};
      if (!in.held(kL))
        return {{"A", "on/off"}, {"hold Y", "bar / vel"}, {"R1+Y", "next pin"}, {"X", "step / pins"}, {"L1+X", "roll"}};
    }
    if (in.held(kL) || in.held(kR)) return {{"Left/Right", "division"}, {"Up/Down", "page"}, {"L+X", "piano roll"}, {"L+Y", "scale"}};
    return {{"A", "on/off"}, {"X", "step / locks"}, {"Y", "next hit"}, {"L+X", "piano roll"}};
  }
  if (lane_focus_ && lane_ >= 0)
    return {{"Left/Right", "move"}, {"Up/Down", lane_ == 0 ? "velocity" : "value"}, {"B", lane_ == 0 ? "reset" : "remove point"},
            {"Select+Up", "notes"}};
  if (in.held(kA)) return {{"Left/Right", "length"}, {"L+Left/Right", "fine"}, {"Up/Down", "pitch"}, {"R+Up/Down", "octave"}};
  if (in.held(kB)) return {{"D-pad", "move"}, {"L+Left/Right", "fine"}, {"R+Up/Down", "octave"}, {"release", "delete"}};
  if (in.held(kY)) return {{"D-pad", "select area"}, {"A", "select all"}, {"release", "toggle note"}};
  if (in.held(kL) || in.held(kR)) return {{"Left/Right", "grid"}, {"Up/Down", "page"}, {"Start", "from cursor"}, {"L+Y", "scale"}};
  if (!app_.open_clip()) return {{"A", "new clip"}, {"L2", app_.session_roll() ? "Session" : "arrange"}};
  if (app_.session_roll()) return {{"A", "add"}, {"B", "delete"}, {"X", "note / clip"}, {"L+X", "steps"},
                                  {"Start", "play clip"}, {"L2", "Session"}};
  return {{"A", "add"}, {"B", "delete"}, {"Y", "select"}, {"X", "note/clip"}, {"L+X", "steps"}};
}

void PianoRollView::draw(Canvas& c) {
  const Theme& th = app_.theme();
  const Project& p = app_.project();
  const Layout l = layout();
  const Rect content = app_.content_rect();
  const Clip* clip = app_.open_clip();
  const Placement* open_pl = app_.open_placement();
  const Font& small = Font::get(FontFace::CondensedBold, app_.u(14));
  const Font& label = Font::get(FontFace::CondensedSemiBold, app_.u(12));
  const Color col = app_.track_colour(app_.track());
  const int colour_index = int(p.tracks[size_t(app_.track())].colour);
  const Color deep = th.track_ink(colour_index);
  const int line = std::max(1, int(app_.u(1)));
  rebuild_rows();

  if (!clip) {
    c.fill(content, th.background);
    const Font& f = Font::get(FontFace::Regular, app_.u(14));
    const char* msg = app_.session_roll() ? "Empty Session cell. Press A to create a clip."
                                          : "No clip on this track. Press A to make one.";
    c.text(f, content.x + (content.w - f.measure(msg)) / 2, content.y + content.h / 2, msg, th.text_secondary);
    return;
  }
  const Tick s = snap();
  const int visible_rows = (l.grid.h + l.row_h - 1) / l.row_h;
  top_row_ = std::clamp(top_row_, 0, std::max(0, int(rows_.size()) - std::max(1, l.grid.h / l.row_h)));
  const Track& track = p.tracks[size_t(app_.track())];
  const bool kit = kit_track(track);
  const auto scale = p.scale_context();
  const bool scale_on = !kit && (scale.mode != ScaleType::Chromatic || scale.locked);
  const int marks_w = scale_on ? std::max(5, int(app_.u(7))) : 0;

  // Ruler: bar numbers and beat ticks; the corner above the keys shows the grid.
  c.fill(Rect{content.x, content.y, l.keys.w, l.ruler.h}, th.panel);
  c.fill(l.ruler, th.header);
  const int rbase = small.baseline_in(l.ruler.y, l.ruler.h);
  c.text(small, content.x + app_.u(8), rbase, step_mode_ ? "STEPS" : kSnaps[snap_index_].name, th.text_secondary);
  const Tick right_tick = scroll_ + Tick(int64_t(l.grid.w) * s / l.cell_w) + s;
  const Tick bar = p.bar_ticks(), beat = p.beat_ticks();
  for (Tick t = scroll_ / beat * beat; t < right_tick; t += beat) {
    int x = tick_x(l, t);
    if (x < l.ruler.x) continue;
    if (t % bar == 0) {
      c.vline(x, l.ruler.y + int(app_.u(6)), l.ruler.bottom(), th.grid_bar);
      c.text(small, x + app_.u(4), rbase, std::to_string(t / bar + 1).c_str(), th.text);
    } else if (int64_t(beat) * l.cell_w / s >= int(app_.u(10))) {
      c.vline(x, l.ruler.bottom() - int(app_.u(4)), l.ruler.bottom(), th.grid_beat);
    }
  }
  int ruler_right = l.ruler.right();
  if (!session_status_.empty()) {
    const int pad = std::max(2, int(app_.u(5)));
    const int w = int(std::ceil(label.measure(session_status_.c_str()))) + 2 * pad;
    if (w < l.ruler.w) {
      ruler_right -= w;
      const Rect badge{ruler_right, l.ruler.y, w, l.ruler.h - line};
      c.fill(badge, th.chip_active);
      c.text(label, badge.x + pad, label.baseline_in(badge.y, badge.h), session_status_.c_str(), th.chip_active_text);
    }
  }
  if (scale_on) {
    const std::string context = std::string(key_name(scale.root)) + " " + scale_name(scale.mode) +
                                (scale.locked ? " / LOCK" : "");
    const int pad = std::max(2, int(app_.u(5)));
    const int w = int(std::ceil(label.measure(context.c_str()))) + 2 * pad;
    if (w <= (ruler_right - l.ruler.x) / 2) {
      const Rect badge{ruler_right - w, l.ruler.y, w, l.ruler.h - line};
      c.fill(badge, th.panel);
      c.vline(badge.x, badge.y, badge.bottom(), th.grid_bar);
      c.text(label, badge.x + pad, label.baseline_in(badge.y, badge.h), context.c_str(), th.text);
    }
  }
  c.fill(Rect{content.x, l.ruler.bottom() - line, content.w, line}, th.text);

  // Lanes.
  for (int r = 0; r < visible_rows; ++r) {
    const int ri = top_row_ + r;
    const int y = l.grid.y + r * l.row_h;
    Rect lane{l.grid.x, y, l.grid.w, std::min(l.row_h, l.grid.bottom() - y)};
    if (ri >= int(rows_.size())) {
      c.fill(Rect{content.x, y, content.w, l.grid.bottom() - y}, th.background);
      break;
    }
    const int pitch = rows_[size_t(ri)];
    const Color row_fill = scale_on
        ? (pitch % 12 == scale.root ? th.scale_root : scale.contains(pitch) ? th.scale_member : th.scale_outside)
        : (!kit && is_black_key(pitch) ? th.row_black : th.row_white);
    c.fill(lane, row_fill);
    if (kit)  // named rows: a firmer line between them
      c.fill(Rect{lane.x, y + l.row_h - line, lane.w, line}, th.grid_beat);
    else
      c.hline(lane.x, lane.right(), y + l.row_h - 1, th.grid_step);
  }

  // Grid lines: steps (if not too dense), beats, bars.
  if (l.cell_w >= int(app_.u(6)))
    for (Tick t = scroll_ / s * s; t < right_tick; t += s) c.vline(tick_x(l, t), l.grid.y, l.grid.bottom(), th.grid_step);
  for (Tick t = scroll_ / beat * beat; t < right_tick; t += beat) {
    int x = tick_x(l, t);
    if (x >= l.grid.x) c.vline(x, l.grid.y, l.grid.bottom(), t % bar == 0 ? th.grid_bar : th.grid_beat);
  }
  // Past the end of the clip.
  const int end_x = tick_x(l, clip->length);
  if (end_x < l.grid.right()) {
    c.fill(Rect{std::max(end_x, l.grid.x), l.grid.y, l.grid.right() - std::max(end_x, l.grid.x), l.grid.h}, th.clip_end_shade);
    if (end_x >= l.grid.x) c.vline(end_x, l.ruler.y, l.grid.bottom(), th.text_secondary);
  }

  auto note_rect = [&](Tick start, Tick len, int pitch) -> Rect {
    const int r = row_of(pitch) - top_row_;
    if (r < 0 || r >= visible_rows) return Rect{};
    const int x0 = tick_x(l, start), x1 = tick_x(l, start + len);
    const int gap = std::max(1, int(app_.u(1)));
    return Rect{x0 + 1, l.grid.y + r * l.row_h + gap, std::max(2, x1 - x0 - 1), l.row_h - 2 * gap};
  };

  // Ghost notes: other tracks playing at the same time, faintly. (Not on kits: their rows are
  // sounds, not pitches.)
  if (!step_mode_ && open_pl && !kit_track(p.tracks[size_t(app_.track())])) {
    const Tick song0 = open_pl->start - open_pl->offset;  // song time of clip time 0
    for (int t = 0; t < int(p.tracks.size()); ++t) {
      if (t == app_.track()) continue;
      const Color gc = app_.track_colour(t).with_alpha(110);
      for (const Placement& op : p.tracks[size_t(t)].arrangement) {
        const Clip* oc = p.find_clip(op.clip_id);
        if (!oc || oc->length <= 0) continue;
        for (Tick rep = -op.offset; rep < op.length; rep += oc->length)
          for (const Note& n : oc->notes) {
            const Tick at = rep + n.start;
            if (at < 0 || at >= op.length) continue;
            const Tick ct = op.start + at - song0;
            if (ct + n.length < scroll_ || ct > right_tick || ct >= clip->length) continue;
            Rect r = note_rect(ct, n.length, n.pitch);
            if (!r.empty()) c.stroke_rect(r, 1, gc);
          }
      }
    }
  }

  // Selection rectangle while Y is held.
  if (!step_mode_ && ((app_.input().held(kY) && y_used_) || area_)) {
    const Tick t0 = std::min(y_anchor_tick_, cursor_), t1 = std::max(y_anchor_tick_, cursor_) + s;
    const int r0 = std::min(row_of(y_anchor_pitch_), row_of(cursor_pitch_)) - top_row_;
    const int r1 = std::max(row_of(y_anchor_pitch_), row_of(cursor_pitch_)) - top_row_;
    c.fill(Rect{tick_x(l, t0), l.grid.y + r0 * l.row_h, tick_x(l, t1) - tick_x(l, t0), (r1 - r0 + 1) * l.row_h},
           th.selection_fill);
  }

  // Notes: the track's colour, paler for quieter notes, outlined in its deep shade on paper.
  // Selected notes are solid in the deep shade (pale in the dark).
  if (step_mode_) draw_step_pads(c, l, *clip);
  else for (const Note& n : clip->notes) {
    Rect r = note_rect(n.start, n.length, n.pitch);
    if (r.empty() || r.right() < l.grid.x || r.x > l.grid.right()) continue;
    const bool sel = contains(selection_, n.id);
    const Color fill = col.mix(th.tint_base, (127 - n.velocity) * 150 / 127);  // quieter: paler
    if (!n.enabled) {
      c.stroke_rect(r, sel ? 2 * line : line, sel ? deep : th.text_secondary);
    } else if (sel) {
      c.fill(r, deep);
    } else {
      c.fill(r, fill);
      if (!th.dark) c.stroke_rect(r, std::max(1, int(app_.u(1) + 0.5f)), deep);
    }
    if (n.num_locks > 0 || n.probability < 100 || n.glide) {
      const int d = std::max(2, int(app_.u(2.5f)));
      c.fill(Rect{r.x + d + line, r.y + (r.h - d) / 2, d, d}, sel ? fill : deep);
    }
  }

  // Keys (or note names, when folded to a scale; or the kit's sounds).
  if (kit) {
    c.fill(l.keys, th.name_column);
    const Font& kf = Font::get(FontFace::CondensedSemiBold, app_.u(14));
    const float sp = app_.u(0.3f);
    for (int r = 0; r < visible_rows && top_row_ + r < int(rows_.size()); ++r) {
      const int pitch = rows_[size_t(top_row_ + r)];
      const int y = l.grid.y + r * l.row_h;
      std::string name = caps(slot_label(track, pitch));
      while (name.size() > 1 && kf.measure(name.c_str(), sp) > l.keys.w - app_.u(12)) name.pop_back();
      c.text(kf, l.keys.x + app_.u(8), kf.baseline_in(y, l.row_h - line), name.c_str(), th.text, sp);
      c.fill(Rect{l.keys.x, y + l.row_h - line, l.keys.w, line}, th.grid_beat);
    }
  } else if (!fold_ && !step_mode_) {
    Rect keyboard = l.keys;
    keyboard.w -= marks_w;
    draw_piano_keys(c, PianoKeysLayout{keyboard, rows_[size_t(top_row_)], visible_rows, l.row_h, app_.scale_value()}, th);
  } else {
    c.fill(l.keys, th.name_column);
    for (int r = 0; r < visible_rows && top_row_ + r < int(rows_.size()); ++r) {
      const int pitch = rows_[size_t(top_row_ + r)];
      const int y = l.grid.y + r * l.row_h;
      const bool root = ((pitch - p.key) % 12 + 12) % 12 == 0;
      const Font& f = root ? Font::get(FontFace::CondensedBold, app_.u(12)) : label;
      std::string name = note_name(pitch);
      c.text(f, l.keys.right() - marks_w - app_.u(6) - f.measure(name.c_str()), f.baseline_in(y, l.row_h),
             name.c_str(), root ? th.text : th.text_secondary);
      c.hline(l.keys.x, l.keys.right(), y + l.row_h - 1, th.name_column_line);
    }
  }
  if (scale_on) {
    // Shape, not just hue: a full-height root bar, a short member tick, no mark outside the scale.
    const Rect marks{l.keys.right() - marks_w, l.keys.y, marks_w, l.keys.h};
    c.fill(marks, th.panel);
    for (int r = 0; r < visible_rows && top_row_ + r < int(rows_.size()); ++r) {
      const int pitch = rows_[size_t(top_row_ + r)];
      if (!scale.contains(pitch)) continue;
      const bool root = pitch % 12 == scale.root;
      const int h = root ? std::max(1, l.row_h - 2 * line) : std::max(2 * line, l.row_h / 3);
      const int w = root ? std::max(2, marks_w - 2 * line) : std::max(1, marks_w / 2);
      const Rect mark{marks.x + (marks.w - w) / 2, l.keys.y + r * l.row_h + (l.row_h - h) / 2, w, h};
      c.fill(mark.intersect(marks), root ? th.note_edge : th.text_secondary);
    }
  }
  // The column lies on the grid like a sheet: a soft shadow over the grid's edge.
  c.vline(l.keys.right() - 1, content.y, l.keys.bottom(), th.grid_bar);
  draw_shadow(c, l.keys.right(), l.grid.y, l.grid.h, int(app_.u(6)), false, th.shadow_strength * 3 / 4);

  // Cursor: viewfinder corners around the cell (grey while the lane below has the focus).
  {
    const int r = row_of(cursor_pitch_) - top_row_;
    if (r >= 0 && r < visible_rows) {
      const int gap = std::max(1, int(app_.u(1)));
      Rect cur{tick_x(l, cursor_) + 1, l.grid.y + r * l.row_h + gap, l.cell_w - 1, l.row_h - 2 * gap};
      const Rect saved = c.clip();
      c.set_clip(saved.intersect(Rect{l.grid.x, content.y, l.grid.w, content.h}));
      draw_brackets(c, cur, lane_focus_ ? th.grid_bar : th.text, app_.u(1));
      c.set_clip(saved);
    }
  }

  if (step_mode_) draw_step_status(c, l, *clip);
  else if (!l.lane.empty()) draw_lane(c, l, *clip);

  // Playhead: an ink line with a marker in the ruler.
  if (last_playhead_x_ >= 0) {
    const int top = last_playhead_x_ < ruler_right ? l.ruler.y + int(app_.u(2)) : l.grid.y;
    c.fill(Rect{last_playhead_x_, top, line, l.grid.bottom() + (step_mode_ ? 0 : l.lane.h) - top}, th.playhead_line);
    if (last_playhead_x_ < ruler_right)
      draw_marker(c, last_playhead_x_, l.ruler.y + int(app_.u(15)), int(app_.u(5)), th.playhead_line);
  }
}

void PianoRollView::draw_step_pads(Canvas& c, const Layout& l, const Clip& clip) {
  const Theme& th = app_.theme();
  const Tick g = snap();
  const int cols = (l.grid.w + l.cell_w - 1) / l.cell_w;
  const int rows = (l.grid.h + l.row_h - 1) / l.row_h;
  if (rows < 1 || cols < 1) return;
  // A small, temporary viewport projection, not a song model. Do not draw a held note as
  // enabled on every subsequent step. Multiple onsets in the same cell remain independently editable.
  struct Pad { const Note* note = nullptr; unsigned count = 0; };
  std::vector<Pad> pads(size_t(rows) * size_t(cols));
  int visible[128];
  std::fill(visible, visible + 128, -1);
  for (int i = 0; i < rows && top_row_ + i < int(rows_.size()); ++i) visible[rows_[size_t(top_row_ + i)]] = i;
  const Tick first = std::max<Tick>(0, scroll_ - g / 2);
  auto it = std::lower_bound(clip.notes.begin(), clip.notes.end(), first, [](const Note& n, Tick t) { return n.start < t; });
  for (; it != clip.notes.end(); ++it) {
    const Note& n = *it;
    if (n.start >= clip.length) break;  // shortening a loop hides later notes without deleting them
    const Tick at = step_at(n.start, g, clip.length);
    if (at < scroll_) continue;
    const int col = (at - scroll_) / g;
    if (col >= cols) break;
    if (n.pitch >= 128 || visible[n.pitch] < 0) continue;
    Pad& pad = pads[size_t(visible[n.pitch]) * cols + size_t(col)];
    ++pad.count;
    const Note* p = pad.note;
    if (!p || n.id == step_focus_ || (p->id != step_focus_ &&
        (std::abs(n.start - at) < std::abs(p->start - at) ||
         (std::abs(n.start - at) == std::abs(p->start - at) && n.id < p->id)))) pad.note = &n;
  }
  const Rect saved = c.clip();
  c.set_clip(saved.intersect(l.grid));
  const int colour = int(app_.project().tracks[size_t(app_.track())].colour);
  const Color ink = th.track_ink(colour), fill = th.track_fill(colour);
  const int line = std::max(1, int(app_.u(1))), gap = std::max(2, int(app_.u(2)));
  const Font& f = Font::get(FontFace::CondensedBold, app_.u(11));
  for (int row = 0; row < rows; ++row) for (int col = 0; col < cols; ++col) {
    const Pad& pad = pads[size_t(row) * cols + size_t(col)];
    if (!pad.note) continue;
    const Note& n = *pad.note;
    Rect r{l.grid.x + col * l.cell_w + gap, l.grid.y + row * l.row_h + gap,
           l.cell_w - 2 * gap, l.row_h - 2 * gap};
    const Color edge = n.enabled ? ink : th.text_secondary;
    if (n.enabled) {
      c.fill(r, fill);
      // The velocity bar remains legible in dark and light themes.
      const int w = std::max(line, (r.w - 2 * line) * drum_velocity(clip, n) / 127);
      c.fill(Rect{r.x + line, r.bottom() - 3 * line, w, 2 * line}, ink);
    } else c.hline(r.x + r.w / 3, r.right() - r.w / 3, r.y + r.h / 2, edge);
    c.stroke_rect(r, line, edge);
    const int y = f.baseline_in(r.y, r.h);
    if (n.num_locks) c.text(f, r.x + app_.u(3), y, "L", edge);
    if (pad.count > 1) {
      const std::string count = std::to_string(pad.count);
      c.text(f, r.right() - f.measure(count.c_str()) - app_.u(2), y, count.c_str(), edge);
    }
  }
  c.set_clip(saved);
}

void PianoRollView::draw_step_status(Canvas& c, const Layout& l, const Clip& clip) {
  const Theme& th = app_.theme();
  const int x = l.keys.x, y = l.lane.y, w = l.keys.w + l.lane.w, h = l.lane.h, line = std::max(1, int(app_.u(1)));
  const Font& title = Font::get(FontFace::CondensedBold, app_.u(15));
  const Font& detail = Font::get(FontFace::CondensedSemiBold, app_.u(13));
  const Note* n = step_note(clip);
  const Track& tr = app_.project().tracks[size_t(app_.track())];
  const bool kit = kit_track(tr);
  const std::string location = kit ? "BAR " + std::to_string(cursor_ / app_.project().bar_ticks() + 1) +
      "   PAD " + std::to_string(cursor_pitch_ - kKitFirstNote + 1) : note_name(cursor_pitch_);
  const std::string heading = std::string("STEP  ") + std::to_string(cursor_ / snap() + 1) + "     " +
      kStepGrids[step_grid_].name + "     " + location + "     " +
      (!n ? "Empty" : n->enabled ? "On" : "Off") + (kit ? "    " + slot_label(tr, cursor_pitch_) : "");
  const std::string detail_text = !n ? "A: add a trigger     X: step settings" :
      "Vel " + std::to_string(drum_velocity(clip, *n)) + "    Micro " + signed_ticks(n->start - cursor_) +
      "    Gate " + std::to_string(n->length) + " t    Chance " + std::to_string(n->probability) + "%" +
      "    Locks " + std::to_string(n->num_locks) + "/" + std::to_string(kMaxLocksPerNote);
  c.fill(Rect{x, y, w, h}, th.panel);
  c.fill(Rect{x, y, w, line}, th.grid_bar);
  c.text(title, x + app_.u(8), title.baseline_in(y + line, h / 2), heading.c_str(), th.text);
  c.text(detail, x + app_.u(8), detail.baseline_in(y + h / 2, h / 2), detail_text.c_str(), th.text_secondary);
}

void PianoRollView::step_pointer(const Layout& l, const Gesture& g, const Clip& clip) {
  const Rect area = app_.content_rect();
  if (!area.contains(g.x, g.y)) return;
  if (g.kind == Gesture::Wheel || g.kind == Gesture::Pan) {
    if (g.kind == Gesture::Pan) scroll_by(l, -float(g.dy) / l.row_h, -float(g.dx) / l.cell_w);
    else if (g.shift) scroll_by(l, 0, -g.wheel_y * 2);
    else scroll_by(l, -g.wheel_y * 3, g.wheel_x * 2);
    return;
  }
  // No action on button-down: a two-finger pan or a long press never adds a phantom trigger.
  if (g.kind != Gesture::Tap && g.kind != Gesture::LongPress) return;
  if (l.lane.contains(g.x, g.y) || l.lane_label.contains(g.x, g.y)) { open_step_settings(); return; }
  if (!l.ruler.contains(g.x, g.y) && g.y < l.grid.y) { set_step_mode(false); return; }
  if (l.grid.contains(g.x, g.y) || l.ruler.contains(g.x, g.y)) {
    const Tick at = tick_at(l, g.x) / snap() * snap();
    if (at < 0 || at >= clip.length) return;
    cursor_ = at;
  }
  const bool on_grid = l.grid.contains(g.x, g.y);
  if (on_grid || l.keys.contains(g.x, g.y)) {
    const int row = row_at(l, g.y);
    if (row < 0) return;
    cursor_pitch_ = rows_[size_t(row)];
  }
  if (on_grid) {
    if (g.kind == Gesture::LongPress || g.button == 2) open_step_settings();
    else if (!g.shift) toggle_step();
  }
  app_.invalidate(area);
}

void PianoRollView::draw_lane(Canvas& c, const Layout& l, const Clip& clip) {
  const Theme& th = app_.theme();
  const Color col = th.track_ink(int(app_.project().tracks[size_t(app_.track())].colour));
  const Tick s = snap();
  const Rect& r = l.lane;
  c.fill(l.lane_label, lane_focus_ ? th.chip : th.panel);
  c.fill(r, th.header);
  c.fill(Rect{l.lane_label.x, r.y, r.right() - l.lane_label.x, std::max(1, int(app_.u(1)))}, th.text);
  // The lane's name, spaced out if it fits, else tight, else shortened.
  const Font& f = Font::get(FontFace::CondensedSemiBold, app_.u(12));
  const float room = l.lane_label.w - app_.u(10);
  std::string name = caps(lane_name());
  const float sp = f.measure(name.c_str(), app_.u(kCapsSpacing)) <= room ? app_.u(kCapsSpacing) : 0;
  while (name.size() > 1 && f.measure(name.c_str(), sp) > room) name.pop_back();
  c.text(f, l.lane_label.x + app_.u(8), l.lane_label.y + int(app_.u(18)), name.c_str(), lane_focus_ ? th.text : th.text_secondary, sp);
  // Under it, the value at the cursor: the lane's, else the track's own.
  if (lane_ > 0) {
    const Track& tr = app_.project().tracks[size_t(app_.track())];
    const Lane* ln = clip.lane(ParamId(lane_));
    const float v = ln && !ln->points.empty() ? ln->value_at(cursor_) : app_.project().track_param(app_.track(), ParamId(lane_));
    const Font& vf = Font::get(FontFace::Regular, app_.u(11));
    std::string text = format_track_param(tr, ParamId(lane_), v);
    while (text.size() > 1 && vf.measure(text.c_str()) > room) text.pop_back();
    c.text(vf, l.lane_label.x + app_.u(8), l.lane_label.y + int(app_.u(34)), text.c_str(), th.text_secondary);
  }
  const Rect plot = Rect{r.x, r.y + int(app_.u(6)), r.w, r.h - int(app_.u(10))};
  float lo, hi;
  lane_range(lo, hi);
  auto y_of = [&](float v) { return plot.bottom() - int((v - lo) / (hi - lo) * plot.h); };
  const Tick right_tick = scroll_ + Tick(int64_t(r.w) * s / l.cell_w) + s;
  // Beat lines, faintly.
  const Tick bar = app_.project().bar_ticks(), beat = app_.project().beat_ticks();
  for (Tick t = scroll_ / beat * beat; t < right_tick; t += beat) {
    int x = tick_x(l, t);
    if (x >= r.x) c.vline(x, r.y + 1, r.bottom(), t % bar == 0 ? th.grid_beat : th.grid_step);
  }
  if (lane_ == 0) {
    // A bar per note, as tall as its velocity.
    const int w = std::max(2, int(app_.u(3)));
    for (const Note& n : clip.notes) {
      const int x = tick_x(l, n.start);
      if (x < r.x || x > r.right()) continue;
      const int y = y_of(n.velocity);
      c.fill(Rect{x + 1, y, w, plot.bottom() - y}, col);
      c.fill(Rect{x + 1 - w / 2, y - w / 2, 2 * w, w}, col);
    }
  } else {
    const Lane* lane = clip.lane(ParamId(lane_));
    if (!lane) {
      // No automation yet: the track's setting, as a flat line.
      const int y = y_of(app_.project().track_param(app_.track(), ParamId(lane_)));
      for (int x = r.x; x < r.right(); x += int(app_.u(6))) c.hline(x, std::min(r.right(), x + int(app_.u(3))), y, th.grid_bar);
    } else {
      int px = -1, py = 0;
      for (int x = r.x; x < r.right(); x += 2) {
        const Tick t = scroll_ + Tick(int64_t(x - r.x) * s / l.cell_w);
        if (t > clip.length) break;
        const int y = y_of(lane->value_at(t));
        if (px >= 0) c.line(float(px), float(py), float(x), float(y), col);
        px = x, py = y;
      }
      const int d = std::max(3, int(app_.u(3)));
      for (const LanePoint& pt : lane->points) {
        const int x = tick_x(l, pt.tick);
        if (x < r.x - d || x > r.right()) continue;
        c.fill(Rect{x - d, y_of(pt.value) - d, 2 * d, 2 * d}, col);
      }
    }
  }
  // Past the clip's end.
  const int end_x = tick_x(l, clip.length);
  if (end_x < r.right()) c.fill(Rect{std::max(end_x, r.x), r.y + 1, r.right() - std::max(end_x, r.x), r.h - 1}, th.clip_end_shade);
  // The cursor's column, when the lane has focus.
  if (lane_focus_) {
    const int x = tick_x(l, cursor_);
    draw_brackets(c, Rect{x + 1, r.y + int(app_.u(5)), l.cell_w - 1, r.h - int(app_.u(10))}, th.text, app_.u(1));
  }
}

// --- The pointer -------------------------------------------------------------------------------

int PianoRollView::row_at(const Layout& l, int y) const {
  if (y < l.grid.y || y >= l.grid.bottom()) return -1;
  const int r = top_row_ + (y - l.grid.y) / l.row_h;
  return r < int(rows_.size()) ? r : -1;
}

Tick PianoRollView::tick_at(const Layout& l, int x) const {
  return scroll_ + Tick(int64_t(x - l.grid.x) * snap() / l.cell_w);
}

Rect PianoRollView::cell_rect(Tick t, int pitch) const {
  const Layout l = layout();
  const int r = row_of(pitch) - top_row_;
  if (r < 0) return Rect{};
  return Rect{tick_x(l, t), l.grid.y + r * l.row_h, l.cell_w, l.row_h}.intersect(l.grid);
}

const Note* PianoRollView::note_at(const Layout& l, int x, int y, bool touch, bool& at_end) const {
  at_end = false;
  const Clip* clip = app_.open_clip();
  const int r = row_at(l, y);
  if (!clip || r < 0 || x < l.grid.x || x >= l.grid.right()) return nullptr;
  const int pitch = rows_[size_t(r)];
  // The right end takes a few pixels either side (a fingertip's worth for a finger), but never
  // more than a third of the note, so a short one can still be moved.
  const int reach = int(app_.u(touch ? 10 : 4));
  const Note* best = nullptr;
  for (const Note& n : clip->notes) {
    if (n.pitch != pitch) continue;
    const int x0 = tick_x(l, n.start), x1 = tick_x(l, n.start + n.length);
    const int end_w = std::min(reach, std::max(1, (x1 - x0) / 3));
    if (x < x0 || x >= x1 + end_w) continue;
    if (!best || n.start > best->start) {
      best = &n;
      at_end = x >= x1 - end_w;
    }
  }
  return best;
}

void PianoRollView::scroll_by(const Layout& l, float rows, float cells) {
  const Clip* clip = app_.open_clip();
  scroll_rows_ += rows;
  scroll_cells_ += cells;
  const int dr = int(scroll_rows_), dc = int(scroll_cells_);
  scroll_rows_ -= float(dr);
  scroll_cells_ -= float(dc);
  if (!dr && !dc) return;
  const int visible_rows = std::max(1, l.grid.h / l.row_h);
  top_row_ = std::max(0, std::min(top_row_ + dr, int(rows_.size()) - visible_rows));
  const Tick s = snap();
  const Tick last = clip ? std::max<Tick>(0, (clip->length - 1) / s * s) : 0;
  scroll_ = std::max<Tick>(0, std::min(last, scroll_ + Tick(dc) * s));
  app_.invalidate(app_.content_rect());
}

void PianoRollView::select_area(Tick t0, Tick t1, int pitch0, int pitch1, bool add) {
  const Clip* clip = app_.open_clip();
  if (!clip) return;
  if (!add) selection_.clear();
  for (const Note& n : clip->notes)
    if (n.pitch >= pitch0 && n.pitch <= pitch1 && n.start < t1 && n.start + n.length > t0 && !contains(selection_, n.id))
      selection_.push_back(n.id);
}

void PianoRollView::pointer_lane(const Layout& l, int x, int y, bool remove) {
  Clip* clip = app_.open_clip();
  if (!clip || l.lane.empty() || ((app_.session_roll_live() || app_.fill_roll()) && lane_ > 0)) return;
  const Tick s = snap();
  x = std::max(l.lane.x, std::min(l.lane.right() - 1, x));
  const Tick t = std::max<Tick>(0, tick_at(l, x) / s * s);
  if (t >= clip->length) return;
  cursor_ = t;
  float lo, hi;
  lane_range(lo, hi);
  // As drawn: the plot inside the strip, low values at the bottom.
  const Rect plot{l.lane.x, l.lane.y + int(app_.u(6)), l.lane.w, l.lane.h - int(app_.u(10))};
  const float frac = std::max(0.0f, std::min(1.0f, float(plot.bottom() - y) / float(std::max(1, plot.h))));
  const float v = lo + frac * (hi - lo);
  EditHistory& h = app_.history();
  if (lane_ == 0) {
    for (const Note& n : std::vector<Note>(clip->notes))
      if (n.start >= t && n.start < t + s) {
        Note copy = n;
        copy.velocity = remove ? 100 : uint8_t(std::max(1, std::min(127, int(v + 0.5f))));
        change_editor_note(clip->id, copy);
      }
  } else {
    const ParamId id = ParamId(lane_);
    Clip copy = *clip;
    Lane* lane = copy.lane(id);
    if (remove) {
      if (!lane) return;
      lane->remove_point(t);
      if (lane->points.empty()) copy.lanes.erase(copy.lanes.begin() + (lane - copy.lanes.data()));
    } else {
      if (!lane) {
        if (copy.lanes.size() >= size_t(kMaxLanesPerClip)) {
          app_.message("Up to 8 lanes per clip");
          return;
        }
        copy.lanes.push_back(Lane{id, {}});
        lane = &copy.lanes.back();
      }
      lane->set_point(t, v);
    }
    h.change_clip(copy);
  }
  app_.invalidate(app_.content_rect());
}

void PianoRollView::pointer_tap(const Layout& l, const Gesture& g) {
  // A finger's tap on an empty cell adds a note (a mouse adds it on the press).
  if (!pressed_empty_) return;
  pressed_empty_ = false;
  Clip* clip = app_.open_clip();
  const int r = row_at(l, g.y);
  if (!clip || r < 0) return;
  const Tick s = snap();
  const Tick t = std::max<Tick>(0, tick_at(l, g.x) / s * s);
  if (t >= clip->length) return;
  cursor_ = t;
  cursor_pitch_ = rows_[size_t(r)];
  if (const Note* overlap = snap_empty_cell()) {
    selection_ = {overlap->id};
    audition(overlap->pitch);
    app_.invalidate(app_.content_rect());
    return;
  }
  Note n;
  n.start = t;
  n.length = std::max<Tick>(1, std::min(last_length_, clip->length - t));
  n.pitch = uint8_t(cursor_pitch_);
  const uint32_t id = add_editor_note(clip->id, n);
  if (!id) return;
  selection_ = {id};
  tap_added_ = id;
  audition(cursor_pitch_);
  app_.invalidate(app_.content_rect());
}

void PianoRollView::finish_edit() {
  cancel_drum_quick();
  let_go();
  auto& history = app_.history();
  if (pointer_group_) history.end_group();
  if (lane_group_open_) history.end_group();
  history.end_gesture();
  pointer_group_ = lane_group_open_ = false;
  pressed_empty_ = pressed_lane_ = area_ = false;
  drag_ = Drag::None;
  drag_note_ = 0;
}

void PianoRollView::let_go() {
  if (key_held_ >= 0 && key_track_ >= 0 && key_track_ < int(app_.project().tracks.size()))
    app_.engine().live_note(key_track_, uint8_t(key_held_), 0);
  key_held_ = key_track_ = -1;
  key_mix_target_ = {};
}

void PianoRollView::pointer(const Gesture& g) {
  const Layout l = layout();
  const Rect content = app_.content_rect();
  EditHistory& h = app_.history();
  auto end_group = [&] {
    if (pointer_group_) h.end_group();
    pointer_group_ = false;
  };
  auto begin_group = [&] {
    if (!pointer_group_) h.begin_group();
    pointer_group_ = true;
  };
  Clip* clip = app_.open_clip();

  if (step_mode_ && clip) {
    step_pointer(l, g, *clip);
    return;
  }
  switch (g.kind) {
    case Gesture::Press: {
      pressed_empty_ = pressed_lane_ = false;
      drag_note_ = 0;
      if (!content.contains(g.x, g.y)) return;
      if (!clip) {  // nothing to edit yet: a one-bar clip, as A makes
        if (g.button != 1) return;
        if (app_.session_roll()) {
          if (app_.create_clip_in_session_roll()) app_.message("New Session clip");
          return;
        }
        const int track = app_.track();
        Tick at = 0;
        for (const Placement& pl : app_.project().tracks[size_t(track)].arrangement) at = std::max(at, pl.start + pl.length);
        h.add_clip(track, app_.project().bar_ticks(), app_.project().round_up_to_bar(at));
        app_.message("New clip");
        return;
      }
      const Tick s = snap();
      if (!l.lane.empty() && (l.lane.contains(g.x, g.y) || l.lane_label.contains(g.x, g.y))) {
        lane_focus_ = true;
        if (!l.lane.contains(g.x, g.y)) {
          app_.invalidate(content);
          return;
        }
        pressed_lane_ = true;
        begin_group();
        pointer_lane(l, g.x, g.y, g.button == 2);
        return;
      }
      if (lane_focus_) {
        lane_focus_ = false;
        app_.invalidate(content);
      }
      if (l.keys.contains(g.x, g.y)) {  // a key: its note, while held, as a MIDI keyboard's (playing or not)
        const int r = row_at(l, g.y);
        if (r >= 0) {
          let_go();
          cursor_pitch_ = input_pitch(rows_[size_t(r)]);
          if (!app_.session_roll_live()) {
            key_held_ = cursor_pitch_;
            key_track_ = app_.track();
            key_mix_target_ = app_.mix_input_target(key_track_);
            app_.engine().live_note(key_track_, uint8_t(key_held_), 100, key_mix_target_);
          }
          app_.invalidate(content);
        }
        return;
      }
      if (l.ruler.contains(g.x, g.y)) {  // the ruler: the cursor to that step, and playback, if playing
        const Tick t = std::max<Tick>(0, tick_at(l, g.x) / s * s);
        if (t < clip->length) {
          cursor_ = t;
          if (app_.engine().playing() && !app_.session_roll()) app_.play_from(cursor_song_position());
        }
        app_.invalidate(content);
        return;
      }
      if (!l.grid.contains(g.x, g.y)) return;
      const int r = row_at(l, g.y);
      if (r < 0) return;
      const Tick t = std::max<Tick>(0, tick_at(l, g.x) / s * s);
      bool at_end = false;
      const Note* n = note_at(l, g.x, g.y, g.touch(), at_end);
      cursor_pitch_ = rows_[size_t(r)];
      if (t < clip->length) cursor_ = t;
      if (n) {
        const uint32_t id = n->id;
        // A right-click, or the second of a double click: deleted (with the selection, if it's in it).
        if (g.button == 2 || (g.taps == 2 && id != tap_added_)) {
          const bool in_sel = contains(selection_, id);
          std::vector<uint32_t> ids = in_sel ? selection_ : std::vector<uint32_t>{id};
          h.begin_group();
          for (uint32_t i : ids)
            if (clip->find(i)) remove_editor_note(clip->id, i);
          h.end_group();
          for (uint32_t i : ids) selection_.erase(std::remove(selection_.begin(), selection_.end(), i), selection_.end());
          if (ids.size() > 1) app_.message("Deleted " + std::to_string(ids.size()) + " notes");
          tap_added_ = 0;
          app_.invalidate(content);
          return;
        }
        if (g.shift) {  // in the selection, or out of it again
          if (contains(selection_, id)) selection_.erase(std::find(selection_.begin(), selection_.end(), id));
          else selection_.push_back(id);
        } else if (!contains(selection_, id)) {
          selection_ = {id};
        }
        last_length_ = n->length;
        drag_note_ = id;
        drag_add_ = at_end;  // held for DragStart: its end, to change its length
        audition(n->pitch);
        tap_added_ = 0;
        app_.invalidate(content);
        return;
      }
      if (g.button == 2) {  // a right-click on an empty cell: nothing selected (a right-drag: an area)
        selection_.clear();
        app_.invalidate(content);
        return;
      }
      tap_added_ = 0;
      // An empty cell: a note, at once, from a mouse; a finger waits for its tap (it may be
      // scrolling). Shift: no note, the start of an area.
      if (g.touch() || g.shift || t >= clip->length) {
        pressed_empty_ = g.touch() && !g.shift;
        app_.invalidate(content);
        return;
      }
      if (const Note* overlap = snap_empty_cell()) {
        selection_ = {overlap->id};
        audition(overlap->pitch);
        app_.invalidate(content);
        return;
      }
      begin_group();
      Note nn;
      nn.start = t;
      nn.length = std::max<Tick>(1, std::min(last_length_, clip->length - t));
      nn.pitch = uint8_t(cursor_pitch_);
      const uint32_t id = add_editor_note(clip->id, nn);
      if (!id) return;
      selection_ = {id};
      tap_added_ = drag_note_ = id;
      drag_add_ = true;  // a drag from here draws its length
      audition(cursor_pitch_);
      app_.invalidate(content);
      return;
    }
    case Gesture::Tap:
      let_go();
      if (clip) pointer_tap(l, g);
      end_group();
      pressed_lane_ = false;
      return;
    case Gesture::LongPress:
      pressed_empty_ = false;  // a long press on an empty cell: an area, not a note
      return;
    case Gesture::DragStart: {
      drag_ = Drag::None;
      pressed_empty_ = false;
      if (key_held_ >= 0) {  // from key to key
        drag_ = Drag::Keys;
        return;
      }
      if (!clip || !content.contains(g.start_x, g.start_y)) return;
      if (pressed_lane_) {
        drag_ = Drag::Lane;
        return;
      }
      if (!l.grid.contains(g.start_x, g.start_y)) return;
      if (drag_note_ && clip->find(drag_note_)) {
        // The note it took hold of, with the rest of the selection if it's in it.
        drag_notes_.clear();
        const std::vector<uint32_t> ids = contains(selection_, drag_note_) ? selection_ : std::vector<uint32_t>{drag_note_};
        for (uint32_t id : ids)
          if (const Note* n = clip->find(id)) drag_notes_.push_back(*n);
        drag_ = drag_add_ ? Drag::Resize : Drag::Move;
        if (drag_ == Drag::Move) drag_pitch_rows_ = rows_;
        drag_dt_ = 0;
        drag_rows_ = 0;
        begin_group();
        return;
      }
      // Over empty cells: an area, from Shift or the right button (a plain press drew a note), or
      // a finger's long press; a finger otherwise scrolls.
      if (g.touch() && !g.long_press) {
        drag_ = Drag::Scroll;
        return;
      }
      drag_ = Drag::Area;
      drag_add_ = false;
      area_ = true;
      y_anchor_tick_ = std::max<Tick>(0, tick_at(l, g.start_x) / snap() * snap());
      const int r = row_at(l, g.start_y);
      y_anchor_pitch_ = r >= 0 ? rows_[size_t(r)] : cursor_pitch_;
      return;
    }
    case Gesture::Drag: {
      if (!clip) return;
      const Tick s = snap();
      switch (drag_) {
        case Drag::None:
          return;
        case Drag::Keys: {
          const int r = row_at(l, std::max(l.grid.y, std::min(l.grid.bottom() - 1, g.y)));
          if (r < 0 || key_held_ < 0) return;
          const int sounded = input_pitch(rows_[size_t(r)]);
          if (sounded == key_held_) return;
          app_.engine().live_note(key_track_, uint8_t(key_held_), 0);
          key_held_ = cursor_pitch_ = sounded;
          app_.engine().live_note(key_track_, uint8_t(key_held_), 100, key_mix_target_);
          app_.invalidate(content);
          return;
        }
        case Drag::Lane:
          pointer_lane(l, g.x, g.y, false);
          return;
        case Drag::Scroll:
          scroll_by(l, -float(g.dy) / l.row_h, -float(g.dx) / l.cell_w);
          return;
        case Drag::Area: {
          const int x = std::max(l.grid.x, std::min(l.grid.right() - 1, g.x));
          const int y = std::max(l.grid.y, std::min(l.grid.bottom() - 1, g.y));
          const Tick last = std::max<Tick>(0, (clip->length - 1) / s * s);
          cursor_ = std::max<Tick>(0, std::min(last, tick_at(l, x) / s * s));
          const int r = row_at(l, y);
          if (r >= 0) cursor_pitch_ = rows_[size_t(r)];
          app_.invalidate(content);
          return;
        }
        case Drag::Move:
        case Drag::Resize: {
          // Whole grid steps and rows from where it was taken hold of (notes off the grid stay off
          // it by as much).
          const int cells = int(std::floor(float(g.x - g.start_x) / l.cell_w + 0.5f));
          const int rows = -int(std::floor(float(g.y - g.start_y) / l.row_h + 0.5f));
          const Tick dt = Tick(cells) * s;
          if (drag_ == Drag::Resize) {
            if (dt == drag_dt_) return;
            drag_dt_ = dt;
            for (const Note& orig : drag_notes_) {
              if (!clip->find(orig.id)) continue;
              Note n = *clip->find(orig.id);
              n.length = std::max(std::min(orig.length, s), std::min(orig.length + dt, clip->length - orig.start));
              if (orig.id == drag_note_) last_length_ = n.length;
              change_editor_note(clip->id, n);
              clip = app_.open_clip();
            }
          } else {
            if (dt == drag_dt_ && rows == drag_rows_) return;
            bool time_ok = true;
            for (const Note& orig : drag_notes_)
              if (orig.start + dt < 0 || orig.start + orig.length + dt > clip->length) time_ok = false;
            const Tick use_dt = time_ok ? dt : drag_dt_;
            const bool pitch_changed = rows != drag_rows_;
            for (const Note& orig : drag_notes_) {
              if (!clip->find(orig.id)) continue;
              Note n = *clip->find(orig.id);
              n.start = orig.start + use_dt;
              // Fold can remove the source row after its last note moves. Use the same projection
              // for the entire gesture, even after a redraw; horizontal motion cannot retune it.
              // At zero vertical displacement restore the literal original, including borrowed tones.
              n.pitch = uint8_t(rows ? input_pitch(move_on_rows(drag_pitch_rows_, orig.pitch, rows)) : orig.pitch);
              change_editor_note(clip->id, n);
              clip = app_.open_clip();
            }
            drag_dt_ = use_dt;
            drag_rows_ = rows;
            if (const Note* held = clip->find(drag_note_)) {
              cursor_ = held->start / s * s;
              cursor_pitch_ = held->pitch;
              if (pitch_changed) audition(held->pitch);
            }
          }
          selection_.clear();
          for (const Note& orig : drag_notes_) selection_.push_back(orig.id);
          rebuild_rows();
          app_.invalidate(content);
          return;
        }
      }
      return;
    }
    case Gesture::DragEnd:
    case Gesture::Cancel: {
      if (drag_ == Drag::Area && clip && g.kind == Gesture::DragEnd) {
        const Tick s = snap();
        const Tick t0 = std::min(y_anchor_tick_, cursor_), t1 = std::max(y_anchor_tick_, cursor_) + s;
        const int p0 = std::min(y_anchor_pitch_, cursor_pitch_), p1 = std::max(y_anchor_pitch_, cursor_pitch_);
        select_area(t0, t1, p0, p1, drag_add_);
        app_.message(std::to_string(selection_.size()) + " selected");
      }
      area_ = false;
      drag_ = Drag::None;
      drag_note_ = 0;
      pressed_lane_ = false;
      let_go();
      end_group();
      app_.invalidate(content);
      return;
    }
    case Gesture::Wheel:
      if (!content.contains(g.x, g.y)) return;
      // Away from the user: up the rows (Shift, or a sideways wheel: back in time).
      if (g.shift) scroll_by(l, 0, -g.wheel_y * 2);
      else scroll_by(l, -g.wheel_y * 3, g.wheel_x * 2);
      return;
    case Gesture::Pan:
      if (content.contains(g.x, g.y)) scroll_by(l, -float(g.dy) / l.row_h, -float(g.dx) / l.cell_w);
      return;
    case Gesture::Pinch: {
      if (!content.contains(g.x, g.y) || g.scale <= 0) return;
      // Spread: a finer grid (the same cell width, so everything grows); pinched: coarser.
      pinch_ += std::log(g.scale);
      const float step = std::log(1.35f);
      int by = 0;
      while (pinch_ >= step) pinch_ -= step, ++by;
      while (pinch_ <= -step) pinch_ += step, --by;
      if (!by) return;
      const int was = snap_index_;
      snap_index_ = std::max(0, std::min(kNumSnaps - 1, snap_index_ + by));
      if (snap_index_ != was) {
        app_.message(std::string("Grid: ") + kSnaps[snap_index_].name);
        cursor_ = cursor_ / snap() * snap();
        keep_cursor_visible(layout());
        app_.invalidate(content);
      }
      return;
    }
  }
}

}  // namespace twill
