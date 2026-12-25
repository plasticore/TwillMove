#include "model/Project.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace twill {

namespace {
const std::vector<ParamInfo> kMacroParams = {
    {kParamEngine, "Engine", 0, 25, 8, true},
    {kParamHarmonics, "Harmonics", 0, 1, 0.5f, false},
    {kParamTimbre, "Timbre", 0, 1, 0.5f, false},
    {kParamMorph, "Morph", 0, 1, 0.5f, false},
    {kParamDecay, "Decay", 0, 1, 0.5f, false},
    {kParamLpgColour, "LPG colour", 0, 1, 0.5f, false},
    {kParamFmAmount, "FM amount", -1, 1, 0, false},
    {kParamTimbreAmount, "Timbre amount", -1, 1, 0, false},
    {kParamMorphAmount, "Morph amount", -1, 1, 0, false},
    {kParamPitch, "Pitch", -24, 24, 0, false},
};
const std::vector<ParamInfo> kSamplerParams = {
    {kParamSamplerMode, "Mode", 0, 4, 0, true},
    {kParamRootNote, "Root note", 0, 127, 60, true},
    {kParamFineTune, "Fine tune", -1, 1, 0, false},
    {kParamSampleStart, "Start", 0, 1, 0, false},
    {kParamSampleEnd, "End", 0, 1, 1, false},
    {kParamLoopMode, "Loop", 0, 2, 0, true},
    {kParamLoopStart, "Loop start", 0, 1, 0, false},
    {kParamLoopEnd, "Loop end", 0, 1, 1, false},
    {kParamReverse, "Reverse", 0, 1, 0, true},
    {kParamSliceMode, "Slice", 0, 1, 0, true},
    {kParamSlices, "Slices", 2, 64, 16, true},
    {kParamGrainPosition, "Position", 0, 1, 0.35f, false},
    {kParamGrainSize, "Grain size", 0, 1, 0.18f, false},
    {kParamGrainDensity, "Density", 0, 1, 0.34f, false},
};
const std::vector<ParamInfo> kToneParams = {
    {kParamFilterType, "Filter", 0, 5, 0, true},
    {kParamCutoff, "Cutoff", 0, 1, 1, false},
    {kParamResonance, "Resonance", 0, 1, 0, false},
    {kParamHpCutoff, "HP cutoff", 0, 1, 0, false},
    {kParamDrive, "Drive", 0, 1, 0, false},
    {kParamAmpMode, "Amp", 0, 1, 0, true},
    {kParamAttack, "Attack", 0, 1, 0, false},
    {kParamDecayTime, "Decay", 0, 1, 0.5f, false},
    {kParamSustain, "Sustain", 0, 1, 1, false},
    {kParamRelease, "Release", 0, 1, 0.3f, false},
};
const std::vector<ParamInfo> kMixerParams = {
    {kParamLevel, "Level", 0, 1, 0.8f, false},
    {kParamPan, "Pan", -1, 1, 0, false},
    {kParamSendChorus, "Chorus send", 0, 1, 0, false},
    {kParamSendDelay, "Delay send", 0, 1, 0, false},
    {kParamSendReverb, "Reverb send", 0, 1, 0, false},
};
const std::vector<ParamInfo> kMasterParams = {
    {kParamMasterLevel, "Master level", 0, 1.5f, 1, false},
    {kParamEqLow, "EQ low", -1, 1, 0, false},
    {kParamEqMid, "EQ mid", -1, 1, 0, false},
    {kParamEqHigh, "EQ high", -1, 1, 0, false},
};
const std::vector<ParamInfo> kEffectParams = {
    {kParamReverbSize, "Reverb size", 0, 1, 0.6f, false},
    {kParamReverbTone, "Reverb tone", 0, 1, 0.5f, false},
    {kParamReverbLofi, "Reverb type", 0, 1, 0, true},
    {kParamDelayTime, "Delay time", 0, 1, 0.625f, false},
    {kParamDelayFeedback, "Delay feedback", 0, 1, 0.4f, false},
    {kParamDelayWidth, "Delay width", 0, 1, 0.7f, false},
    {kParamChorusRate, "Chorus rate", 0, 1, 0.3f, false},
    {kParamChorusDepth, "Chorus depth", 0, 1, 0.5f, false},
    {kParamCompThreshold, "Comp threshold", 0, 1, 0, false},
    {kParamCompRatio, "Comp ratio", 0, 1, 0.4f, false},
    {kParamCompRelease, "Comp release", 0, 1, 0.4f, false},
    {kParamLimiter, "Limiter", 0, 1, 1, true},
};
const std::vector<ParamInfo> kMidiParams = {
    {kParamMidiCcA, "CC A", 0, 127, 64, true},
    {kParamMidiCcB, "CC B", 0, 127, 64, true},
};
// Indexed by PerformanceTarget minus 1. Unlike the instrument's base parameters, the value of a
// gesture at rest is always zero. Static storage also permits use from the render thread.
constexpr std::array<ParamInfo, kPerformanceTargetCount - 1> kPerformanceParams{{
    {kParamPerformanceModWheel, "Mod wheel", -1, 1, 0, false},
    {kParamPerformancePitchBend, "Pitch bend", -1, 1, 0, false},
    {kParamPerformanceMacro1, "Macro 1", -1, 1, 0, false},
    {kParamPerformanceMacro2, "Macro 2", -1, 1, 0, false},
    {kParamPerformanceMacro3, "Macro 3", -1, 1, 0, false},
    {kParamPerformanceMacro4, "Macro 4", -1, 1, 0, false},
}};
const char* const kNoteNames[12] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
}  // namespace

ParamId performance_param(PerformanceTarget target) {
  const int i = int(target) - 1;
  return i >= 0 && i < int(kPerformanceParams.size()) ? kPerformanceParams[size_t(i)].id : kParamNone;
}

PerformanceTarget performance_target(ParamId id) {
  if (id < kParamPerformanceModWheel || id > kParamPerformanceMacro4) return PerformanceTarget::Off;
  for (size_t i = 0; i < kPerformanceParams.size(); ++i)
    if (kPerformanceParams[i].id == id) return PerformanceTarget(i + 1);
  return PerformanceTarget::Off;
}

const char* performance_target_name(PerformanceTarget target) {
  const int i = int(target) - 1;
  return i >= 0 && i < int(kPerformanceParams.size()) ? kPerformanceParams[size_t(i)].name : "Off";
}

bool performance_supported(InstrumentType instrument, PerformanceTarget target) {
  if (performance_param(target) == kParamNone) return false;
  if (target == PerformanceTarget::Macro3 || target == PerformanceTarget::Macro4)
    return instrument == InstrumentType::Macro || instrument == InstrumentType::Sampler;
  return instrument == InstrumentType::Macro || instrument == InstrumentType::Sampler || instrument == InstrumentType::MidiOut;
}

ParamId performance_macro_param(InstrumentType instrument, PerformanceTarget target) {
  if (target != PerformanceTarget::Macro1 && target != PerformanceTarget::Macro2) return kParamNone;
  const bool first = target == PerformanceTarget::Macro1;
  if (instrument == InstrumentType::Macro) return first ? kParamTimbre : kParamMorph;
  if (instrument == InstrumentType::Sampler) return first ? kParamCutoff : kParamDrive;
  if (instrument == InstrumentType::MidiOut) return first ? kParamMidiCcA : kParamMidiCcB;
  return kParamNone;
}

float performance_value(float value) {
  return std::isfinite(value) ? std::max(-1.0f, std::min(value, 1.0f)) : 0.0f;
}

PerformanceTarget PerformanceMapping::target(int axis) const {
  return axis >= 0 && axis < kPerformanceAxisCount ? axes_[size_t(axis)] : PerformanceTarget::Off;
}

bool PerformanceMapping::assign(int axis, PerformanceTarget next) {
  if (axis < 0 || axis >= kPerformanceAxisCount || int(next) >= kPerformanceTargetCount) return false;
  const auto old = axes_[size_t(axis)];
  if (next == old) return false;
  if (next != PerformanceTarget::Off)
    for (auto& mapped : axes_) if (mapped == next) { mapped = old; break; }
  axes_[size_t(axis)] = next;
  return true;
}

const char* mod_type_name(ModType t) {
  switch (t) {
    case ModType::Off: return "Off";
    case ModType::Envelope: return "Envelope";
    case ModType::Lfo: return "LFO";
    case ModType::Velocity: return "Velocity";
    case ModType::KeyTrack: return "Key tracking";
  }
  return "?";
}

const char* lfo_shape_name(LfoShape s) {
  switch (s) {
    case LfoShape::Sine: return "Sine";
    case LfoShape::Triangle: return "Triangle";
    case LfoShape::Saw: return "Saw";
    case LfoShape::Square: return "Square";
    case LfoShape::Random: return "Random";
  }
  return "?";
}

float lfo_hz(float rate) { return 0.05f * std::pow(400.0f, std::min(1.0f, std::max(0.0f, rate))); }

namespace {
const float kSyncBeats[] = {16, 8, 4, 2, 1, 0.5f, 0.25f};
const char* const kSyncNames[] = {"4 bars", "2 bars", "1 bar", "1/2", "1/4", "1/8", "1/16"};
int sync_index(float rate) { return std::max(0, std::min(6, int(rate * 6 + 0.5f))); }
}  // namespace

float lfo_sync_beats(float rate, float bar_beats) {
  const int i = sync_index(rate);
  return i <= 2 ? kSyncBeats[i] / 4 * bar_beats : kSyncBeats[i];  // the bars are the song's
}

std::string lfo_rate_text(const Modulator& m) {
  if (m.sync) return kSyncNames[sync_index(m.rate)];
  char b[24];
  const float hz = lfo_hz(m.rate);
  std::snprintf(b, sizeof b, hz < 1 ? "%.2f Hz" : "%.1f Hz", hz);
  return b;
}

std::vector<ParamId> mod_destinations(InstrumentType t, bool grain) {
#if TWILL_PLUGINS
  if (t == InstrumentType::Plugin) return {};  // a plugin's sound is its own
#endif
  std::vector<ParamId> d = {kParamPitch};
  if (t == InstrumentType::Macro)
    for (ParamId id : {kParamHarmonics, kParamTimbre, kParamMorph, kParamDecay, kParamLpgColour}) d.push_back(id);
  else if (grain && t == InstrumentType::Sampler) d.push_back(kParamFineTune);
  else
    for (ParamId id : {kParamSampleStart, kParamFineTune}) d.push_back(id);
  if (grain && t == InstrumentType::Sampler)
    for (ParamId id : {kParamGrainPosition, kParamGrainSize, kParamGrainDensity}) d.push_back(id);
  for (ParamId id : {kParamCutoff, kParamResonance, kParamHpCutoff, kParamDrive}) d.push_back(id);
  return d;
}

const std::vector<ParamInfo>& macro_params() { return kMacroParams; }
const std::vector<ParamInfo>& sampler_params() { return kSamplerParams; }
const std::vector<ParamInfo>& tone_params() { return kToneParams; }
const std::vector<ParamInfo>& mixer_params() { return kMixerParams; }
const std::vector<ParamInfo>& master_params() { return kMasterParams; }
const std::vector<ParamInfo>& effect_params() { return kEffectParams; }

bool MixSettings::operator==(const MixSettings& o) const {
  return master == o.master && eq_low == o.eq_low && eq_mid == o.eq_mid && eq_high == o.eq_high &&
         reverb_size == o.reverb_size && reverb_tone == o.reverb_tone && delay_time == o.delay_time &&
         delay_feedback == o.delay_feedback && chorus_rate == o.chorus_rate && chorus_depth == o.chorus_depth &&
         comp_threshold == o.comp_threshold && comp_ratio == o.comp_ratio && comp_release == o.comp_release &&
         limiter == o.limiter && reverb_lofi == o.reverb_lofi && delay_width == o.delay_width;
}

float MixSettings::get(ParamId id) const {
  switch (id) {
    case kParamMasterLevel: return master;
    case kParamEqLow: return eq_low;
    case kParamEqMid: return eq_mid;
    case kParamEqHigh: return eq_high;
    case kParamReverbSize: return reverb_size;
    case kParamReverbTone: return reverb_tone;
    case kParamDelayTime: return delay_time;
    case kParamDelayFeedback: return delay_feedback;
    case kParamDelayWidth: return delay_width;
    case kParamChorusRate: return chorus_rate;
    case kParamChorusDepth: return chorus_depth;
    case kParamCompThreshold: return comp_threshold;
    case kParamCompRatio: return comp_ratio;
    case kParamCompRelease: return comp_release;
    case kParamLimiter: return limiter ? 1.0f : 0.0f;
    case kParamReverbLofi: return reverb_lofi ? 1.0f : 0.0f;
    default: return 0;
  }
}

void MixSettings::set(ParamId id, float v) {
  if (const ParamInfo* info = param_info(id)) v = std::min(info->max, std::max(info->min, v));
  switch (id) {
    case kParamMasterLevel: master = v; break;
    case kParamEqLow: eq_low = v; break;
    case kParamEqMid: eq_mid = v; break;
    case kParamEqHigh: eq_high = v; break;
    case kParamReverbSize: reverb_size = v; break;
    case kParamReverbTone: reverb_tone = v; break;
    case kParamDelayTime: delay_time = v; break;
    case kParamDelayFeedback: delay_feedback = v; break;
    case kParamDelayWidth: delay_width = v; break;
    case kParamChorusRate: chorus_rate = v; break;
    case kParamChorusDepth: chorus_depth = v; break;
    case kParamCompThreshold: comp_threshold = v; break;
    case kParamCompRatio: comp_ratio = v; break;
    case kParamCompRelease: comp_release = v; break;
    case kParamLimiter: limiter = v > 0.5f; break;
    case kParamReverbLofi: reverb_lofi = v > 0.5f; break;
    default: break;
  }
}

int delay_division(float v) {
  return std::max(0, std::min(kDelayDivisions - 1, int(v * (kDelayDivisions - 1) + 0.5f)));
}

float delay_division_beats(int division, float bar_beats) {
  static const float beats[kDelayDivisions - 1] = {0.125f, 0.25f, 1.0f / 3, 0.5f, 0.75f, 1, 1.5f, 2};
  const int d = std::max(0, std::min(kDelayDivisions - 1, division));
  return d == kDelayDivisions - 1 ? bar_beats : beats[d];
}

const char* delay_division_name(int division) {
  static const char* const names[kDelayDivisions] = {"1/32", "1/16", "1/8 T", "1/8", "1/8 dotted",
                                                     "1/4", "1/4 dotted", "1/2", "1 bar"};
  return names[std::max(0, std::min(kDelayDivisions - 1, division))];
}

float cutoff_hz(float v) { return 20.0f * std::pow(1000.0f, std::min(1.0f, std::max(0.0f, v))); }
std::string voices_label(int voices) { return voices == 0 ? "Legato" : std::to_string(voices); }

float comp_threshold_db(float v) { return -40.0f * std::min(1.0f, std::max(0.0f, v)); }
float comp_ratio(float v) { return 1.5f + 8.5f * std::min(1.0f, std::max(0.0f, v)); }
float comp_release_seconds(float v) { return 0.03f * std::pow(1.0f / 0.03f, std::min(1.0f, std::max(0.0f, v))); }

float kit_decay_seconds(float v) {
  if (v >= 1) return 0;
  return 0.02f * std::pow(200.0f, std::max(0.0f, v) / 0.98f);
}

float env_seconds(float v) { return 0.001f * std::pow(10000.0f, std::min(1.0f, std::max(0.0f, v))); }
float env_value(float seconds) {
  return seconds <= 0.001f ? 0.0f : std::min(1.0f, std::log10(seconds / 0.001f) / 4.0f);
}

std::string format_param(ParamId id, float v) {
  char b[32];
  auto time = [&](float seconds) {
    if (seconds < 1) std::snprintf(b, sizeof b, "%.0f ms", seconds * 1000);
    else std::snprintf(b, sizeof b, "%.2f s", seconds);
  };
  switch (id) {
    case kParamPerformanceModWheel:
      std::snprintf(b, sizeof b, "%.0f%%", std::max(0.0f, performance_value(v)) * 100); return b;
    case kParamPerformancePitchBend: case kParamPerformanceMacro1: case kParamPerformanceMacro2:
    case kParamPerformanceMacro3: case kParamPerformanceMacro4:
      std::snprintf(b, sizeof b, "%+.0f%%", performance_value(v) * 100); return b;
    case kParamCompThreshold:
      if (v <= 0) return "Off";
      std::snprintf(b, sizeof b, "%.0f dB", comp_threshold_db(v));
      return b;
    case kParamCompRatio:
      std::snprintf(b, sizeof b, "%.1f:1", comp_ratio(v));
      return b;
    case kParamCompRelease:
      time(comp_release_seconds(v));
      return b;
    case kParamSamplerMode: return v < 0.5f ? "Single" : v < 1.5f ? "Slices" : v < 2.5f ? "Kit" : v < 3.5f ? "Multi" : "Grain";
    case kParamGrainSize: std::snprintf(b, sizeof b, "%.0f ms", 10 + 380 * v); return b;
    case kParamGrainDensity: std::snprintf(b, sizeof b, "%.0f/s", 2 + 78 * v); return b;
    case kParamGrainPosition: std::snprintf(b, sizeof b, "%.0f%%", 100 * v); return b;
    case kParamSliceMode: return v > 0.5f ? "At transients" : "Equal";
    case kParamLoopMode: return v < 0.5f ? "Off" : v < 1.5f ? "Forward" : "Ping-pong";
    case kParamReverse: case kParamLimiter: return v > 0.5f ? "On" : "Off";
    case kParamReverbLofi: return v > 0.5f ? "Lo-fi" : "Clean";
    case kParamFilterType:
      return v < 0.5f ? "Off" : v < 1.5f ? "Low-pass" : v < 2.5f ? "Band-pass" : v < 3.5f ? "High-pass" : v < 4.5f ? "Low + high-pass" : "Low-pass 24";
    case kParamAmpMode: return v < 0.5f ? "Low-pass gate" : "ADSR";
    case kParamRootNote: {
      int n = int(v + 0.5f);
      return std::string(kNoteNames[n % 12]) + std::to_string(n / 12 - 1);
    }
    case kParamSlices: case kParamEngine: case kParamMidiCcA: case kParamMidiCcB:
      return std::to_string(int(v + 0.5f));
    case kParamFineTune: std::snprintf(b, sizeof b, "%+.0f cents", v * 100); return b;
    case kParamCutoff: case kParamHpCutoff: {
      float hz = cutoff_hz(v);
      if (hz < 1000) std::snprintf(b, sizeof b, "%.0f Hz", hz);
      else std::snprintf(b, sizeof b, "%.1f kHz", hz / 1000);
      return b;
    }
    case kParamAttack: case kParamDecayTime: case kParamRelease: time(env_seconds(v)); return b;
    case kParamPan: std::snprintf(b, sizeof b, "%+.0f", v * 100); return b;
    case kParamEqLow: case kParamEqMid: case kParamEqHigh:
      std::snprintf(b, sizeof b, "%+.1f dB", v * 12); return b;
    case kParamDelayTime: return delay_division_name(delay_division(v));
    case kParamFmAmount: case kParamTimbreAmount: case kParamMorphAmount:
      std::snprintf(b, sizeof b, "%+.0f%%", v * 100); return b;
    default: std::snprintf(b, sizeof b, "%.0f%%", v * 100); return b;
  }
}

bool SamplerSettings::operator==(const SamplerSettings& o) const {
  if (mode != o.mode || sample != o.sample || root != o.root || fine != o.fine || start != o.start ||
      end != o.end || loop != o.loop || loop_start != o.loop_start || loop_end != o.loop_end ||
      reverse != o.reverse || slices != o.slices || slice_transients != o.slice_transients || preset != o.preset ||
      grain_position != o.grain_position || grain_size != o.grain_size || grain_density != o.grain_density ||
      fit_bars != o.fit_bars || grain_spray != o.grain_spray || grain_scatter != o.grain_scatter ||
      grain_spread != o.grain_spread)
    return false;
  for (int i = 0; i < kKitSlots; ++i)
    if (!(kit[i] == o.kit[i])) return false;
  return true;
}

float SamplerSettings::get(ParamId id) const {
  switch (id) {
    case kParamSamplerMode: return float(mode);
    case kParamRootNote: return float(root);
    case kParamFineTune: return fine;
    case kParamGrainPosition: return grain_position;
    case kParamGrainSize: return grain_size;
    case kParamGrainDensity: return grain_density;
    case kParamSampleStart: return start;
    case kParamSampleEnd: return end;
    case kParamLoopMode: return float(loop);
    case kParamLoopStart: return loop_start;
    case kParamLoopEnd: return loop_end;
    case kParamReverse: return reverse ? 1.0f : 0.0f;
    case kParamSlices: return float(slices);
    case kParamSliceMode: return slice_transients ? 1.0f : 0.0f;
    default: return 0;
  }
}

void SamplerSettings::set(ParamId id, float v) {
  if (const ParamInfo* info = param_info(id)) v = std::min(info->max, std::max(info->min, v));
  switch (id) {
    case kParamSamplerMode: mode = SamplerMode(int(v + 0.5f)); break;
    case kParamRootNote: root = int(v + 0.5f); break;
    case kParamFineTune: fine = v; break;
    case kParamGrainPosition: grain_position = v; break;
    case kParamGrainSize: grain_size = v; break;
    case kParamGrainDensity: grain_density = v; break;
    case kParamSampleStart: start = std::min(v, end); break;
    case kParamSampleEnd: end = std::max(v, start); break;
    case kParamLoopMode: loop = LoopMode(int(v + 0.5f)); break;
    case kParamLoopStart: loop_start = std::min(v, loop_end); break;
    case kParamLoopEnd: loop_end = std::max(v, loop_start); break;
    case kParamReverse: reverse = v > 0.5f; break;
    case kParamSlices: slices = int(v + 0.5f); break;
    case kParamSliceMode: slice_transients = v > 0.5f; break;
    default: break;
  }
}

bool ToneSettings::operator==(const ToneSettings& o) const {
  return filter == o.filter && cutoff == o.cutoff && resonance == o.resonance && hp_cutoff == o.hp_cutoff &&
         drive == o.drive &&
         attack == o.attack && decay == o.decay && sustain == o.sustain && release == o.release &&
         amp_mode == o.amp_mode;
}

float ToneSettings::get(ParamId id) const {
  switch (id) {
    case kParamFilterType: return float(filter);
    case kParamCutoff: return cutoff;
    case kParamResonance: return resonance;
    case kParamHpCutoff: return hp_cutoff;
    case kParamDrive: return drive;
    case kParamAttack: return attack;
    case kParamDecayTime: return decay;
    case kParamSustain: return sustain;
    case kParamRelease: return release;
    case kParamAmpMode: return float(amp_mode);
    default: return 0;
  }
}

void ToneSettings::set(ParamId id, float v) {
  if (const ParamInfo* info = param_info(id)) v = std::min(info->max, std::max(info->min, v));
  switch (id) {
    case kParamFilterType: filter = FilterType(int(v + 0.5f)); break;
    case kParamCutoff: cutoff = v; break;
    case kParamResonance: resonance = v; break;
    case kParamHpCutoff: hp_cutoff = v; break;
    case kParamDrive: drive = v; break;
    case kParamAttack: attack = v; break;
    case kParamDecayTime: decay = v; break;
    case kParamSustain: sustain = v; break;
    case kParamRelease: release = v; break;
    case kParamAmpMode: amp_mode = int(v + 0.5f); break;
    default: break;
  }
}

const ParamInfo* param_info(ParamId id) {
  const PerformanceTarget gesture = performance_target(id);
  if (gesture != PerformanceTarget::Off) return &kPerformanceParams[size_t(gesture) - 1];
  for (const auto* list : {&kMacroParams, &kSamplerParams, &kToneParams, &kMidiParams, &kMixerParams, &kMasterParams,
                           &kEffectParams})
    for (const ParamInfo& p : *list)
      if (p.id == id) return &p;
  return nullptr;
}

bool Note::operator==(const Note& o) const {
  if (id != o.id || start != o.start || length != o.length || pitch != o.pitch ||
      velocity != o.velocity || probability != o.probability || glide != o.glide || enabled != o.enabled ||
      num_locks != o.num_locks)
    return false;
  // Sound depends on the parameter mapping, not the order in which the user added its locks.
  return std::is_permutation(locks, locks + num_locks, o.locks);
}

const ParamLock* Note::lock(ParamId pid) const {
  for (int i = 0; i < num_locks; ++i)
    if (locks[i].id == pid) return &locks[i];
  return nullptr;
}

bool Note::set_lock(ParamId pid, float value) {
  for (int i = 0; i < num_locks; ++i)
    if (locks[i].id == pid) {
      locks[i].value = value;
      return true;
    }
  if (num_locks == kMaxLocksPerNote) return false;
  locks[num_locks++] = ParamLock{pid, value};
  return true;
}

void Note::clear_lock(ParamId pid) {
  for (int i = 0; i < num_locks; ++i)
    if (locks[i].id == pid) {
      locks[i] = locks[--num_locks];
      locks[num_locks] = ParamLock{};
      return;
    }
}

bool Clip::operator==(const Clip& o) const {
  return id == o.id && track == o.track && name == o.name && length == o.length &&
         notes == o.notes && lanes == o.lanes && next_note_id == o.next_note_id;
}

Lane* Clip::lane(ParamId p) {
  for (Lane& l : lanes)
    if (l.param == p) return &l;
  return nullptr;
}

const Lane* Clip::lane(ParamId p) const { return const_cast<Clip*>(this)->lane(p); }

float Lane::value_at(Tick t) const {
  if (points.empty()) return 0;
  if (t <= points.front().tick) return points.front().value;
  if (t >= points.back().tick) return points.back().value;
  auto it = std::upper_bound(points.begin(), points.end(), t,
                             [](Tick x, const LanePoint& p) { return x < p.tick; });
  const LanePoint& b = *it;
  const LanePoint& a = *(it - 1);
  return a.value + (b.value - a.value) * float(t - a.tick) / float(b.tick - a.tick);
}

void Lane::set_point(Tick t, float value) {
  if (performance_target(param) != PerformanceTarget::Off) value = performance_value(value);
  auto it = std::lower_bound(points.begin(), points.end(), t,
                             [](const LanePoint& p, Tick x) { return p.tick < x; });
  if (it != points.end() && it->tick == t) it->value = value;
  else points.insert(it, LanePoint{t, value});
}

void Lane::remove_point(Tick t) {
  points.erase(std::remove_if(points.begin(), points.end(), [t](const LanePoint& p) { return p.tick == t; }),
               points.end());
}

const std::vector<ParamId>& mix_automatable_params() {
  static const std::vector<ParamId> v = {kParamReverbSize,   kParamReverbTone, kParamDelayTime, kParamDelayFeedback,
                                         kParamDelayWidth,   kParamChorusRate, kParamChorusDepth, kParamEqLow,
                                         kParamEqMid,        kParamEqHigh,     kParamMasterLevel};
  return v;
}

std::string cc_label(int cc) {
  const char* use = nullptr;
  switch (cc) {
    case 1: use = "Mod wheel"; break;
    case 2: use = "Breath"; break;
    case 7: use = "Volume"; break;
    case 10: use = "Pan"; break;
    case 11: use = "Expression"; break;
    case 64: use = "Sustain"; break;
    case 71: use = "Resonance"; break;
    case 72: use = "Release"; break;
    case 73: use = "Attack"; break;
    case 74: use = "Cutoff"; break;
    default: break;
  }
  return use ? std::to_string(cc) + " (" + use + ")" : std::to_string(cc);
}

namespace {

// The macro oscillator's chords (its chord bank, in order), which the chord engine (14) and the
// chiptune arpeggio (7) read from Harmonics at 1.02 times the setting, and the arpeggio's patterns,
// read from Timbre: four directions, each over one, two or four octaves.
constexpr int kNumChords = 11, kNumArpPatterns = 12;
const char* const kChordNames[kNumChords] = {"Octave", "Fifth", "Sus4", "Minor", "Minor 7th", "Minor 9th",
                                             "Minor 11th", "6/9", "Major 9th", "Major 7th", "Major"};
const char* const kArpPatternNames[kNumArpPatterns] = {
    "Up, 1 octave",       "Up, 2 octaves",     "Up, 4 octaves",     "Down, 1 octave",
    "Down, 2 octaves",    "Down, 4 octaves",   "Up-down, 1 octave", "Up-down, 2 octaves",
    "Up-down, 4 octaves", "Random, 1 octave",  "Random, 2 octaves", "Random, 4 octaves"};

// The steps a track's engine reads a setting in: their names, how many, and the scale it applies.
struct Steps {
  const char* const* names = nullptr;
  int count = 0;
  float scale = 1;
  int index(float v) const { return std::max(0, std::min(count - 1, int(v * scale * count))); }
};
}  // namespace

float stepped_harmonics(int engine, float v) {
  if (engine != 7 && engine != 14) return v;
  const Steps s{kChordNames, kNumChords, 1.02f};
  return (s.index(v) + 0.5f) / s.count / s.scale;
}

float stepped_timbre(int engine, float v) {
  if (engine != 7) return v;
  const Steps s{kArpPatternNames, kNumArpPatterns, 1};
  return (s.index(v) + 0.5f) / s.count / s.scale;
}

namespace {

Steps steps_of(const Track& t, ParamId id) {
  if (t.instrument != InstrumentType::Macro) return {};
  if (id == kParamHarmonics && (t.macro.engine == 7 || t.macro.engine == 14)) return {kChordNames, kNumChords, 1.02f};
  if (id == kParamTimbre && t.macro.engine == 7) return {kArpPatternNames, kNumArpPatterns, 1};
  if (id == kParamHarmonics && t.macro.engine == 25) {
    static const char* const kFm4Algos[4] = {"Stack", "Dual 2+2", "Branch", "Parallel"};
    return {kFm4Algos, 4, 1.f};
  }
  return {};
}

}  // namespace

std::string format_track_param(const Track& t, ParamId id, float v) {
  if (id == kParamPerformancePitchBend && (t.instrument == InstrumentType::Macro || t.instrument == InstrumentType::Sampler)) {
    char text[24];
    std::snprintf(text, sizeof text, "%+.2f st", performance_value(v) * kPerformanceBendSemitones);
    return text;
  }
  if (id == kParamPerformanceModWheel && t.instrument == InstrumentType::MidiOut)
    return std::to_string(int(std::max(0.0f, performance_value(v)) * 127.0f + 0.5f));
  const Steps s = steps_of(t, id);
  return s.count ? std::string(s.names[s.index(v)]) : format_param(id, v);
}

float step_track_param(const Track& t, ParamId id, float v, int step, bool coarse, float fine) {
  const ParamInfo* info = param_info(id);
  if (!info) return v;
  const Steps s = steps_of(t, id);
  if (s.count) {
    const int i = std::max(0, std::min(s.count - 1, s.index(v) + step * (coarse ? 3 : 1)));
    v = (i + 0.5f) / s.count / s.scale;  // the middle of its step
  } else if (info->integer) {
    v += float(step * (coarse ? (id == kParamRootNote ? 12 : 4) : 1));
  } else {
    v += step * (info->max - info->min) * (coarse ? fine * 10 : fine);
  }
  return std::max(info->min, std::min(info->max, v));
}

const char* synth_category_name(SynthCategory c) {
  switch (c) {
    case SynthCategory::Analog: return "Analog";
    case SynthCategory::FmHarmonic: return "FM & Harm";
    case SynthCategory::KeysChord: return "Keys & Chord";
    case SynthCategory::PhysVocal: return "Phys & Vocal";
    case SynthCategory::DrumsNoise: return "Drums & Noise";
  }
  return "Analog";
}

SynthCategory synth_engine_category(int engine) {
  switch (engine) {
    case 0: case 1: case 8: case 9: case 16: case 24: return SynthCategory::Analog;
    case 2: case 3: case 4: case 5: case 10: case 12: case 25: return SynthCategory::FmHarmonic;
    case 6: case 7: case 13: case 14: return SynthCategory::KeysChord;
    case 11: case 15: case 19: case 20: return SynthCategory::PhysVocal;
    case 17: case 18: case 21: case 22: case 23: return SynthCategory::DrumsNoise;
    default: return SynthCategory::Analog;
  }
}

const std::vector<int>& synth_category_engines(SynthCategory c) {
  static const std::vector<int> kAnalog = {24, 8, 0, 9, 1, 16};
  static const std::vector<int> kFm = {25, 10, 2, 3, 4, 12, 5};
  static const std::vector<int> kKeys = {13, 14, 6, 7};
  static const std::vector<int> kPhys = {19, 20, 11, 15};
  static const std::vector<int> kDrums = {21, 22, 23, 17, 18};
  switch (c) {
    case SynthCategory::Analog: return kAnalog;
    case SynthCategory::FmHarmonic: return kFm;
    case SynthCategory::KeysChord: return kKeys;
    case SynthCategory::PhysVocal: return kPhys;
    case SynthCategory::DrumsNoise: return kDrums;
  }
  return kAnalog;
}

const char* synth_param_label(int engine, ParamId id) {
  struct Labels { const char* h; const char* t; const char* m; };
  // Concise, musical labels matching each of the 26 models (index 0-25).
  static constexpr Labels kLabels[26] = {
      {"Cutoff", "Resonance", "Wave"},          // 0: Analog + filter
      {"Distortion", "Modulation", "Shape"},    // 1: Phase distortion
      {"Patch", "Mod depth", "Env / Decay"},    // 2: 6-op FM bank 1
      {"Patch", "Mod depth", "Env / Decay"},    // 3: 6-op FM bank 2
      {"Patch", "Mod depth", "Env / Decay"},    // 4: 6-op FM bank 3
      {"Terrain", "Path X", "Path Y"},          // 5: Wave terrain
      {"Chord / Reg", "Register", "Ensemble"},  // 6: String machine
      {"Chord", "Arp pattern", "Pulse width"},  // 7: Chiptune Arp
      {"Detune", "Pulse / Saw", "Wave"},        // 8: Virtual analog
      {"Wave", "Fold", "Asymmetry"},            // 9: Waveshaper
      {"Ratio", "Index", "Feedback"},           // 10: Two-op FM
      {"Ratio", "Formant", "Shape"},            // 11: Formant
      {"Partials", "Brightness", "Tilt"},       // 12: Additive
      {"Bank", "Wave X", "Wave Y"},             // 13: Wavetable
      {"Chord", "Inversion", "Wave"},           // 14: Chords
      {"Formant", "Bank", "Word"},              // 15: Speech
      {"Spread", "Density", "Detune"},          // 16: Swarm
      {"Filter type", "Frequency", "Resonance"},// 17: Filtered noise
      {"Frequency", "Density", "Filter"},       // 18: Particles
      {"Inharmonic", "Bright", "Decay"},        // 19: Plucked string
      {"Structure", "Bright", "Damping"},       // 20: Modal resonator
      {"Attack", "Tone", "Decay"},              // 21: Bass drum
      {"Snappy", "Tone", "Decay"},              // 22: Snare drum
      {"Metallic", "Filter", "Decay"},          // 23: Hi-hat
      {"Detune", "Sub / Mix", "Spread"},        // 24: Hyper saw
      {"Algorithm", "Mod index", "Ratio / FB"}, // 25: 4-op FM
  };
  if (engine >= 0 && engine < 26) {
    if (id == kParamHarmonics) return kLabels[engine].h;
    if (id == kParamTimbre) return kLabels[engine].t;
    if (id == kParamMorph) return kLabels[engine].m;
  }
  const ParamInfo* info = param_info(id);
  return info ? info->name : "?";
}

std::string param_name(const Track& t, ParamId id) {
  if (id == kParamMidiCcA || id == kParamMidiCcB) return "CC " + std::to_string(t.midi_cc[id - kParamMidiCcA]);
  if (id >= kParamPerformanceMacro1 && id <= kParamPerformanceMacro4) {
    const int idx = int(id) - int(kParamPerformanceMacro1);
    if (t.matrix.mask() & (1u << (MMacro1 + idx)))
      return std::string(performance_target_name(performance_target(id))) + ": " + t.matrix.names[size_t(idx)];
  }
  const auto target = performance_target(id);
  if (const ParamId destination = performance_macro_param(t.instrument, target); destination != kParamNone)
    return std::string(performance_target_name(target)) + ": " + param_name(t, destination);
  if (t.instrument == InstrumentType::Macro &&
      (id == kParamHarmonics || id == kParamTimbre || id == kParamMorph))
    return synth_param_label(t.macro.engine, id);
  const ParamInfo* info = param_info(id);
  return info ? info->name : "?";
}

std::vector<ParamId> automatable_params(InstrumentType t, bool grain) {
  std::vector<ParamId> v;
  auto append_performance = [&] {
    for (const ParamInfo& param : kPerformanceParams)
      if (performance_supported(t, performance_target(param.id))) v.push_back(param.id);
  };
#if TWILL_PLUGINS
  if (t == InstrumentType::Plugin) {  // the track's mixer, and the mix
    v = {kParamLevel, kParamPan, kParamSendChorus, kParamSendDelay, kParamSendReverb};
    for (ParamId id : mix_automatable_params()) v.push_back(id);
    return v;
  }
#endif
  if (t == InstrumentType::MidiOut) {
    v = {kParamMidiCcA, kParamMidiCcB};
    append_performance();
    for (ParamId id : mix_automatable_params()) v.push_back(id);
    return v;
  }
  if (t == InstrumentType::Macro)
    for (ParamId id : {kParamHarmonics, kParamTimbre, kParamMorph, kParamDecay, kParamLpgColour}) v.push_back(id);
  else if (grain && t == InstrumentType::Sampler) v.push_back(kParamFineTune);
  else
    for (ParamId id : {kParamFineTune, kParamSampleStart}) v.push_back(id);
  if (grain && t == InstrumentType::Sampler)
    for (ParamId id : {kParamGrainPosition, kParamGrainSize, kParamGrainDensity}) v.push_back(id);
  for (ParamId id : {kParamCutoff, kParamResonance, kParamHpCutoff, kParamDrive, kParamLevel, kParamPan,
                     kParamSendChorus, kParamSendDelay, kParamSendReverb})
    v.push_back(id);
  append_performance();
  for (ParamId id : mix_automatable_params()) v.push_back(id);
  return v;
}

std::vector<ParamId> lockable_params(const Track& track) {
  // External MIDI CCs keep their distinct, wire-level behavior in the original note inspector.
  if (track.instrument != InstrumentType::Macro && track.instrument != InstrumentType::Sampler) return {};
  // Start with familiar sound controls; exclude mixer/master and mod-only destinations.
  std::vector<ParamId> result;
  if (track.instrument == InstrumentType::Macro) {
    result = {kParamTimbre, kParamMorph, kParamHarmonics, kParamEngine, kParamDecay, kParamLpgColour,
              kParamFmAmount, kParamTimbreAmount, kParamMorphAmount, kParamAmpMode};
  } else {
    result = {kParamFineTune};
    if (track.sampler.mode == SamplerMode::Grain)
      for (ParamId id : {kParamGrainPosition, kParamGrainSize, kParamGrainDensity, kParamReverse}) result.push_back(id);
    if (track.sampler.mode == SamplerMode::Single || track.sampler.mode == SamplerMode::Slice) {
      result.push_back(kParamRootNote);
      if (track.sampler.mode == SamplerMode::Single || !track.sampler.slice_transients) {
        result.push_back(kParamSampleStart);
        result.push_back(kParamSampleEnd);
      }
      result.push_back(kParamReverse);
      result.push_back(kParamLoopMode);
      if (track.sampler.mode == SamplerMode::Single) {
        result.push_back(kParamLoopStart);
        result.push_back(kParamLoopEnd);
      } else if (!track.sampler.slice_transients) {
        result.push_back(kParamSlices);
      }
    }
  }
  for (ParamId id : {kParamFilterType, kParamCutoff, kParamResonance, kParamHpCutoff, kParamDrive,
                     kParamAttack, kParamDecayTime, kParamSustain, kParamRelease}) result.push_back(id);
  return result;
}

Note* Clip::find(uint32_t note_id) {
  for (Note& n : notes)
    if (n.id == note_id) return &n;
  return nullptr;
}

const Note* Clip::find(uint32_t note_id) const { return const_cast<Clip*>(this)->find(note_id); }

void Clip::sort() {
  std::stable_sort(notes.begin(), notes.end(), [](const Note& a, const Note& b) {
    return a.start != b.start ? a.start < b.start : a.pitch < b.pitch;
  });
}

bool MacroSettings::operator==(const MacroSettings& o) const {
  return engine == o.engine && harmonics == o.harmonics && timbre == o.timbre && morph == o.morph &&
         decay == o.decay && lpg_colour == o.lpg_colour && fm_amount == o.fm_amount &&
         timbre_amount == o.timbre_amount && morph_amount == o.morph_amount && output == o.output &&
         arp_rate == o.arp_rate;
}

float MacroSettings::get(ParamId id) const {
  switch (id) {
    case kParamEngine: return float(engine);
    case kParamHarmonics: return harmonics;
    case kParamTimbre: return timbre;
    case kParamMorph: return morph;
    case kParamDecay: return decay;
    case kParamLpgColour: return lpg_colour;
    case kParamFmAmount: return fm_amount;
    case kParamTimbreAmount: return timbre_amount;
    case kParamMorphAmount: return morph_amount;
    default: return 0;
  }
}

void MacroSettings::set(ParamId id, float v) {
  if (const ParamInfo* info = param_info(id)) v = std::min(info->max, std::max(info->min, v));
  switch (id) {
    case kParamEngine: engine = int(v + 0.5f); break;
    case kParamHarmonics: harmonics = v; break;
    case kParamTimbre: timbre = v; break;
    case kParamMorph: morph = v; break;
    case kParamDecay: decay = v; break;
    case kParamLpgColour: lpg_colour = v; break;
    case kParamFmAmount: fm_amount = v; break;
    case kParamTimbreAmount: timbre_amount = v; break;
    case kParamMorphAmount: morph_amount = v; break;
    default: break;
  }
}

void copy_sound(const Track& from, Track& to) {
  to.instrument = from.instrument;
  to.voices = from.voices;
  to.matrix = from.matrix;
  to.macro = from.macro;
  to.sampler = from.sampler;
  to.tone = from.tone;
  to.timing_ms = from.timing_ms;
  std::copy(std::begin(from.mods), std::end(from.mods), std::begin(to.mods));
}

std::string timing_label(int ms) {
  if (ms == 0) return "On the beat";
  return std::to_string(ms < 0 ? -ms : ms) + (ms < 0 ? " ms early" : " ms late");
}

namespace {
// Positions come from the sample clock and aren't exact: one a hair past a note's tick would start
// it a block early. Within a millionth of a tick, a whole tick is taken as exact.
double snap_tick(double x) {
  const double n = std::round(x);
  return std::fabs(x - n) < 1e-6 ? n : x;
}
}  // namespace

Tick swing_unit(SwingGrid g) { return g == SwingGrid::Eighths ? kTicksPerQuarter / 2 : kTicksPerQuarter / 4; }

namespace {
// The start of the pair of steps `t` falls in, counted from its bar's start; false for a bar's odd
// last step (in 7/8 or 7/16), which plays straight.
bool swing_pair(double t, Tick unit, Tick bar, double& base) {
  const double pair = 2.0 * unit;
  const double origin = bar > 0 ? std::floor(t / bar) * bar : 0.0;
  base = origin + std::floor((t - origin) / pair) * pair;
  return bar <= 0 || base + pair <= origin + bar;
}
}  // namespace

double swing_tick(double t, int swing, Tick unit, Tick bar) {
  if (swing <= kSwingStraight || unit <= 0) return t;
  double base;
  if (!swing_pair(t, unit, bar, base)) return t;
  const double pair = 2.0 * unit, r = t - base;
  const double mid = pair * swing / 100.0;  // where the off-beat step plays
  return snap_tick(base + (r < unit ? r * mid / unit : mid + (r - unit) * (pair - mid) / unit));
}

double unswing_tick(double t, int swing, Tick unit, Tick bar) {
  if (swing <= kSwingStraight || unit <= 0) return t;
  double base;
  if (!swing_pair(t, unit, bar, base)) return t;
  const double pair = 2.0 * unit, r = t - base;
  const double mid = pair * swing / 100.0;
  return snap_tick(base + (r < mid ? r * unit / mid : unit + (r - mid) * unit / (pair - mid)));
}

std::string swing_label(int swing) {
  return swing <= kSwingStraight ? "Off" : std::to_string(swing) + "%";
}

std::string track_swing_label(int swing) { return swing == kSwingSong ? "Song's" : swing_label(swing); }

const char* swing_grid_name(SwingGrid g) { return g == SwingGrid::Eighths ? "1/8" : "1/16"; }

bool has_sound_preset(const Track& t) {
  return t.instrument == InstrumentType::Macro || t.instrument == InstrumentType::Sampler;
}

bool track_supports_mix_group(const Track& t) {
  return t.instrument == InstrumentType::Macro || t.instrument == InstrumentType::Sampler;
}

bool valid_mix_routing(const Project& p) {
  return p.tracks.size() <= kMaxTracks &&
         std::all_of(p.mix_groups.begin(), p.mix_groups.end(), mix_group_valid) &&
         std::all_of(p.tracks.begin(), p.tracks.end(), [](const Track& t) {
           return !t.mix_group || (t.mix_group <= kMixGroupCount && track_supports_mix_group(t));
         });
}

bool has_mix_routing(const Project& p) {
  return std::any_of(p.mix_groups.begin(), p.mix_groups.end(),
                     [](const MixGroupSettings& g) { return g != MixGroupSettings{}; }) ||
         std::any_of(p.tracks.begin(), p.tracks.end(), [](const Track& t) { return t.mix_group != 0; });
}

bool track_supports_insert_fx(const Track& t) {
  return track_supports_mix_group(t);
}

bool valid_insert_fx(const Project& p) {
  return p.tracks.size() <= kMaxTracks && insert_fx_valid(p.master_insert) &&
         std::all_of(p.group_inserts.begin(), p.group_inserts.end(), insert_fx_valid) &&
         std::all_of(p.tracks.begin(), p.tracks.end(), [](const Track& t) {
           return !uses_bus_comp(t.insert_fx) && insert_fx_valid(t.insert_fx) && (t.insert_fx == InsertFxSettings{} || track_supports_insert_fx(t));
         });
}

bool has_insert_fx_settings(const Project& p) {
  return p.master_insert != InsertFxSettings{} ||
         std::any_of(p.group_inserts.begin(), p.group_inserts.end(),
                     [](const InsertFxSettings& fx) { return fx != InsertFxSettings{}; }) ||
         std::any_of(p.tracks.begin(), p.tracks.end(), [](const Track& t) { return t.insert_fx != InsertFxSettings{}; });
}

bool has_active_insert_fx(const Project& p) {
  return p.master_insert.active() ||
         std::any_of(p.group_inserts.begin(), p.group_inserts.end(),
                     [](const InsertFxSettings& fx) { return fx.active(); }) ||
         std::any_of(p.tracks.begin(), p.tracks.end(), [](const Track& t) { return t.insert_fx.active(); });
}

bool is_kit(const Track& t) { return t.instrument == InstrumentType::Sampler && t.sampler.mode == SamplerMode::Kit; }

uint64_t Track::next_mix_track_id() noexcept {
  // Projects and presets can also be decoded on a background worker. This counter
  // is never used to build or mutate anything in the audio callback.
  static std::atomic<uint64_t> next{1};
  return next.fetch_add(1, std::memory_order_relaxed);
}

bool Track::operator==(const Track& o) const {
  return name == o.name && colour == o.colour && instrument == o.instrument && voices == o.voices &&
         macro == o.macro && sampler == o.sampler && tone == o.tone && level == o.level && pan == o.pan &&
         send_chorus == o.send_chorus && send_delay == o.send_delay && send_reverb == o.send_reverb &&
         timing_ms == o.timing_ms && swing == o.swing && performance_arp == o.performance_arp &&
         mix_group == o.mix_group && insert_fx == o.insert_fx && matrix == o.matrix &&
         std::equal(std::begin(mods), std::end(mods), std::begin(o.mods)) && midi_channel == o.midi_channel &&
         midi_cc[0] == o.midi_cc[0] && midi_cc[1] == o.midi_cc[1] &&
#if TWILL_PLUGINS
         plugin == o.plugin &&
#endif
         mute == o.mute && solo == o.solo && arrangement == o.arrangement;
}

bool valid_actions(const std::vector<PerformanceAction>& actions) {
  if (actions.size() > kMaxActions) return false;
  Tick previous = 0;
  for (const auto& a : actions) {
    if (a.start < previous || a.end <= a.start || a.end > kMaxActionTick || a.filter > PerformanceFilter::Wash ||
        (a.muted_groups & ~3u) || (!a.muted_groups && a.filter == PerformanceFilter::Off)) return false;
    previous = a.end;
  }
  return true;
}

bool Project::operator==(const Project& o) const {
  return name == o.name && tempo == o.tempo && time_sig_num == o.time_sig_num &&
         time_sig_den == o.time_sig_den && loop == o.loop && loop_start == o.loop_start &&
         loop_end == o.loop_end && key == o.key && scale == o.scale && scale_lock == o.scale_lock &&
         performance_axes == o.performance_axes && mix_groups == o.mix_groups &&
         group_inserts == o.group_inserts && master_insert == o.master_insert &&
         mix == o.mix && midi_clock == o.midi_clock && swing == o.swing && swing_grid == o.swing_grid &&
         actions == o.actions && tracks == o.tracks &&
         clips == o.clips && next_clip_id == o.next_clip_id;
}

Clip* Project::find_clip(uint32_t id) {
  for (Clip& c : clips)
    if (c.id == id) return &c;
  return nullptr;
}

const Clip* Project::find_clip(uint32_t id) const { return const_cast<Project*>(this)->find_clip(id); }

Clip& Project::add_clip(int track, Tick length) {
  Clip c;
  c.id = next_clip_id++;
  c.track = track;
  c.length = length;
  clips.push_back(c);
  return clips.back();
}

void Project::set_time_signature(int num, int den) {
  time_sig_num = std::max(1, std::min(kTimeSigNumMax, num));
  int best = 4;
  for (int d : kTimeSigDens)
    if (std::abs(d - den) < std::abs(best - den)) best = d;
  time_sig_den = best;
}

Tick Project::song_end() const {
  Tick end = actions.empty() ? 0 : actions.back().end;
  for (const Track& t : tracks)
    for (const Placement& pl : t.arrangement) end = std::max(end, pl.start + pl.length);
  return end;
}

float Project::track_param(int t, ParamId id) const {
  if (performance_target(id) != PerformanceTarget::Off) return 0;  // a gesture lane starts neutral
  if (id >= 300) return mix.get(id);  // the master and effects: one setting for the whole project
  const Track& tr = tracks[size_t(t)];
  switch (id) {
    case kParamLevel: return tr.level;
    case kParamPan: return tr.pan;
    case kParamSendChorus: return tr.send_chorus;
    case kParamSendDelay: return tr.send_delay;
    case kParamSendReverb: return tr.send_reverb;
    case kParamMidiCcA: case kParamMidiCcB: return 64;  // a lane's starting point; tracks keep no value
    default: break;
  }
  if (id >= 40 && id < 60) return tr.tone.get(id);
  if (id >= 20 && id < 40) return tr.sampler.get(id);
  return tr.macro.get(id);
}

void Project::set_track_param(int t, ParamId id, float v) {
  if (performance_target(id) != PerformanceTarget::Off) return;  // a live gesture never edits the underlying patch
  Track& tr = tracks[size_t(t)];
  if (const ParamInfo* info = param_info(id)) v = std::min(info->max, std::max(info->min, v));
  switch (id) {
    case kParamLevel: tr.level = v; return;
    case kParamPan: tr.pan = v; return;
    case kParamSendChorus: tr.send_chorus = v; return;
    case kParamSendDelay: tr.send_delay = v; return;
    case kParamSendReverb: tr.send_reverb = v; return;
    case kParamMidiCcA: case kParamMidiCcB: return;
    default: break;
  }
  if (id >= 40 && id < 60) tr.tone.set(id, v);
  else if (id >= 20 && id < 40) tr.sampler.set(id, v);
  else tr.macro.set(id, v);
}

}  // namespace twill
