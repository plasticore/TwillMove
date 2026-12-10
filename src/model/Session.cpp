#include "model/Session.h"

#include <algorithm>

namespace twill {

void SessionGrid::install(Project& project) {
  ++epoch;
  ++generation;
  columns = {};
  removed_tracks_.clear();
  scenes = {1, 2};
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
  const int limit = std::min(playable_tracks, int(project.tracks.size()));
  for (int col = 0; col < kColumns; ++col) {
    const int index = track_index(project, col);
    if (index < 0 || index >= limit) {
      if (index < 0 && columns[col].track &&
          std::none_of(project.tracks.begin(), project.tracks.end(),
              [&](const Track& t) { return t.session_id == columns[col].track; }))
        removed_tracks_.push_back(columns[col]);
      columns[col] = {};
    } else if (columns[col].reset != project.tracks[index].session_reset) {
      columns[col] = Column{columns[col].track, project.tracks[index].session_reset};
    }
  }
  for (auto& column : columns) {
    if (column.track) continue;
    for (int i = 0; i < limit; ++i) {
      const Track& candidate = project.tracks[i];
      if (!candidate.session_id || std::count_if(project.tracks.begin(), project.tracks.end(),
          [&](const Track& track) { return track.session_id == candidate.session_id; }) != 1)
        continue;
      if (std::any_of(columns.begin(), columns.end(), [&](const Column& c) { return c.track == candidate.session_id; }))
        continue;
      const auto removed = std::find_if(removed_tracks_.begin(), removed_tracks_.end(),
          [&](const Column& old) { return old.track == candidate.session_id; });
      if (removed == removed_tracks_.end()) {
        column = Column{candidate.session_id, candidate.session_reset};
      } else {
        column = *removed;
        removed_tracks_.erase(removed);
      }
      break;
    }
  }
  if (columns[1].track && (!columns[0].track || track_index(project, 1) < track_index(project, 0)))
    std::swap(columns[0], columns[1]);
  for (int col = 0; col < kColumns; ++col)
    if (before[col].track != columns[col].track || before[col].reset != columns[col].reset ||
        before[col].clips != columns[col].clips || before[col].stops != columns[col].stops) {
      ++generation;
      break;
    }
}

void SessionGrid::replace_scene(int row) {
  if (row < 0 || row >= kScenes || next_scene_ == UINT64_MAX) return;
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
    return std::find(column.clips.begin(), column.clips.end(), clip) != column.clips.end();
  };
  return std::any_of(columns.begin(), columns.end(), bound) ||
      std::any_of(removed_tracks_.begin(), removed_tracks_.end(), bound);
}

bool SessionGrid::bind(const Project& project, int scene, int column, uint32_t clip) {
  if (scene < 0 || scene >= kScenes) return false;
  const int index = track_index(project, column);
  if (index < 0) return false;
  if (clip) {
    const auto& track = project.tracks[index];
    if (std::count_if(project.clips.begin(), project.clips.end(),
            [&](const Clip& c) { return c.id == clip && c.length > 0; }) != 1 ||
        std::count_if(project.clips.begin(), project.clips.end(),
            [&](const Clip& c) { return c.id == clip; }) != 1 ||
        std::none_of(track.arrangement.begin(), track.arrangement.end(),
            [&](const Placement& p) { return p.clip_id == clip && p.length > 0; })) return false;
  }
  columns[column].clips[scene] = clip;
  columns[column].stops[scene] = false;
  ++generation;
  return true;
}

bool SessionGrid::set_stop(const Project& project, int scene, int column) {
  if (!bind(project, scene, column, 0)) return false;
  columns[column].stops[scene] = true;
  return true;
}

void SessionGrid::seed(const Project& project) {
  for (int col = 0; col < kColumns; ++col) {
    const int track = track_index(project, col);
    if (track < 0) continue;
    int row = 0;
    for (const auto& placement : project.tracks[track].arrangement) {
      if (!placement.clip_id || std::find(columns[col].clips.begin(), columns[col].clips.end(),
                                         placement.clip_id) != columns[col].clips.end())
        continue;
      if (bind(project, row, col, placement.clip_id) && ++row == kScenes) break;
    }
  }
}

}  // namespace twill
