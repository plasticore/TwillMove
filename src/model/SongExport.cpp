#include "model/SongExport.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <utility>
#include <vector>

#include "model/Edit.h"
#include "model/SongPlan.h"
#include "model/SessionTake.h"

namespace twill {
namespace {

// Preview holds references only. No Clip is copied and no ID, placement or history
// entry is allocated until all tracks and the whole proposed interval have passed.
struct Span {
  int track, section;
  Tick start, end;
  const Clip* clip;  // null denotes a deliberately persisted, zero-event Song rest
  Tick offset = 0;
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

// Session releases a run at STOP/relaunch/end. A normal Placement has no
// matching release, so prove that each Kit voice is already gone by that edge.
// The final occurrence of each pad is sufficient at fixed tuning: earlier hits
// cannot finish later. EMPTY and repeat boundaries stay inside the same span.
std::string kit_tail_problem(const Track& t, const Clip& c, Tick offset, Tick length,
                             int64_t edge, float bpm, const SongSampleFrames& frames) {
  std::array<int64_t, kKitSlots> last, certain;
  last.fill(-1);
  certain.fill(-1);
  for (const auto& n : c.notes) {
    const auto at = last_onset(n, c, offset, length);
    if (at < 0) continue;
    const int pad = n.pitch - kKitFirstNote;
    if (pad < 0 || pad >= kKitSlots) return "note outside the Kit";
    if (n.num_locks > kMaxLocksPerNote || n.lock(kParamSamplerMode) || n.lock(kParamFineTune))
      return "Kit tuning or mode lock needs direct Song render";
    last[pad] = std::max(last[pad], at);
    if (n.probability == 100) certain[pad] = std::max(certain[pad], at);
  }
  if (*std::max_element(last.begin(), last.end()) < 0) return {};
  if (!std::isfinite(bpm) || bpm <= 0) return "invalid Kit tempo";
  for (const auto& mod : t.mods)
    if (mod.type != ModType::Off && mod.dest == kParamPitch && mod.depth != 0)
      return "Kit pitch modulation needs direct Song render";
  for (const auto& lane : c.lanes)
    if (!lane.points.empty() && (lane.param == kParamSamplerMode || lane.param == kParamFineTune ||
                                 lane.param == kParamPerformancePitchBend))
      return "Kit pitch or mode automation needs direct Song render";

  constexpr double rate = 48000.;  // SampleData::frames, not the source WAV rate
  constexpr double guard = 48.;    // four 12-frame grids for onset/edge rounding and final voice retirement
  const double frames_per_tick = rate * 60. / (double(bpm) * kTicksPerQuarter);
  for (int pad = 0; pad < kKitSlots; ++pad) {
    if (last[pad] < 0) continue;
    const auto& slot = t.sampler.kit[pad];
    const int count = frames && !slot.sample.empty() ? frames(slot.sample) : 0;
    if (count < 2) return "Kit sample not loaded: note " + std::to_string(kKitFirstNote + pad);
    const double speed = std::exp2(double(slot.tune + t.sampler.fine) / 12.);
    if (!(speed > 0) || !std::isfinite(speed)) return "invalid Kit tuning";
    const double room = (edge - last[pad]) * frames_per_tick;
    if (std::ceil(count / speed) + guard <= room) continue;

    // Only a guaranteed *later* strike can silence the last open hat. With
    // Engine's 5 ms forced ADSR release, level <= 1 reaches < 1e-4 in just
    // over 10 ms. Reserve 12 ms plus rounding; never count a probabilistic
    // strike, the incoming section, or a mere note gate as a choke.
    bool choked = false;
    if (slot.choke > 0) {
      for (int j = 0; j < kKitSlots; ++j) {
        if (t.sampler.kit[j].choke == slot.choke && certain[j] > last[pad] &&
            (edge - certain[j]) * frames_per_tick >= .012 * rate + guard) {
          choked = true;
          break;
        }
      }
    }
    if (!choked)
      return "Kit tail at note " + std::to_string(kKitFirstNote + pad) +
             " crosses a source boundary; render Song instead";
  }
  return {};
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
           Blueprint& b, std::string& error, const SongSampleFrames& frames,
           const SessionTake* take = nullptr) {
  SongPlan plan;
  if (take) {
    if (take->status.load() != SessionTake::Ready || take->revision != edits.revision() ||
        take->epoch != grid.epoch || take->layout != grid.generation || take->bar != p.bar_ticks() ||
        take->bar <= 0 || take->length <= 0 || take->length % take->bar || take->count > take->events.size()) {
      error = "Take changed or incomplete; arrangement unchanged";
      return false;
    }
    plan.total_ticks = take->length;
    plan.bar_ticks = take->bar;
    plan.count = 1;  // only used for naming a trailing rest; the take has its own timeline
  } else if (!plan_song(p, grid, plan, error)) return false;
  auto fail = [&](const std::string& why) { error = why; return false; };

  if (!valid_actions(p.actions)) return fail("Invalid Arrangement actions");
  int64_t last_placement = p.actions.empty() ? 0 : p.actions.back().end;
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
  if (take) {
    std::array<int, SessionGrid::kColumns> opened;
    opened.fill(-1);
    Tick previous = 0;
    for (size_t i = 0; i < take->count; ++i) {
      const auto& e = take->events[i];
      const int col = grid.column_for_track(e.track);
      const int track = col < 0 ? -1 : grid.track_index(p, col);
      if (track < 0 || e.tick < previous || e.tick >= take->length)
        return fail("Take track or timeline changed");
      previous = e.tick;
      if (opened[col] >= 0) {
        auto& span = b.spans[size_t(opened[col])];
        span.end = std::min(span.end, Tick(anchor + e.tick));
        if (span.end <= span.start) return fail("Two changes fall on the same tick");
        opened[col] = -1;
      }
      if (!e.id) continue;
      const auto& source = grid.columns[col];
      if (!e.run || e.row < 0 || e.row >= (e.fill ? kFillRows : SessionGrid::kScenes) ||
          (e.fill ? source.fills[e.row] : source.clips[e.row]) != e.id)
        return fail("Take source changed");
      const auto* clip = p.find_clip(e.id);
      if (!clip || clip->track != track || e.offset < 0 || e.offset >= clip->length)
        return fail("Take source clip changed");
      // A pre-existing note whose gate spans the first bar cannot be chased
      // by a normal Placement. A Fill return intentionally never chases.
      if (!e.tick && e.offset && !is_kit(p.tracks[track])) {
        for (const auto& n : clip->notes) {
          if (!playable(n, *clip)) continue;
          const auto age = (int64_t(e.offset) - n.start + clip->length) % clip->length;
          if (age && age < n.length)
            return fail("A note is held across the first bar; start from its launch");
        }
      }
      opened[col] = int(b.spans.size());
      // Fill is a one-shot, not a loop. At fractional subblock boundaries the
      // returning source can first sound one tick AFTER the Fill's exclusive
      // end. Preserve that hole and the actual resume phase independently.
      const int64_t start = anchor + e.tick;
      const Tick end = e.fill ? Tick(std::min<int64_t>(b.preview.end, start + clip->length - e.offset))
                              : b.preview.end;
      b.spans.push_back({track, int(i), Tick(start), end, clip, e.offset});
    }
    if (b.spans.empty()) return fail("No performed Session clips");
    for (const auto& span : b.spans) last_music = std::max(last_music, Tick(span.end - anchor));
  } else for (int col = 0; col < SessionGrid::kColumns; ++col) {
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

    const bool kit = is_kit(t);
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
        if (kit) {
          const auto problem = kit_tail_problem(t, *old, pl.offset, pl.length, int64_t(s.start) - pl.start, p.tempo, frames);
          if (!problem.empty()) return fail(where + "prior Arrangement: " + problem);
          continue;  // note lengths are not gates on Kit
        }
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
      const auto at = last_onset(n, clip, s.offset, duration);
      if (at < 0) continue;
      notes = true;
      // A CC lock uses the same held-value cache and handoff. Inactive notes
      // above do not send a CC; preserve their editable locks in the clone.
      if (midi && std::any_of(n.locks, n.locks + n.num_locks, [](const ParamLock& lock) { return cc(lock.id); }))
        return fail(where + "MIDI CC P-lock cannot be exported faithfully");
      if (kit) continue;  // preserve the original editable gate; one-shots are checked below
      if (at + n.length > duration)
        return fail(where + "note gate crosses STOP/relaunch/end");
      if (t.instrument == InstrumentType::Macro && (t.voices == 0 || (t.voices == 1 && n.glide)) &&
          int64_t(s.start) + (int64_t(n.start) + clip.length - s.offset) % clip.length - prior_gate <= kLegatoGap)
        return fail(where + "legato can join two independent launches");
      new_gate = std::max(new_gate, int64_t(s.start) + at + n.length);
    }
    last_gate[s.track] = new_gate;
    if (notes && kit) {
      if (p.midi_clock == MidiClock::Follow) return fail(where + "Kit tail check needs a fixed internal clock");
      const auto problem = kit_tail_problem(t, clip, s.offset, duration, duration, p.tempo, frames);
      if (!problem.empty()) return fail(where + problem);
    }
    if (notes && t.instrument == InstrumentType::Sampler && t.sampler.mode == SamplerMode::Multi)
      return fail(where + "Multi one-shot tails need an explicit source release");
  }
  if (p.next_clip_id == UINT32_MAX || b.spans.size() > uint64_t(UINT32_MAX) - p.next_clip_id)
    return fail("No room for independent Arrangement clip IDs");
  b.preview.placements = int(b.spans.size());
  return true;
}

}  // namespace

bool preview_song_export(const Project& p, const SessionGrid& grid, const EditHistory& edits,
                         SongExportPreview& out, std::string& error, const SongSampleFrames& frames) {
  out = {};
  Blueprint b;
  if (!build(p, grid, edits, b, error, frames)) return false;
  out = b.preview;
  return true;
}

bool prepare_session_take(const Project& p, const SessionGrid& grid, const EditHistory& edits,
                          const SessionTake& take, SongExportBatch& batch, std::string& error,
                          const SongSampleFrames& frames) {
  Blueprint b;
  if (!build(p, grid, edits, b, error, frames, &take)) return false;
  batch = {};
  if (take.action_count > take.actions.size() || take.action_count + p.actions.size() > kMaxActions) {
    error = "Not enough room for the recorded performance actions"; return false;
  }
  batch.actions.assign(take.actions.begin(), take.actions.begin() + take.action_count);
  if (!valid_actions(batch.actions) || (!batch.actions.empty() &&
      (batch.actions.back().end > take.length || int64_t(batch.actions.back().end) + b.preview.start > kMaxActionTick))) {
    error = "Invalid or out-of-range recorded performance actions"; return false;
  }
  for (auto& action : batch.actions) {
    action.start += b.preview.start;
    action.end += b.preview.start;
  }
  batch.performed = true;
  batch.epoch = grid.epoch;
  batch.generation = grid.generation;
  batch.expected_revision = edits.revision();
  batch.append_start = b.preview.start;
  for (const auto& track : p.tracks) batch.expected_arrangements.push_back(track.arrangement);
  for (const auto& span : b.spans) {
    SongExportClip item;
    item.track = p.tracks[span.track].session_id;
    if (span.clip) item.content = *span.clip;
    else { item.content.name = "Take rest"; item.content.length = span.end - span.start; }
    item.content.id = 0;
    item.content.track = span.track;
    item.content.session_only = false;
    item.placements.push_back({span.start, 0, span.offset, Tick(span.end - span.start)});
    batch.clips.push_back(std::move(item));
  }
  return true;
}

bool append_song_export(const Project& p, const SessionGrid& grid, EditHistory& edits,
                        const SongExportPreview& expected, std::string& error, const SongSampleFrames& frames) {
  auto stale = [&] { error = "Song or Arrangement changed; preview again"; return false; };
  if (expected.epoch != grid.epoch || expected.generation != grid.generation ||
      expected.revision != edits.revision()) return stale();
  Blueprint b;
  if (!build(p, grid, edits, b, error, frames)) return false;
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
