#include "model/Edit.h"

#include <algorithm>

namespace twill {

bool EditHistory::apply(const Edit& e) {
  switch (e.kind) {
    case Edit::Kind::AddNote: {
      Clip* c = p_.find_clip(e.clip_id);
      if (!c || c->find(e.note.id)) return false;
      c->notes.push_back(e.note);
      c->next_note_id = std::max(c->next_note_id, e.note.id + 1);
      c->sort();
      return true;
    }
    case Edit::Kind::RemoveNote: {
      Clip* c = p_.find_clip(e.clip_id);
      if (!c) return false;
      auto it = std::find_if(c->notes.begin(), c->notes.end(),
                             [&](const Note& n) { return n.id == e.note.id; });
      if (it == c->notes.end()) return false;
      c->notes.erase(it);
      return true;
    }
    case Edit::Kind::ChangeNote: {
      Clip* c = p_.find_clip(e.clip_id);
      Note* n = c ? c->find(e.note_after.id) : nullptr;
      if (!n) return false;
      *n = e.note_after;
      c->sort();
      return true;
    }
    case Edit::Kind::SetTrackParam:
      if (e.track < 0 || e.track >= int(p_.tracks.size())) return false;
      p_.set_track_param(e.track, e.param, e.after);
      return true;
    case Edit::Kind::SetTempo:
      p_.tempo = e.after;
      return true;
    case Edit::Kind::AddClip:
      if (!e.clip.id || e.clip.id == UINT32_MAX || p_.find_clip(e.clip.id)) return false;
      p_.clips.push_back(e.clip);
      if (!e.clip.session_only) p_.next_clip_id = std::max(p_.next_clip_id, e.clip.id + 1);
      return true;
    case Edit::Kind::RemoveClip: {
      if (session_ && session_->uses_clip(e.clip.id)) return false;
      for (const Track& track : p_.tracks)
        if (std::any_of(track.arrangement.begin(), track.arrangement.end(),
                        [&](const Placement& placement) { return placement.clip_id == e.clip.id; }))
          return false;
      auto it = std::find_if(p_.clips.begin(), p_.clips.end(),
                             [&](const Clip& c) { return c.id == e.clip.id; });
      if (it == p_.clips.end()) return false;
      p_.clips.erase(it);
      return true;
    }
    case Edit::Kind::ChangeClip: {
      Clip* c = p_.find_clip(e.clip_after.id);
      if (!c) return false;
      *c = e.clip_after;
      return true;
    }
    case Edit::Kind::SetSessionSlot: {
      if (!session_) return false;
      if (const ClipId id = e.slot_after.clip) {
        const Clip* clip = p_.find_clip(id);
        if (!clip || clip->loopLengthTicks() <= 0 || std::count_if(p_.clips.begin(), p_.clips.end(),
              [id](const Clip& candidate) { return candidate.id == id; }) != 1) return false;
      }
      return session_->set_slot(e.slot_key, e.slot_after);
    }
    case Edit::Kind::SetArrangement:
      if (e.track < 0 || e.track >= int(p_.tracks.size())) return false;
      p_.tracks[e.track].arrangement = e.placements_after;
      return true;
    case Edit::Kind::SetSwing: {
      const int v = int(e.after);
      p_.swing = v % 100;
      p_.swing_grid = SwingGrid(v / 100);
      return true;
    }
    case Edit::Kind::SetTimeSig: {
      const int v = int(e.after);
      p_.set_time_signature(v % 100, v / 100);
      return true;
    }
    case Edit::Kind::SetScaleLock:
      p_.scale_lock = e.after != 0;
      return true;
    case Edit::Kind::SetPerformanceAxis:
      p_.performance_axes = e.axes_after;
      return true;
    case Edit::Kind::SetKeyScale: {
      int v = int(e.after);
      p_.key = v % 12;
      p_.scale = ScaleType(v / 12);
      return true;
    }
    case Edit::Kind::SetProjectParam:
      p_.mix.set(e.param, e.after);
      return true;
    case Edit::Kind::MoveTrack: {
      const int n = int(p_.tracks.size()), from = int(e.before), to = int(e.after);
      if (from < 0 || from >= n || to < 0 || to >= n) return false;
      Track t = std::move(p_.tracks[size_t(from)]);
      p_.tracks.erase(p_.tracks.begin() + from);
      p_.tracks.insert(p_.tracks.begin() + to, std::move(t));
      return true;
    }
    case Edit::Kind::ChangeTrack: {
      if (e.track < 0 || e.track >= int(p_.tracks.size())) return false;
      Track t = e.track_after;
      const Track& current = p_.tracks[size_t(e.track)];
      t.arrangement = current.arrangement;
      t.session_id = current.session_id;
      t.session_reset = current.session_reset + (e.track_before.session_reset != e.track_after.session_reset);
      p_.tracks[size_t(e.track)] = std::move(t);
      return true;
    }
    case Edit::Kind::SetTrackFlags: {
      if (e.track < 0 || e.track >= int(p_.tracks.size())) return false;
      int v = int(e.after);
      Track& t = p_.tracks[e.track];
      t.mute = v & 1;
      t.solo = (v >> 1) & 1;
      t.voices = v >> 2;
      return true;
    }
  }
  return false;
}

Edit EditHistory::inverse(const Edit& e) {
  Edit inv = e;
  switch (e.kind) {
    case Edit::Kind::AddNote: inv.kind = Edit::Kind::RemoveNote; break;
    case Edit::Kind::RemoveNote: inv.kind = Edit::Kind::AddNote; break;
    case Edit::Kind::ChangeNote:
      inv.note = e.note_after;
      inv.note_after = e.note;
      break;
    case Edit::Kind::SetTrackParam:
    case Edit::Kind::SetTempo:
    case Edit::Kind::SetKeyScale:
    case Edit::Kind::SetScaleLock:
    case Edit::Kind::SetSwing:
    case Edit::Kind::SetTimeSig:
    case Edit::Kind::SetTrackFlags:
    case Edit::Kind::SetProjectParam:
    case Edit::Kind::MoveTrack:
      inv.before = e.after;
      inv.after = e.before;
      break;
    case Edit::Kind::AddClip: inv.kind = Edit::Kind::RemoveClip; break;
    case Edit::Kind::RemoveClip: inv.kind = Edit::Kind::AddClip; break;
    case Edit::Kind::ChangeClip:
      inv.clip = e.clip_after;
      inv.clip_after = e.clip;
      break;
    case Edit::Kind::SetSessionSlot:
      std::swap(inv.slot_before, inv.slot_after);
      break;
    case Edit::Kind::SetPerformanceAxis:
      std::swap(inv.axes_before, inv.axes_after);
      break;
    case Edit::Kind::SetArrangement:
      inv.placements = e.placements_after;
      inv.placements_after = e.placements;
      break;
    case Edit::Kind::ChangeTrack:
      inv.track_before = e.track_after;
      inv.track_after = e.track_before;
      break;
  }
  return inv;
}

void EditHistory::record(const Edit& e) {
  redo_.clear();
  ++revision_;
  if (group_depth_ > 0) {
    if (!open_group_started_) {
      undo_.emplace_back();
      open_group_started_ = true;
    }
    undo_.back().push_back(e);
    last_mergeable_ = false;
    return;
  }
  bool mergeable = e.kind == Edit::Kind::SetTrackParam || e.kind == Edit::Kind::SetTempo ||
                   e.kind == Edit::Kind::SetProjectParam || e.kind == Edit::Kind::SetSwing ||
                   e.kind == Edit::Kind::SetTimeSig;
  if (mergeable && last_mergeable_ && !undo_.empty() && undo_.back().size() == 1) {
    Edit& last = undo_.back()[0];
    if (last.kind == e.kind && last.track == e.track && last.param == e.param) {
      last.after = e.after;
      return;
    }
  }
  undo_.push_back(Group{e});
  last_mergeable_ = mergeable;
}

uint32_t EditHistory::add_note(uint32_t clip_id, Note note) {
  Clip* c = p_.find_clip(clip_id);
  if (!c) return 0;
  note.id = c->next_note_id;
  Edit e = Edit::of(Edit::Kind::AddNote);
  e.clip_id = clip_id;
  e.note = note;
  if (!apply(e)) return 0;
  record(e);
  return note.id;
}

bool EditHistory::remove_note(uint32_t clip_id, uint32_t note_id) {
  Clip* c = p_.find_clip(clip_id);
  const Note* n = c ? c->find(note_id) : nullptr;
  if (!n) return false;
  Edit e = Edit::of(Edit::Kind::RemoveNote);
  e.clip_id = clip_id;
  e.note = *n;
  apply(e);
  record(e);
  return true;
}

bool EditHistory::change_note(uint32_t clip_id, const Note& updated) {
  Clip* c = p_.find_clip(clip_id);
  const Note* n = c ? c->find(updated.id) : nullptr;
  if (!n) return false;
  if (*n == updated) return true;
  Edit e = Edit::of(Edit::Kind::ChangeNote);
  e.clip_id = clip_id;
  e.note = *n;
  e.note_after = updated;
  apply(e);
  record(e);
  return true;
}

void EditHistory::set_track_param(int track, ParamId id, float value) {
  if (track < 0 || track >= int(p_.tracks.size())) return;
  Edit e = Edit::of(Edit::Kind::SetTrackParam);
  e.track = track;
  e.param = id;
  e.before = p_.track_param(track, id);
  Edit change = e;
  change.after = value;
  apply(change);
  e.after = p_.track_param(track, id);  // after clamping
  if (e.after == e.before) return;
  record(e);
}

void EditHistory::set_tempo(float bpm) {
  bpm = std::min(300.0f, std::max(20.0f, bpm));
  if (bpm == p_.tempo) return;
  Edit e = Edit::of(Edit::Kind::SetTempo);
  e.before = p_.tempo;
  e.after = bpm;
  apply(e);
  record(e);
}

void EditHistory::set_project_param(ParamId id, float value) {
  Edit e = Edit::of(Edit::Kind::SetProjectParam);
  e.param = id;
  e.before = p_.mix.get(id);
  MixSettings probe = p_.mix;
  probe.set(id, value);
  e.after = probe.get(id);  // after clamping
  if (e.after == e.before) return;
  apply(e);
  record(e);
}

void EditHistory::set_key_scale(int key, ScaleType scale) {
  if (int(scale) >= int(ScaleType::kCount)) scale = ScaleType::Chromatic;
  Edit e = Edit::of(Edit::Kind::SetKeyScale);
  e.before = float(p_.key + 12 * int(p_.scale));
  e.after = float(((key % 12) + 12) % 12 + 12 * int(scale));
  if (e.before == e.after) return;
  apply(e);
  record(e);
}

void EditHistory::set_scale_lock(bool locked) {
  if (locked == p_.scale_lock) return;
  Edit e = Edit::of(Edit::Kind::SetScaleLock);
  e.before = float(p_.scale_lock);
  e.after = float(locked);
  apply(e);
  record(e);
}

bool EditHistory::set_performance_axis(int axis, PerformanceTarget target) {
  Edit e = Edit::of(Edit::Kind::SetPerformanceAxis);
  e.axes_before = e.axes_after = p_.performance_axes;
  if (!e.axes_after.assign(axis, target)) return false;
  apply(e);
  record(e);
  return true;
}

void EditHistory::set_swing(int swing, SwingGrid grid) {
  swing = std::max(kSwingStraight, std::min(kSwingMax, swing));
  Edit e = Edit::of(Edit::Kind::SetSwing);
  e.before = float(p_.swing + 100 * int(p_.swing_grid));
  e.after = float(swing + 100 * int(grid));
  if (e.before == e.after) return;
  apply(e);
  record(e);
}

void EditHistory::set_time_signature(int num, int den) {
  Project clamped;
  clamped.set_time_signature(num, den);
  Edit e = Edit::of(Edit::Kind::SetTimeSig);
  e.before = float(p_.time_sig_num + 100 * p_.time_sig_den);
  e.after = float(clamped.time_sig_num + 100 * clamped.time_sig_den);
  if (e.before == e.after) return;
  apply(e);
  record(e);
}

void EditHistory::set_track_flags(int track, bool mute, bool solo, int voices) {
  if (track < 0 || track >= int(p_.tracks.size())) return;
  const Track& t = p_.tracks[track];
  voices = std::max(0, std::min(voices, kMaxVoicesPerTrack));  // 0 is legato
  Edit e = Edit::of(Edit::Kind::SetTrackFlags);
  e.track = track;
  e.before = float(int(t.mute) | int(t.solo) << 1 | t.voices << 2);
  e.after = float(int(mute) | int(solo) << 1 | voices << 2);
  if (e.before == e.after) return;
  apply(e);
  record(e);
}

void EditHistory::change_track(int track, const Track& updated) {
  if (track < 0 || track >= int(p_.tracks.size())) return;
  Track before = p_.tracks[size_t(track)];
  Track after = updated;
  if (after.session_id != before.session_id) after.session_reset = before.session_reset;
  after.arrangement = before.arrangement;
  if (after == before && after.session_reset == before.session_reset) return;
  before.arrangement.clear();  // not needed in the undo record
  after.arrangement.clear();
  Edit e = Edit::of(Edit::Kind::ChangeTrack);
  e.track = track;
  e.track_before = std::move(before);
  e.track_after = std::move(after);
  apply(e);
  record(e);
}

ClipId EditHistory::reserve_clip_id() {
  ClipId id = std::max(p_.next_clip_id, next_authored_clip_id_);
  while (id != UINT32_MAX && p_.find_clip(id)) ++id;
  if (id == UINT32_MAX) return 0;
  next_authored_clip_id_ = id + 1;
  return id;
}

uint32_t EditHistory::add_clip(int track, Tick length, Tick place_at) {
  if (track < 0 || track >= int(p_.tracks.size())) return 0;
  Edit add = Edit::of(Edit::Kind::AddClip);
  add.clip.id = reserve_clip_id();
  if (!add.clip.id) return 0;
  add.clip.track = track;
  add.clip.length = std::max<Tick>(1, length);
  std::vector<Placement> placements = p_.tracks[track].arrangement;
  placements.push_back(Placement{place_at, add.clip.id, 0, add.clip.length});
  std::sort(placements.begin(), placements.end(),
            [](const Placement& a, const Placement& b) { return a.start < b.start; });
  if (!apply(add)) return 0;
  begin_group();
  record(add);
  set_arrangement(track, placements);
  end_group();
  return add.clip.id;
}

ClipId EditHistory::create_session_clip(SessionSlotKey key, Tick loop_length, ClipId duplicate) {
  const auto before = session_ ? session_->slot(key) : std::nullopt;
  if (!before) return 0;
  const int track = session_->track_index(p_, session_->column_for_track(key.track));
  if (track < 0) return 0;
  const auto* source = duplicate ? p_.find_clip(duplicate) : nullptr;
  if (duplicate && (!source || std::count_if(p_.clips.begin(), p_.clips.end(),
      [duplicate](const Clip& clip) { return clip.id == duplicate; }) != 1)) return 0;

  Clip content;
  if (source) content = *source;
  else content.length = std::max<Tick>(1, loop_length);
  return write_session_clip(key, *before, std::move(content));
}

ClipId EditHistory::write_session_clip(SessionSlotKey key, SessionSlot expected, Clip content) {
  const auto before = session_ ? session_->slot(key) : std::nullopt;
  if (!before || !(*before == expected)) return 0;
  const int track = session_->track_index(p_, session_->column_for_track(key.track));
  if (track < 0 || content.loopLengthTicks() <= 0) return 0;
  content.track = track;
  content.session_only = true;
  Edit bind = Edit::of(Edit::Kind::SetSessionSlot);
  bind.slot_key = key;
  bind.slot_before = *before;
  return install_clip(std::move(content), std::move(bind));
}

ClipId EditHistory::write_arrangement_clip(int track, Placement geometry,
                                         const std::optional<Placement>& expected, Clip content) {
  if (track < 0 || track >= int(p_.tracks.size()) || content.loopLengthTicks() <= 0 ||
      geometry.start < 0 || geometry.offset < 0 || geometry.length <= 0 ||
      int64_t(geometry.start) + geometry.length > INT32_MAX ||
      int64_t(geometry.offset) + geometry.length > INT32_MAX) return 0;

  Edit bind = Edit::of(Edit::Kind::SetArrangement);
  bind.track = track;
  bind.placements = p_.tracks[track].arrangement;
  bind.placements_after = bind.placements;
  auto& placements = bind.placements_after;
  size_t placement_index;
  if (expected) {
    const auto original = std::find(placements.begin(), placements.end(), *expected);
    if (original == placements.end() || geometry.start != original->start ||
        geometry.offset != original->offset || geometry.length != original->length) return 0;
    placement_index = size_t(original - placements.begin());
  } else {
    for (const Placement& other : placements)
      if (geometry.start < int64_t(other.start) + other.length &&
          other.start < int64_t(geometry.start) + geometry.length) return 0;
    const auto it = std::lower_bound(placements.begin(), placements.end(), geometry.start,
        [](const Placement& placement, Tick tick) { return placement.start < tick; });
    placement_index = size_t(it - placements.begin());
    placements.insert(it, geometry);
  }
  content.track = track;
  content.session_only = false;
  return install_clip(std::move(content), std::move(bind), placement_index);
}

ClipId EditHistory::install_clip(Clip content, Edit bind, size_t placement_index) {
  const ClipId id = reserve_clip_id();
  if (!id) return 0;
  content.id = id;
  Edit add = Edit::of(Edit::Kind::AddClip);
  add.clip = content;
  std::vector<Placement> placements;
  const bool is_slot = bind.kind == Edit::Kind::SetSessionSlot;
  if (is_slot) {
    bind.slot_after = {id, false};
  } else {
    bind.placements_after[placement_index].clip_id = id;
    placements = bind.placements_after;
  }
  Group group;
  group.reserve(2);
  group.push_back(std::move(add));
  group.push_back(std::move(bind));
  if (undo_.size() == undo_.capacity())
    undo_.reserve(undo_.size() + std::max<size_t>(1, undo_.size()));
  if (p_.clips.size() == p_.clips.capacity())
    p_.clips.reserve(p_.clips.size() + std::max<size_t>(1, p_.clips.size()));

  // Everything that can allocate is prepared before changing either reference or content.
  const Edit& attach = group.back();
  if (is_slot && !session_->set_slot(attach.slot_key, attach.slot_after)) return 0;
  const bool persistent = !content.session_only;
  p_.clips.push_back(std::move(content));
  if (!is_slot) p_.tracks[attach.track].arrangement.swap(placements);
  if (persistent) p_.next_clip_id = std::max(p_.next_clip_id, id + 1);
  undo_.push_back(std::move(group));
  redo_.clear();
  group_depth_ = 0;
  gesture_ = open_group_started_ = last_mergeable_ = false;
  ++revision_;
  return id;
}

bool EditHistory::set_session_slot(SessionSlotKey key, SessionSlot slot) {
  const auto before = session_ ? session_->slot(key) : std::nullopt;
  if (!before) return false;
  if (*before == slot) return true;
  Edit edit = Edit::of(Edit::Kind::SetSessionSlot);
  edit.slot_key = key;
  edit.slot_before = *before;
  edit.slot_after = slot;
  if (!apply(edit)) return false;
  record(edit);
  return true;
}

bool EditHistory::set_clip_loop_length(ClipId id, Tick length) {
  const auto* clip = p_.find_clip(id);
  if (!clip || length <= 0) return false;
  Clip updated = *clip;
  updated.length = length;
  return change_clip(updated);
}

bool EditHistory::change_clip(const Clip& updated) {
  Clip* c = p_.find_clip(updated.id);
  if (!c) return false;
  if (*c == updated) return true;
  Edit e = Edit::of(Edit::Kind::ChangeClip);
  e.clip = *c;
  e.clip_after = updated;
  apply(e);
  record(e);
  return true;
}

void EditHistory::set_arrangement(int track, std::vector<Placement> placements) {
  if (track < 0 || track >= int(p_.tracks.size())) return;
  std::sort(placements.begin(), placements.end(),
            [](const Placement& a, const Placement& b) { return a.start < b.start; });
  if (placements == p_.tracks[track].arrangement) return;
  Edit e = Edit::of(Edit::Kind::SetArrangement);
  e.track = track;
  e.placements = p_.tracks[track].arrangement;
  e.placements_after = std::move(placements);
  apply(e);
  record(e);
}

void EditHistory::move_track(int from, int to) {
  const int n = int(p_.tracks.size());
  if (from < 0 || from >= n || to < 0 || to >= n || from == to) return;
  Edit e = Edit::of(Edit::Kind::MoveTrack);
  e.before = float(from);
  e.after = float(to);
  apply(e);
  record(e);
}

void EditHistory::clear_track(int track) {
  if (track < 0 || track >= int(p_.tracks.size())) return;
  Track fresh;
  fresh.name = "Synth";  // a fresh track is a synth, wherever it sits
  fresh.colour = p_.tracks[size_t(track)].colour;
  fresh.session_id = p_.tracks[size_t(track)].session_id;
  fresh.session_reset = p_.tracks[size_t(track)].session_reset;
  begin_group();
  const int column = session_ ? session_->column_for_track(fresh.session_id) : -1;
  if (column >= 0) {
    for (int row = 0; row < SessionGrid::kScenes; ++row)
      set_session_slot(session_->slot_key(row, column), {});
  } else {
    ++fresh.session_reset;
  }
  set_arrangement(track, {});
  change_track(track, fresh);
  end_group();
}

void EditHistory::begin_group() {
  if (group_depth_++ == 0) open_group_started_ = false;
}

void EditHistory::end_group() {
  if (group_depth_ > 0) --group_depth_;
}

bool EditHistory::undo_removes_session_clip(const SessionGrid& grid) const {
  if (undo_.empty()) return false;
  return std::any_of(undo_.back().begin(), undo_.back().end(), [&](const Edit& edit) {
    return edit.kind == Edit::Kind::AddClip && grid.uses_clip(edit.clip.id);
  });
}

bool EditHistory::replay(const Group& group, bool reverse) {
  const auto at = [&](size_t step) -> const Edit& { return group[reverse ? group.size() - 1 - step : step]; };
  for (size_t step = 0; step < group.size(); ++step) {
    if (reverse ? apply(inverse(at(step))) : apply(at(step))) continue;
    // A reference can block deletion. Restore any changes earlier in the group
    // before returning, and leave the group on its original history stack.
    while (step > 0) {
      --step;
      if (reverse) apply(at(step));
      else apply(inverse(at(step)));
    }
    return false;
  }
  return true;
}

bool EditHistory::undo() {
  // Whatever was open is over: an edit after this starts a group of its own, not the one below.
  group_depth_ = 0;
  gesture_ = false;
  open_group_started_ = false;
  if (undo_.empty() || !replay(undo_.back(), true)) return false;
  Group g = std::move(undo_.back());
  undo_.pop_back();
  redo_.push_back(std::move(g));
  last_mergeable_ = false;
  ++revision_;
  return true;
}

bool EditHistory::redo() {
  group_depth_ = 0;
  gesture_ = false;
  open_group_started_ = false;
  if (redo_.empty() || !replay(redo_.back(), false)) return false;
  Group g = std::move(redo_.back());
  redo_.pop_back();
  undo_.push_back(std::move(g));
  last_mergeable_ = false;
  ++revision_;
  return true;
}

}  // namespace twill
