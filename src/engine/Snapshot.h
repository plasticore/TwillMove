// What the audio thread plays: an immutable copy of the project, built on the UI thread after each
// edit and handed over by pointer (design §6, "Threads and edits"). Nothing in it changes after
// it's built, so the audio thread reads it without locks.
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "engine/InsertProcessor.h"
#include "model/Multisample.h"
#include "model/Project.h"
#include "model/Session.h"
#include "model/SongPlan.h"
#if TWILL_PLUGINS
#include "platform/Plugins.h"
#endif

namespace twill {

struct SampleData;
// Finds a loaded sample by path (on the UI thread, while building a snapshot). The samples must
// stay alive while any snapshot or voice may use them (the app's sample cache keeps them).
using SampleResolver = std::function<const SampleData*(const std::string& path)>;
#if TWILL_PLUGINS
// The loaded plugin a Plugin track plays (on the UI thread, while building a snapshot); null if none.
// The app keeps it alive while any snapshot may use it.
using PluginResolver = std::function<PluginInstance*(const Track& t)>;
#endif
// The same for a multisample's preset, read with its zones (and their samples loaded, so `samples`
// finds them); null when it can't be read.
using MultisampleResolver = std::function<const Multisample*(const std::string& path)>;

// A multisample zone as the audio thread plays it: its sample found, and its frames at 48 kHz.
struct SnapZone {
  const SampleData* sample = nullptr;
  int index = 0;  // in the Multisample's zones (missing ones aren't here, so this can differ)
  int lo_key = 0, hi_key = 127, lo_vel = 0, hi_vel = 127, root = 60;
  float tune = 0, gain = 1, pan = 0;
  int begin = 0, end = 0;        // frames
  bool loop = false, one_shot = false;
  int loop_a = 0, loop_b = 0;    // frames
  int xfade = 0;                 // the loop's crossfade, frames (fits the loop and what's before it)
  bool xfade_linear = false;
  float keytrack = 1, veltrack = 1, lo_rand = 0, hi_rand = 1;
  bool tune_after_keytrack = false;
  SeqMode seq = SeqMode::Always;
  int seq_group = 0, seq_length = 0, seq_position = 1;
};

// SamplerSettings without its strings, so the audio thread can copy it freely.
struct SnapSamplerParams {
  SamplerMode mode = SamplerMode::Single;
  int root = 60;
  float fine = 0, start = 0, end = 1;
  LoopMode loop = LoopMode::Off;
  float loop_start = 0, loop_end = 1;
  bool reverse = false;
  int slices = 16;
  bool slice_transients = false;
  float grain_position = 0.35f, grain_size = 0.18f, grain_density = 0.34f;
  int fit_bars = 0;
  float grain_spray = 0.f, grain_scatter = 0.f, grain_spread = 0.f;
  void set(ParamId id, float value);  // for parameter locks
};

// Per-voice automation only copies the parameters. Kit slots are immutable at note onset.
struct SnapSampler : SnapSamplerParams {
  struct Slot {
    float tune = 0, level = 1, pan = 0;
    int choke = 0;
    float decay = 1;
    float send_chorus = 0, send_delay = 0, send_reverb = 0;  // added to the track's
    float filter = 0, drive = 0, start = 0;
  } kit[kKitSlots];
};

// A lane's value at a moment, as the engine applies it.
struct LaneValue {
  ParamId id = kParamNone;
  float value = 0;
};

struct SnapClip {
  ClipId id = 0;              // verify the Session projection still addresses this exact immutable Clip
  uint8_t cc = 0;             // CC A/B used by a playable note lock or nonempty lane
  Tick length = 0;
  std::vector<Note> notes;  // sorted by start
  std::vector<Lane> lanes;
};

struct SnapPlacement {
  Tick start = 0, length = 0, offset = 0;
  const SnapClip* clip = nullptr;
};

struct SnapTrack {
  uint64_t track_id = 0;      // runtime identity, never inferred from an array index
  uint64_t track_reset = 0;     // source replacement with the same stable track ID
  uint64_t mix_track_id = 0, mix_source_reset = 0;  // audio-only identity, independent of Session
  int session_column = -1;    // reverse lookup in the immutable projection
  uint8_t arrangement_cc = 0; // controllers touched by any Arrangement placement
  InstrumentType instrument = InstrumentType::Macro;
  int voices = 1;
  bool legato = false;  // one voice; touching or overlapping notes slur instead of retriggering
  MacroSettings macro;
  SnapSampler sampler;
  ToneSettings tone;
  const SampleData* sample = nullptr;              // the sampler's sample (single and slice modes)
  const SampleData* kit[kKitSlots] = {};           // kit mode
  std::vector<int> slice_points;  // slicing at transients: each slice's first frame, then the last's end
  std::vector<SnapZone> zones;    // multi mode: the preset's zones whose samples are loaded
  float level = 0.8f, pan = 0;
  float send_chorus = 0, send_delay = 0, send_reverb = 0;
  int timing_ms = 0;  // Track::timing_ms
  int swing = kSwingStraight;  // the track's own or the song's (Track::swing)
  Matrix matrix;
  unsigned matrix_mask = 0;
  Modulator mods[kModulators];
  int midi_channel = 0;
  int midi_cc[2] = {1, 74};
#if TWILL_PLUGINS
  PluginInstance* plugin = nullptr;  // Plugin tracks: what plays them
#endif
  bool expression_channel_isolated = true;  // MIDI bend and controllers affect every note on a channel
  bool audible = true;  // scheduler admission; never controlled by a Group's fader/mute/solo
  uint8_t mix_group = 0;  // dry+weighted sends: 0 Direct, 1..kMixGroupCount; never a MIDI address
  bool mix_open = true;   // routed mixer gate: mute first, then union of track and group solos
  InsertPlan insert_fx{};  // dry-only, pre-Group; immutable prepared DSP (no model functions on callback)
  // Sorted unique clip IDs on this track. Built on the UI thread; route admission by the
  // audio thread never scans an arbitrarily large Arrangement. Pointers live in this snapshot.
  std::vector<const SnapClip*> arrangement_clips;
  std::vector<SnapPlacement> placements;  // sorted by start
};

struct SnapSession {
  // Optional control-thread admission for a note-only edit. The callback accepts it
  // only for the exact still-playing run; future launches use the normal slot content.
  struct NoteEdit {
    SessionSlotKey key{};
    ClipId clip = 0;
    uint64_t run = 0, revision = 0;
  };
  struct Slot {
    uint32_t id = 0;             // nonzero with null clip is an invalid binding
    const SnapClip* clip = nullptr;
    bool stop = false;
    uint8_t cc = 0;              // CC A/B used by lanes or note locks
  };
  struct Column {
    uint64_t track = 0;
    int render_index = -1;
    std::array<Slot, SessionGrid::kScenes> slots{};
    std::array<Slot, kFillRows> fills{};
    NoteEdit note_edit{};
  };
  uint64_t epoch = 0;
  uint64_t generation = 0;
  std::array<Column, SessionGrid::kColumns> columns{};
  std::array<uint64_t, SessionGrid::kScenes> scenes{};
  struct FillRow {
    Tick length = 0;
    bool bad_length = false, unsupported_controls = false;
  };
  std::array<FillRow, kFillRows> fill_rows{};
  bool fill_internal_clock = true;
};

enum class SongAdmission : uint8_t { Empty, Ready, Invalid, Conflict, Unsupported };
// Audition-only, carried by the normal snapshot handoff. Never a project Clip or Session run.
struct SnapRecall {
  uint64_t ticket = 0, clock_generation = 0;
  int track = -1;
  SnapClip clip;
};

struct Snapshot {
  SnapRecall recall;
  SnapSession session;
  SongPlan song_plan;  // bounded; completely resolved and preflighted by project_session, off the callback
  SongAdmission song_admission = SongAdmission::Empty;
  uint64_t revision = 0;  // the EditHistory revision it was built from
  float tempo = 120;
  float bar_beats = 4;  // a bar's length in beats (the delay's longest time)
  Tick bar_ticks = 4 * kTicksPerQuarter;  // the same in ticks (swing starts its pairs at each bar)
  Tick swing_unit = kTicksPerQuarter / 4;  // the swing grid's step
  bool midi_clock_out = false;  // 24 clocks a beat, with start and stop, while playing
  bool loop = false;
  Tick loop_start = 0, loop_end = 0;
  MixSettings mix;
  uint64_t mix_project_generation = 0;  // optional producer identity, even without a Session grid
  uint64_t mix_command_watermark = 0;    // set by Engine::submit before publication
  bool mix_routing_valid = true;  // reject an invalid proposal on the producer, never silently flatten it
  bool mix_routing = false;       // audible track destinations or a Group solo require the new mix path
  struct GroupGain { float left = 1, right = 1; };
  std::array<GroupGain, kMixGroupCount> group_gains{};  // post-group stereo balance, level and mute
  bool insert_fx_plan_valid = true;
  bool has_track_insert = false, has_insert_fx = false;  // Engine::submit, actual audible plans
  std::array<InsertPlan, kMixGroupCount> group_inserts{};
  InsertPlan master_insert{};
  bool has_performance_lanes = false;
  bool actions_valid = true;
  std::vector<PerformanceAction> actions;  // immutable, sorted, bounded at projection
  std::vector<SnapClip> clips;    // placements point into this; never resized after building
  std::vector<SnapTrack> tracks;
};

// Builds a snapshot of the first `max_tracks` tracks (the rest stay in the project, silent on this
// device; design §6, "Track count").
std::unique_ptr<Snapshot> build_snapshot(const Project& p, int max_tracks, uint64_t revision,
                                         const SampleResolver& samples = nullptr,
                                         const MultisampleResolver& multisamples = nullptr
#if TWILL_PLUGINS
                                         , const PluginResolver& plugins = nullptr
#endif
);

// Source (not index) ownership of internal voices, route ramps and cached track state.
struct MixTrackMatches {
  std::array<int, kMaxTracks> old_for_new, new_for_old;
  MixTrackMatches() { old_for_new.fill(-1); new_for_old.fill(-1); }
};
bool same_mix_project(const Snapshot* old, const Snapshot& next);
MixTrackMatches match_mix_sources(const Snapshot* old, const Snapshot& next);

// Both manual cues and whole-Song preflight use the same physical MIDI-wire admission rule.
bool session_cc_conflict(const Snapshot& snapshot, const std::array<int, SessionGrid::kColumns>& rows);
// Musical/routing inputs which determine queued entries and their timing. Bounded and RT-safe.
// Edits inside the same compatible Clip may be adopted without restarting its run.
bool compatible_song_snapshots(const Snapshot& before, const Snapshot& after);
// Resolve the grid against freshly built immutable clips. Call on the UI thread.
void project_session(Snapshot& snapshot, const Project& project, const SessionGrid& grid);

}  // namespace twill
