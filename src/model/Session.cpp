#include "model/Session.h"

#include <algorithm>

namespace twill {

// A bounded, displayable UTF-8 caption; do not serialize control characters, broken
// multibyte strings, overlong encodings, UTF-16 surrogates, or code points above U+10FFFF.
bool valid_song_caption(const std::string& caption) {
  if (caption.size() > kMaxSongCaptionBytes) return false;
  for (size_t i = 0; i < caption.size();) {
    const uint8_t lead = uint8_t(caption[i++]);
    if (lead < 0x80) {
      if (lead < 0x20 || lead == 0x7f) return false;
      continue;
    }
    if (lead < 0xc2 || lead > 0xf4) return false;
    const int tail = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
    if (i + size_t(tail) > caption.size()) return false;
    uint32_t cp = lead & (0x7f >> (tail + 1));
    for (int j = 0; j < tail; ++j) {
      const uint8_t b = uint8_t(caption[i++]);
      if ((b & 0xc0) != 0x80) return false;
      cp = (cp << 6) | (b & 0x3f);
    }
    if (cp < 0xa0 || (tail == 2 && cp < 0x800) || (tail == 3 && cp < 0x10000) ||
        (cp >= 0xd800 && cp <= 0xdfff) || cp > 0x10ffff) return false;
  }
  return true;
}

bool SongFileSection::valid() const {
  return row >= 0 && row < SessionFileLayout::kRows && repeats >= 1 && repeats <= kMaxSongRepeats &&
         valid_song_caption(caption);
}

bool SessionFileLayout::valid_song(const Project& project) const {
  if (song.empty()) return true;
  if (!present || project.tracks.size() > tracks.size() || song.size() > kMaxSongSections ||
      !std::all_of(song.begin(), song.end(), [](const SongFileSection& s) { return s.valid(); }))
    return false;
  // A valid row index that points to a missing Clip would pass the structural checks
  // but produce an unloadable file. Reject before writing to an existing project.
  for (size_t i = 0; i < project.tracks.size(); ++i) for (const SessionSlot& slot : tracks[i]) {
    if (!slot.clip) continue;
    const Clip* cl = project.find_clip(slot.clip);
    if (slot.stop || !cl || cl->loopLengthTicks() <= 0 ||
        std::count_if(project.clips.begin(), project.clips.end(),
                      [&](const Clip& c) { return c.id == slot.clip; }) != 1) return false;
  }
  return true;
}


bool SessionFileLayout::has_fill() const {
  if (fill_bars != decltype(fill_bars){{1, 1, 1}}) return true;
  return std::any_of(fill_tracks.begin(), fill_tracks.end(), [](const auto& cells) {
    return std::any_of(cells.begin(), cells.end(), [](ClipId id) { return id != 0; });
  });
}

bool SessionFileLayout::valid_fill(const Project& project) const {
  if (!has_fill()) return true;
  if (project.tracks.size() > fill_tracks.size() ||
      std::any_of(fill_bars.begin(), fill_bars.end(), [](uint8_t bars) { return bars != 1 && bars != 2; }))
    return false;
  std::array<ClipId, kFillRows * kMaxTracks> seen{};
  size_t used = 0;
  for (size_t track = 0; track < fill_tracks.size(); ++track) for (ClipId id : fill_tracks[track]) {
    if (!id) continue;
    if (track >= project.tracks.size() || std::find(seen.begin(), seen.begin() + used, id) != seen.begin() + used)
      return false;
    const Clip* clip = project.find_clip(id);
    if (!clip || !clip->session_only || clip->track != int(track) || clip->loopLengthTicks() <= 0 ||
        std::count_if(project.clips.begin(), project.clips.end(), [id](const Clip& c) { return c.id == id; }) != 1)
      return false;
    for (size_t t = 0; t < project.tracks.size(); ++t) {
      if (std::any_of(tracks[t].begin(), tracks[t].end(), [id](const auto& slot) { return slot.clip == id; }) ||
          std::any_of(project.tracks[t].arrangement.begin(), project.tracks[t].arrangement.end(),
                      [id](const auto& placement) { return placement.clip_id == id; })) return false;
    }
    // Meter changes and unsupported authored data remain readable, not silently rewritten.
    seen[used++] = id;
  }
  return true;
}

void SessionGrid::install(Project& project) {
  ++epoch;
  ++generation;
  columns = {};
  fill_bars = {{1, 1, 1}};
  song.clear();
  removed_tracks_.clear();
  for (int row = 0; row < kScenes; ++row) scenes[row] = uint64_t(row + 1);
  next_scene_ = kScenes;
  for (Track& track : project.tracks) track.session_id = 0;
}

int SessionGrid::track_index(const Project& project, int column) const {
  if (column < 0 || column >= kColumns || !columns[column].track) return -1;
  int match = -1;
  for (size_t i = 0; i < project.tracks.size(); ++i)
    if (project.tracks[i].session_id == columns[column].track) {
      if (match >= 0) return -1;
      match = int(i);
    }
  return match;
}

void SessionGrid::refresh(Project& project, int playable_tracks) {
  if (!epoch) return;
  const auto before = columns;
  for (Track& track : project.tracks)
    if (!track.session_id && next_track_ != UINT64_MAX) track.session_id = ++next_track_;
  const int limit = std::min({kColumns, playable_tracks, int(project.tracks.size())});
  columns = {};
  // Build the grid in Arrangement order, while keeping bindings with track IDs.
  for (int col = 0; col < limit; ++col) {
    const Track& track = project.tracks[col];
    const auto same_track = [&](const Column& saved) { return saved.track == track.session_id; };
    if (!track.session_id || std::count_if(project.tracks.begin(), project.tracks.end(),
          [&](const Track& t) { return t.session_id == track.session_id; }) != 1)
      continue;
    const auto old = std::find_if(before.begin(), before.end(), same_track);
    const auto removed = std::find_if(removed_tracks_.begin(), removed_tracks_.end(), same_track);
    Column& column = columns[col];
    column = Column{track.session_id, track.session_reset};
    if (old != before.end() && old->reset == track.session_reset) {
      column = *old;
    } else if (removed != removed_tracks_.end() && removed->reset == track.session_reset) {
      column = *removed;
    }
    if (removed != removed_tracks_.end()) removed_tracks_.erase(removed);
  }
  // Undo, or a move back into the eight playable columns, may restore a track.
  for (const auto& old : before) {
    if (!old.track || std::any_of(columns.begin(), columns.end(),
          [&](const Column& column) { return column.track == old.track; })) continue;
    const auto matches = std::count_if(project.tracks.begin(), project.tracks.end(),
          [&](const Track& track) { return track.session_id == old.track; });
    if (matches <= 1) removed_tracks_.push_back(old);
  }
  for (int col = 0; col < kColumns; ++col)
    if (before[col].track != columns[col].track || before[col].reset != columns[col].reset ||
        before[col].clips != columns[col].clips || before[col].stops != columns[col].stops) {
      ++generation;
      break;
    }
}

void SessionGrid::replace_scene(int row) {
  if (row < 0 || row >= kScenes || next_scene_ + 1 >= kFirstFillScene) return;
  scenes[row] = ++next_scene_;
  for (auto& column : removed_tracks_) {
    column.clips[row] = 0;
    column.stops[row] = false;
  }
  for (auto& column : columns) {
    column.clips[row] = 0;
    column.stops[row] = false;
  }
  ++generation;
}

bool SessionGrid::uses_clip(uint32_t clip) const {
  if (!clip) return false;
  const auto bound = [&](const Column& column) {
    return std::find(column.clips.begin(), column.clips.end(), clip) != column.clips.end() ||
           std::find(column.fills.begin(), column.fills.end(), clip) != column.fills.end();
  };
  return std::any_of(columns.begin(), columns.end(), bound) ||
      std::any_of(removed_tracks_.begin(), removed_tracks_.end(), bound);
}


bool SessionGrid::uses_fill_clip(ClipId clip) const {
  if (!clip) return false;
  const auto bound = [clip](const Column& col) {
    return std::find(col.fills.begin(), col.fills.end(), clip) != col.fills.end();
  };
  return std::any_of(columns.begin(), columns.end(), bound) ||
         std::any_of(removed_tracks_.begin(), removed_tracks_.end(), bound);
}

SessionSlotKey SessionGrid::fill_key(int row, int column) const {
  if (row < 0 || row >= kFillRows || column < 0 || column >= kColumns || !columns[column].track) return {};
  return {epoch, fill_scene_id(row), columns[column].track};
}

bool SessionGrid::set_fill_bars(int row, uint8_t bars) {
  if (row < 0 || row >= kFillRows || (bars != 1 && bars != 2)) return false;
  if (fill_bars[row] != bars) { fill_bars[row] = bars; ++generation; }
  return true;
}

Tick SessionGrid::fill_length(const Project& project, int row) const {
  return row >= 0 && row < kFillRows ? project.bar_ticks() * fill_bars[row] : 0;
}

SessionSlotKey SessionGrid::slot_key(int row, int column) const {
  if (row < 0 || row >= kScenes || column < 0 || column >= kColumns || !columns[column].track) return {};
  return {epoch, scenes[row], columns[column].track};
}

int SessionGrid::row_for_scene(uint64_t scene) const {
  if (!scene) return -1;
  const auto found = std::find(scenes.begin(), scenes.end(), scene);
  return found == scenes.end() ? -1 : int(found - scenes.begin());
}

int SessionGrid::column_for_track(uint64_t track) const {
  if (!track) return -1;
  const auto found = std::find_if(columns.begin(), columns.end(),
                                 [&](const Column& column) { return column.track == track; });
  return found == columns.end() ? -1 : int(found - columns.begin());
}

const SessionGrid::Column* SessionGrid::find_column(uint64_t track) const {
  if (!track) return nullptr;
  const int visible = column_for_track(track);
  if (visible >= 0) return &columns[visible];
  const auto found = std::find_if(removed_tracks_.begin(), removed_tracks_.end(),
                                  [&](const Column& column) { return column.track == track; });
  return found == removed_tracks_.end() ? nullptr : &*found;
}

std::optional<SessionSlot> SessionGrid::slot(SessionSlotKey key) const {
  if (!key.epoch || key.epoch != epoch) return std::nullopt;
  const Column* col = find_column(key.track);
  if (!col) return std::nullopt;
  const int fill = fill_row_for_scene(key.scene);
  if (fill >= 0) return SessionSlot{col->fills[fill], false};
  const int row = row_for_scene(key.scene);
  if (row < 0) return std::nullopt;
  return SessionSlot{col->clips[row], col->stops[row]};
}

bool SessionGrid::set_slot(SessionSlotKey key, SessionSlot value) {
  if (!key.epoch || key.epoch != epoch || (value.clip && value.stop)) return false;
  auto* column = const_cast<Column*>(find_column(key.track));
  if (!column) return false;
  const int fill = fill_row_for_scene(key.scene);
  if (fill >= 0) {
    if (value.stop) return false;
    if (column->fills[fill] == value.clip) return true;
    if (value.clip && uses_clip(value.clip)) return false;
    column->fills[fill] = value.clip;
    ++generation;
    return true;
  }
  const int row = row_for_scene(key.scene);
  if (row < 0 || uses_fill_clip(value.clip)) return false;
  if (SessionSlot{column->clips[row], column->stops[row]} == value) return true;
  column->clips[row] = value.clip;
  column->stops[row] = value.stop;
  ++generation;
  return true;
}

bool SessionGrid::bind(const Project& project, int scene, int column, ClipId clip) {
  const int index = track_index(project, column);
  if (index < 0) return false;
  if (clip) {
    const Clip* source = project.find_clip(clip);
    if (!source || source->loopLengthTicks() <= 0 ||
        std::count_if(project.clips.begin(), project.clips.end(),
                      [&](const Clip& c) { return c.id == clip; }) != 1) return false;
  }
  return set_slot(slot_key(scene, column), {clip, false});
}

bool SessionGrid::set_stop(const Project& project, int scene, int column) {
  return track_index(project, column) >= 0 && set_slot(slot_key(scene, column), {0, true});
}

namespace {
// Legacy songs have no slot chunk: their first distinct playable placements seed each column.
std::array<SessionSlot, SessionGrid::kScenes> seeded(const Project& project, const Track& track) {
  std::array<SessionSlot, SessionGrid::kScenes> values{};
  int row = 0;
  for (const auto& pl : track.arrangement) {
    if (pl.length <= 0 || !pl.clip_id ||
        std::find_if(values.begin(), values.begin() + row, [&](const SessionSlot& slot) {
          return slot.clip == pl.clip_id;
        }) != values.begin() + row) continue;
    const Clip* cl = project.find_clip(pl.clip_id);
    if (!cl || cl->loopLengthTicks() <= 0 || std::count_if(project.clips.begin(), project.clips.end(),
        [&](const Clip& c) { return c.id == pl.clip_id; }) != 1) continue;
    values[row++].clip = pl.clip_id;
    if (row == SessionGrid::kScenes) break;
  }
  return values;
}
}  // namespace

void SessionGrid::seed(const Project& project) {
  for (int col = 0; col < kColumns; ++col) {
    const int track = track_index(project, col);
    if (track < 0) continue;
    const auto values = seeded(project, project.tracks[track]);
    for (int row = 0; row < kScenes; ++row) set_slot(slot_key(row, col), values[row]);
  }
}

SessionFileLayout SessionGrid::file_layout(const Project& project) const {
  SessionFileLayout saved;
  saved.fill_bars = fill_bars;
  if (!song.empty()) {
    saved.present = true;  // never reconstruct a chained scene from Arrangement seed order
    saved.song.reserve(song.size());
    for (const auto& section : song) {
      const int row = epoch && std::count(scenes.begin(), scenes.end(), section.scene) == 1
          ? row_for_scene(section.scene) : -1;
      saved.song.push_back({row, section.repeats, section.caption});
    }
  }
  for (size_t i = 0; i < project.tracks.size() && i < saved.tracks.size(); ++i) {
    const Track& track = project.tracks[i];
    const Column* c = find_column(track.session_id);
    if (c && c->reset == track.session_reset) {
      for (int row = 0; row < kScenes; ++row)
        saved.tracks[i][row] = {c->clips[row], c->stops[row]};
      saved.fill_tracks[i] = c->fills;
    }
    const auto implicit = column_for_track(track.session_id) >= 0
        ? seeded(project, track) : std::array<SessionSlot, kScenes>{};
    if (saved.tracks[i] != implicit) saved.present = true;
  }
  // Keep unplaced library clips, even those not bound to a slot at the moment.
  if (std::any_of(project.clips.begin(), project.clips.end(),
                  [](const Clip& clip) { return clip.session_only; })) saved.present = true;
  return saved;
}

bool SessionGrid::restore_layout(const Project& project, const SessionFileLayout& saved) {
  if ((!epoch && (!saved.song.empty() || saved.has_fill())) || !saved.valid_song(project) || !saved.valid_fill(project)) return false;
  if (!song.empty()) ++generation;
  song.clear();
  fill_bars = saved.fill_bars;
  if (!saved.present && !saved.has_fill()) { seed(project); return true; }
  // install/refresh have already given this song fresh live identities. Track order is only
  // consulted here; moves and undo after load still follow the runtime track IDs.
  for (size_t i = 0; i < project.tracks.size() && i < saved.tracks.size(); ++i) {
    const Track& track = project.tracks[i];
    const int col = column_for_track(track.session_id);
    if (!track.session_id) continue;
    if (col < 0) {
      if (std::none_of(saved.tracks[i].begin(), saved.tracks[i].end(),
                       [](const SessionSlot& s) { return s.clip || s.stop; }) &&
          std::none_of(saved.fill_tracks[i].begin(), saved.fill_tracks[i].end(), [](ClipId id) { return id != 0; })) continue;
      removed_tracks_.push_back(Column{track.session_id, track.session_reset});
    }
    Column& column = col >= 0 ? columns[col] : removed_tracks_.back();
    column.fills = saved.fill_tracks[i];
    for (int row = 0; row < kScenes; ++row) {
      column.clips[row] = saved.tracks[i][row].clip;
      column.stops[row] = saved.tracks[i][row].stop;
    }
  }
  song.reserve(saved.song.size());
  for (const auto& s : saved.song) song.push_back({scenes[size_t(s.row)], s.repeats, s.caption});
  ++generation;
  return true;
}

}  // namespace twill
