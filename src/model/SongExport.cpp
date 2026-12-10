#include "model/SongExport.h"

#include <algorithm>
#include <array>
#include <limits>
#include <utility>
#include <vector>

#include "model/Edit.h"
#include "model/SongPlan.h"

namespace twill {
namespace {

// Preview holds references only. No Clip is copied and no ID, placement or history
// entry is allocated until all tracks and the whole proposed interval have passed.
struct Span {
  int track, section;
  Tick start, end;
  const Clip* clip;  // null denotes a deliberately persisted, zero-event Song rest
};
struct Blueprint {
  SongExportPreview preview;
  std::vector<Span> spans;
};
constexpr int64_t kMaxTick = std::numeric_limits<Tick>::max();
constexpr size_t kCloneBudget = 8 * 1024 * 1024;  // leaves space for undo, live model and snapshots on the handheld
constexpr size_t kPlacementBudget = 128 * 1024;   // existing placements whose baselines will be copied at commit
constexpr Tick kLegatoGap = kTicksPerQuarter / 32;  // 1/128 note; safely beyond the two-block legato window at 300 BPM

bool playable(const Note& n, const Clip& c) {
  return n.enabled && n.probability && n.length > 0 && n.start >= 0 && n.start < c.length;
}

// No loop expansion: find the last onset before the placement's exclusive end,
// even for a cropped/offset old placement or a very short loop repeated for hours.
int64_t last_onset(const Note& n, const Clip& c, Tick offset, Tick length) {
  if (!playable(n, c) || length <= 0) return -1;
  const int64_t loop = c.length;
  const int64_t first = (int64_t(n.start) - offset % loop + loop) % loop;
  return first < length ? first + (length - 1 - first) / loop * loop : -1;
}

bool cc(ParamId id) { return id == kParamMidiCcA || id == kParamMidiCcB; }

bool debit(size_t count, size_t size, size_t& remaining) {
  if (count > remaining / size) return false;
  remaining -= count * size;
  return true;
}
bool debit_clip(const Clip& c, size_t& remaining) {
  if (!debit(1, sizeof(Clip), remaining) || !debit(c.name.size(), 1, remaining) ||
      !debit(c.notes.size(), sizeof(Note), remaining) || !debit(c.lanes.size(), sizeof(Lane), remaining))
    return false;
  for (const auto& lane : c.lanes)
    if (!debit(lane.points.size(), sizeof(LanePoint), remaining)) return false;
  return true;
}

bool build(const Project& p, const SessionGrid& grid, const EditHistory& edits,
           Blueprint& b, std::string& error) {
  SongPlan plan;
  if (!plan_song(p, grid, plan, error)) return false;
  auto fail = [&](const std::string& why) { error = why; return false; };

  int64_t last_placement = 0;
  size_t placements_left = kPlacementBudget;
  for (const auto& track : p.tracks) {
    if (!debit(track.arrangement.size(), 1, placements_left))
      return fail("Arrangement too large to stage an undoable append");
    for (const Placement& pl : track.arrangement) {
      const int64_t end = int64_t(pl.start) + pl.length;
      if (pl.start < 0 || pl.length <= 0 || pl.offset < 0 || end > kMaxTick ||
          int64_t(pl.offset) + pl.length > kMaxTick)
        return fail("An existing placement has invalid geometry");
      last_placement = std::max(last_placement, end);
    }
  }
  const int64_t anchor = (last_placement + plan.bar_ticks - 1) / plan.bar_ticks * plan.bar_ticks;
  if (anchor + plan.total_ticks > kMaxTick) return fail("No room at the end of the Arrangement");
  b.preview = {Tick(anchor), Tick(anchor + plan.total_ticks), plan.bar_ticks, 0,
               grid.epoch, grid.generation, edits.revision()};

  // One span from a launch to a STOP, next launch or chain end. Rows with EMPTY
  // are intentionally invisible here; neither phase nor active notes get reset.
  Tick last_music = 0;
  for (int col = 0; col < SessionGrid::kColumns; ++col) {
    const int track = grid.track_index(p, col);
    if (track < 0) continue;
    int active = -1;
    const Clip* clip = nullptr;
    for (int i = 0; i <= plan.count; ++i) {
      const bool at_end = i == plan.count;
      const Tick edge = at_end ? plan.total_ticks : plan.entries[i].start;
      const int row = at_end ? 0 : plan.entries[i].row;
      const auto id = at_end ? ClipId(0) : grid.columns[col].clips[row];
      if (!at_end && !id && !grid.columns[col].stops[row]) continue;
      if (active >= 0) {
        const Tick start = plan.entries[active].start;
        b.spans.push_back({track, active, Tick(anchor + start), Tick(anchor + edge), clip});
        last_music = std::max(last_music, edge);
      }
      active = id ? i : -1;
      clip = id ? p.find_clip(id) : nullptr;  // identity, uniqueness and positive length checked by plan_song
    }
  }
  if (last_music < plan.total_ticks) {
    // Placements have no project-end field. Persist tail silence (or a whole
    // silent Song) as an *empty* editable Clip: no notes, CC, lanes or fabricated sound.
    int rest_track = -1;
    for (int col = 0; col < SessionGrid::kColumns && rest_track < 0; ++col) {
      const int ti = grid.track_index(p, col);
      if (ti < 0) continue;
#if TWILL_PLUGINS
      if (p.tracks[ti].instrument == InstrumentType::Plugin) continue;
#endif
      rest_track = ti;
    }
    if (rest_track < 0) return fail("No playable track for the ending rest");
    b.spans.push_back({rest_track, plan.count - 1, Tick(anchor + last_music), b.preview.end, nullptr});
  }

  // Each track's spans above are already in time order. Track state is examined
  // even when muted/soloed today: those switches remain live after export.
  std::array<bool, kMaxTracks> first{};
  std::array<int64_t, kMaxTracks> last_gate{};
  first.fill(true);
  last_gate.fill(-int64_t(kLegatoGap) - 1);
  size_t remaining = kCloneBudget;
  for (const auto& s : b.spans) {
    if (!s.clip) continue;
    const Track& t = p.tracks[s.track];
    const Clip& clip = *s.clip;
    const Tick duration = s.end - s.start;
    const auto where = "Section " + std::to_string(s.section + 1) + ", track " + std::to_string(s.track + 1) + ": ";
    if (!debit_clip(clip, remaining)) return fail(where + "export exceeds the clone memory budget");
    if (clip.length < 2) return fail(where + "loop too short for Arrangement scheduling");
    if (clip.lanes.size() > kMaxLanesPerClip) return fail(where + "too many automation lanes");
    if (t.timing_ms || (t.swing == kSwingSong ? p.swing : t.swing) != kSwingStraight)
      return fail(where + "set track timing and swing straight before export");

    const bool midi = t.instrument == InstrumentType::MidiOut;
    if (midi) {
      // The Arrangement reads lanes at the end of a scheduling block; Session
      // reads them at its start and retires the old controller state on handoff.
      // A placement cannot express that read phase or release: even a constant
      // lane can miss a retransmit, and a ramp can emit an extra value at a wrap.
      for (const Lane& lane : clip.lanes) {
        if (lane.points.empty()) continue;
        if (cc(lane.param)) return fail(where + "MIDI CC automation cannot be exported faithfully");
        if (performance_target(lane.param) != PerformanceTarget::Off)
          return fail(where + "MIDI expression release cannot be exported");
      }
    }

    if (first[s.track]) {
      // A preceding Arrangement note can ring past its cropped placement even
      // when the new placements do not geometrically overlap. Do not amputate it.
      for (const auto& pl : t.arrangement) {
        const Clip* old = p.find_clip(pl.clip_id);
        if (!old || old->length <= 0) continue;
        for (const auto& n : old->notes) {
          const auto at = last_onset(n, *old, pl.offset, pl.length);
          if (at >= 0) last_gate[s.track] = std::max(last_gate[s.track], int64_t(pl.start) + at + n.length);
        }
      }
      first[s.track] = false;
      if (last_gate[s.track] > s.start) return fail(where + "old Arrangement gate overlaps the append");
    }
    const int64_t prior_gate = last_gate[s.track];
    int64_t new_gate = prior_gate;
    bool notes = false;
    for (const auto& n : clip.notes) {
      if (n.num_locks > kMaxLocksPerNote) return fail(where + "invalid parameter locks");
      const auto at = last_onset(n, clip, 0, duration);
      if (at < 0) continue;
      notes = true;
      // A CC lock uses the same held-value cache and handoff. Inactive notes
      // above do not send a CC; preserve their editable locks in the clone.
      if (midi && std::any_of(n.locks, n.locks + n.num_locks, [](const ParamLock& lock) { return cc(lock.id); }))
        return fail(where + "MIDI CC P-lock cannot be exported faithfully");
      if (at + n.length > duration)
        return fail(where + "note gate crosses STOP/relaunch/end");
      if (t.instrument == InstrumentType::Macro && (t.voices == 0 || (t.voices == 1 && n.glide)) &&
          int64_t(s.start) + n.start - prior_gate <= kLegatoGap)
        return fail(where + "legato can join two independent launches");
      new_gate = std::max(new_gate, int64_t(s.start) + at + n.length);
    }
    last_gate[s.track] = new_gate;
    if (notes && t.instrument == InstrumentType::Sampler &&
        (t.sampler.mode == SamplerMode::Kit || t.sampler.mode == SamplerMode::Multi))
      return fail(where + "one-shot sample tails need an explicit source release");
  }
  if (p.next_clip_id == UINT32_MAX || b.spans.size() > uint64_t(UINT32_MAX) - p.next_clip_id)
    return fail("No room for independent Arrangement clip IDs");
  b.preview.placements = int(b.spans.size());
  return true;
}

}  // namespace

bool preview_song_export(const Project& p, const SessionGrid& grid, const EditHistory& edits,
                         SongExportPreview& out, std::string& error) {
  out = {};
  Blueprint b;
  if (!build(p, grid, edits, b, error)) return false;
  out = b.preview;
  return true;
}

bool append_song_export(const Project& p, const SessionGrid& grid, EditHistory& edits,
                        const SongExportPreview& expected, std::string& error) {
  auto stale = [&] { error = "Song or Arrangement changed; preview again"; return false; };
  if (expected.epoch != grid.epoch || expected.generation != grid.generation ||
      expected.revision != edits.revision()) return stale();
  Blueprint b;
  if (!build(p, grid, edits, b, error)) return false;
  if (expected.start != b.preview.start || expected.end != b.preview.end ||
      expected.placements != b.preview.placements || expected.bar_ticks != b.preview.bar_ticks) return stale();

  SongExportBatch batch;
  batch.epoch = expected.epoch;
  batch.generation = expected.generation;
  batch.expected_revision = expected.revision;
  batch.append_start = expected.start;
  for (const auto& track : p.tracks) batch.expected_arrangements.push_back(track.arrangement);
  batch.clips.reserve(b.spans.size());
  for (const auto& s : b.spans) {
    SongExportClip item;
    item.track = p.tracks[s.track].session_id;
    if (s.clip) item.content = *s.clip;
    else { item.content.name = "Song rest"; item.content.length = s.end - s.start; }
    item.content.id = 0;  // only the atomic history transaction may allocate a stable ID
    item.content.track = s.track;
    item.content.session_only = false;
    item.placements.push_back({s.start, 0, 0, Tick(s.end - s.start)});
    batch.clips.push_back(std::move(item));
  }
  return edits.append_song_arrangement(batch, error);
}

}  // namespace twill
