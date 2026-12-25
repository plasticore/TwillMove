// The project: tracks, clips of notes, the arrangement, and instrument settings (design §8).
// Plain data; the UI edits it through Edit commands (model/Edit.h) and the engine plays immutable
// snapshots built from it (engine/Snapshot.h).
#pragma once
#include "model/Matrix.h"
#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "model/InsertFx.h"
#include "model/MixRouting.h"
#include "model/PerformanceArpSettings.h"
#include "model/Scale.h"

namespace twill {

using Tick = int32_t;
constexpr Tick kTicksPerQuarter = 960;
constexpr int kMaxTracks = 16;         // the file format's limit; a device may play fewer
constexpr int kMaxLocksPerNote = 4;
constexpr int kMaxVoicesPerTrack = 8;

// Parameters, by stable id: saved projects keep working as parameters are added. Ids are never
// reused or renumbered.
enum ParamId : uint16_t {
  kParamNone = 0,
  // Macro-oscillator.
  kParamEngine = 1,
  kParamHarmonics = 2,
  kParamTimbre = 3,
  kParamMorph = 4,
  kParamDecay = 5,
  kParamLpgColour = 6,
  kParamFmAmount = 7,
  kParamTimbreAmount = 8,
  kParamMorphAmount = 9,
  kParamPitch = 10,  // modulation destination only: semitones
  // Sampler.
  kParamSampleStart = 20,
  kParamSampleEnd = 21,
  kParamLoopStart = 22,
  kParamLoopEnd = 23,
  kParamFineTune = 24,
  kParamRootNote = 25,
  kParamSlices = 26,
  kParamLoopMode = 27,
  kParamReverse = 28,
  kParamSamplerMode = 29,
  kParamGrainPosition = 31,
  kParamGrainSize = 32,
  kParamGrainDensity = 33,
  kParamSliceMode = 30,  // 0: equal slices, 1: at transients
  // Every instrument: filter, drive, amp envelope.
  kParamFilterType = 40,
  kParamCutoff = 41,
  kParamResonance = 42,
  kParamDrive = 43,
  kParamAttack = 44,
  kParamDecayTime = 45,
  kParamSustain = 46,
  kParamRelease = 47,
  kParamAmpMode = 48,  // macro oscillator: 0 = its own low-pass gate, 1 = the ADSR
  kParamHpCutoff = 49,  // the high-pass half of FilterType::LowHighPass
  // MIDI Out: the track's two assignable controllers (Track::midi_cc), 0-127.
  kParamMidiCcA = 60,
  kParamMidiCcB = 61,
  // Clip lanes for performance gestures. These identify what was played, not which stick was
  // moved: changing a project's stick assignment never reroutes already-recorded automation.
  kParamPerformanceModWheel = 62,
  kParamPerformancePitchBend = 63,
  kParamPerformanceMacro1 = 64,
  kParamPerformanceMacro2 = 65,
  kParamPerformanceMacro3 = 66,
  kParamPerformanceMacro4 = 67,
  // Track mixer.
  kParamLevel = 100,
  kParamPan = 101,
  kParamSendChorus = 102,
  kParamSendDelay = 103,
  kParamSendReverb = 104,
  // Project: master and effects (Project::mix).
  kParamMasterLevel = 300,
  kParamEqLow = 301,
  kParamEqMid = 302,
  kParamEqHigh = 303,
  kParamReverbSize = 304,
  kParamReverbTone = 305,
  kParamDelayTime = 306,
  kParamDelayFeedback = 307,
  kParamChorusRate = 308,
  kParamChorusDepth = 309,
  kParamCompThreshold = 310,  // master compressor: 0 is off
  kParamCompRatio = 311,
  kParamCompRelease = 312,
  kParamLimiter = 313,  // master limiter: 1 on, 0 off (a soft clip instead)
  kParamReverbLofi = 314,  // reverb type: 0 clean, 1 Lo-fi
  kParamDelayWidth = 315,
};

enum class InstrumentType : uint8_t;  // below

// The four logical axes are always LX, LY, RX, RY. Input and lane values are normalized and
// centered at zero; ModWheel uses its positive half (zero wheel at rest, not MIDI value 64).
enum class PerformanceTarget : uint8_t { Off = 0, ModWheel = 1, PitchBend = 2, Macro1 = 3, Macro2 = 4, Macro3 = 5, Macro4 = 6 };
constexpr int kPerformanceAxisCount = 4;
constexpr int kPerformanceTargetCount = int(PerformanceTarget::Macro4) + 1;  // includes Off
constexpr int kPerformanceDestinationCount = int(PerformanceTarget::Macro4);  // excludes Off: Bend, Wheel, M1..M4
constexpr float kPerformanceBendSemitones = 2.0f;  // internal instruments; MIDI receiver sets its own range
ParamId performance_param(PerformanceTarget target);  // Off/invalid -> kParamNone
PerformanceTarget performance_target(ParamId id);   // nonperformance lane -> Off
const char* performance_target_name(PerformanceTarget target);
bool performance_supported(InstrumentType instrument, PerformanceTarget target);
// Underlying Timbre/Morph, Cutoff/Drive or track CC A/B for a macro. All other targets -> None.
ParamId performance_macro_param(InstrumentType instrument, PerformanceTarget target);
float performance_value(float value);  // clamp to [-1,1]; non-finite -> neutral

class PerformanceMapping {
 public:
  PerformanceTarget target(int axis) const;
  // Swap when a non-Off target is already assigned. Any number of axes may be Off.
  // False means out of bounds, unknown target, or no change.
  bool assign(int axis, PerformanceTarget target);
  bool operator==(const PerformanceMapping& o) const { return axes_ == o.axes_; }
  bool operator!=(const PerformanceMapping& o) const { return !(*this == o); }

 private:
  std::array<PerformanceTarget, kPerformanceAxisCount> axes_{{
      PerformanceTarget::Macro1, PerformanceTarget::ModWheel, PerformanceTarget::Macro2, PerformanceTarget::PitchBend}};
};

struct ParamInfo {
  ParamId id;
  const char* name;
  float min, max, default_value;
  bool integer;
};
const ParamInfo* param_info(ParamId id);  // null for unknown ids
const std::vector<ParamInfo>& macro_params();
const std::vector<ParamInfo>& sampler_params();
const std::vector<ParamInfo>& tone_params();   // filter, drive, envelope
const std::vector<ParamInfo>& mixer_params();
const std::vector<ParamInfo>& master_params();   // master level and EQ
const std::vector<ParamInfo>& effect_params();   // reverb, delay, chorus
// A parameter's name as the app shows it for a track: "CC 74" for a MIDI Out controller,
// semantic oscillator labels for Macro engines, and custom Macro names when routed in Mod Matrix.
struct Track;
std::string param_name(const Track& t, ParamId id);

// Synth engine categories (grouping the 24 macro-oscillator models by musical role).
enum class SynthCategory : uint8_t { Analog = 0, FmHarmonic = 1, KeysChord = 2, PhysVocal = 3, DrumsNoise = 4 };
constexpr int kSynthCategoryCount = 5;
const char* synth_category_name(SynthCategory c);
SynthCategory synth_engine_category(int engine);
const std::vector<int>& synth_category_engines(SynthCategory c);
const char* synth_param_label(int engine, ParamId id);
// A MIDI controller's number, with its usual use if it has one ("74 (Cutoff)").
std::string cc_label(int cc);
// Display text for a parameter's value ("1.2 kHz", "40 ms", "Forward").
std::string format_param(ParamId id, float value);
// The same for a track's setting, where its engine reads one in steps: the chiptune arpeggio's chord
// and pattern, and the chord engine's chord, are named ("Minor", "Up-down, 2 octaves"). The sound
// view, parameter locks and automation lanes all show values this way.
std::string format_track_param(const Track& t, ParamId id, float value);
// The macro oscillator reads some settings in steps (the chiptune arpeggio's chord and pattern, the
// chord engine's chord), with a little memory at each step's edge. These move such settings to the
// middle of the step the Sound page names, where the oscillator can only read that step.
float stepped_harmonics(int engine, float v);
float stepped_timbre(int engine, float v);
// One press of a control from `value`: to the middle of the next step where the engine reads the
// setting in steps, else by `fine` of the range (ten times that when coarse), or by 1 (4, or 12 for
// the root note, when coarse) for a whole-number setting. Kept in range.
float step_track_param(const Track& t, ParamId id, float value, int step, bool coarse, float fine);
// "Legato" for 0, else the number of voices.
std::string voices_label(int voices);
// Conversions shared by the engine and the UI.
float cutoff_hz(float v);      // 0-1 to 20 Hz - 20 kHz
float env_seconds(float v);
float env_value(float seconds);  // env_seconds' inverse, kept in range
// A kit slot's decay: the time a hit takes to fade by 60 dB, 20 ms to about 3.6 s; 0 at 1, which
// means no fade (the drum plays to the end of its sample).
float kit_decay_seconds(float v);
// The master compressor's settings in real units.
float comp_threshold_db(float v);  // 0 .. -40
float comp_ratio(float v);         // 1.5 .. 10
float comp_release_seconds(float v);    // 0-1 to 1 ms - 10 s

struct ParamLock {
  ParamId id = kParamNone;
  float value = 0;
  bool operator==(const ParamLock& o) const { return id == o.id && value == o.value; }
};

struct Note {
  uint32_t id = 0;  // unique within its clip, so edits can name a note however notes move
  Tick start = 0, length = kTicksPerQuarter / 4;
  uint8_t pitch = 60;
  uint8_t velocity = 100;
  uint8_t probability = 100;  // percent
  bool glide = false;         // mono tracks: slide from the previous note without retriggering
  uint8_t num_locks = 0;
  ParamLock locks[kMaxLocksPerNote];
  bool enabled = true;  // muted steps retain the exact same note, timing, probability and locks

  bool operator==(const Note& o) const;
  const ParamLock* lock(ParamId id) const;
  bool set_lock(ParamId id, float value);  // false if there's no room for another lock
  void clear_lock(ParamId id);
};

// Automation (design §7, "Lanes"): a parameter's value over the clip's time, as points with
// straight lines between them; before the first point and after the last, the value holds.
struct LanePoint {
  Tick tick = 0;
  float value = 0;
  bool operator==(const LanePoint& o) const { return tick == o.tick && value == o.value; }
};
struct Lane {
  ParamId param = kParamNone;
  std::vector<LanePoint> points;  // sorted by tick, at most one per tick
  bool operator==(const Lane& o) const { return param == o.param && points == o.points; }
  float value_at(Tick t) const;
  void set_point(Tick t, float value);  // adds or replaces the point at t
  void remove_point(Tick t);
};
constexpr int kMaxLanesPerClip = 8;
// Parameters a lane can automate on an instrument (and the mixer's), in menu order. Every track's
// lanes can also automate the effects and master (mix_automatable_params()); a lane for one of
// those on any playing clip sets it for the whole mix.
std::vector<ParamId> automatable_params(InstrumentType t, bool grain = false);
// Instrument parameters which a trigger can actually change (not track/master controls).
std::vector<ParamId> lockable_params(const Track& track);
const std::vector<ParamId>& mix_automatable_params();

using ClipId = uint32_t;  // stable within one project; zero denotes no clip

struct Clip {
  ClipId id = 0;
  int track = 0;
  std::string name;
  Tick length = 4 * kTicksPerQuarter; // canonical loop length in ticks; also the legacy CLIP field
  Tick loopLengthTicks() const { return length; }
  bool session_only = false;  // transient library content unless placed in Arrangement
  std::vector<Note> notes;  // kept sorted by start, then pitch
  std::vector<Lane> lanes;
  uint32_t next_note_id = 1;
  Lane* lane(ParamId p);
  const Lane* lane(ParamId p) const;

  bool operator==(const Clip& o) const;
  Note* find(uint32_t note_id);
  const Note* find(uint32_t note_id) const;
  void sort();
};

// A clip placed on a track's timeline. Plays `length` ticks starting `offset` ticks into the clip,
// looping the clip if `length` is longer than it.
struct Placement {
  Tick start = 0;
  ClipId clip_id = 0;
  Tick offset = 0;
  Tick length = 4 * kTicksPerQuarter;
  bool operator==(const Placement& o) const {
    return start == o.start && clip_id == o.clip_id && offset == o.offset && length == o.length;
  }
};

#if TWILL_PLUGINS
enum class InstrumentType : uint8_t { Macro = 0, Sampler = 1, MidiOut = 2, Plugin = 3 };
#else
enum class InstrumentType : uint8_t { Macro = 0, Sampler = 1, MidiOut = 2 };
#endif
enum class MacroOutput : uint8_t { Main = 0, Aux = 1, Mix = 2, Stereo = 3, Wide = 4 };
// How fast the chiptune engine's arpeggio steps while a note is held: eighth, sixteenth,
// thirty-second or sixty-fourth notes at the song's tempo.
enum class ArpRate : uint8_t { Eighth = 0, Sixteenth = 1, ThirtySecond = 2, SixtyFourth = 3 };
constexpr int kNumArpRates = 4;
inline int arp_steps_per_beat(ArpRate r) { return 2 << int(r); }
inline const char* arp_rate_name(ArpRate r) {
  static const char* const names[kNumArpRates] = {"1/8", "1/16", "1/32", "1/64"};
  return names[int(r)];
}

struct MacroSettings {
  int engine = 8;
  float harmonics = 0.5f, timbre = 0.5f, morph = 0.5f;
  float decay = 0.5f, lpg_colour = 0.5f;
  float fm_amount = 0, timbre_amount = 0, morph_amount = 0;
  MacroOutput output = MacroOutput::Main;
  ArpRate arp_rate = ArpRate::Sixteenth;  // the chiptune engine's arpeggio (track chunk version 9)
  bool operator==(const MacroSettings& o) const;
  float get(ParamId id) const;
  void set(ParamId id, float value);
};

// Multi: a multisample, its zones read from a sample library's preset (model/Multisample.h).
enum class SamplerMode : uint8_t { Single = 0, Slice = 1, Kit = 2, Multi = 3, Grain = 4 };
enum class LoopMode : uint8_t { Off = 0, Forward = 1, PingPong = 2 };
// LowHighPass: a low-pass into a high-pass, no resonance; cutoff is the low-pass's, hp_cutoff the
// high-pass's.
enum class FilterType : uint8_t { Off = 0, LowPass = 1, BandPass = 2, HighPass = 3, LowHighPass = 4, LowPass24 = 5 };

constexpr int kGrainHeldVoices = 3;
constexpr int kKitSlots = 16;  // kit slot i plays on note kKitFirstNote + i
constexpr int kKitFirstNote = 36;

struct KitSlot {
  std::string sample;  // path, relative to the data folder unless absolute
  float tune = 0;      // semitones
  float level = 1;
  float pan = 0;
  int choke = 0;       // 0: none; slots sharing a group cut each other off
  float decay = 1;     // 0-1, see kit_decay_seconds(); 1: the whole sample (track chunk version 8)
  // This drum's own sends, 0-1, added to the track's (version 12): the snare to the reverb, say.
  float send_chorus = 0, send_delay = 0, send_reverb = 0;
  float filter = 0;  // DJ filter: -1 (LP) .. 0 (Off) .. +1 (HP)
  float drive = 0;   // 0..1 per-slot saturation
  float start = 0;   // 0..0.9 sample start fraction
  bool operator==(const KitSlot& o) const {
    return sample == o.sample && tune == o.tune && level == o.level && pan == o.pan && choke == o.choke &&
           decay == o.decay && send_chorus == o.send_chorus && send_delay == o.send_delay &&
           send_reverb == o.send_reverb && filter == o.filter && drive == o.drive && start == o.start;
  }
};

struct SamplerSettings {
  SamplerMode mode = SamplerMode::Single;
  std::string sample;
  int root = 60;
  float fine = 0;               // semitones, -1..1
  float start = 0, end = 1;     // fractions of the sample
  LoopMode loop = LoopMode::Off;
  float loop_start = 0, loop_end = 1;
  bool reverse = false;
  int slices = 16;              // equal: how many; at transients: the most there can be
  bool slice_transients = false;  // track chunk version 6
  KitSlot kit[kKitSlots];
  float grain_position = 0.35f, grain_size = 0.18f, grain_density = 0.34f;
  std::string preset;  // Multi: the preset file, as `sample` is named (track chunk version 10)
  uint8_t fit_bars = 0;  // Auto-Repitch: 0=Off, 1=1/2 bar, 2=1 bar, 3=2 bars, 4=4 bars
  float grain_spray = 0.f, grain_scatter = 0.f, grain_spread = 0.f;  // [0..1]
  bool operator==(const SamplerSettings& o) const;
  float get(ParamId id) const;
  void set(ParamId id, float value);
};

// Modulators (design §6): four per instrument, each driving one parameter.
enum class ModType : uint8_t { Off = 0, Envelope = 1, Lfo = 2, Velocity = 3, KeyTrack = 4 };
enum class LfoShape : uint8_t { Sine = 0, Triangle = 1, Saw = 2, Square = 3, Random = 4 };
constexpr int kModulators = 4;
struct Modulator {
  ModType type = ModType::Off;
  ParamId dest = kParamNone;
  float depth = 0.5f;            // -1..1, as a share of the destination's range (pitch: of 24 semitones)
  LfoShape shape = LfoShape::Sine;
  float rate = 0.5f;             // LFO: 0-1 (free: 0.05-20 Hz; synced: 4 bars to 1/16)
  bool sync = false;
  float attack = 0, decay = 0.4f;  // envelope: 0-1, see env_seconds()
  // LFO: restart with each note, or run on per track (free: from when playback starts; synced:
  // locked to the song position, so a 1-bar LFO lines up with every bar).
  bool retrigger = true;
  bool operator==(const Modulator& o) const {
    return type == o.type && dest == o.dest && depth == o.depth && shape == o.shape && rate == o.rate &&
           sync == o.sync && attack == o.attack && decay == o.decay && retrigger == o.retrigger;
  }
};
const char* mod_type_name(ModType t);
const char* lfo_shape_name(LfoShape s);
float lfo_hz(float rate);                  // free-running rate
// Synced rate: length of a cycle in quarter notes; "1 bar" and longer follow the song's bar,
// `bar_beats` quarter notes long.
float lfo_sync_beats(float rate, float bar_beats = 4);
std::string lfo_rate_text(const Modulator& m);
// Parameters a modulator can drive on an instrument, in menu order.
std::vector<ParamId> mod_destinations(InstrumentType t, bool grain = false);

// The part every instrument shares after its sound source (design §6).
struct ToneSettings {
  FilterType filter = FilterType::Off;
  float cutoff = 1, resonance = 0, drive = 0;
  float hp_cutoff = 0;  // LowHighPass only (track chunk version 11)
  float attack = 0, decay = 0.5f, sustain = 1, release = 0.3f;  // 0-1, see env_seconds()
  int amp_mode = 0;  // macro oscillator: 0 = its low-pass gate, 1 = the ADSR
  bool operator==(const ToneSettings& o) const;
  float get(ParamId id) const;
  void set(ParamId id, float value);
};

#if TWILL_PLUGINS
// A plugin the platform hosts (platform/Plugins.h), as a Plugin track keeps it: which, and its
// state for the file (a PLUG chunk, ProjectFile.cpp).
struct PluginSettings {
  std::string id;      // the plugin's own id: found by it wherever it is installed
  std::string path;    // where it was loaded from: a hint
  std::string name;    // as shown, even where it is not installed
  uint32_t slot = 0;   // the loaded instance it plays (the app's), unique in the project; 0: none
  std::vector<uint8_t> state;  // its own state, as last saved (not compared: the plugin's, not an edit)
  bool operator==(const PluginSettings& o) const {
    return id == o.id && path == o.path && name == o.name && slot == o.slot;
  }
};
#endif

struct Track {
  // Runtime identity moves with this track. The existing file codec and content
  // equality do not persist or compare either value.
  uint64_t session_id = 0;
  uint64_t session_reset = 0;
  // Control-thread ownership for routing even on Arrangement-only builds, where
  // Session never assigns IDs. Moves/copies retain it; files and content equality do not.
  uint64_t mix_track_id = next_mix_track_id();
  uint64_t mix_source_reset = 0;  // clear/undo advance it, never revive the old audio source
  std::string name;
  uint32_t colour = 0;  // index into the theme's track colours, kept when the track moves
  InstrumentType instrument = InstrumentType::Macro;
  int voices = 1;  // 0: legato (one voice; touching or overlapping notes slur, see voices_label())
  MacroSettings macro;
  SamplerSettings sampler;
  ToneSettings tone;
  float level = 0.8f;  // 0-1
  float pan = 0;       // -1..1
  float send_chorus = 0, send_delay = 0, send_reverb = 0;  // 0-1
  // When the track's notes play against the beat, in ms (kTimingMs either way): below 0 early, for a
  // sound that's slow to start; above 0 late. Part of the sound, so sound presets keep it
  // (track chunk version 13).
  int timing_ms = 0;
  // Its own swing (see swing_tick()), or kSwingSong to follow the song's. Part of the music, not the
  // sound, so sound presets don't keep it (track chunk version 14).
  int swing = -1;
  Matrix matrix;
  Modulator mods[kModulators];
  int midi_channel = 0;  // MIDI Out tracks: 0-15 (track chunk version 4)
  int midi_cc[2] = {1, 74};  // MIDI Out tracks: the controllers kParamMidiCcA/B send (version 5)
#if TWILL_PLUGINS
  PluginSettings plugin;     // Plugin tracks
#endif
  bool mute = false, solo = false;
  std::vector<Placement> arrangement;  // sorted by start
  uint8_t mix_group = 0;               // 0 direct to Master, 1..kMixGroupCount; follows the track
  InsertFxSettings insert_fx{};         // project mixer state, never copied into a sound preset
  PerfArpSettings performance_arp{};   // track-owned authored defaults, never in a sound preset

  bool operator==(const Track& o) const;

 private:
  static uint64_t next_mix_track_id() noexcept;
};

// A track's sound, as a sound preset or kit keeps it: the instrument and everything on the sound
// page (engine or sampler settings, kit slots, filter, drive, envelope, modulators, voices), not
// the mixer's settings, name, colour, MIDI or per-track performance defaults.
void copy_sound(const Track& from, Track& to);
constexpr int kTimingMs = 250;  // Track::timing_ms's range, either way
// "On the beat", "30 ms early", "12 ms late".
std::string timing_label(int ms);
// Swing (design §2, "Grooves"): on a grid of 16ths or 8ths, every second step plays later. The
// amount is where that off-beat step falls in its pair of steps, in percent: 50 is straight, 66 a
// triplet feel, 75 the most. Notes keep their places in the piano roll; they play swung.
constexpr int kSwingSong = -1, kSwingStraight = 50, kSwingMax = 75;
enum class SwingGrid : uint8_t { Sixteenths = 0, Eighths = 1 };
Tick swing_unit(SwingGrid g);  // a step of the grid, in ticks
// Where a song position plays with swing, and back. Positions are in ticks; the pairs of steps
// start at each bar (`bar` ticks long; 0: one pair after another from 0), so a bar's first beat
// never moves. A bar with an odd number of steps (7/8 on eighths) plays its last one straight.
double swing_tick(double tick, int swing, Tick unit, Tick bar = 0);
double unswing_tick(double tick, int swing, Tick unit, Tick bar = 0);
// "Off", "58%"; a track's: "Song's", "Off", "58%".
std::string swing_label(int swing);
std::string track_swing_label(int swing);
const char* swing_grid_name(SwingGrid g);
// Whether a track's sound can be kept as a preset: the synth and the sampler (not MIDI Out or a
// plugin).
bool has_sound_preset(const Track& t);
// A sampler track in kit mode: its presets are kits.
bool is_kit(const Track& t);

// The delay's times: MixSettings::delay_time (0-1) picks one of these divisions, evenly spaced: 1/32,
// 1/16, 1/8 triplet, 1/8, dotted 1/8, 1/4, dotted 1/4, 1/2, a bar. (Before PROJ version 9 there were
// seven, 1/16 to 1/2; older songs' settings and lanes are moved onto these when loaded.)
constexpr int kDelayDivisions = 9;
int delay_division(float delay_time);
// The division's length in beats; a bar is `bar_beats` (4 in 4/4, 3 in 6/8).
float delay_division_beats(int division, float bar_beats);
const char* delay_division_name(int division);

// The master section and the send effects' settings.
struct MixSettings {
  float master = 1;                            // 0-1.5
  float eq_low = 0, eq_mid = 0, eq_high = 0;   // -1..1 (x 12 dB)
  float reverb_size = 0.6f, reverb_tone = 0.5f;
  // The reverb's tail kept at 12 bits, as the original was: grainy as it fades, then cut off at
  // about -60 dB. Off: kept in floats, a smooth fade (PROJ version 7; songs from before load clean).
  bool reverb_lofi = false;
  float delay_time = 0.625f;                   // 0-1: a division (delay_division()); 1/4
  float delay_feedback = 0.4f;
  // How far apart the delay's echoes after the first (which is centred) bounce: 0 all in the centre,
  // 1 hard left and right (PROJ version 8; songs from before load at 1, the ping-pong they had).
  float delay_width = 0.7f;
  float chorus_rate = 0.3f, chorus_depth = 0.5f;
  // Master compressor, after the EQ: threshold 0-1 (0 off, 1 = -40 dB), ratio 0-1 (1.5:1 to 10:1),
  // release 0-1 (30 ms to 1 s). See comp_threshold_db() and friends.
  float comp_threshold = 0, comp_ratio = 0.4f, comp_release = 0.4f;
  // Last on the master: a look-ahead peak limiter (ceiling -0.3 dBFS), or when off, a tanh soft clip.
  bool limiter = true;  // PROJ version 6
  bool operator==(const MixSettings& o) const;
  float get(ParamId id) const;
  void set(ParamId id, float value);
};

// Time signatures Twill plays: 1 to 16 beats of a whole, half, quarter, eighth or sixteenth note.
constexpr int kTimeSigNumMax = 16;
constexpr int kTimeSigDens[] = {1, 2, 4, 8, 16};

// MIDI clock (24 a beat, with start, stop and continue): sent, followed, or neither.
enum class MidiClock : uint8_t { Off = 0, Send = 1, Follow = 2 };

// Arrangement-only post-insert gestures. Contiguous ranges may be edited
// independently. A gap restores the unmodified mixer without writing its state.
enum class PerformanceFilter : uint8_t {
  Off = 0,
  HighPass = 1,
  LowPass = 2,
  Stutter = 3,
  TapeStop = 4,
  HalfTime = 5,
  Wash = 6,
};
constexpr int kMaxActions = 1024;
constexpr Tick kMaxActionTick = 1 << 28;  // portable timeline bound, leaves space for safe bar rounding
struct PerformanceAction {
  Tick start = 0, end = 0;  // absolute ticks, [start,end)
  PerformanceFilter filter = PerformanceFilter::Off;
  uint8_t muted_groups = 0; // A=1 B=2
  bool releasing = false;  // releasing one of two held filters can uncover the other
  bool operator==(const PerformanceAction& o) const {
    return start == o.start && end == o.end && filter == o.filter &&
           muted_groups == o.muted_groups && releasing == o.releasing;
  }
  bool operator!=(const PerformanceAction& o) const { return !(*this == o); }
};
bool valid_actions(const std::vector<PerformanceAction>& actions);

struct Project {
  std::string name = "Untitled";
  float tempo = 120;
  // The time signature (design §2, "Time signature"): every bar of the song has it. Set it through
  // set_time_signature(), which keeps it to what Twill plays.
  int time_sig_num = 4, time_sig_den = 4;
  bool loop = true;
  Tick loop_start = 0, loop_end = 4 * 4 * kTicksPerQuarter;
  int key = 0;                            // 0 = C ... 11 = B
  ScaleType scale = ScaleType::Chromatic;  // project-wide key/mode (PROJ v2)
  bool scale_lock = false;                 // editing policy only (optional PROJ v11)
  ScaleContext scale_context() const { return {key, scale, scale_lock}; }
  PerformanceMapping performance_axes;     // project input assignment only (optional PROJ v12)
  MixSettings mix;                         // file version 3
  std::array<MixGroupSettings, kMixGroupCount> mix_groups{};  // ID minus one; optional ROUT
  std::array<InsertFxSettings, kMixGroupCount> group_inserts{};  // same IDs, before group faders
  InsertFxSettings master_insert{};  // music bus only; independent of the original master controls
  MidiClock midi_clock = MidiClock::Off;   // file version 4
  int swing = kSwingStraight;              // file version 10, with swing_grid
  SwingGrid swing_grid = SwingGrid::Sixteenths;
  std::vector<Track> tracks;
  std::vector<Clip> clips;
  uint32_t next_clip_id = 1;
  std::vector<PerformanceAction> actions;

  bool operator==(const Project& o) const;
  // Bars and beats: a beat is the time signature's bottom note (a quarter in 4/4, an eighth in 7/8),
  // a bar its top number of them. All bar arithmetic goes through these, so they are where changes
  // of meter within a song would go.
  Tick beat_ticks() const { return 4 * kTicksPerQuarter / time_sig_den; }
  Tick bar_ticks() const { return time_sig_num * beat_ticks(); }
  int bar_at(Tick t) const { return int(t / bar_ticks()); }        // from 0
  Tick bar_start(int bar) const { return Tick(bar) * bar_ticks(); }
  Tick round_up_to_bar(Tick t) const { return (t + bar_ticks() - 1) / bar_ticks() * bar_ticks(); }
  // Clamped to kTimeSigNumMax and the nearest of kTimeSigDens.
  void set_time_signature(int num, int den);
  Clip* find_clip(uint32_t id);
  const Clip* find_clip(uint32_t id) const;
  Clip& add_clip(int track, Tick length);
  Tick song_end() const;  // end of the last placement or Arrangement gesture
  float track_param(int track, ParamId id) const;
  void set_track_param(int track, ParamId id, float value);
};

}  // namespace twill
