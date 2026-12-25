// TwillMove Sustained-Churn DSP Stress Benchmark & Real-Time Safety Profiler.
//
// Runs real production twill_core (Engine, Snapshot, App, AppBounce, EngineFill,
// PerformanceMacroDsp, InsertProcessor, GroupMixer, Effects, PlaitsVoice, GrainVoice)
// via twill_headless_harness without SDL or audio hardware.
//
// Usage:
//   twill_dsp_bench [--mode full|quick|asan|tsan] [--label NAME] [--commit SHA]
//                   [--scenario all|heavy_polyphony|resample_churn|control_storm|hotspots]
//                   [--output-json PATH]

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "HeadlessHarness.h"
#include "RtAllocTracker.h"
#include "app/FactorySounds.h"
#include "engine/Engine.h"
#include "engine/InsertProcessor.h"
#include "engine/PerformanceMacro.h"
#include "engine/Sample.h"
#include "engine/Snapshot.h"
#include "model/Edit.h"
#include "model/PortableProject.h"
#include "model/Project.h"
#include "model/Session.h"

namespace {

using Clock = std::chrono::steady_clock;
using namespace twill;
using namespace twill::headless;
using namespace twill_bench;

struct BenchOptions {
  std::string mode = "full";  // full | quick | asan | tsan
  std::string label = "local";
  std::string commit = "unknown";
  std::string scenario = "all";
  std::string output_json;
};

struct TimingSummary {
  int block_size = 512;
  int workers = 0;
  size_t blocks = 0;
  double simulated_audio_sec = 0.0;
  double wall_sec = 0.0;
  double budget_us = 0.0;

  double avg_us = 0.0;
  double p50_us = 0.0;
  double p95_us = 0.0;
  double p99_us = 0.0;
  double p999_us = 0.0;
  double max_us = 0.0;

  double avg_pct = 0.0;
  double p50_pct = 0.0;
  double p95_pct = 0.0;
  double p99_pct = 0.0;
  double p999_pct = 0.0;
  double max_pct = 0.0;
  double worst_headroom_pct = 0.0;

  uint32_t late_blocks = 0;
  uint32_t voices_stolen = 0;
  double active_voices_avg = 0.0;
  int active_voices_max = 0;

  size_t nan_count = 0;
  size_t inf_count = 0;
  float peak_abs = 0.0f;
  double rms_accum_sq = 0.0;
  size_t total_samples = 0;
  double rms_total() const {
    return total_samples > 0 ? std::sqrt(rms_accum_sq / double(total_samples)) : 0.0;
  }

  RtAllocStats rt_allocs{};
  MemorySnapshot mem_before{};
  MemorySnapshot mem_after{};
};

double percentile_sorted(const std::vector<double>& sorted, double p) {
  if (sorted.empty()) return 0.0;
  const double idx = std::clamp(p, 0.0, 1.0) * double(sorted.size() - 1);
  const size_t lo = size_t(std::floor(idx));
  const size_t hi = std::min(sorted.size() - 1, lo + 1);
  const double frac = idx - double(lo);
  return sorted[lo] * (1.0 - frac) + sorted[hi] * frac;
}

void finalize_timing(TimingSummary& s, std::vector<double>& times_us) {
  s.blocks = times_us.size();
  s.budget_us = 1e6 * double(s.block_size) / double(Engine::kSampleRate);
  s.simulated_audio_sec = double(s.blocks) * double(s.block_size) / double(Engine::kSampleRate);
  if (times_us.empty()) return;

  double sum = 0.0;
  for (double t : times_us) sum += t;
  std::sort(times_us.begin(), times_us.end());

  s.avg_us = sum / double(times_us.size());
  s.p50_us = percentile_sorted(times_us, 0.50);
  s.p95_us = percentile_sorted(times_us, 0.95);
  s.p99_us = percentile_sorted(times_us, 0.99);
  s.p999_us = percentile_sorted(times_us, 0.999);
  s.max_us = times_us.back();

  const double inv_budget = 100.0 / s.budget_us;
  s.avg_pct = s.avg_us * inv_budget;
  s.p50_pct = s.p50_us * inv_budget;
  s.p95_pct = s.p95_us * inv_budget;
  s.p99_pct = s.p99_us * inv_budget;
  s.p999_pct = s.p999_us * inv_budget;
  s.max_pct = s.max_us * inv_budget;
  s.worst_headroom_pct = 100.0 - s.max_pct;
}

void accumulate_audio_health(TimingSummary& s, const float* buf, int frames) {
  for (int i = 0; i < frames * 2; ++i) {
    const float v = buf[i];
    if (std::isnan(v)) {
      ++s.nan_count;
    } else if (std::isinf(v)) {
      ++s.inf_count;
    } else {
      const float av = std::fabs(v);
      if (av > s.peak_abs) s.peak_abs = av;
      s.rms_accum_sq += double(v) * double(v);
      ++s.total_samples;
    }
  }
}

std::string json_escape(const std::string& in) {
  std::string out;
  out.reserve(in.size() + 8);
  for (char c : in) {
    if (c == '\\') out += "\\\\";
    else if (c == '"') out += "\\\"";
    else if (c == '\n') out += "\\n";
    else out += c;
  }
  return out;
}

std::string format_timing_json(const TimingSummary& s, const std::string& extra_fields = "") {
  std::ostringstream os;
  os << std::fixed << std::setprecision(4);
  os << "{\n";
  os << "      \"block_size\": " << s.block_size << ",\n";
  os << "      \"workers\": " << s.workers << ",\n";
  os << "      \"blocks\": " << s.blocks << ",\n";
  os << "      \"simulated_audio_sec\": " << s.simulated_audio_sec << ",\n";
  os << "      \"wall_sec\": " << s.wall_sec << ",\n";
  os << "      \"budget_us\": " << s.budget_us << ",\n";
  os << "      \"avg_us\": " << s.avg_us << ",\n";
  os << "      \"p50_us\": " << s.p50_us << ",\n";
  os << "      \"p95_us\": " << s.p95_us << ",\n";
  os << "      \"p99_us\": " << s.p99_us << ",\n";
  os << "      \"p999_us\": " << s.p999_us << ",\n";
  os << "      \"max_us\": " << s.max_us << ",\n";
  os << "      \"avg_pct_budget\": " << s.avg_pct << ",\n";
  os << "      \"p50_pct_budget\": " << s.p50_pct << ",\n";
  os << "      \"p95_pct_budget\": " << s.p95_pct << ",\n";
  os << "      \"p99_pct_budget\": " << s.p99_pct << ",\n";
  os << "      \"p999_pct_budget\": " << s.p999_pct << ",\n";
  os << "      \"max_pct_budget\": " << s.max_pct << ",\n";
  os << "      \"worst_headroom_pct\": " << s.worst_headroom_pct << ",\n";
  os << "      \"late_blocks\": " << s.late_blocks << ",\n";
  os << "      \"voices_stolen\": " << s.voices_stolen << ",\n";
  os << "      \"active_voices_avg\": " << s.active_voices_avg << ",\n";
  os << "      \"active_voices_max\": " << s.active_voices_max << ",\n";
  os << "      \"nan_count\": " << s.nan_count << ",\n";
  os << "      \"inf_count\": " << s.inf_count << ",\n";
  os << "      \"peak_abs\": " << s.peak_abs << ",\n";
  os << "      \"rms_total\": " << s.rms_total() << ",\n";
  os << "      \"rt_alloc_tracking_enabled\": " << (s.rt_allocs.tracking_enabled ? "true" : "false") << ",\n";
  os << "      \"rt_malloc_hook_active\": " << (s.rt_allocs.malloc_hook_active ? "true" : "false") << ",\n";
  os << "      \"rt_alloc_count\": " << s.rt_allocs.alloc_count << ",\n";
  os << "      \"rt_alloc_bytes\": " << s.rt_allocs.alloc_bytes << ",\n";
  os << "      \"rt_free_count\": " << s.rt_allocs.free_count << ",\n";
  os << "      \"global_alloc_count_during_rt\": " << s.rt_allocs.global_alloc_count << ",\n";
  os << "      \"global_alloc_bytes_during_rt\": " << s.rt_allocs.global_alloc_bytes << ",\n";
  os << "      \"phys_footprint_before_mb\": " << s.mem_before.phys_footprint_mb << ",\n";
  os << "      \"phys_footprint_after_mb\": " << s.mem_after.phys_footprint_mb << ",\n";
  os << "      \"phys_footprint_delta_mb\": " << (s.mem_after.phys_footprint_mb - s.mem_before.phys_footprint_mb) << ",\n";
  os << "      \"resident_after_mb\": " << s.mem_after.resident_mb << ",\n";
  os << "      \"peak_rss_mb\": " << s.mem_after.ru_maxrss_mb;
  if (!extra_fields.empty()) {
    os << ",\n" << extra_fields << "\n";
  } else {
    os << "\n";
  }
  os << "    }";
  return os.str();
}

void print_timing_line(const std::string& name, const TimingSummary& s) {
  std::printf(
      "  %-28s blk=%4d w=%d | avg=%6.2f%% p95=%6.2f%% p99=%6.2f%% p99.9=%6.2f%% max=%6.2f%% "
      "(avg=%6.1fus max=%7.1fus) | v=%.1f/%d steal=%u | alloc=%llu(%lluB) | NaN=%zu Inf=%zu | foot=%.1fMB\n",
      name.c_str(), s.block_size, s.workers, s.avg_pct, s.p95_pct, s.p99_pct, s.p999_pct, s.max_pct,
      s.avg_us, s.max_us, s.active_voices_avg, s.active_voices_max, s.voices_stolen,
      (unsigned long long)s.rt_allocs.alloc_count, (unsigned long long)s.rt_allocs.alloc_bytes,
      s.nan_count, s.inf_count, s.mem_after.phys_footprint_mb);
}

// ---------------------------------------------------------------------------
// Heavy Mixed-Engine Stress Project (8 tracks, all 6 engine modes + heavy Plaits,
// 7/8 time signature, 138 BPM, 70% swing + per-track swing override, inserts & sends)
// ---------------------------------------------------------------------------

Project build_heavy_stress_project(const MixedEngineAssets& assets) {
  Project p = make_mixed_engines_project(assets, 138.0f, 7, 8, 70, SwingGrid::Sixteenths);
  const Tick bar = p.bar_ticks();  // 7 * 480 = 3360 ticks
  const Tick step = kTicksPerQuarter / 4;  // 240 ticks (16th)
  p.loop = true;
  p.loop_start = 0;
  p.loop_end = 2 * bar;

  // Enable full master & send effects chain (Chorus + synced Delay + Reverb + Master EQ + Comp + Limiter).
  p.mix.master = 0.92f;
  p.mix.eq_low = 0.15f;
  p.mix.eq_mid = -0.10f;
  p.mix.eq_high = 0.18f;
  p.mix.comp_threshold = 0.45f;
  p.mix.comp_ratio = 0.50f;
  p.mix.comp_release = 0.35f;
  p.mix.limiter = true;
  p.mix.chorus_rate = 0.45f;
  p.mix.chorus_depth = 0.65f;
  p.mix.delay_time = 0.375f;  // 1/8 synced
  p.mix.delay_feedback = 0.55f;
  p.mix.delay_width = 0.85f;
  p.mix.reverb_size = 0.72f;
  p.mix.reverb_tone = 0.55f;

  // Mix groups & group inserts + master insert.
  p.mix_groups[0].level = 0.90f;
  p.mix_groups[1].level = 0.88f;
  p.group_inserts[0].type = InsertFxType::BusComp;
  p.group_inserts[0].bus_comp = 55;
  p.group_inserts[0].bus_attack = 1;
  p.group_inserts[1].type = InsertFxType::ModFx;
  p.group_inserts[1].fx_mode = 1;  // phaser
  p.group_inserts[1].fx_a = 0.45f;
  p.group_inserts[1].fx_b = 0.65f;
  p.group_inserts[1].fx_mix = 0.5f;
  p.master_insert.type = InsertFxType::Compressor;
  p.master_insert.threshold_db = -14.0f;
  p.master_insert.ratio = 3.5f;

  auto add_note_dense = [&](Clip& c, Tick start, Tick len, uint8_t pitch, uint8_t vel, bool glide = false) {
    Note n;
    n.id = c.next_note_id++;
    n.start = start;
    n.length = len;
    n.pitch = pitch;
    n.velocity = vel;
    n.glide = glide;
    c.notes.push_back(n);
  };

  // Enrich the 6 existing tracks with heavier density, inserts, filters, mod matrix, per-track swing.
  // Track 0: Plaits Macro (Hyper Saw, 4 voices, Wide output, LowPass24 + drive + automation + Duck insert).
  if (p.tracks.size() > 0) {
    auto& t = p.tracks[0];
    t.voices = 4;
    t.macro.engine = 24;  // Hyper saw
    t.macro.output = MacroOutput::Wide;
    t.macro.harmonics = 0.68f;
    t.macro.timbre = 0.55f;
    t.macro.morph = 0.62f;
    t.tone.filter = FilterType::LowPass24;
    t.tone.cutoff = 0.62f;
    t.tone.resonance = 0.35f;
    t.tone.drive = 0.35f;
    t.tone.amp_mode = 1;
    t.tone.attack = 0.02f;
    t.tone.decay = 0.40f;
    t.tone.sustain = 0.65f;
    t.tone.release = 0.35f;
    t.send_chorus = 0.25f;
    t.send_delay = 0.30f;
    t.send_reverb = 0.35f;
    t.mix_group = 1;
    t.insert_fx.type = InsertFxType::Duck;
    t.insert_fx.fx_mode = 2;  // kick sidechain
    t.insert_fx.fx_a = 0.55f;
    t.insert_fx.fx_b = 0.35f;
    t.mods[0].type = ModType::Lfo;
    t.mods[0].dest = kParamCutoff;
    t.mods[0].depth = 0.30f;
    t.mods[0].sync = true;
    t.mods[0].rate = 0.5f;
    t.mods[0].retrigger = false;
    t.matrix.lfo[0].sync = 2;
    t.matrix.routes[0] = {MLfo1, kParamTimbre, 0.25f, false};
    t.matrix.routes[1] = {MEnv1, kParamMorph, 0.30f, false};
    t.matrix.routes[2] = {MMacro1, kParamCutoff, 0.40f, false};
    t.matrix.routes[3] = {MMacro2, kParamDrive, 0.35f, false};
  }

  // Track 1: Sampler (Single) — dense chords + DualFilter insert.
  if (p.tracks.size() > 1) {
    auto& t = p.tracks[1];
    t.voices = 3;
    t.tone.filter = FilterType::LowHighPass;
    t.tone.cutoff = 0.78f;
    t.tone.hp_cutoff = 0.15f;
    t.tone.drive = 0.2f;
    t.send_delay = 0.25f;
    t.send_reverb = 0.25f;
    t.insert_fx.type = InsertFxType::DualFilter;
    t.insert_fx.fx_a = 0.12f;
    t.insert_fx.fx_b = 0.85f;
    t.insert_fx.fx_c = 0.20f;
    t.insert_fx.fx_mix = 0.8f;
  }

  // Track 2: Slicer — per-track swing override (72%), LoFi insert, rapid 16th slices.
  if (p.tracks.size() > 2) {
    auto& t = p.tracks[2];
    t.voices = 2;
    t.swing = 72;
    t.send_chorus = 0.20f;
    t.send_delay = 0.35f;
    t.insert_fx.type = InsertFxType::LoFi;
    t.insert_fx.fx_a = 0.35f;
    t.insert_fx.fx_b = 0.25f;
    t.insert_fx.fx_c = 0.2f;
    t.insert_fx.fx_mix = 0.45f;
    if (!t.arrangement.empty()) {
      if (Clip* c = p.find_clip(t.arrangement[0].clip_id)) {
        c->notes.clear();
        for (int i = 0; i < bar / step; ++i) {
          add_note_dense(*c, Tick(i) * step, step * 3 / 4, uint8_t(60 + (i % 8)), uint8_t(95 + (i % 3) * 10));
        }
        c->sort();
      }
    }
  }

  // Track 3: Drum Kit — per-track swing 72%, kit filter/drive/sends, choke groups.
  if (p.tracks.size() > 3) {
    auto& t = p.tracks[3];
    t.swing = 72;
    t.sampler.kit[0].drive = 0.35f;
    t.sampler.kit[0].filter = -0.15f;
    t.sampler.kit[2].send_reverb = 0.40f;
    t.sampler.kit[2].drive = 0.25f;
    t.sampler.kit[6].choke = 1;
    t.sampler.kit[6].filter = 0.20f;
    t.sampler.kit[10].choke = 1;
    t.mix_group = 2;
  }

  // Track 4: Multisampler — 3-voice chords with crossfade loops.
  if (p.tracks.size() > 4) {
    auto& t = p.tracks[4];
    t.voices = 4;
    t.tone.filter = FilterType::LowPass;
    t.tone.cutoff = 0.75f;
    t.send_chorus = 0.30f;
    t.send_reverb = 0.35f;
    t.mix_group = 1;
  }

  // Track 5: Grain Sampler — dense granular cloud with matrix LFO + spray/scatter/spread.
  if (p.tracks.size() > 5) {
    auto& t = p.tracks[5];
    t.voices = kGrainHeldVoices;
    t.sampler.grain_density = 0.85f;
    t.sampler.grain_size = 0.38f;
    t.sampler.grain_spray = 0.30f;
    t.sampler.grain_scatter = 0.20f;
    t.sampler.grain_spread = 0.65f;
    t.send_delay = 0.30f;
    t.send_reverb = 0.40f;
    t.matrix.lfo[0].hz = 1.5f;
    t.matrix.routes[0] = {MLfo1, kParamGrainPosition, 0.25f, false};
    t.matrix.routes[1] = {MLfo1, MXSpread, 0.25f, false};
  }

  // Track 6: Heavy Plaits Synth #2 (4-op FM, engine 25, legato + glide + Stereo + Saturator).
  {
    Track t;
    t.name = "FM4 Lead";
    t.colour = 6;
    t.instrument = InstrumentType::Macro;
    t.voices = 0;  // legato mono
    t.macro.engine = 25;  // 4-op FM
    t.macro.output = MacroOutput::Stereo;
    t.macro.harmonics = 0.45f;
    t.macro.timbre = 0.65f;
    t.macro.morph = 0.55f;
    t.tone.filter = FilterType::LowPass;
    t.tone.cutoff = 0.72f;
    t.tone.resonance = 0.42f;
    t.tone.drive = 0.28f;
    t.tone.amp_mode = 1;
    t.tone.attack = 0.01f;
    t.tone.decay = 0.30f;
    t.tone.sustain = 0.70f;
    t.tone.release = 0.22f;
    t.level = 0.55f;
    t.send_delay = 0.35f;
    t.send_reverb = 0.30f;
    t.mix_group = 1;
    t.insert_fx.type = InsertFxType::Saturator;
    t.insert_fx.fx_mode = 0;
    t.insert_fx.fx_a = 0.50f;
    t.insert_fx.fx_b = 0.65f;
    t.insert_fx.fx_mix = 0.70f;
    p.tracks.push_back(t);

    Clip& c = p.add_clip(6, bar);
    const uint8_t seq[7] = {60, 63, 67, 70, 72, 67, 65};
    for (int i = 0; i < 7; ++i) {
      add_note_dense(c, Tick(i) * (bar / 7), bar / 7 + 40, seq[i], 108, i > 0);
    }
    Lane l;
    l.param = kParamTimbre;
    l.set_point(0, 0.25f);
    l.set_point(bar / 2, 0.85f);
    l.set_point(bar - 1, 0.35f);
    c.lanes.push_back(l);
    c.sort();
    p.tracks[6].arrangement.push_back(Placement{0, c.id, 0, 2 * bar});
  }

  // Track 7: Heavy Plaits Synth #3 (String machine engine 6, polyphony 4, high CPU voice).
  {
    Track t;
    t.name = "Strings";
    t.colour = 7;
    t.instrument = InstrumentType::Macro;
    t.voices = 4;
    t.macro.engine = 6;  // String machine
    t.macro.output = MacroOutput::Stereo;
    t.macro.harmonics = 0.60f;
    t.macro.timbre = 0.58f;
    t.macro.morph = 0.50f;
    t.tone.filter = FilterType::BandPass;
    t.tone.cutoff = 0.68f;
    t.tone.resonance = 0.25f;
    t.tone.amp_mode = 1;
    t.tone.attack = 0.06f;
    t.tone.decay = 0.45f;
    t.tone.sustain = 0.75f;
    t.tone.release = 0.50f;
    t.level = 0.48f;
    t.send_chorus = 0.35f;
    t.send_reverb = 0.45f;
    t.mix_group = 2;
    p.tracks.push_back(t);

    Clip& c = p.add_clip(7, bar);
    add_note_dense(c, 0, bar - 60, 55, 92);
    add_note_dense(c, 0, bar - 60, 62, 88);
    add_note_dense(c, bar / 2, bar / 2 - 40, 67, 94);
    add_note_dense(c, bar / 2, bar / 2 - 40, 71, 86);
    c.sort();
    p.tracks[7].arrangement.push_back(Placement{0, c.id, 0, 2 * bar});
  }

  // Extend all track placements to cover the 2-bar loop.
  for (auto& t : p.tracks) {
    if (!t.arrangement.empty()) {
      t.arrangement[0].length = 2 * bar;
    }
  }
  return p;
}

// ---------------------------------------------------------------------------
// Scenario 1: Heavy Polyphony / Mixed Engines
// ---------------------------------------------------------------------------

TimingSummary run_heavy_polyphony(int block_size, int workers, double duration_sec) {
  HarnessConfig cfg;
  cfg.block_size = block_size;
  cfg.max_voices = 16;
  cfg.max_synth_voices = 8;
  cfg.max_tracks = 8;
  cfg.worker_threads = workers;

  OfflineEngineDriver driver(cfg);
  // CRITICAL: clear observer so Engine::render_jobs() actually dispatches to helper threads!
  driver.engine().set_observer(nullptr);

  const MixedEngineAssets assets = driver.mount_mixed_engine_assets();
  Project p = build_heavy_stress_project(assets);

  const uint64_t rev = driver.submit_project(p, nullptr, 1);
  driver.wait_for_revision(rev);
  driver.engine().play();

  // Warmup 0.5s so delay/reverb tails, voices, and worker threads reach steady state.
  std::vector<float> buf(size_t(block_size) * 2, 0.0f);
  const int warmup_blocks = std::max(4, int(0.5 * double(Engine::kSampleRate) / double(block_size)));
  for (int i = 0; i < warmup_blocks; ++i) {
    driver.render_single_block(buf.data(), block_size);
  }

  const int total_blocks = std::max(8, int(std::ceil(duration_sec * double(Engine::kSampleRate) / double(block_size))));
  std::vector<double> times_us;
  times_us.reserve(size_t(total_blocks));

  TimingSummary s;
  s.block_size = block_size;
  s.workers = workers;
  const uint32_t late_before = driver.engine().late_blocks();
  const uint32_t stolen_before = driver.engine().voices_stolen();
  s.mem_before = sample_memory();
  (void)read_rt_alloc_stats(true);

  int64_t voices_sum = 0;
  const auto wall_t0 = Clock::now();
  for (int b = 0; b < total_blocks; ++b) {
    const auto t0 = Clock::now();
    {
      RtAllocScope rt_guard(true);
      driver.render_single_block(buf.data(), block_size);
    }
    const double us = std::chrono::duration<double, std::micro>(Clock::now() - t0).count();
    times_us.push_back(us);

    const int av = driver.engine().active_voices();
    voices_sum += av;
    if (av > s.active_voices_max) s.active_voices_max = av;
    accumulate_audio_health(s, buf.data(), block_size);
  }
  s.wall_sec = std::chrono::duration<double>(Clock::now() - wall_t0).count();
  s.rt_allocs = read_rt_alloc_stats(true);
  s.mem_after = sample_memory();
  s.late_blocks = driver.engine().late_blocks() - late_before;
  s.voices_stolen = driver.engine().voices_stolen() - stolen_before;
  s.active_voices_avg = total_blocks > 0 ? double(voices_sum) / double(total_blocks) : 0.0;
  finalize_timing(s, times_us);
  return s;
}

// ---------------------------------------------------------------------------
// Scenario 2: Continuous Resampling Churn (bounce to slicer / bounce to sampler)
// ---------------------------------------------------------------------------

struct ResampleChurnResult {
  TimingSummary timing{};
  int iterations = 0;
  int bounces_succeeded = 0;
  int bounces_failed = 0;
  int slicer_bounces = 0;
  int sampler_bounces = 0;
  int frame_count_mismatches = 0;
  int max_dangling_voices_after_stop = 0;
  double bounce_avg_ms = 0.0;
  double bounce_max_ms = 0.0;
  double phys_start_mb = 0.0;
  double phys_mid_mb = 0.0;
  double phys_end_mb = 0.0;
  double phys_delta_mb = 0.0;
  double phys_slope_mb_per_iter = 0.0;
  double rss_start_mb = 0.0;
  double rss_end_mb = 0.0;
  double rss_delta_mb = 0.0;
  double early_quarter_avg_pct = 0.0;
  double late_quarter_avg_pct = 0.0;
  double block_time_drift_pct = 0.0;
  std::vector<double> iter_phys_mb;
  std::vector<double> iter_p99_pct;
};

ResampleChurnResult run_resample_churn(int iterations, int block_size) {
  ResampleChurnResult res;
  res.iterations = iterations;
  res.timing.block_size = block_size;
  res.timing.workers = 0;

  HarnessConfig cfg;
  cfg.block_size = block_size;
  cfg.max_voices = 16;
  cfg.max_tracks = 8;
  cfg.worker_threads = 0;

  HeadlessAppSession session(cfg, /*session_prototype=*/true, /*create_temp_root=*/true);
  const MixedEngineAssets assets = session.mount_mixed_engine_assets();

  // Seed initial autosave project with rich 7/8 mixed engines and 1 empty target track (track 6).
  Project seed = make_mixed_engines_project(assets, 132.0f, 7, 8, 68, SwingGrid::Sixteenths);
  {
    Track empty_target;
    empty_target.name = "Bounce Target";
    empty_target.colour = 6;
    empty_target.instrument = InstrumentType::Macro;
    empty_target.level = 0.85f;
    seed.tracks.push_back(empty_target);
  }
  session.platform().write_file(App::kAutosaveName, save_project(seed));
  if (!session.start()) {
    std::fprintf(stderr, "ERROR: resample_churn failed to start HeadlessAppSession\n");
    return res;
  }

  // Pump UI + audio a few frames so App initializes SessionGrid and Engine adopts the snapshot.
  for (int i = 0; i < 4; ++i) session.step_frame(0, 16, nullptr, 2);

  const int source_track = 0;  // Plaits Macro synth clip
  const int target_track = int(session.project().tracks.size()) - 1;
  ClipId source_clip = 0;
  if (!session.project().tracks[size_t(source_track)].arrangement.empty()) {
    source_clip = session.project().tracks[size_t(source_track)].arrangement[0].clip_id;
  }
  const Tick clip_len = source_clip && session.project().find_clip(source_clip)
                            ? session.project().find_clip(source_clip)->length
                            : session.project().bar_ticks();
  const int expected_frames = App::bounce_frames(session.project(), clip_len);

  std::vector<float> buf(size_t(block_size) * 2, 0.0f);
  std::vector<double> all_times_us;
  const int blocks_per_iter = std::max(16, int(1.0 * double(Engine::kSampleRate) / double(block_size)));
  all_times_us.reserve(size_t(iterations) * size_t(blocks_per_iter));

  double bounce_ms_sum = 0.0;
  int64_t voices_sum = 0;
  const uint32_t late_before = session.engine().late_blocks();
  const uint32_t stolen_before = session.engine().voices_stolen();

  const MemorySnapshot mem0 = sample_memory();
  res.timing.mem_before = mem0;
  res.phys_start_mb = mem0.phys_footprint_mb;
  res.rss_start_mb = mem0.ru_maxrss_mb;
  (void)read_rt_alloc_stats(true);

  const auto wall_t0 = Clock::now();
  for (int iter = 0; iter < iterations; ++iter) {
    const bool to_sampler = (iter % 2) == 1;

    // Ensure stopped & source unmuted & target track empty before bouncing.
    if (session.engine().playing()) {
      session.engine().stop();
    }
    for (int d = 0; d < 4; ++d) session.engine().render(buf.data(), block_size);
    session.step_frame(0, 16, nullptr, 2);

    if (session.project().tracks[size_t(source_track)].mute) {
      session.history().set_track_flags(source_track, false, false,
                                        session.project().tracks[size_t(source_track)].voices);
    }
    session.history().clear_track(target_track);
    session.step_frame(0, 16, nullptr, 2);

    // Execute real production App::bounce_clip (offline render + WAV publish + track bind).
    const auto bt0 = Clock::now();
    const bool ok = session.app().bounce_clip(source_track, source_clip, to_sampler);
    const double bounce_ms = std::chrono::duration<double, std::milli>(Clock::now() - bt0).count();
    bounce_ms_sum += bounce_ms;
    if (bounce_ms > res.bounce_max_ms) res.bounce_max_ms = bounce_ms;

    if (ok) {
      ++res.bounces_succeeded;
      if (to_sampler) ++res.sampler_bounces;
      else ++res.slicer_bounces;

      // Verify bounced sample loaded with exact expected frame count.
      const std::string& sample_path = session.project().tracks[size_t(target_track)].sampler.sample;
      auto loaded = session.app().load_sample(sample_path);
      if (!loaded || loaded->frames != expected_frames) {
        ++res.frame_count_mismatches;
      }
    } else {
      ++res.bounces_failed;
    }

    // Push updated snapshot (including newly bounced Slicer / Sampler track) and play sustained audio.
    session.step_frame(0, 16, nullptr, 2);
    session.engine().play();

    std::vector<double> iter_times;
    iter_times.reserve(size_t(blocks_per_iter));
    for (int b = 0; b < blocks_per_iter; ++b) {
      // Trigger live notes on the freshly bounced target track (slices 60..67 or scale degrees).
      if (b % 8 == 0) {
        const uint8_t pitch = uint8_t(60 + ((b / 8) % 8));
        session.engine().live_note(target_track, pitch, 110);
      } else if (b % 8 == 5) {
        const uint8_t pitch = uint8_t(60 + ((b / 8) % 8));
        session.engine().live_note(target_track, pitch, 0);
      }

      const auto t0 = Clock::now();
      {
        RtAllocScope rt_guard(true);
        session.engine().render(buf.data(), block_size);
      }
      const double us = std::chrono::duration<double, std::micro>(Clock::now() - t0).count();
      all_times_us.push_back(us);
      iter_times.push_back(us);

      const int av = session.engine().active_voices();
      voices_sum += av;
      if (av > res.timing.active_voices_max) res.timing.active_voices_max = av;
      accumulate_audio_health(res.timing, buf.data(), block_size);
    }

    // Stop playback and drain release tails (~0.6s) to check for dangling stuck voices.
    session.engine().stop();
    for (int k = 0; k < 8; ++k) session.engine().live_note(target_track, uint8_t(60 + k), 0);
    const int drain_blocks = std::max(8, int(0.6 * double(Engine::kSampleRate) / double(block_size)));
    for (int d = 0; d < drain_blocks; ++d) {
      session.engine().render(buf.data(), block_size);
    }
    const int dangling = session.engine().active_voices();
    if (dangling > res.max_dangling_voices_after_stop) res.max_dangling_voices_after_stop = dangling;

    // Advance UI clock in realistic 1.0s steps so App::free_unused_samples() (500ms cadence)
    // and Engine::collect_garbage() exercise real sample/snapshot reclamation.
    session.engine().collect_garbage();
    session.step_frame(0, 550, nullptr, 2);
    session.step_frame(0, 550, nullptr, 2);

    std::sort(iter_times.begin(), iter_times.end());
    const double budget_us = 1e6 * double(block_size) / double(Engine::kSampleRate);
    res.iter_p99_pct.push_back(percentile_sorted(iter_times, 0.99) * 100.0 / budget_us);

    const MemorySnapshot ms = sample_memory();
    res.iter_phys_mb.push_back(ms.phys_footprint_mb);
    if (iter == iterations / 2) res.phys_mid_mb = ms.phys_footprint_mb;
  }

  res.timing.wall_sec = std::chrono::duration<double>(Clock::now() - wall_t0).count();
  res.timing.rt_allocs = read_rt_alloc_stats(true);
  res.timing.mem_after = sample_memory();
  res.timing.late_blocks = session.engine().late_blocks() - late_before;
  res.timing.voices_stolen = session.engine().voices_stolen() - stolen_before;
  res.timing.active_voices_avg = all_times_us.empty() ? 0.0 : double(voices_sum) / double(all_times_us.size());

  // Compute block-time drift (last quarter vs first quarter) BEFORE sorting all_times_us!
  if (all_times_us.size() >= 16) {
    const size_t q = all_times_us.size() / 4;
    double early_sum = 0.0, late_sum = 0.0;
    for (size_t i = 0; i < q; ++i) early_sum += all_times_us[i];
    for (size_t i = all_times_us.size() - q; i < all_times_us.size(); ++i) late_sum += all_times_us[i];
    const double budget_us = 1e6 * double(block_size) / double(Engine::kSampleRate);
    res.early_quarter_avg_pct = (early_sum / double(q)) * 100.0 / budget_us;
    res.late_quarter_avg_pct = (late_sum / double(q)) * 100.0 / budget_us;
    res.block_time_drift_pct = res.late_quarter_avg_pct - res.early_quarter_avg_pct;
  }

  finalize_timing(res.timing, all_times_us);
  res.bounce_avg_ms = iterations > 0 ? bounce_ms_sum / double(iterations) : 0.0;
  res.phys_end_mb = res.timing.mem_after.phys_footprint_mb;
  res.phys_delta_mb = res.phys_end_mb - res.phys_start_mb;
  res.phys_slope_mb_per_iter = iterations > 1 ? res.phys_delta_mb / double(iterations - 1) : 0.0;
  res.rss_end_mb = res.timing.mem_after.ru_maxrss_mb;
  res.rss_delta_mb = res.rss_end_mb - res.rss_start_mb;

  session.stop();
  return res;
}

// ---------------------------------------------------------------------------
// Scenario 3: Concurrent UI / Control Storm (Performance Macros + 8x3 Fill Scenes
//             + Snapshot Churn + Background Resampling + Multi-Threaded Workers)
// ---------------------------------------------------------------------------

struct ControlStormResult {
  TimingSummary timing{};
  uint64_t macro_updates = 0;
  uint64_t axis_updates = 0;
  uint64_t fill_switches = 0;
  uint64_t snapshots_submitted = 0;
  uint64_t bg_resamples_completed = 0;
  uint64_t capture_cycles = 0;
  uint32_t fill_missed_notes = 0;
};

void populate_session_and_fills(Project& p, SessionGrid& grid) {
  grid.install(p);
  grid.refresh(p, int(p.tracks.size()));
  grid.seed(p);

  const Tick bar = p.bar_ticks();
  // Populate all 3 Fill rows across tracks 0..5 with dense 1-bar fill clips.
  for (int row = 0; row < kFillRows; ++row) {
    grid.set_fill_bars(row, 1);
    for (int col = 0; col < std::min<int>(6, int(p.tracks.size())); ++col) {
      Clip& fc = p.add_clip(col, bar);
      fc.session_only = true;
      fc.name = "Fill_" + std::to_string(row + 1) + "_T" + std::to_string(col + 1);
      const Tick step = kTicksPerQuarter / 4;
      for (int s = 0; s < bar / step; s += 2) {
        Note n;
        n.id = fc.next_note_id++;
        n.start = Tick(s) * step;
        n.length = step;
        n.pitch = uint8_t((col == 3 ? 36 : 60) + ((s + row * 3) % 8));
        n.velocity = 112;
        fc.notes.push_back(n);
      }
      fc.sort();
      grid.set_slot(grid.fill_key(row, col), SessionSlot{fc.id, false});
    }
  }
}

ControlStormResult run_control_storm(int block_size, int workers, double duration_sec, bool concurrent_threads) {
  ControlStormResult res;
  res.timing.block_size = block_size;
  res.timing.workers = workers;

  HarnessConfig cfg;
  cfg.block_size = block_size;
  cfg.max_voices = 16;
  cfg.max_synth_voices = 8;
  cfg.max_tracks = 8;
  cfg.worker_threads = workers;

  OfflineEngineDriver driver(cfg);
  driver.engine().set_observer(nullptr);

  const MixedEngineAssets assets = driver.mount_mixed_engine_assets();
  Project p = build_heavy_stress_project(assets);
  SessionGrid grid;
  populate_session_and_fills(p, grid);

  constexpr uint64_t kProjGen = 1;
  uint64_t rev = driver.submit_project(p, &grid, kProjGen);
  driver.wait_for_revision(rev);

  // Enter Session mode and launch Scene 0.
  Engine::SessionRequest enter{};
  enter.action = Engine::SessionAction::Enter;
  enter.epoch = grid.epoch;
  enter.version = rev;
  enter.generation = grid.generation;
  driver.engine().request_session(enter);

  Engine::SessionRequest launch{};
  launch.action = Engine::SessionAction::LaunchScene;
  launch.epoch = grid.epoch;
  launch.version = rev;
  launch.generation = grid.generation;
  launch.scene = grid.scenes[0];
  launch.immediate = true;
  driver.engine().request_session(launch);

  std::vector<float> warmup_buf(size_t(block_size) * 2, 0.0f);
  for (int i = 0; i < 12; ++i) driver.render_single_block(warmup_buf.data(), block_size);

  const int total_blocks = std::max(16, int(std::ceil(duration_sec * double(Engine::kSampleRate) / double(block_size))));
  std::vector<double> times_us;
  times_us.reserve(size_t(total_blocks));

  const uint32_t late_before = driver.engine().late_blocks();
  const uint32_t stolen_before = driver.engine().voices_stolen();
  const uint32_t fill_missed_before = driver.engine().fill_missed_notes();
  res.timing.mem_before = sample_memory();
  (void)read_rt_alloc_stats(true);

  static constexpr PerformanceFilter kFilters[7] = {
      PerformanceFilter::Off,      PerformanceFilter::HighPass, PerformanceFilter::LowPass,
      PerformanceFilter::Stutter,  PerformanceFilter::TapeStop, PerformanceFilter::HalfTime,
      PerformanceFilter::Wash,
  };

  auto apply_control_step = [&](uint64_t step_idx, uint64_t& fill_token, uint64_t& active_capture,
                                std::vector<float>& cap_scratch) {
    const uint64_t stop_gen = driver.engine().stop_generation();

    // 1. Sweep Performance Macros + Rapid 8x3 Fill Scene switching.
    PerformanceMacroRequest macro{};
    macro.project = kProjGen;
    macro.stop = stop_gen;
    macro.filter = kFilters[step_idx % 7];
    macro.muted_groups = uint8_t((step_idx / 5) % 4);
    macro.solo = (step_idx % 19 == 0) ? grid.columns[0].track : 0;
    macro.releasing = (step_idx % 7 == 0);
    if (step_idx % 4 != 3) {
      if (step_idx % 4 == 0) {
        ++fill_token;
        ++res.fill_switches;
      }
      macro.fill_token = fill_token;
      macro.fill_epoch = grid.epoch;
      macro.fill_layout = grid.generation;
      macro.fill_row = int((step_idx / 4) % kFillRows);
    }
    driver.engine().set_performance_macro(macro);
    ++res.macro_updates;

    // 2. Sweep all 6 Performance Axes (PitchBend, ModWheel, Macro1..4).
    const float phase = float(step_idx) * 0.13f;
    const std::array<float, kPerformanceDestinationCount> axes = {
        std::sin(phase) * 0.5f,
        0.5f + 0.5f * std::sin(phase * 0.7f),
        std::sin(phase * 1.1f),
        std::cos(phase * 0.9f),
        std::sin(phase * 1.7f),
        std::cos(phase * 1.3f),
    };
    const int target_col = int(step_idx % 6);
    driver.engine().set_performance_axes({grid.epoch, grid.scenes[0], grid.columns[size_t(target_col)].track}, axes);
    ++res.axis_updates;

    // 3. Periodically mutate Project parameters and publish a fresh Snapshot + collect_garbage.
    if (step_idx % 12 == 0) {
      p.tracks[0].tone.cutoff = 0.30f + 0.55f * (0.5f + 0.5f * std::sin(phase));
      p.tracks[5].sampler.grain_position = 0.15f + 0.70f * (0.5f + 0.5f * std::cos(phase));
      p.mix.reverb_lofi = ((step_idx / 24) % 2) == 1;
      if (driver.engine().snapshot_space()) {
        if (driver.submit_project(p, &grid, kProjGen) > 0) {
          ++res.snapshots_submitted;
        }
      }
      driver.engine().collect_garbage();
    }

    // 4. Drive live MusicCapture start/read/stop/release cycles concurrently.
    if (active_capture == 0 && step_idx % 20 == 2) {
      active_capture = driver.engine().start_music_capture(kProjGen);
    } else if (active_capture != 0) {
      uint64_t first = 0;
      (void)driver.engine().read_music_capture(active_capture, cap_scratch.data(), 1024, first);
      const auto info = driver.engine().music_capture_info(active_capture);
      if (info.terminal()) {
        driver.engine().release_music_capture(active_capture, true);
        active_capture = 0;
        ++res.capture_cycles;
      } else if (step_idx % 20 == 14) {
        driver.engine().stop_music_capture(active_capture);
      }
    }
  };

  const auto wall_t0 = Clock::now();
  if (!concurrent_threads) {
    // Deterministic interleaved control storm (no thread scheduling noise; tracks global RT allocs cleanly).
    std::vector<float> buf(size_t(block_size) * 2, 0.0f);
    std::vector<float> cap_scratch(2048, 0.0f);
    uint64_t fill_token = 1;
    uint64_t active_capture = 0;
    int64_t voices_sum = 0;

    for (int b = 0; b < total_blocks; ++b) {
      apply_control_step(uint64_t(b), fill_token, active_capture, cap_scratch);

      const auto t0 = Clock::now();
      {
        RtAllocScope rt_guard(true);
        driver.render_single_block(buf.data(), block_size);
      }
      const double us = std::chrono::duration<double, std::micro>(Clock::now() - t0).count();
      times_us.push_back(us);

      const int av = driver.engine().active_voices();
      voices_sum += av;
      if (av > res.timing.active_voices_max) res.timing.active_voices_max = av;
      accumulate_audio_health(res.timing, buf.data(), block_size);
    }
    if (active_capture != 0) {
      driver.engine().cancel_music_capture(active_capture);
      driver.render_single_block(buf.data(), block_size);
      driver.engine().release_music_capture(active_capture, true);
    }
    res.timing.active_voices_avg = total_blocks > 0 ? double(voices_sum) / double(total_blocks) : 0.0;
  } else {
    // True multi-threaded concurrent storm:
    //   Thread 1 (Audio RT): continuous Engine::render(512) with helper workers=3
    //   Thread 2 (UI Control): continuous Performance Macro / Axis / Fill / Snapshot / MusicCapture churn
    //   Thread 3 (Background Resample): concurrent offline bounce Engine renders + encode_wav16
    std::atomic<bool> audio_done{false};
    std::atomic<uint64_t> bg_resamples{0};

    // Thread 3: background offline resampling engine (independent Engine instance, same as AppBounce).
    // Allocate OfflineEngineDriver on heap: Engine itself is >300 KB and macOS pthread stacks are 512 KB!
    // Hold NonRtThreadGuard so legal off-RT bounce allocations are excluded while Engine workers remain tracked.
    std::thread bg_thread([&]() {
      NonRtThreadGuard non_rt;
      auto bg_driver = std::make_unique<OfflineEngineDriver>(HarnessConfig{512, 16, 8, 8, 0, false});
      bg_driver->engine().set_observer(nullptr);
      const MixedEngineAssets bg_assets = bg_driver->mount_mixed_engine_assets();
      Project bp = make_mixed_engines_project(bg_assets, 138.0f, 7, 8, 70, SwingGrid::Sixteenths);
      const int bounce_len = App::bounce_frames(bp, bp.bar_ticks());
      std::vector<float> pcm(size_t(bounce_len) * 2, 0.0f);
      while (!audio_done.load(std::memory_order_acquire)) {
        const uint64_t r = bg_driver->submit_project(bp, nullptr, 1);
        bg_driver->wait_for_revision(r);
        bg_driver->engine().locate(0);
        bg_driver->engine().play();
        for (int pos = 0; pos < bounce_len && !audio_done.load(std::memory_order_relaxed); pos += 512) {
          const int n = std::min(512, bounce_len - pos);
          bg_driver->render_single_block(pcm.data() + size_t(pos) * 2, n);
        }
        bg_driver->engine().stop();
        if (!audio_done.load(std::memory_order_relaxed)) {
          auto wav = encode_wav16(pcm.data(), bounce_len);
          if (!wav.empty()) bg_resamples.fetch_add(1, std::memory_order_relaxed);
        }
      }
    });

    // Thread 2: concurrent UI/control storm (excluded via NonRtThreadGuard so Engine workers remain tracked).
    std::thread control_thread([&]() {
      NonRtThreadGuard non_rt;
      std::vector<float> cap_scratch(2048, 0.0f);
      uint64_t fill_token = 1;
      uint64_t active_capture = 0;
      uint64_t step_idx = 0;
      while (!audio_done.load(std::memory_order_acquire)) {
        apply_control_step(step_idx++, fill_token, active_capture, cap_scratch);
        std::this_thread::sleep_for(std::chrono::microseconds(150));
      }
      if (active_capture != 0) {
        driver.engine().cancel_music_capture(active_capture);
      }
    });

    // Thread 1 (current thread acting as Audio RT thread):
    std::vector<float> buf(size_t(block_size) * 2, 0.0f);
    int64_t voices_sum = 0;
    for (int b = 0; b < total_blocks; ++b) {
      const auto t0 = Clock::now();
      {
        // Track BOTH the audio thread AND all 3 Engine::worker_main helper threads!
        // Threads 2 & 3 hold NonRtThreadGuard so their legal off-RT allocations are excluded.
        RtAllocScope rt_guard(/*track_global=*/true);
        driver.render_single_block(buf.data(), block_size);
      }
      const double us = std::chrono::duration<double, std::micro>(Clock::now() - t0).count();
      times_us.push_back(us);

      const int av = driver.engine().active_voices();
      voices_sum += av;
      if (av > res.timing.active_voices_max) res.timing.active_voices_max = av;
      accumulate_audio_health(res.timing, buf.data(), block_size);
    }

    audio_done.store(true, std::memory_order_release);
    control_thread.join();
    bg_thread.join();
    driver.engine().collect_garbage();

    res.bg_resamples_completed = bg_resamples.load(std::memory_order_relaxed);
    res.timing.active_voices_avg = total_blocks > 0 ? double(voices_sum) / double(total_blocks) : 0.0;
  }

  res.timing.wall_sec = std::chrono::duration<double>(Clock::now() - wall_t0).count();
  res.timing.rt_allocs = read_rt_alloc_stats(true);
  res.timing.mem_after = sample_memory();
  res.timing.late_blocks = driver.engine().late_blocks() - late_before;
  res.timing.voices_stolen = driver.engine().voices_stolen() - stolen_before;
  res.fill_missed_notes = driver.engine().fill_missed_notes() - fill_missed_before;
  finalize_timing(res.timing, times_us);
  return res;
}

// ---------------------------------------------------------------------------
// Scenario 4: Targeted Spike Hotspot Attribution (isolating RT anti-patterns)
// ---------------------------------------------------------------------------

struct HotspotItem {
  std::string name;
  std::string location;
  double median_us = 0.0;
  double max_us = 0.0;
  double pct_of_512_budget = 0.0;
  double ratio_vs_steady = 0.0;
};

std::vector<HotspotItem> run_hotspot_probes() {
  constexpr int kBlock = 512;
  constexpr double kBudgetUs = 1e6 * double(kBlock) / double(Engine::kSampleRate);
  constexpr int kTrials = 30;
  std::vector<float> buf(size_t(kBlock) * 2, 0.0f);

  HarnessConfig cfg;
  cfg.block_size = kBlock;
  cfg.max_voices = 16;
  cfg.max_synth_voices = 8;
  cfg.max_tracks = 8;
  cfg.worker_threads = 0;

  OfflineEngineDriver driver(cfg);
  driver.engine().set_observer(nullptr);
  const MixedEngineAssets assets = driver.mount_mixed_engine_assets();
  Project p = build_heavy_stress_project(assets);
  SessionGrid grid;
  populate_session_and_fills(p, grid);

  uint64_t rev = driver.submit_project(p, &grid, 1);
  driver.wait_for_revision(rev);
  driver.engine().play();
  for (int i = 0; i < 60; ++i) driver.render_single_block(buf.data(), kBlock);

  auto measure_trials = [&](auto&& trigger_fn) -> std::pair<double, double> {
    std::vector<double> samples;
    samples.reserve(kTrials);
    for (int i = 0; i < kTrials; ++i) {
      trigger_fn(i);
      const auto t0 = Clock::now();
      driver.render_single_block(buf.data(), kBlock);
      samples.push_back(std::chrono::duration<double, std::micro>(Clock::now() - t0).count());
      // Settle 2 blocks between triggers
      driver.render_single_block(buf.data(), kBlock);
      driver.render_single_block(buf.data(), kBlock);
    }
    std::sort(samples.begin(), samples.end());
    return {percentile_sorted(samples, 0.50), samples.back()};
  };

  std::vector<HotspotItem> items;

  // 1. Steady-state block baseline (no control mutation).
  const auto steady = measure_trials([](int) {});
  const double steady_med = std::max(1.0, steady.first);
  items.push_back({"steady_block_512_w0", "src/engine/Engine.cpp:2521", steady.first, steady.second,
                   steady.second * 100.0 / kBudgetUs, 1.0});

  // 2. Wash FX engage (128 KB synchronous std::fill_n inside process_filter).
  const auto wash = measure_trials([&](int) {
    PerformanceMacroRequest off{};
    off.project = 1;
    off.stop = driver.engine().stop_generation();
    off.filter = PerformanceFilter::Off;
    driver.engine().set_performance_macro(off);
    for (int d = 0; d < 20; ++d) driver.render_single_block(buf.data(), kBlock);

    PerformanceMacroRequest on{};
    on.project = 1;
    on.stop = driver.engine().stop_generation();
    on.filter = PerformanceFilter::Wash;
    driver.engine().set_performance_macro(on);
  });
  items.push_back({"wash_fx_engage_128kb_zero", "src/engine/PerformanceMacro.h:160", wash.first, wash.second,
                   wash.second * 100.0 / kBudgetUs, wash.first / steady_med});

  // 3. reverb_lofi toggle (64 KB / 32 KB synchronous init_reverb inside Effects::process).
  const auto lofi = measure_trials([&](int i) {
    p.mix.reverb_lofi = (i % 2) == 0;
    driver.submit_project(p, &grid, 1);
  });
  items.push_back({"reverb_lofi_toggle_64kb_init", "src/engine/Effects.cpp:358", lofi.first, lofi.second,
                   lofi.second * 100.0 / kBudgetUs, lofi.first / steady_med});

  // 4. Track reorder snapshot adoption (adopt_inserts ~141.8 KB stack copy + reconcile_mix_sources).
  const auto reorder = measure_trials([&](int) {
    std::swap(p.tracks[0], p.tracks[1]);
    grid.refresh(p, int(p.tracks.size()));
    driver.submit_project(p, &grid, 1);
  });
  items.push_back({"track_reorder_adopt_inserts_stack_copy", "src/engine/Engine.cpp:2221", reorder.first,
                   reorder.second, reorder.second * 100.0 / kBudgetUs, reorder.first / steady_med});

  // 5. Stop + reset PerformanceMacroDsp (256 KB zeroing of ring_ + wash_buf_).
  const auto stop_reset = measure_trials([&](int) {
    driver.engine().play();
    driver.render_single_block(buf.data(), kBlock);
    PerformanceMacroRequest on{};
    on.project = 1;
    on.stop = driver.engine().stop_generation();
    on.filter = PerformanceFilter::Wash;
    driver.engine().set_performance_macro(on);
    driver.render_single_block(buf.data(), kBlock);
    // Project generation switch forces PerformanceMacroDsp::reset() (256 KB zero).
    driver.submit_project(p, &grid, 2);
    driver.render_single_block(buf.data(), kBlock);
    driver.submit_project(p, &grid, 1);
  });
  items.push_back({"project_switch_macro_reset_256kb_zero", "src/engine/PerformanceMacro.h:68", stop_reset.first,
                   stop_reset.second, stop_reset.second * 100.0 / kBudgetUs, stop_reset.first / steady_med});

  return items;
}

BenchOptions parse_args(int argc, char** argv) {
  BenchOptions opt;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--mode" && i + 1 < argc) opt.mode = argv[++i];
    else if (a == "--label" && i + 1 < argc) opt.label = argv[++i];
    else if (a == "--commit" && i + 1 < argc) opt.commit = argv[++i];
    else if (a == "--scenario" && i + 1 < argc) opt.scenario = argv[++i];
    else if (a == "--output-json" && i + 1 < argc) opt.output_json = argv[++i];
  }
  return opt;
}

}  // namespace

int main(int argc, char** argv) {
  const BenchOptions opt = parse_args(argc, argv);

  init_rt_alloc_tracker();
  const bool tracker_ok = self_test_rt_alloc_tracker();
  if (!tracker_ok) {
    std::fprintf(stderr, "FATAL: RtAllocTracker self-test failed!\n");
    return 2;
  }

  const bool is_quick = (opt.mode != "full");
  const double heavy_sec = is_quick ? 3.0 : 20.0;
  const int churn_iters = is_quick ? 6 : 24;
  const double storm_sec = is_quick ? 3.0 : 15.0;

  std::printf("=== TwillMove DSP Stress Benchmark ===\n");
  std::printf("label=%s commit=%s mode=%s | sizeof(Engine)=%zu B, sizeof(InsertProcessor)=%zu B, 16x=%zu B\n",
              opt.label.c_str(), opt.commit.c_str(), opt.mode.c_str(), sizeof(Engine),
              sizeof(InsertProcessor), sizeof(std::array<InsertProcessor, kMaxTracks>));

  std::ostringstream json;
  json << std::fixed << std::setprecision(4);
  json << "{\n";
  json << "  \"label\": \"" << json_escape(opt.label) << "\",\n";
  json << "  \"commit\": \"" << json_escape(opt.commit) << "\",\n";
  json << "  \"mode\": \"" << json_escape(opt.mode) << "\",\n";
  json << "  \"sample_rate\": " << Engine::kSampleRate << ",\n";
  json << "  \"sub_block_frames\": " << Engine::kSubBlock << ",\n";
  json << "  \"sizeof_engine_bytes\": " << sizeof(Engine) << ",\n";
  json << "  \"sizeof_insert_processor_bytes\": " << sizeof(InsertProcessor) << ",\n";
  json << "  \"sizeof_track_inserts_array_bytes\": " << sizeof(std::array<InsertProcessor, kMaxTracks>) << ",\n";
  json << "  \"rt_alloc_self_test_passed\": " << (tracker_ok ? "true" : "false") << ",\n";
  json << "  \"scenarios\": {\n";

  bool first_entry = true;
  auto emit_entry = [&](const std::string& key, const std::string& body) {
    if (!first_entry) json << ",\n";
    first_entry = false;
    json << "    \"" << key << "\": " << body;
  };

  int failures = 0;

  // 1. Heavy Polyphony / Mixed Engines
  if (opt.scenario == "all" || opt.scenario == "heavy_polyphony") {
    std::printf("\n[Scenario 1: heavy_polyphony (%.1fs simulated audio per config)]\n", heavy_sec);
    const std::array<std::pair<int, int>, 4> configs = {{
        {512, 0},
        {512, 3},
        {1024, 0},
        {1024, 3},
    }};
    for (const auto& [blk, w] : configs) {
      const std::string key = "heavy_polyphony_b" + std::to_string(blk) + "_w" + std::to_string(w);
      const TimingSummary s = run_heavy_polyphony(blk, w, heavy_sec);
      print_timing_line(key, s);
      emit_entry(key, format_timing_json(s));
      if (s.nan_count > 0 || s.inf_count > 0) ++failures;
      if (s.rt_allocs.tracking_enabled &&
          (s.rt_allocs.alloc_count > 0 || s.rt_allocs.global_alloc_count > 0)) {
        ++failures;
      }
    }
  }

  // 2. Continuous Resampling Churn
  if (opt.scenario == "all" || opt.scenario == "resample_churn") {
    std::printf("\n[Scenario 2: resample_churn (%d bounce-to-slicer/sampler iterations)]\n", churn_iters);
    const ResampleChurnResult r = run_resample_churn(churn_iters, 512);
    print_timing_line("resample_churn_b512", r.timing);
    std::printf("    bounces=%d/%d (slicer=%d sampler=%d mismatch=%d) avg=%.1fms max=%.1fms | "
                "dangling_voices=%d | phys=%.2f->%.2fMB (delta=%+.2fMB, slope=%+.3fMB/iter) | "
                "drift=%+.3f%% (early=%.2f%% late=%.2f%%)\n",
                r.bounces_succeeded, r.iterations, r.slicer_bounces, r.sampler_bounces,
                r.frame_count_mismatches, r.bounce_avg_ms, r.bounce_max_ms,
                r.max_dangling_voices_after_stop, r.phys_start_mb, r.phys_end_mb,
                r.phys_delta_mb, r.phys_slope_mb_per_iter, r.block_time_drift_pct,
                r.early_quarter_avg_pct, r.late_quarter_avg_pct);

    std::ostringstream extra;
    extra << std::fixed << std::setprecision(4);
    extra << "      \"iterations\": " << r.iterations << ",\n";
    extra << "      \"bounces_succeeded\": " << r.bounces_succeeded << ",\n";
    extra << "      \"bounces_failed\": " << r.bounces_failed << ",\n";
    extra << "      \"slicer_bounces\": " << r.slicer_bounces << ",\n";
    extra << "      \"sampler_bounces\": " << r.sampler_bounces << ",\n";
    extra << "      \"frame_count_mismatches\": " << r.frame_count_mismatches << ",\n";
    extra << "      \"bounce_avg_ms\": " << r.bounce_avg_ms << ",\n";
    extra << "      \"bounce_max_ms\": " << r.bounce_max_ms << ",\n";
    extra << "      \"max_dangling_voices_after_stop\": " << r.max_dangling_voices_after_stop << ",\n";
    extra << "      \"phys_start_mb\": " << r.phys_start_mb << ",\n";
    extra << "      \"phys_mid_mb\": " << r.phys_mid_mb << ",\n";
    extra << "      \"phys_end_mb\": " << r.phys_end_mb << ",\n";
    extra << "      \"phys_delta_mb\": " << r.phys_delta_mb << ",\n";
    extra << "      \"phys_slope_mb_per_iter\": " << r.phys_slope_mb_per_iter << ",\n";
    extra << "      \"rss_start_mb\": " << r.rss_start_mb << ",\n";
    extra << "      \"rss_end_mb\": " << r.rss_end_mb << ",\n";
    extra << "      \"rss_delta_mb\": " << r.rss_delta_mb << ",\n";
    extra << "      \"early_quarter_avg_pct\": " << r.early_quarter_avg_pct << ",\n";
    extra << "      \"late_quarter_avg_pct\": " << r.late_quarter_avg_pct << ",\n";
    extra << "      \"block_time_drift_pct\": " << r.block_time_drift_pct << ",\n";
    extra << "      \"iter_phys_footprint_mb\": [";
    for (size_t i = 0; i < r.iter_phys_mb.size(); ++i) {
      if (i) extra << ", ";
      extra << r.iter_phys_mb[i];
    }
    extra << "],\n";
    extra << "      \"iter_p99_pct_budget\": [";
    for (size_t i = 0; i < r.iter_p99_pct.size(); ++i) {
      if (i) extra << ", ";
      extra << r.iter_p99_pct[i];
    }
    extra << "]";
    emit_entry("resample_churn_b512", format_timing_json(r.timing, extra.str()));
    if (r.bounces_failed > 0 || r.frame_count_mismatches > 0 ||
        r.timing.nan_count > 0 || r.timing.inf_count > 0 ||
        (r.timing.rt_allocs.tracking_enabled &&
         (r.timing.rt_allocs.alloc_count > 0 || r.timing.rt_allocs.global_alloc_count > 0))) {
      ++failures;
    }
  }

  // 3. Concurrent UI / Control Storm
  if (opt.scenario == "all" || opt.scenario == "control_storm") {
    std::printf("\n[Scenario 3: control_storm (%.1fs simulated audio)]\n", storm_sec);

    // 3a. Deterministic single-thread interleaved control storm (clean apples-to-apples timing).
    const ControlStormResult sync_r = run_control_storm(512, 0, storm_sec, false);
    print_timing_line("control_storm_sync_w0", sync_r.timing);
    {
      std::ostringstream extra;
      extra << "      \"concurrent_threads\": false,\n";
      extra << "      \"macro_updates\": " << sync_r.macro_updates << ",\n";
      extra << "      \"axis_updates\": " << sync_r.axis_updates << ",\n";
      extra << "      \"fill_switches\": " << sync_r.fill_switches << ",\n";
      extra << "      \"snapshots_submitted\": " << sync_r.snapshots_submitted << ",\n";
      extra << "      \"capture_cycles\": " << sync_r.capture_cycles << ",\n";
      extra << "      \"bg_resamples_completed\": " << sync_r.bg_resamples_completed << ",\n";
      extra << "      \"fill_missed_notes\": " << sync_r.fill_missed_notes;
      emit_entry("control_storm_sync_w0", format_timing_json(sync_r.timing, extra.str()));
    }
    if (sync_r.timing.nan_count > 0 || sync_r.timing.inf_count > 0 ||
        (sync_r.timing.rt_allocs.tracking_enabled &&
         (sync_r.timing.rt_allocs.alloc_count > 0 || sync_r.timing.rt_allocs.global_alloc_count > 0))) {
      ++failures;
    }

    // 3b. True multi-threaded storm: Audio thread + 3 helper workers + Control thread + BG resample thread.
    const ControlStormResult mt_r = run_control_storm(512, 3, storm_sec, true);
    print_timing_line("control_storm_mt_w3", mt_r.timing);
    std::printf("    mt_ops: macros=%llu axes=%llu fills=%llu snaps=%llu captures=%llu bg_resamples=%llu fill_missed=%u\n",
                (unsigned long long)mt_r.macro_updates, (unsigned long long)mt_r.axis_updates,
                (unsigned long long)mt_r.fill_switches, (unsigned long long)mt_r.snapshots_submitted,
                (unsigned long long)mt_r.capture_cycles, (unsigned long long)mt_r.bg_resamples_completed,
                mt_r.fill_missed_notes);
    {
      std::ostringstream extra;
      extra << "      \"concurrent_threads\": true,\n";
      extra << "      \"macro_updates\": " << mt_r.macro_updates << ",\n";
      extra << "      \"axis_updates\": " << mt_r.axis_updates << ",\n";
      extra << "      \"fill_switches\": " << mt_r.fill_switches << ",\n";
      extra << "      \"snapshots_submitted\": " << mt_r.snapshots_submitted << ",\n";
      extra << "      \"capture_cycles\": " << mt_r.capture_cycles << ",\n";
      extra << "      \"bg_resamples_completed\": " << mt_r.bg_resamples_completed << ",\n";
      extra << "      \"fill_missed_notes\": " << mt_r.fill_missed_notes;
      emit_entry("control_storm_mt_w3", format_timing_json(mt_r.timing, extra.str()));
    }
    if (mt_r.timing.nan_count > 0 || mt_r.timing.inf_count > 0 ||
        (mt_r.timing.rt_allocs.tracking_enabled &&
         (mt_r.timing.rt_allocs.alloc_count > 0 || mt_r.timing.rt_allocs.global_alloc_count > 0))) {
      ++failures;
    }
  }

  json << "\n  },\n";

  // 4. Hotspot Probes
  std::vector<HotspotItem> hotspots;
  if (opt.scenario == "all" || opt.scenario == "hotspots") {
    std::printf("\n[Scenario 4: hotspot_spikes (isolated single-block RT spike attribution)]\n");
    hotspots = run_hotspot_probes();
    for (const auto& h : hotspots) {
      std::printf("  %-40s median=%7.1fus max=%7.1fus (max=%.2f%% of 512b) ratio=%.2fx [%s]\n",
                  h.name.c_str(), h.median_us, h.max_us, h.pct_of_512_budget, h.ratio_vs_steady,
                  h.location.c_str());
    }
  }
  json << "  \"hotspots\": [\n";
  for (size_t i = 0; i < hotspots.size(); ++i) {
    const auto& h = hotspots[i];
    json << "    {\n";
    json << "      \"name\": \"" << json_escape(h.name) << "\",\n";
    json << "      \"location\": \"" << json_escape(h.location) << "\",\n";
    json << "      \"median_us\": " << h.median_us << ",\n";
    json << "      \"max_us\": " << h.max_us << ",\n";
    json << "      \"max_pct_of_512_budget\": " << h.pct_of_512_budget << ",\n";
    json << "      \"ratio_vs_steady\": " << h.ratio_vs_steady << "\n";
    json << "    }" << (i + 1 < hotspots.size() ? "," : "") << "\n";
  }
  json << "  ],\n";
  json << "  \"failures\": " << failures << "\n";
  json << "}\n";

  if (!opt.output_json.empty()) {
    std::ofstream out(opt.output_json);
    if (!out) {
      std::fprintf(stderr, "ERROR: failed to write JSON output to %s\n", opt.output_json.c_str());
      return 1;
    }
    out << json.str();
    std::printf("\nWrote JSON metrics to %s\n", opt.output_json.c_str());
  }

  std::printf("\nBenchmark finished: failures=%d\n", failures);
  return failures == 0 ? 0 : 1;
}
