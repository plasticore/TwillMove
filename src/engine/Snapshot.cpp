#include "engine/Snapshot.h"

#include <algorithm>
#include <bitset>
#include <cmath>

#include "engine/Sample.h"

namespace twill {

void SnapSamplerParams::set(ParamId id, float v) {
  // A real-time overlay, not an edit to the instrument. Never construct a string-owning kit here.
  // Keep start/end overrides independent of insertion order; start_sampler bounds the final frames.
  const ParamInfo* info = param_info(id);
  if (!info) return;
  v = std::min(info->max, std::max(info->min, v));
  switch (id) {
    case kParamFineTune: fine = v; break;
    case kParamGrainPosition: grain_position = v; break;
    case kParamGrainSize: grain_size = v; break;
    case kParamGrainDensity: grain_density = v; break;
    case kParamSampleStart: start = v; break;
    case kParamSampleEnd: end = v; break;
    case kParamLoopStart: loop_start = v; break;
    case kParamLoopEnd: loop_end = v; break;
    case kParamReverse: reverse = v > 0.5f; break;
    case kParamRootNote: root = int(v + 0.5f); break;
    case kParamLoopMode: loop = LoopMode(int(v + 0.5f)); break;
    case kParamSlices: slices = int(v + 0.5f); break;
    case kParamSliceMode: slice_transients = v > 0.5f; break;
    case kParamSamplerMode: mode = SamplerMode(int(v + 0.5f)); break;
    default: break;
  }
}

std::unique_ptr<Snapshot> build_snapshot(const Project& p, int max_tracks, uint64_t revision,
                                         const SampleResolver& samples,
                                         const MultisampleResolver& multisamples
#if TWILL_PLUGINS
                                         , const PluginResolver& plugins
#endif
) {
  auto s = std::make_unique<Snapshot>();
  s->revision = revision;
  s->actions_valid = valid_actions(p.actions);
  if (s->actions_valid) s->actions = p.actions;
  s->tempo = p.tempo;
  s->swing_unit = swing_unit(p.swing_grid);
  // An invalid in-memory/imported meter cannot divide by zero before Song admission gets
  // a chance to reject it. Never rewrite the project; ordinary render projection gets 4/4.
  const bool valid_meter = p.time_sig_num >= 1 && p.time_sig_num <= kTimeSigNumMax &&
      std::find(std::begin(kTimeSigDens), std::end(kTimeSigDens), p.time_sig_den) != std::end(kTimeSigDens);
  s->bar_ticks = valid_meter ? p.bar_ticks() : 4 * kTicksPerQuarter;
  s->bar_beats = float(s->bar_ticks) / float(kTicksPerQuarter);
  s->midi_clock_out = p.midi_clock == MidiClock::Send;
  s->loop = p.loop && p.loop_end > p.loop_start;
  s->loop_start = p.loop_start;
  s->loop_end = p.loop_end;
  s->mix = p.mix;
  s->mix_routing_valid = valid_mix_routing(p);
  s->insert_fx_plan_valid = valid_insert_fx(p);
  if (s->insert_fx_plan_valid) {
    for (int g = 0; g < kMixGroupCount; ++g) s->group_inserts[g] = prepare_insert(p.group_inserts[g]);
    s->master_insert = prepare_insert(p.master_insert);
  }
  bool any_group_solo = false;
  for (int g = 0; g < kMixGroupCount; ++g) {
    const auto& group = p.mix_groups[g];
    any_group_solo |= group.solo;
    if (!mix_group_valid(group)) continue;  // producer rejects the complete invalid projection
    const float level = group.mute ? 0.f : group.level;
    // Stereo balance, not equal-power mono pan: unity centre leaves both source channels alone.
    s->group_gains[g] = {level * (group.pan > 0.f ? 1.f - group.pan : 1.f),
                         level * (group.pan < 0.f ? 1.f + group.pan : 1.f)};
  }
  s->mix_routing = any_group_solo;  // an empty solo Group can intentionally solo silence

  s->clips.reserve(p.clips.size());  // placements keep pointers into this vector
  for (const Clip& c : p.clips) {
    SnapClip sc;
    sc.id = c.id;
    sc.length = std::max<Tick>(1, c.loopLengthTicks());
    for (const Note& n : c.notes)
      // A disabled step is still an editable Note, but schedules neither sound nor locks.
      if (n.enabled && n.start >= 0 && n.start < c.length && n.length > 0 &&
          n.num_locks <= kMaxLocksPerNote) sc.notes.push_back(n);
    std::stable_sort(sc.notes.begin(), sc.notes.end(),
                     [](const Note& a, const Note& b) { return a.start < b.start; });
    for (const Lane& l : c.lanes)
      if (!l.points.empty()) sc.lanes.push_back(l);
    auto mark_cc = [&](ParamId id) {
      if (id == kParamMidiCcA || id == kParamMidiCcB) sc.cc |= uint8_t(1u << (id - kParamMidiCcA));
    };
    for (const Lane& l : sc.lanes) {
      mark_cc(l.param);
      if (performance_target(l.param) != PerformanceTarget::Off) s->has_performance_lanes = true;
    }
    for (const Note& n : sc.notes)
      for (int j = 0; j < n.num_locks; ++j) mark_cc(n.locks[j].id);
    s->clips.push_back(std::move(sc));
  }
  auto snap_clip = [&](uint32_t id) -> const SnapClip* {
    for (size_t i = 0; i < p.clips.size(); ++i)
      if (p.clips[i].id == id) return &s->clips[i];
    return nullptr;
  };

  const int n = std::min<int>(int(p.tracks.size()), max_tracks);
  bool any_solo = false;
  for (int i = 0; i < n; ++i) any_solo |= p.tracks[i].solo;
  for (int i = 0; i < n; ++i) {
    const Track& t = p.tracks[i];
    SnapTrack st;
    st.track_id = t.session_id;
    st.track_reset = t.session_reset;
    st.mix_track_id = t.mix_track_id;
    st.mix_source_reset = t.mix_source_reset;
    st.instrument = t.instrument;
    st.voices = std::max(1, std::min(t.voices, kMaxVoicesPerTrack));
    st.legato = t.voices == 0;
    if (t.instrument == InstrumentType::Sampler && t.sampler.mode == SamplerMode::Grain) {
      st.voices = std::min(st.voices, kGrainHeldVoices);
      st.legato = false;
    }
    st.macro = t.macro;
    st.tone = t.tone;
    const SamplerSettings& sm = t.sampler;
    st.sampler.mode = sm.mode;
    st.sampler.root = sm.root;
    st.sampler.fine = sm.fine;
    st.sampler.start = sm.start;
    st.sampler.end = sm.end;
    st.sampler.loop = sm.loop;
    st.sampler.loop_start = sm.loop_start;
    st.sampler.loop_end = sm.loop_end;
    st.sampler.reverse = sm.reverse;
    st.sampler.slices = sm.slices;
    st.sampler.slice_transients = sm.slice_transients;
    st.sampler.grain_position = sm.grain_position;
    st.sampler.grain_size = sm.grain_size;
    st.sampler.grain_density = sm.grain_density;
    st.sampler.fit_bars = sm.fit_bars;
    st.sampler.grain_spray = sm.grain_spray;
    st.sampler.grain_scatter = sm.grain_scatter;
    st.sampler.grain_spread = sm.grain_spread;
    for (int k = 0; k < kKitSlots; ++k)
      st.sampler.kit[k] = SnapSampler::Slot{sm.kit[k].tune,        sm.kit[k].level,      sm.kit[k].pan,
                                           sm.kit[k].choke,       sm.kit[k].decay,      sm.kit[k].send_chorus,
                                           sm.kit[k].send_delay,  sm.kit[k].send_reverb,
                                           sm.kit[k].filter,      sm.kit[k].drive,      sm.kit[k].start};
    if (samples && t.instrument == InstrumentType::Sampler) {
      if (!sm.sample.empty()) st.sample = samples(sm.sample);
      if (st.sample && sm.mode == SamplerMode::Slice && sm.slice_transients)
        st.slice_points = transient_slices(*st.sample, sm.start, sm.end, sm.slices);
      for (int k = 0; k < kKitSlots; ++k)
        if (!sm.kit[k].sample.empty()) st.kit[k] = samples(sm.kit[k].sample);
      const Multisample* ms = sm.mode == SamplerMode::Multi && !sm.preset.empty() && multisamples
                                  ? multisamples(sm.preset) : nullptr;
      if (ms)
        for (size_t zi = 0; zi < ms->zones.size(); ++zi) {
          const Zone& z = ms->zones[zi];
          const SampleData* d = samples(z.sample);
          if (!d || d->frames < 2) continue;  // missing: said when the preset loaded
          // The zone's frames are the file's; the sample is kept at 48 kHz.
          const double scale = d->source_rate > 0 ? 48000.0 / d->source_rate : 1.0;
          auto frame = [&](int f, int fallback) {
            return f < 0 ? fallback : std::max(0, std::min(d->frames, int(std::lround(f * scale))));
          };
          SnapZone sz;
          sz.sample = d;
          sz.index = int(zi);
          sz.lo_key = z.lo_key, sz.hi_key = z.hi_key, sz.lo_vel = z.lo_vel, sz.hi_vel = z.hi_vel, sz.root = z.root;
          sz.tune = z.tune, sz.gain = z.gain, sz.pan = z.pan;
          sz.begin = std::min(d->frames - 1, frame(z.start, 0));
          sz.end = std::max(sz.begin + 1, frame(z.end, d->frames));
          sz.loop = z.loop || (z.loop_if_marked && d->loop_start >= 0 && d->loop_end > d->loop_start);
          sz.one_shot = z.one_shot;
          sz.keytrack = z.keytrack, sz.tune_after_keytrack = z.tune_after_keytrack, sz.veltrack = z.veltrack;
          sz.lo_rand = z.lo_rand, sz.hi_rand = z.hi_rand;
          // Loop points: the zone's, else the file's own markers, else the whole zone.
          const int la = z.loop_start >= 0 ? frame(z.loop_start, 0) : d->loop_start >= 0 ? d->loop_start : sz.begin;
          const int lb = z.loop_end >= 0 ? frame(z.loop_end, 0) + 1 : d->loop_end >= 0 ? d->loop_end : sz.end;
          sz.loop_a = std::max(sz.begin, std::min(sz.end - 1, la));
          sz.loop_b = std::max(sz.loop_a + 1, std::min(sz.end, lb));
          // The crossfade reads as far before the loop's start as it is long, so it fits in both.
          const int xf = z.loop_crossfade > 0 ? int(std::lround(z.loop_crossfade * scale))
                                              : int(std::lround(z.loop_crossfade_s * 48000.0f));
          sz.xfade = std::max(0, std::min({xf, sz.loop_b - sz.loop_a, sz.loop_a}));
          sz.xfade_linear = z.crossfade_linear;
          sz.seq = z.seq, sz.seq_group = z.seq_group, sz.seq_length = z.seq_length, sz.seq_position = z.seq_position;
          st.zones.push_back(sz);
        }
    }
    st.level = t.level;
    st.pan = t.pan;
    st.send_chorus = t.send_chorus;
    st.send_delay = t.send_delay;
    st.send_reverb = t.send_reverb;
    st.timing_ms = t.timing_ms;
    st.swing = t.swing == kSwingSong ? p.swing : t.swing;
    st.matrix = t.matrix;
    st.matrix_mask = t.matrix.mask();
    for (int m = 0; m < kModulators; ++m) st.mods[m] = t.mods[m];
    st.midi_channel = t.midi_channel;
    st.midi_cc[0] = t.midi_cc[0];
    st.midi_cc[1] = t.midi_cc[1];
#if TWILL_PLUGINS
    if (plugins && t.instrument == InstrumentType::Plugin) st.plugin = plugins(t);
#endif
    if (track_supports_mix_group(t) && t.mix_group <= kMixGroupCount) st.mix_group = t.mix_group;
    s->mix_routing |= st.mix_group != 0;
    // A grouped internal track keeps its phase while another track is solo: Group solo can
    // then open it without retriggering a note or changing a Session/Song/MIDI owner.
    // Direct tracks (including external MIDI) retain their original scheduler admission.
    st.audible = !t.mute && (!any_solo || t.solo || st.mix_group != 0);
    const bool own_group_solo = st.mix_group && p.mix_groups[st.mix_group - 1].solo;
    st.mix_open = !t.mute && (!(any_solo || any_group_solo) || t.solo || own_group_solo);
    if (s->insert_fx_plan_valid && track_supports_insert_fx(t)) st.insert_fx = prepare_insert(t.insert_fx);
    for (const Placement& pl : t.arrangement) {
      const SnapClip* c = snap_clip(pl.clip_id);
      if (!c || pl.length <= 0) continue;
      st.arrangement_cc |= c->cc;
      st.arrangement_clips.push_back(c);
      st.placements.push_back(SnapPlacement{pl.start, pl.length, pl.offset, c});
    }
    std::sort(st.arrangement_clips.begin(), st.arrangement_clips.end(),
              [](const SnapClip* a, const SnapClip* b) { return a->id < b->id; });
    st.arrangement_clips.erase(std::unique(st.arrangement_clips.begin(), st.arrangement_clips.end()),
                               st.arrangement_clips.end());
    std::sort(st.placements.begin(), st.placements.end(),
              [](const SnapPlacement& a, const SnapPlacement& b) { return a.start < b.start; });
    s->tracks.push_back(std::move(st));
  }
  // A muted sibling may still receive live MIDI keyboard input. Only an exclusively routed
  // channel can isolate performance bend/CC to one track; normal pre-existing CC rules stand.
  std::array<int, 16> channel_users{};
  for (const auto& track : s->tracks)
    if (track.instrument == InstrumentType::MidiOut) ++channel_users[track.midi_channel & 15];
  for (auto& track : s->tracks)
    if (track.instrument == InstrumentType::MidiOut)
      track.expression_channel_isolated = channel_users[track.midi_channel & 15] == 1;
  return s;
}

bool same_mix_project(const Snapshot* old, const Snapshot& next) {
  // Legacy Arrangement has no Session epoch. App provides a generation even in that mode.
  return old && old->mix_project_generation == next.mix_project_generation &&
      old->session.epoch == next.session.epoch;
}

MixTrackMatches match_mix_sources(const Snapshot* old, const Snapshot& next) {
  MixTrackMatches matched;
  if (!same_mix_project(old, next)) return matched;
  const int a_size = std::min(kMaxTracks, int(old->tracks.size()));
  const int b_size = std::min(kMaxTracks, int(next.tracks.size()));
  const auto session_id = [&](const SnapTrack& t) { return t.track_id && (next.session.epoch || !t.mix_track_id); };
  const auto id = [&](const SnapTrack& t) { return session_id(t) ? t.track_id : t.mix_track_id; };
  const auto same_id = [&](const SnapTrack& a, const SnapTrack& b) {
    // Prefer the installed Session identity. Otherwise keep the two ID namespaces separate.
    return session_id(a) == session_id(b) && id(a) && id(a) == id(b);
  };
  for (int i = 0; i < a_size; ++i) {
    const auto& a = old->tracks[i];
    if (!id(a) || std::count_if(old->tracks.begin(), old->tracks.begin() + a_size,
        [&](const auto& track) { return same_id(a, track); }) != 1) continue;
    int j = -1;
    for (int k = 0; k < b_size; ++k) {
      if (!same_id(a, next.tracks[k])) continue;
      if (j >= 0) { j = -1; break; }  // a copied/ambiguous identity cannot inherit an old voice
      j = k;
    }
    if (j < 0) continue;
    const auto& b = next.tracks[j];
    if (a.instrument != b.instrument || a.track_reset != b.track_reset ||
        a.mix_source_reset != b.mix_source_reset) continue;
    matched.new_for_old[i] = j;
    matched.old_for_new[j] = i;
  }
  return matched;  // no match: fail closed, never pretend the occupant of the same index is the same source
}

bool session_cc_conflict(const Snapshot& snapshot, const std::array<int, SessionGrid::kColumns>& rows) {
  // Same channel + controller is one physical wire. Incoming Session locks/lanes
  // cannot take that wire from another Session or from another track's Arrangement
  // (which may be returned at any time). Arrangement-only collisions keep their legacy behavior.
  const auto& grid = snapshot.session;
  std::bitset<16 * 128> sessions;
  for (int col = 0; col < SessionGrid::kColumns; ++col) {
    const int row = rows[col];
    const auto& column = grid.columns[col];
    if (row < 0 || row >= SessionGrid::kScenes || column.render_index < 0) continue;
    const auto& track = snapshot.tracks[column.render_index];
    const uint8_t cc = column.slots[row].cc;
    if (!cc || track.instrument != InstrumentType::MidiOut || !track.audible) continue;
    const int channel = (track.midi_channel & 15) * 128;
    for (int i = 0; i < 2; ++i) {
      if (!(cc & (1 << i))) continue;
      const int controller = track.midi_cc[i] & 127;
      if (sessions.test(channel + controller)) return true;
      for (const auto& other : snapshot.tracks) {
        if (&other == &track || !other.audible || other.instrument != InstrumentType::MidiOut ||
            (other.midi_channel & 15) != (track.midi_channel & 15)) continue;
        for (int j = 0; j < 2; ++j)
          if ((other.arrangement_cc & (1 << j)) && (other.midi_cc[j] & 127) == controller) return true;
      }
    }
    // CC A and B may intentionally target the same controller within one track.
    for (int i = 0; i < 2; ++i)
      if (cc & (1 << i)) sessions.set(channel + (track.midi_cc[i] & 127));
  }
  return false;
}

bool compatible_song_snapshots(const Snapshot& a, const Snapshot& b) {
  const auto& p = a.song_plan;
  const auto& q = b.song_plan;
  if (a.song_admission != SongAdmission::Ready || b.song_admission != SongAdmission::Ready ||
      a.session.epoch != b.session.epoch || a.session.generation != b.session.generation ||
      p.count != q.count || p.epoch != q.epoch || p.generation != q.generation ||
      p.bar_ticks != q.bar_ticks || p.total_ticks != q.total_ticks ||
      a.tempo != b.tempo || a.bar_ticks != b.bar_ticks || a.loop != b.loop ||
      a.loop_start != b.loop_start || a.loop_end != b.loop_end || a.swing_unit != b.swing_unit ||
      a.midi_clock_out != b.midi_clock_out || a.tracks.size() != b.tracks.size()) return false;
  for (int i = 0; i < p.count; ++i) {
    const auto& x = p.entries[i];
    const auto& y = q.entries[i];
    if (x.scene != y.scene || x.row != y.row || x.start != y.start || x.duration != y.duration) return false;
  }
  for (size_t i = 0; i < a.tracks.size(); ++i) {
    const auto& x = a.tracks[i];
    const auto& y = b.tracks[i];
    if (x.track_id != y.track_id || x.instrument != y.instrument ||
        x.session_column != y.session_column || x.audible != y.audible ||
        x.timing_ms != y.timing_ms || x.swing != y.swing) return false;
    if (x.instrument == InstrumentType::MidiOut &&
        (x.midi_channel != y.midi_channel || x.midi_cc[0] != y.midi_cc[0] ||
         x.midi_cc[1] != y.midi_cc[1] || x.arrangement_cc != y.arrangement_cc ||
         x.expression_channel_isolated != y.expression_channel_isolated)) return false;
  }
  if (a.session.scenes != b.session.scenes) return false;
  for (int i = 0; i < SessionGrid::kColumns; ++i) {
    const auto& x = a.session.columns[i];
    const auto& y = b.session.columns[i];
    if (x.track != y.track || x.render_index != y.render_index) return false;
    for (int r = 0; r < SessionGrid::kScenes; ++r) {
      const auto& old = x.slots[r];
      const auto& fresh = y.slots[r];
      if (old.id != fresh.id || old.stop != fresh.stop || old.cc != fresh.cc ||
          bool(old.clip) != bool(fresh.clip) || (old.clip && old.clip->length != fresh.clip->length))
        return false;
    }
  }
  return true;
}

static SongAdmission project_song(Snapshot& s, const Project& project, const SessionGrid& grid) {
  s.song_plan = {};
  if (grid.song.empty()) return SongAdmission::Empty;
  // Bound the deltas visited by the grid; use the same supported range as the tempo editor.
  if (!std::isfinite(project.tempo) || project.tempo < 20 || project.tempo > 300) return SongAdmission::Invalid;
  // This project can keep following MIDI in ordinary Session. Song explicitly owns its transport.
  if (project.midi_clock == MidiClock::Follow) return SongAdmission::Unsupported;
#if TWILL_PLUGINS
  // Plugin timed gates do not distinguish background Arrangement vs live/audition ownership.
  // Do not promise an isolated Song stop if a background plugin arrangement would run.
  for (const auto& track : s.tracks)
    if (track.audible && track.instrument == InstrumentType::Plugin && !track.placements.empty())
      return SongAdmission::Unsupported;
#endif
  std::string error;  // UI thread only
  if (!plan_song(project, grid, s.song_plan, error)) return SongAdmission::Invalid;
  std::array<int, SessionGrid::kColumns> owners;
  owners.fill(-1);  // clean start, uncovered columns continue Arrangement
  for (int i = 0; i < s.song_plan.count; ++i) {
    const int row = s.song_plan.entries[i].row;
    for (int c = 0; c < SessionGrid::kColumns; ++c) {
      const auto& col = s.session.columns[c];
      const auto& slot = col.slots[row];
      if (!slot.id && !grid.columns[c].stops[row]) continue;
      if (col.render_index < 0) return SongAdmission::Unsupported;  // current device's track limit
      if (slot.id && (!slot.clip || slot.clip->length <= 0)) return SongAdmission::Invalid;
      owners[c] = slot.id ? row : SessionGrid::kScenes;  // STOP or new run; EMPTY leaves owner untouched
    }
    if (session_cc_conflict(s, owners)) return SongAdmission::Conflict;
  }
  return SongAdmission::Ready;
}

void project_session(Snapshot& snapshot, const Project& project, const SessionGrid& grid) {
  auto& session = snapshot.session;
  session = {};
  for (auto& track : snapshot.tracks) track.session_column = -1;
  session.epoch = grid.epoch;
  session.generation = grid.generation;
  session.scenes = grid.scenes;
  session.fill_internal_clock = project.midi_clock != MidiClock::Follow;
  for (int row = 0; row < kFillRows; ++row) session.fill_rows[row].length = snapshot.bar_ticks * grid.fill_bars[row];
  const auto resolve_clip = [&](ClipId id) {
    size_t found = project.clips.size();
    if (id) for (size_t i = 0; i < project.clips.size(); ++i) {
      if (project.clips[i].id != id) continue;
      if (found != project.clips.size()) return project.clips.size();
      found = i;
    }
    return found;
  };
  for (int column = 0; column < SessionGrid::kColumns; ++column) {
    auto& projected = session.columns[column];
    projected.track = grid.columns[column].track;
    const int index = grid.track_index(project, column);
    if (index >= 0 && index < int(snapshot.tracks.size()) && snapshot.tracks[index].track_id == projected.track) {
#if TWILL_PLUGINS
      if (snapshot.tracks[index].instrument != InstrumentType::Plugin)
#endif
        projected.render_index = index;
    }
    if (projected.render_index >= 0) snapshot.tracks[projected.render_index].session_column = column;
    for (int scene = 0; scene < SessionGrid::kScenes; ++scene) {
      auto& slot = projected.slots[scene];
      slot.id = grid.columns[column].clips[scene];
      slot.stop = grid.columns[column].stops[scene] && projected.render_index >= 0;
      if (!slot.id || projected.render_index < 0) continue;
      const size_t found = resolve_clip(slot.id);
      if (found == project.clips.size() || found >= snapshot.clips.size() ||
          snapshot.clips[found].id != slot.id || project.clips[found].length <= 0 ||
          snapshot.clips[found].length != project.clips[found].loopLengthTicks()) continue;
      slot.clip = &snapshot.clips[found];
      slot.cc = slot.clip->cc;
    }
    for (int row = 0; row < kFillRows; ++row) {
      auto& slot = projected.fills[row];
      auto& timing = session.fill_rows[row];
      slot.id = grid.columns[column].fills[row];
      if (!slot.id || projected.render_index < 0) continue;
      const auto instrument = snapshot.tracks[projected.render_index].instrument;
      if (instrument != InstrumentType::Sampler && instrument != InstrumentType::Macro) continue;
      const size_t found = resolve_clip(slot.id);
      if (found >= project.clips.size() || found >= snapshot.clips.size() ||
          snapshot.clips[found].id != slot.id || project.clips[found].length != timing.length ||
          !project.clips[found].session_only || project.clips[found].track != index) {
        timing.bad_length = true; continue;
      }
      const auto& source = project.clips[found];
      if (!source.lanes.empty() || std::any_of(source.notes.begin(), source.notes.end(),
                                        [](const Note& n) { return n.num_locks; })) {
        timing.unsupported_controls = true;
        continue;
      }
      const auto& clip = snapshot.clips[found];
      if (std::any_of(clip.notes.begin(), clip.notes.end(),
                      [](const Note& n) { return n.velocity && n.probability; })) slot.clip = &clip;
    }
  }
  snapshot.song_admission = project_song(snapshot, project, grid);
}

}  // namespace twill
