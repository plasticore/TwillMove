#include "model/Edit.h"

#include <algorithm>
#include <unordered_set>

namespace twill {

struct SongChange {
  uint64_t epoch;
  std::vector<SongSection> before, after;
};

struct SongAppendRecord {
  struct Target {
    int index;
    uint64_t track, reset;
    std::vector<Placement> before, after;
    uint64_t structure_track = 0;  // Arrangement also owns tracks outside the eight Session columns.
  };
  uint64_t epoch = 0;
  ClipId next_before = 1, next_after = 1;
  std::vector<Clip> clips;  // fresh, ascending IDs; never aliases the Session library
  std::vector<Target> targets;
  std::vector<PerformanceAction> actions_before, actions_after;
};

// Edit by stable identity in an installed Session. Arrangement-only routing may
// use the legacy track index when neither the record nor current track has an ID.
// The app clears history on project replacement, and moves undo/redo in order.
Track* EditHistory::resolve_authored_track(const Edit& e, bool allow_uninstalled) {
  const uint64_t epoch = session_ ? session_->epoch : 0;
  if (e.slot_key.epoch != epoch || (session_ && !epoch && !allow_uninstalled)) return nullptr;
  if (!e.slot_key.track)
    return !epoch && e.track >= 0 && e.track < int(p_.tracks.size()) &&
           !p_.tracks[size_t(e.track)].session_id ? &p_.tracks[size_t(e.track)] : nullptr;
  if (session_ && !epoch) return nullptr;  // the grid cannot own identities yet
  Track* target = nullptr;
  for (Track& track : p_.tracks) {
    if (track.session_id != e.slot_key.track) continue;
    if (target) return nullptr;
    target = &track;
  }
  return target;
}

namespace {
bool is_insert_edit(Edit::Kind kind) {
  return kind == Edit::Kind::SetTrackInsertFx || kind == Edit::Kind::SetGroupInsertFx ||
         kind == Edit::Kind::SetMasterInsertFx;
}

bool insert_topology_changed(const InsertFxSettings& a, const InsertFxSettings& b) {
  return a.type != b.type || a.bypass != b.bypass;
}

// Nonzero only for one numeric field. Independent automation/locks don't address these IDs.
unsigned insert_numeric_field(const InsertFxSettings& a, const InsertFxSettings& b) {
  if (insert_topology_changed(a, b)) return 0;
  const unsigned bits = unsigned(a.low_db != b.low_db) |
      (unsigned(a.mid_db != b.mid_db) << 1) | (unsigned(a.high_db != b.high_db) << 2) |
      (unsigned(a.threshold_db != b.threshold_db) << 3) | (unsigned(a.ratio != b.ratio) << 4) |
      (unsigned(a.bus_comp != b.bus_comp) << 5) | (unsigned(a.bus_attack != b.bus_attack) << 6);
  return bits && !(bits & (bits - 1)) ? bits : 0;
}
}  // namespace

InsertFxSettings* EditHistory::resolve_insert_fx(const Edit& e) {
  if (e.slot_key.epoch != (session_ ? session_->epoch : 0)) return nullptr;
  if (e.kind == Edit::Kind::SetMasterInsertFx) return &p_.master_insert;
  if (e.kind == Edit::Kind::SetGroupInsertFx)
    return e.track >= 1 && e.track <= kMixGroupCount ? &p_.group_inserts[size_t(e.track - 1)] : nullptr;
  if (e.kind != Edit::Kind::SetTrackInsertFx || !e.mix_track_identity) return nullptr;
  Track* target = nullptr;
  for (auto& t : p_.tracks) {
    if (t.mix_track_id != e.mix_track_identity) continue;
    if (target) return nullptr;  // ambiguous copied identity, not an editable live target
    target = &t;
  }
  return target && track_supports_insert_fx(*target) ? &target->insert_fx : nullptr;
}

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
        if (fill_row_for_scene(e.slot_key.scene) >= 0) {
          if (!clip->session_only || clip->track < 0 || clip->track >= int(p_.tracks.size()) ||
              p_.tracks[clip->track].session_id != e.slot_key.track) return false;
          for (const Track& t : p_.tracks)
            if (std::any_of(t.arrangement.begin(), t.arrangement.end(),
                            [id](const Placement& placement) { return placement.clip_id == id; })) return false;
        }
      }
      return session_->set_slot(e.slot_key, e.slot_after);
    }
    case Edit::Kind::SetFillBars:
      return session_ && session_->epoch == e.slot_key.epoch && session_->set_fill_bars(e.track, uint8_t(e.after));
    case Edit::Kind::SetSong: {
      const auto& s = *e.song_change;
      if (!session_ || session_->epoch != s.epoch ||
          session_->song != (e.after ? s.before : s.after)) return false;
      session_->song = e.after ? s.after : s.before;
      ++session_->generation;
      return true;
    }
    case Edit::Kind::AppendSong:
      return apply_song_append(*e.song_append, e.after != 0);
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
      // Apply the same permutation to authored-track coordinates. Placements and
      // Session slots still reference the same Clip IDs, including shared clips.
      for (Clip& clip : p_.clips) {
        if (clip.track == from) clip.track = to;
        else if (from < to && from < clip.track && clip.track <= to) --clip.track;
        else if (to < from && to <= clip.track && clip.track < from) ++clip.track;
      }
      return true;
    }
    case Edit::Kind::SetTrackPerformanceArp: {
      Track* target = resolve_authored_track(e);
      if (!target || target->performance_arp != e.track_before.performance_arp ||
          !perf_arp_valid(e.track_after.performance_arp)) return false;
      target->performance_arp = e.track_after.performance_arp;
      return true;
    }
    case Edit::Kind::SetTrackMixGroup: {
      Track* t = resolve_authored_track(e, true);
      if (!t || t->mix_group != e.before || e.after < 0 || e.after > kMixGroupCount ||
          (e.after != 0 && !track_supports_mix_group(*t))) return false;
      t->mix_group = uint8_t(e.after);
      return true;
    }
    case Edit::Kind::SetMixGroup: {
      if ((session_ && session_->epoch != e.slot_key.epoch) || e.track < 1 || e.track > kMixGroupCount ||
          !mix_group_valid(e.group_after)) return false;
      auto& group = p_.mix_groups[size_t(e.track - 1)];
      if (group != e.group_before) return false;
      group = e.group_after;
      return true;
    }
    case Edit::Kind::SetTrackInsertFx:
    case Edit::Kind::SetGroupInsertFx:
    case Edit::Kind::SetMasterInsertFx: {
      auto* target = resolve_insert_fx(e);
      if (!target || *target != e.insert_before || !insert_fx_valid(e.insert_after) ||
          (e.kind == Edit::Kind::SetTrackInsertFx && uses_bus_comp(e.insert_after))) return false;
      *target = e.insert_after;
      return true;
    }
    case Edit::Kind::ChangeTrack: {
      if (e.track < 0 || e.track >= int(p_.tracks.size()) || e.track_after.mix_group > kMixGroupCount ||
          (e.track_after.mix_group && !track_supports_mix_group(e.track_after)) ||
          !insert_fx_valid(e.track_after.insert_fx) || uses_bus_comp(e.track_after.insert_fx) ||
          (has_insert_fx_settings(e.track_after.insert_fx) && !track_supports_insert_fx(e.track_after))) return false;
      Track t = e.track_after;
      const Track& current = p_.tracks[size_t(e.track)];
      t.arrangement = current.arrangement;
      t.session_id = current.session_id;
      t.session_reset = current.session_reset + (e.track_before.session_reset != e.track_after.session_reset);
      t.mix_track_id = current.mix_track_id;
      t.mix_source_reset = current.mix_source_reset + e.reset_mix_source;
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
    case Edit::Kind::SetFillBars:
    case Edit::Kind::SetSong:
    case Edit::Kind::AppendSong:
    case Edit::Kind::SetTrackMixGroup:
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
    case Edit::Kind::SetMixGroup:
      std::swap(inv.group_before, inv.group_after);
      break;
    case Edit::Kind::SetTrackInsertFx:
    case Edit::Kind::SetGroupInsertFx:
    case Edit::Kind::SetMasterInsertFx:
      std::swap(inv.insert_before, inv.insert_after);
      break;
    case Edit::Kind::SetPerformanceAxis:
      std::swap(inv.axes_before, inv.axes_after);
      break;
    case Edit::Kind::SetArrangement:
      inv.placements = e.placements_after;
      inv.placements_after = e.placements;
      break;
    case Edit::Kind::SetTrackPerformanceArp:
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
  if (is_insert_edit(e.kind)) {
    if (e.insert_gesture && last_mergeable_ && !undo_.empty() && undo_.back().size() == 1) {
      Edit& last = undo_.back()[0];
      if (last.kind == e.kind && last.insert_gesture == e.insert_gesture && last.track == e.track &&
          last.mix_track_identity == e.mix_track_identity && last.slot_key.epoch == e.slot_key.epoch &&
          last.insert_after == e.insert_before &&
          insert_numeric_field(last.insert_before, last.insert_after) ==
              insert_numeric_field(e.insert_before, e.insert_after)) {
        last.insert_after = e.insert_after;
        if (last.insert_before == last.insert_after) {
          undo_.pop_back();  // dragging back to the original value leaves no empty undo step
          last_mergeable_ = false;
        }
        return;
      }
    }
    undo_.push_back(Group{e});
    last_mergeable_ = e.insert_gesture != 0;
    return;
  }
  bool mergeable = e.kind == Edit::Kind::SetTrackParam || e.kind == Edit::Kind::SetTempo ||
                   e.kind == Edit::Kind::SetProjectParam || e.kind == Edit::Kind::SetSwing ||
                   e.kind == Edit::Kind::SetTimeSig ||
                   (e.kind == Edit::Kind::SetMixGroup && e.param != kParamNone);
  if (mergeable && last_mergeable_ && !undo_.empty() && undo_.back().size() == 1) {
    Edit& last = undo_.back()[0];
    if (last.kind == e.kind && last.track == e.track && last.param == e.param &&
        last.slot_key.epoch == e.slot_key.epoch) {
      if (e.kind == Edit::Kind::SetMixGroup) last.group_after = e.group_after;
      else last.after = e.after;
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

bool EditHistory::set_track_performance_arp(int track, const PerfArpSettings& settings) {
  if (track < 0 || track >= int(p_.tracks.size()) || !perf_arp_valid(settings)) return false;
  const Track& target = p_.tracks[size_t(track)];
  if (session_ && (!session_->epoch || !target.session_id)) return false;
  if (target.session_id && std::count_if(p_.tracks.begin(), p_.tracks.end(), [&](const Track& t) {
        return t.session_id == target.session_id;
      }) != 1) return false;
  if (settings == target.performance_arp) return true;
  Edit e = Edit::of(Edit::Kind::SetTrackPerformanceArp);
  e.track = track;
  e.slot_key = {session_ ? session_->epoch : 0, 0, target.session_id};
  e.track_before.performance_arp = target.performance_arp;
  e.track_after.performance_arp = settings;
  if (!apply(e)) return false;
  record(e);
  return true;
}

bool EditHistory::set_track_mix_group(int track, int group_id) {
  if (track < 0 || track >= int(p_.tracks.size()) || group_id < 0 || group_id > kMixGroupCount)
    return false;
  const auto& t = p_.tracks[size_t(track)];
  if (group_id && !track_supports_mix_group(t)) return false;
  Edit e = Edit::of(Edit::Kind::SetTrackMixGroup);
  e.track = track;
  e.slot_key = {session_ ? session_->epoch : 0, 0, t.session_id};
  e.before = float(t.mix_group);
  e.after = float(group_id);
  if (!apply(e)) return false;
  if (e.before != e.after) record(e);
  return true;
}

bool EditHistory::set_mix_group(int group_id, const MixGroupSettings& settings) {
  if (group_id < 1 || group_id > kMixGroupCount || !mix_group_valid(settings)) return false;
  const auto before = p_.mix_groups[size_t(group_id - 1)];
  if (before == settings) return true;
  Edit e = Edit::of(Edit::Kind::SetMixGroup);
  e.track = group_id;
  e.slot_key.epoch = session_ ? session_->epoch : 0;
  e.group_before = before;
  e.group_after = settings;
  if (before.mute == settings.mute && before.solo == settings.solo) {
    if (before.pan == settings.pan) e.param = kParamLevel;
    else if (before.level == settings.level) e.param = kParamPan;
  }
  if (!apply(e)) return false;
  record(e);
  return true;
}

bool EditHistory::set_insert_fx(Edit::Kind kind, int index, const InsertFxSettings& settings, uint64_t gesture) {
  if (!insert_fx_valid(settings) || (kind == Edit::Kind::SetTrackInsertFx && uses_bus_comp(settings))) return false;
  Edit e = Edit::of(kind);
  e.track = index;
  e.slot_key.epoch = session_ ? session_->epoch : 0;
  if (kind == Edit::Kind::SetTrackInsertFx) {
    if (index < 0 || index >= int(p_.tracks.size())) return false;
    e.mix_track_identity = p_.tracks[size_t(index)].mix_track_id;
  }
  auto* target = resolve_insert_fx(e);
  if (!target || !insert_fx_valid(*target)) return false;
  if (*target == settings) return true;
  e.insert_before = *target;
  e.insert_after = settings;
  if (insert_numeric_field(e.insert_before, e.insert_after)) e.insert_gesture = gesture;
  if (!apply(e)) return false;
  record(e);
  return true;
}

bool EditHistory::set_track_insert_fx(int track, const InsertFxSettings& settings, uint64_t gesture) {
  return set_insert_fx(Edit::Kind::SetTrackInsertFx, track, settings, gesture);
}

bool EditHistory::set_group_insert_fx(int group_id, const InsertFxSettings& settings, uint64_t gesture) {
  return set_insert_fx(Edit::Kind::SetGroupInsertFx, group_id, settings, gesture);
}

bool EditHistory::set_master_insert_fx(const InsertFxSettings& settings, uint64_t gesture) {
  return set_insert_fx(Edit::Kind::SetMasterInsertFx, 0, settings, gesture);
}

void EditHistory::change_track(int track, const Track& updated) {
  change_track_settings(track, updated, false);
}

void EditHistory::change_track_settings(int track, const Track& updated, bool reset_mix_source) {
  if (track < 0 || track >= int(p_.tracks.size())) return;
  Track before = p_.tracks[size_t(track)];
  Track after = updated;
  // A sound edit (including a preset) does not edit the mixer insert. Clear Track is the
  // distinct replacement action. Converting to MIDI/Plugin requires explicitly clearing
  // the insert and returning to Direct before changing the engine.
  if (!reset_mix_source) after.insert_fx = before.insert_fx;
  if (after.mix_group > kMixGroupCount || (after.mix_group && !track_supports_mix_group(after)) ||
      (has_insert_fx_settings(after.insert_fx) && !track_supports_insert_fx(after))) return;
  if (after.session_id != before.session_id) after.session_reset = before.session_reset;
  after.arrangement = before.arrangement;
  if (!reset_mix_source && after == before && after.session_reset == before.session_reset) return;
  before.arrangement.clear();  // not needed in the undo record
  after.arrangement.clear();
  Edit e = Edit::of(Edit::Kind::ChangeTrack);
  e.track = track;
  e.track_before = std::move(before);
  e.track_after = std::move(after);
  e.reset_mix_source = reset_mix_source;
  if (apply(e)) record(e);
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
  const int fill = fill_row_for_scene(key.scene);
  if (fill >= 0 && (before->clip || content.length != session_->fill_length(p_, fill) ||
                    !content.lanes.empty() || std::any_of(content.notes.begin(), content.notes.end(),
                        [](const Note& n) { return n.num_locks; }))) return 0;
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
  const bool append = group_depth_ > 0 && open_group_started_;
  if (append) {
    auto& open = undo_.back();
    open.reserve(open.size() + group.size());
  } else if (undo_.size() == undo_.capacity()) {
    undo_.reserve(undo_.size() + std::max<size_t>(1, undo_.size()));
  }
  if (p_.clips.size() == p_.clips.capacity())
    p_.clips.reserve(p_.clips.size() + std::max<size_t>(1, p_.clips.size()));

  // Everything that can allocate is prepared before changing either reference or content.
  const Edit& attach = group.back();
  if (is_slot && !session_->set_slot(attach.slot_key, attach.slot_after)) return 0;
  const bool persistent = !content.session_only;
  p_.clips.push_back(std::move(content));
  if (!is_slot) p_.tracks[attach.track].arrangement.swap(placements);
  if (persistent) p_.next_clip_id = std::max(p_.next_clip_id, id + 1);
  if (append) {
    for (Edit& edit : group) undo_.back().push_back(std::move(edit));
  } else {
    undo_.push_back(std::move(group));
    open_group_started_ = group_depth_ > 0;
  }
  redo_.clear();
  last_mergeable_ = false;
  ++revision_;
  return id;
}

// Stage a complete row and all fresh contents away from the live project. No
// visible slot changes until every binding and ID has passed validation.
bool EditHistory::collect_scene(int row, const std::array<SessionSlot, SessionGrid::kColumns>& inputs,
                                bool linked, uint64_t epoch, uint64_t generation, uint64_t revision) {
  if (!session_ || !epoch || session_->epoch != epoch || session_->generation != generation ||
      revision_ != revision || group_depth_ || row < 0 || row >= SessionGrid::kScenes) return false;
  const auto layout = session_->file_layout(p_);
  for (const auto& t : layout.tracks) if (t[row].clip || t[row].stop) return false;
  for (const auto& part : session_->song) if (part.scene == session_->scenes[row]) return false;
  SessionGrid staged = *session_;
  ClipId next = std::max<ClipId>(1, std::max(next_authored_clip_id_, p_.next_clip_id));
  std::vector<Clip> clones;
  Group edits;
  bool any = false;
  for (int col = 0; col < SessionGrid::kColumns; ++col) {
    const int track = staged.track_index(p_, col);
    const auto key = staged.slot_key(row, col);
    const auto old = staged.slot(key);
    auto value = inputs[col];
    if (track < 0) {
      if (value.clip || value.stop || key.track) return false;
      continue;
    }
    if (!old || old->clip || old->stop || (value.clip && value.stop)) return false;
    if (!value.clip && !value.stop) continue;
    if (value.clip) {
      const auto* source = p_.find_clip(value.clip);
      if (!source || source->length <= 0 || session_->uses_fill_clip(value.clip) ||
          std::count_if(p_.clips.begin(), p_.clips.end(), [&](const Clip& c) { return c.id == value.clip; }) != 1)
        return false;
      any = true;
      if (!linked) {
        while (next != UINT32_MAX && (p_.find_clip(next) || session_->uses_clip(next))) ++next;
        if (next == UINT32_MAX) return false;
        clones.push_back(*source);
        auto& clone = clones.back();
        clone.track = track;
        clone.session_only = true;
        clone.id = value.clip = next++;
        auto add = Edit::of(Edit::Kind::AddClip);
        add.clip = clone;
        edits.push_back(std::move(add));
      }
    }
    if (!staged.set_slot(key, value)) return false;
    auto bind = Edit::of(Edit::Kind::SetSessionSlot);
    bind.slot_key = key;
    bind.slot_after = value;
    edits.push_back(std::move(bind));
  }
  if (!any || clones.size() > p_.clips.max_size() - p_.clips.size()) return false;
  undo_.reserve(undo_.size() + 1);
  p_.clips.reserve(p_.clips.size() + clones.size());
  for (auto& clone : clones) p_.clips.push_back(std::move(clone));
  session_->columns = staged.columns;
  session_->generation = staged.generation;
  next_authored_clip_id_ = next;
  undo_.push_back(std::move(edits));
  redo_.clear();
  last_mergeable_ = false;
  ++revision_;
  return true;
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


bool EditHistory::erase_fill_clip(SessionSlotKey key) {
  if (!session_ || fill_row_for_scene(key.scene) < 0) return false;
  const auto old = session_->slot(key);
  const Clip* clip = old && old->clip ? p_.find_clip(old->clip) : nullptr;
  if (!clip || !clip->session_only) return false;
  Edit unbind = Edit::of(Edit::Kind::SetSessionSlot), remove = Edit::of(Edit::Kind::RemoveClip);
  unbind.slot_key = key;
  unbind.slot_before = *old;
  remove.clip = *clip;
  if (!apply(unbind)) return false;
  if (!apply(remove)) { apply(inverse(unbind)); return false; }
  begin_group();
  record(unbind); record(remove);
  end_group();
  return true;
}

bool EditHistory::resize_fill_row(int row, uint8_t bars) {
  if (!session_ || row < 0 || row >= kFillRows || (bars != 1 && bars != 2)) return false;
  std::array<ClipId, kMaxTracks> changed{};
  size_t count = 0;
  const Tick length = p_.bar_ticks() * bars;
  for (const Track& track : p_.tracks) {
    const auto slot = session_->slot({session_->epoch, fill_scene_id(row), track.session_id});
    if (!slot || !slot->clip) continue;
    const Clip* clip = p_.find_clip(slot->clip);
    if (!clip || !clip->session_only || count == changed.size()) return false;
    if (clip->length != length) changed[count++] = clip->id;
  }
  begin_group();
  if (session_->fill_bars[row] != bars) {
    Edit e = Edit::of(Edit::Kind::SetFillBars);
    e.slot_key.epoch = session_->epoch;
    e.track = row;
    e.before = float(session_->fill_bars[row]); e.after = float(bars);
    if (!apply(e)) { end_group(); return false; }
    record(e);
  }
  // As in ordinary Clips, shortening hides late events, which are retained for Undo or re-extension.
  for (size_t i = 0; i < count; ++i) set_clip_loop_length(changed[i], length);
  end_group();
  return true;
}

bool EditHistory::set_song(uint64_t expected_epoch, const std::vector<SongSection>& sections) {
  if (!session_ || !expected_epoch || expected_epoch != session_->epoch ||
      sections.size() > kMaxSongSections) return false;
  for (const auto& section : sections) {
    if (!section.scene || section.repeats < 1 || section.repeats > kMaxSongRepeats ||
        !valid_song_caption(section.caption)) return false;
    if (session_->row_for_scene(section.scene) < 0) {
      // A replaced scene is deliberately not "fixed" by using its old row. Let people
      // repair missing entries one at a time, but don't introduce more stale references.
      const auto same = [&](const SongSection& s) { return s.scene == section.scene; };
      if (std::count_if(sections.begin(), sections.end(), same) >
          std::count_if(session_->song.begin(), session_->song.end(), same)) return false;
    }
  }
  if (sections == session_->song) return true;
  Edit edit = Edit::of(Edit::Kind::SetSong);
  edit.after = 1;
  edit.song_change = std::make_shared<SongChange>(SongChange{expected_epoch, session_->song, sections});
  if (!apply(edit)) return false;
  record(edit);
  return true;
}

// All reference changes are planned off-project. An extracted portion keeps
// the complete Clip, including its lanes, locks and phase, with a new ID.
namespace {
// Moving or modifying part of a gesture must not remove the parts outside
// the mark. Half-open cuts keep adjacent on/off boundaries unambiguous.
void keep_outside(std::vector<PerformanceAction>& out, PerformanceAction a, Tick begin, Tick end) {
  if (a.start < begin) { auto left = a; left.end = begin; out.push_back(left); }
  if (a.end > end) { a.start = end; out.push_back(a); }
}
}  // namespace

bool EditHistory::edit_action(size_t index, PerformanceAction expected, Tick begin, Tick end,
                              std::optional<PerformanceAction> replacement, uint64_t revision, std::string& why) {
  const auto fail = [&](const char* message) { why = message; return false; };
  if (!session_ || group_depth_ || revision_ != revision || index >= p_.actions.size() ||
      p_.actions[index] != expected || !valid_actions(p_.actions))
    return fail("Actions changed; preview again");
  if (begin < 0 || end <= begin || expected.start >= end || expected.end <= begin)
    return fail("Action outside marked bars");
  if (replacement && (replacement->start < begin || replacement->end > end))
    return fail("Keep action inside marked bars");
  auto record = std::make_shared<SongAppendRecord>();
  record->epoch = session_->epoch;
  record->next_before = record->next_after = p_.next_clip_id;
  record->actions_before = p_.actions;
  auto& result = record->actions_after;
  result.insert(result.end(), p_.actions.begin(), p_.actions.begin()+index);
  if (replacement) {
    auto original = expected;
    original.start = std::max(expected.start, begin);
    original.end = std::min(expected.end, end);
    if (original == *replacement) return fail("No action changes");
    result.push_back(*replacement);
  }
  keep_outside(result, expected, begin, end);
  result.insert(result.end(), p_.actions.begin()+index+1, p_.actions.end());
  return commit_arrangement(record, why);
}

bool EditHistory::set_actions(std::vector<PerformanceAction> next, const char* /*label*/) {
  if (group_depth_) return false;
  std::sort(next.begin(), next.end(), [](const auto& a, const auto& b) { return a.start < b.start; });
  if (!next.empty() && !valid_actions(next)) return false;
  if (next == p_.actions) return false;
  auto record = std::make_shared<SongAppendRecord>();
  record->epoch = session_ ? session_->epoch : 0;
  record->next_before = record->next_after = p_.next_clip_id;
  record->actions_before = p_.actions;
  record->actions_after = std::move(next);
  std::string why;
  return commit_arrangement(record, why);
}

bool EditHistory::edit_section(SectionAction action, int track, Tick begin, Tick end, Tick destination,
                               int octaves, uint64_t revision, std::string& why) {
  const auto fail = [&](const char* reason) { why = reason; return false; };
  const bool isolate = action == SectionAction::Independent;
  const bool copy = action == SectionAction::Copy;
  if (!session_ || revision_ != revision || group_depth_) return fail("Edit changed; select the bars again");
  const Tick bar = p_.bar_ticks();
  if (bar <= 0 || begin < 0 || end <= begin || begin % bar || end % bar ||
      p_.tracks.size() > kMaxTracks || track < 0 || track >= int(p_.tracks.size()))
    return fail("Invalid bar range");
  if (isolate) destination = begin;
  if (octaves < -1 || octaves > 1 || (octaves && (!isolate || is_kit(p_.tracks[track]))))
    return fail("Choose a melodic track for octave changes");
  if (destination < 0 || destination % bar || int64_t(destination) + (end - begin) > INT32_MAX ||
      (!isolate && destination < end && int64_t(destination) + (end - begin) > begin))
    return fail("Choose a separate empty destination");
  const Tick target_end = destination + (end - begin);
  auto record = std::make_shared<SongAppendRecord>();
  record->epoch = session_->epoch;
  record->next_before = p_.next_clip_id;
  ClipId id = std::max<ClipId>(1, std::max(next_authored_clip_id_, p_.next_clip_id));
  const int64_t shift = int64_t(destination) - begin;
  Tick copied_end = destination;
  size_t notes = 0, points = 0;
  for (int i = 0; i < int(p_.tracks.size()); ++i) {
    if (isolate && i != track) continue;
    const auto& t = p_.tracks[i];
    if (!t.mix_track_id) return fail("Missing track identity");
    std::vector<Placement> result;
    bool touched = false;
    for (const auto& pl : t.arrangement) {
      if (pl.start < 0 || pl.length <= 0 || pl.offset < 0 || int64_t(pl.start)+pl.length > INT32_MAX ||
          int64_t(pl.offset)+pl.length > INT32_MAX) return fail("Invalid placement");
      const Tick edge = pl.start + pl.length;
      if (!isolate && pl.start < target_end && edge > destination)
        return fail("Destination occupied on at least one track");
      const Tick lo = std::max(begin, pl.start), hi = std::min(end, edge);
      if (lo >= hi) { result.push_back(pl); continue; }
      const Clip* c = p_.find_clip(pl.clip_id);
      if (!c || c->length <= 0 || c->track != i) return fail("Missing or mismatched clip");
      // A held gate belongs to its original attack. Moving only the tail would
      // require synthesising a second Note On. Decline rather than truncate it.
      for (const Tick cut : {begin, end}) {
        if (cut <= pl.start || cut > edge || (isolate && cut == edge)) continue;
        const int64_t phase = int64_t(pl.offset) + (cut - pl.start);
        for (const auto& n : c->notes) {
          if (!n.enabled || !n.probability || !n.velocity) continue;
          if (n.start < 0 || n.start >= c->length) return fail("Invalid note timing");
          if (phase <= n.start) continue;
          const int64_t last = ((phase - 1 - n.start) / c->length) * c->length + n.start;
          if (last >= pl.offset && last + n.length > phase)
            return fail("Held note crosses the edge; include its whole gate");
        }
      }
      touched = true;
      auto part = [&](Tick a, Tick b) {
        return Placement{a, pl.clip_id, Tick((int64_t(pl.offset) + (a - pl.start)) % c->length), b-a};
      };
      if (copy) result.push_back(pl);
      else {
        if (lo > pl.start) result.push_back(part(pl.start, lo));
        if (hi < edge) result.push_back(part(hi, edge));
      }
      Placement piece = part(lo, hi);
      piece.start = Tick(int64_t(lo) + shift);
      copied_end = std::max(copied_end, piece.start + piece.length);
      if (isolate || copy) {
        if (record->clips.size() >= 4096 || (notes += c->notes.size()) > 65536)
          return fail("Select a smaller section");
        for (const auto& lane : c->lanes)
          if ((points += lane.points.size()) > 131072) return fail("Select fewer automation points");
        while (id != UINT32_MAX && (p_.find_clip(id) || session_->uses_clip(id))) ++id;
        if (id == UINT32_MAX) return fail("No free clip IDs");
        record->clips.push_back(*c);
        auto& clone = record->clips.back();
        clone.id = piece.clip_id = id++;
        clone.track = i;
        clone.session_only = false;
        if (octaves) for (auto& n : clone.notes) {
          const int pitch = int(n.pitch) + 12 * octaves;
          if (pitch < 0 || pitch > 127) return fail("Octave would exceed the note range");
          n.pitch = uint8_t(pitch);
        }
      }
      result.push_back(piece);
    }
    if (!touched) continue;
    std::sort(result.begin(), result.end(), [](const Placement& a, const Placement& b) { return a.start < b.start; });
    Tick last = 0;
    for (const auto& pl : result) {
      if (pl.start < last) return fail("Existing placements overlap");
      last = pl.start + pl.length;
    }
    record->targets.push_back({i, t.session_id, t.session_reset, t.arrangement, std::move(result), t.mix_track_id});
  }
  record->actions_before = p_.actions;
  // An independent take of one melody edits notes only, never a global mix gesture.
  for (auto a : p_.actions) {
    if (!isolate && a.start < target_end && a.end > destination)
      return fail("Destination contains a performance action");
    if (isolate || a.end <= begin || a.start >= end) {
      record->actions_after.push_back(a);
      continue;
    }
    if (copy) record->actions_after.push_back(a);
    else keep_outside(record->actions_after, a, begin, end);
    a.start = Tick(std::max(a.start, begin) + shift);
    a.end = Tick(std::min(a.end, end) + shift);
    copied_end = std::max(copied_end, a.end);
    record->actions_after.push_back(a);
  }
  if (record->targets.empty() && record->actions_after == record->actions_before)
    return fail("No clips or actions in this selection");
  // Like Song export, retain terminal silence as an editable zero-event Clip.
  // Include it in this operation's ID allocation, collision checks and Undo.
  if (copy && destination >= p_.song_end() && copied_end < target_end) {
    if (record->clips.size() >= 4096) return fail("Select a smaller section");
    while (id != UINT32_MAX && (p_.find_clip(id) || session_->uses_clip(id))) ++id;
    if (id == UINT32_MAX) return fail("No free clip IDs");
    int i = record->targets.empty() ? track : record->targets.front().index;
#if TWILL_PLUGINS
    if (p_.tracks[i].instrument == InstrumentType::Plugin) {
      i = 0;
      while (i < int(p_.tracks.size()) && p_.tracks[i].instrument == InstrumentType::Plugin) ++i;
      if (i == int(p_.tracks.size())) return fail("No playable track for the ending rest");
    }
#endif
    auto& targets = record->targets;
    auto at = std::find_if(targets.begin(), targets.end(), [i](const auto& t) { return t.index == i; });
    if (at == targets.end()) {
      const auto& t = p_.tracks[i];
      targets.push_back({i, t.session_id, t.session_reset, t.arrangement, t.arrangement, t.mix_track_id});
      at = targets.end() - 1;
    }
    auto& rest = record->clips.emplace_back();
    rest.id = id++;
    rest.track = i;
    rest.name = "Section rest";
    rest.length = target_end - copied_end;
    at->after.push_back({copied_end, rest.id, 0, rest.length});
  }
  record->next_after = record->clips.empty() ? record->next_before : id;
  return commit_arrangement(record, why);
}

bool EditHistory::apply_song_append(const SongAppendRecord& record, bool forward) {
  if ((session_ ? record.epoch != session_->epoch
                : (!record.targets.empty() || !record.clips.empty() || record.epoch != 0)) ||
      p_.actions != (forward ? record.actions_before : record.actions_after)) return false;
  std::array<const std::vector<Placement>*, kMaxTracks> results{};
  for (const auto& t : record.targets) {
    if (t.index < 0 || t.index >= int(p_.tracks.size()) || t.index >= kMaxTracks ||
        (t.structure_track ? p_.tracks[t.index].mix_track_id != t.structure_track :
         session_->track_index(p_, session_->column_for_track(t.track)) != t.index) ||
        p_.tracks[t.index].session_reset != t.reset ||
        p_.tracks[t.index].arrangement != (forward ? t.before : t.after)) return false;
    results[size_t(t.index)] = forward ? &t.after : &t.before;
  }
  const auto find_generated = [&](ClipId id) {
    const auto it = std::lower_bound(record.clips.begin(), record.clips.end(), id,
        [](const Clip& clip, ClipId key) { return clip.id < key; });
    return it != record.clips.end() && it->id == id ? it : record.clips.end();
  };
  const auto generated = [&](ClipId id) { return find_generated(id) != record.clips.end(); };
  std::vector<bool> found(record.clips.size());
  for (const Clip& live : p_.clips) {
    const auto it = find_generated(live.id);
    if (it == record.clips.end()) continue;
    const size_t index = size_t(it - record.clips.begin());
    if (forward || found[index] || live.session_only || !(live == *it)) return false;
    found[index] = true;
  }
  if (!forward && std::find(found.begin(), found.end(), false) != found.end()) return false;
  for (const Clip& clone : record.clips) {
    if (session_->uses_clip(clone.id)) return false;  // never adopt a dangling reference or delete a rebound clone
  }
  for (size_t i = 0; i < p_.tracks.size(); ++i) {
    const auto& existing = !forward && i < results.size() && results[i]
        ? *results[i] : p_.tracks[i].arrangement;
    if (std::any_of(existing.begin(), existing.end(), [&](const Placement& pl) { return generated(pl.clip_id); }))
      return false;
  }

  // All checks and allocating copies precede the first visible edit, including on redo.
  auto actions = forward ? record.actions_after : record.actions_before;
  std::vector<std::vector<Placement>> prepared;
  prepared.reserve(record.targets.size());
  for (const auto& t : record.targets) prepared.push_back(forward ? t.after : t.before);
  if (forward) {
    auto clones = record.clips;
    if (clones.size() > p_.clips.max_size() - p_.clips.size()) return false;
    p_.clips.reserve(p_.clips.size() + clones.size());
    for (auto& c : clones) p_.clips.push_back(std::move(c));
    p_.next_clip_id = std::max(p_.next_clip_id, record.next_after);
  }
  p_.actions.swap(actions);
  for (size_t i = 0; i < prepared.size(); ++i)
    p_.tracks[record.targets[i].index].arrangement.swap(prepared[i]);
  if (!forward) {
    p_.clips.erase(std::remove_if(p_.clips.begin(), p_.clips.end(),
                                 [&](const Clip& c) { return generated(c.id); }), p_.clips.end());
    if (p_.next_clip_id == record.next_after) p_.next_clip_id = record.next_before;
  }
  return true;
}

bool EditHistory::append_song_arrangement(const SongExportBatch& batch, std::string& reason) {
  const auto fail = [&](const char* why) { reason = why; return false; };
  if (!session_ || !batch.epoch || batch.epoch != session_->epoch ||
      batch.generation != session_->generation ||
      (batch.expected_revision && *batch.expected_revision != revision_))
    return fail("Song changed; preview again");
  if (!batch.performed && (session_->song.empty() || std::any_of(session_->song.begin(), session_->song.end(),
      [&](const SongSection& s) { return session_->row_for_scene(s.scene) < 0; })))
    return fail("Song is empty or has a missing scene");
  if (group_depth_) return fail("Finish the current edit first");
  if (p_.tracks.size() > kMaxTracks || batch.expected_arrangements.size() != p_.tracks.size())
    return fail("Arrangement tracks changed");
  if (p_.time_sig_num < 1 || p_.time_sig_num > kTimeSigNumMax || p_.time_sig_den < 1 ||
      p_.time_sig_den > 16 || (p_.time_sig_den & (p_.time_sig_den - 1)) != 0)
    return fail("Invalid project time signature");
  if (!valid_actions(p_.actions) || !valid_actions(batch.actions) ||
      (!batch.actions.empty() && (!batch.performed || batch.actions.front().start < batch.append_start)))
    return fail("Invalid performance actions");
  int64_t tail = p_.actions.empty() ? 0 : p_.actions.back().end;
  std::unordered_set<ClipId> occupied;
  occupied.reserve(p_.clips.size());
  for (const Clip& c : p_.clips) occupied.insert(c.id);
  const auto valid_geometry = [](const Placement& pl) {
    return pl.start >= 0 && pl.offset >= 0 && pl.length > 0 &&
           int64_t(pl.start) + pl.length <= INT32_MAX && int64_t(pl.offset) + pl.length <= INT32_MAX;
  };
  for (size_t i = 0; i < p_.tracks.size(); ++i) {
    const auto& existing = p_.tracks[i].arrangement;
    if (existing != batch.expected_arrangements[i]) return fail("Arrangement changed; preview again");
    for (const auto& pl : existing) {
      if (!valid_geometry(pl)) return fail("Existing placement exceeds the timeline");
      occupied.insert(pl.clip_id);
      tail = std::max(tail, int64_t(pl.start) + pl.length);
    }
  }
  const int64_t bar = p_.bar_ticks();
  if (batch.append_start != (tail + bar - 1) / bar * bar) return fail("Append position changed");
  constexpr size_t kMaxPieces = size_t(kMaxSongSections) * kMaxSongRepeats * SessionGrid::kColumns;
  if (batch.clips.empty() || batch.clips.size() > kMaxPieces) return fail("Invalid export clip count");

  auto record = std::make_shared<SongAppendRecord>();
  record->epoch = batch.epoch;
  record->next_before = p_.next_clip_id;
  record->clips.reserve(batch.clips.size());
  std::array<std::vector<Placement>, kMaxTracks> additions;
  ClipId id = std::max<ClipId>(1, std::max(p_.next_clip_id, next_authored_clip_id_));
  size_t pieces = 0;
  for (const auto& item : batch.clips) {
    const int index = session_->track_index(p_, session_->column_for_track(item.track));
    if (index < 0) return fail("Export track changed");
    if (item.placements.empty() || item.placements.size() > kMaxPieces - pieces)
      return fail("Invalid export placement count");
    pieces += item.placements.size();
    if (item.content.length <= 0 || item.content.lanes.size() > kMaxLanesPerClip ||
        item.content.notes.size() > UINT32_MAX ||
        std::any_of(item.content.notes.begin(), item.content.notes.end(),
                    [](const Note& n) { return n.num_locks > kMaxLocksPerNote; }) ||
        std::any_of(item.content.lanes.begin(), item.content.lanes.end(),
                    [](const Lane& l) { return l.points.size() > UINT32_MAX; }))
      return fail("Invalid generated clip");
    while (id != UINT32_MAX && (occupied.count(id) || session_->uses_clip(id))) ++id;
    if (id == UINT32_MAX) return fail("No more clip IDs available");
    for (auto pl : item.placements) {
      if (!valid_geometry(pl) || pl.start < batch.append_start || pl.offset >= item.content.length)
        return fail("Invalid appended placement");
      pl.clip_id = id;
      additions[index].push_back(pl);
    }
    record->clips.push_back(item.content);
    auto& clone = record->clips.back();
    clone.id = id++;
    clone.track = index;
    clone.session_only = false;
  }
  record->next_after = id;
  for (size_t i = 0; i < p_.tracks.size(); ++i) {
    auto& add = additions[i];
    if (add.empty()) continue;
    const auto& track = p_.tracks[i];
    if (track.arrangement.size() > UINT32_MAX - add.size()) return fail("Too many placements on track");
    std::sort(add.begin(), add.end(), [](const Placement& a, const Placement& b) { return a.start < b.start; });
    int64_t last = batch.append_start;
    for (const auto& pl : add) {
      if (pl.start < last) return fail("New placements overlap");
      last = int64_t(pl.start) + pl.length;
    }
    record->targets.push_back({int(i), track.session_id, track.session_reset, track.arrangement, track.arrangement});
    auto& after = record->targets.back().after;
    after.insert(after.end(), add.begin(), add.end());  // even a legacy unsorted prefix is preserved exactly
  }
  record->actions_before = record->actions_after = p_.actions;
  record->actions_after.insert(record->actions_after.end(), batch.actions.begin(), batch.actions.end());
  return commit_arrangement(record, reason);
}

bool EditHistory::commit_arrangement(const std::shared_ptr<SongAppendRecord>& record, std::string& reason) {
  auto& after = record->actions_after;
  std::sort(after.begin(), after.end(), [](const auto& a, const auto& b) { return a.start < b.start; });
  if (!valid_actions(record->actions_before) || !valid_actions(after)) {
    reason = after.size() > size_t(kMaxActions) ? "Too many performance actions" : "Invalid or overlapping actions";
    return false;
  }
  Edit change = Edit::of(Edit::Kind::AppendSong);
  change.after = 1;
  change.song_append = record;
  Group group;
  group.push_back(std::move(change));
  if (undo_.size() == undo_.capacity()) undo_.reserve(undo_.size() + std::max<size_t>(1, undo_.size()));
  if (!apply(group.front())) { reason = "Arrangement changed; preview again"; return false; }
  next_authored_clip_id_ = std::max(next_authored_clip_id_, record->next_after);
  undo_.push_back(std::move(group));
  redo_.clear();
  last_mergeable_ = false;
  ++revision_;
  reason.clear();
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

bool EditHistory::moves_routed_track(int from, int to) const {
  const auto [first, last] = std::minmax(from, to);
  if (first < 0 || last >= int(p_.tracks.size()) || first == last) return false;
  return std::any_of(p_.tracks.begin() + first, p_.tracks.begin() + last + 1,
                     [](const Track& t) { return t.mix_group != 0 || has_insert_fx_settings(t.insert_fx); });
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
  if (session_)
    for (int row = 0; row < kFillRows; ++row)
      erase_fill_clip({session_->epoch, fill_scene_id(row), fresh.session_id});
  set_arrangement(track, {});
  change_track_settings(track, fresh, true);
  end_group();
}

void EditHistory::begin_group() {
  if (group_depth_++ == 0) open_group_started_ = false;
}

void EditHistory::end_group() {
  if (group_depth_ > 0) --group_depth_;
}

bool EditHistory::mix_destination_pending(bool redo) const {
  const auto& stack = redo ? redo_ : undo_;
  return !stack.empty() && std::any_of(stack.back().begin(), stack.back().end(), [this](const Edit& e) {
    // Reversing a move reverses its endpoints, but not the span of shifted tracks.
    // Without an earlier topology edit, the first move shifting an affected track
    // necessarily contains that track in its current position.
    return e.kind == Edit::Kind::SetTrackMixGroup ||
           (e.kind == Edit::Kind::AppendSong && e.song_append &&
            e.song_append->actions_before != e.song_append->actions_after) ||
           (is_insert_edit(e.kind) && insert_topology_changed(e.insert_before, e.insert_after)) ||
           (e.kind == Edit::Kind::ChangeTrack &&
            (e.track_before.mix_group != e.track_after.mix_group || e.track_before.insert_fx != e.track_after.insert_fx)) ||
           (e.kind == Edit::Kind::MoveTrack && moves_routed_track(int(e.before), int(e.after)));
  });
}

bool EditHistory::clip_notes_pending(ClipId clip, bool redo) const {
  const auto& stack = redo ? redo_ : undo_;
  if (stack.empty() || stack.back().empty()) return false;
  return std::all_of(stack.back().begin(), stack.back().end(), [clip](const Edit& e) {
    return e.clip_id == clip &&
        (e.kind == Edit::Kind::AddNote || e.kind == Edit::Kind::RemoveNote || e.kind == Edit::Kind::ChangeNote) &&
        !e.note.num_locks && !e.note_after.num_locks;
  });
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
