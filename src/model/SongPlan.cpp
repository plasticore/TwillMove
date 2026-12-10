#include "model/SongPlan.h"

#include <algorithm>
#include <iterator>
#include <limits>

namespace twill {

bool plan_song(const Project& p, const SessionGrid& grid, SongPlan& out, std::string& error) {
  out = {};
  error.clear();
  auto fail = [&](const std::string& why) { error = why; return false; };
  if (grid.song.empty()) return fail("Song has no sections");
  if (!grid.epoch || grid.song.size() > kMaxSongSections || p.tracks.size() > kMaxTracks)
    return fail("Invalid Song or Session");
  if (p.time_sig_num < 1 || p.time_sig_num > kTimeSigNumMax ||
      std::find(std::begin(kTimeSigDens), std::end(kTimeSigDens), p.time_sig_den) == std::end(kTimeSigDens))
    return fail("Invalid project meter");

  SongPlan plan;
  plan.epoch = grid.epoch;
  plan.generation = grid.generation;
  plan.bar_ticks = p.bar_ticks();
  // Each Scene is resolved only once, even when referenced throughout a long chain.
  std::array<int64_t, SessionGrid::kScenes> scene_ticks{};
  int64_t cursor = 0;
  for (const auto& section : grid.song) {
    const auto here = "Section " + std::to_string(plan.count + 1) + ": ";
    const int row = grid.row_for_scene(section.scene);
    if (row < 0 || std::count(grid.scenes.begin(), grid.scenes.end(), section.scene) != 1)
      return fail(here + "Scene no longer exists");
    if (section.repeats < 1 || section.repeats > kMaxSongRepeats)
      return fail(here + "invalid repeat count");
    auto& once = scene_ticks[row];
    if (!once) {
      int64_t longest = 1;  // all empty / STOP: one project bar
      for (int col = 0; col < grid.kColumns; ++col) {
        const auto& binding = grid.columns[col];
        const ClipId id = binding.clips[row];
        if (!id && !binding.stops[row]) continue;
        const auto where = here + "column " + std::to_string(col + 1) + ": ";
        const int track = grid.track_index(p, col);
        if (track < 0 || binding.reset != p.tracks[track].session_reset ||
            grid.column_for_track(binding.track) != col)
          return fail(where + "track binding changed");
#if TWILL_PLUGINS
        if (p.tracks[track].instrument == InstrumentType::Plugin)
          return fail(where + "plugin tracks cannot play in Session");
#endif
        if (!id) continue;
        if (binding.stops[row]) return fail(where + "slot is both Clip and STOP");
        const Clip* cl = p.find_clip(id);
        if (!cl || cl->length <= 0 || std::count_if(p.clips.begin(), p.clips.end(),
              [id](const Clip& c) { return c.id == id; }) != 1)
          return fail(where + "missing, duplicate or invalid Clip");
        if (std::any_of(cl->notes.begin(), cl->notes.end(),
              [](const Note& n) { return n.num_locks > kMaxLocksPerNote; }))
          return fail(where + "invalid parameter locks");
        // The binding selects the destination instrument. The Clip's library
        // track is deliberately not used (the same content may play elsewhere).
        longest = std::max(longest, int64_t(cl->length));
      }
      for (size_t i = 0; i < p.tracks.size(); ++i) {
        const uint64_t track = p.tracks[i].session_id;
        if (!track || grid.column_for_track(track) >= 0) continue;
        const auto slot = grid.slot({grid.epoch, section.scene, track});
        if (slot && (slot->clip || slot->stop))
          return fail(here + "track " + std::to_string(i + 1) + " is outside playable Session columns");
      }
      once = (longest + plan.bar_ticks - 1) / plan.bar_ticks * plan.bar_ticks;
    }
    const int64_t duration = once * section.repeats;
    if (cursor + duration > std::numeric_limits<Tick>::max())
      return fail(here + "Song exceeds the timeline limit");
    plan.entries[plan.count++] = {section.scene, row, Tick(cursor), Tick(duration)};
    cursor += duration;
  }
  plan.total_ticks = Tick(cursor);
  out = plan;
  return true;
}

}  // namespace twill
