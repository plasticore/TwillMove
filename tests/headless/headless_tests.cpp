// Comprehensive macOS headless DSP test suite over REAL production twill_core.
// Zero SDL, zero hardware I/O, zero mocked core DSP/Engine/App logic.

#include "HeadlessHarness.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

using namespace twill;
using namespace twill::headless;

namespace {

int g_checks = 0;
int g_failures = 0;

void fail_msg(const char* file, int line, const char* expr, const std::string& detail = {}) {
  ++g_failures;
  std::fprintf(stderr, "  [FAIL] %s:%d: %s", file, line, expr);
  if (!detail.empty()) std::fprintf(stderr, " | %s", detail.c_str());
  std::fprintf(stderr, "\n");
}

#define CHECK(expr)                                                  \
  do {                                                               \
    ++g_checks;                                                      \
    if (!(expr)) fail_msg(__FILE__, __LINE__, #expr);                \
  } while (0)

#define CHECK_MSG(expr, msg)                                         \
  do {                                                               \
    ++g_checks;                                                      \
    if (!(expr)) fail_msg(__FILE__, __LINE__, #expr, (msg));         \
  } while (0)

Note make_note(uint32_t id, Tick start, Tick length, uint8_t pitch, uint8_t velocity = 100) {
  Note n;
  n.id = id;
  n.start = start;
  n.length = length;
  n.pitch = pitch;
  n.velocity = velocity;
  n.probability = 100;
  n.enabled = true;
  return n;
}

// Measures high-frequency energy ratio via first-difference RMS / signal RMS.
// Useful for verifying LowPass vs HighPass and cutoff sweeps deterministically.
float spectral_brightness(const std::vector<float>& stereo) {
  const size_t frames = stereo.size() / 2;
  if (frames < 4) return 0.0f;
  double sig_sq = 0.0, diff_sq = 0.0;
  for (size_t i = 1; i < frames; ++i) {
    const double l = stereo[i * 2];
    const double r = stereo[i * 2 + 1];
    const double dl = l - double(stereo[(i - 1) * 2]);
    const double dr = r - double(stereo[(i - 1) * 2 + 1]);
    sig_sq += l * l + r * r;
    diff_sq += dl * dl + dr * dr;
  }
  return sig_sq > 1e-12 ? float(std::sqrt(diff_sq / sig_sq)) : 0.0f;
}

// Computes maximum absolute difference between two stereo buffers of equal length.
float max_buffer_diff(const std::vector<float>& a, const std::vector<float>& b) {
  if (a.size() != b.size()) return std::numeric_limits<float>::infinity();
  float md = 0.0f;
  for (size_t i = 0; i < a.size(); ++i) {
    md = std::max(md, std::fabs(a[i] - b[i]));
  }
  return md;
}

// ---------------------------------------------------------------------------
// 0. DSP Analyzer Self-Test & Adversarial Mutation Sanity
// ---------------------------------------------------------------------------

void test_dsp_analyzer_adversarial_mutations() {
  std::printf("[TEST] 0. DSP analyzer self-test & adversarial mutation detection\n");

  // Render a clean, symmetric real Sampler tone through OfflineEngineDriver (zero mocking).
  HarnessConfig cfg;
  cfg.block_size = 512;
  OfflineEngineDriver driver(cfg);
  driver.register_synthetic_sine("samples/clean_ref.wav", 120000, 220.0f, 0.5f);

  Project p;
  p.tempo = 120.0f;
  p.loop = false;
  Track t;
  t.name = "CleanSampler";
  t.instrument = InstrumentType::Sampler;
  t.sampler.mode = SamplerMode::Single;
  t.sampler.sample = "samples/clean_ref.wav";
  t.sampler.root = 60;
  t.tone.filter = FilterType::Off;
  t.tone.attack = 0.02f;
  t.tone.sustain = 1.0f;
  t.tone.release = 0.1f;
  t.level = 0.8f;
  p.tracks.push_back(t);

  Clip& clip = p.add_clip(0, p.bar_ticks());
  clip.notes.push_back(make_note(clip.next_note_id++, 0, p.bar_ticks() - 120, 60, 100));
  p.tracks[0].arrangement.push_back({0, clip.id, 0, p.bar_ticks()});

  const uint64_t rev = driver.submit_project(p);
  CHECK(rev > 0);
  driver.engine().locate(0);
  driver.engine().play();

  const int total_frames = expected_frames_for_ticks(p.tempo, p.bar_ticks());
  CHECK(total_frames == 96000);
  std::vector<float> clean;
  driver.render_frames(total_frames, clean);

  const std::vector<size_t> seams = {24000, 48000, 72000};
  const DspMetrics base = analyze_stereo(clean, Engine::kSampleRate, seams);
  CHECK_MSG(!base.has_nan_or_inf(), format_dsp_report(base));
  CHECK_MSG(base.rms_total > 0.02f, format_dsp_report(base));
  CHECK_MSG(base.max_abs_dc < 0.02f, format_dsp_report(base));
  CHECK_MSG(base.max_sample_diff < 0.08f, format_dsp_report(base));
  CHECK_MSG(base.max_second_diff < 0.05f, format_dsp_report(base));
  CHECK_MSG(base.max_impulse_click < 0.02f, format_dsp_report(base));
  CHECK_MSG(base.max_local_spike_ratio < 8.0f, format_dsp_report(base));
  CHECK_MSG(base.max_seam_diff < 0.15f, format_dsp_report(base));
  CHECK_MSG(base.max_seam_energy_jump_db < 6.0f, format_dsp_report(base));

  // Mutation A: single NaN sample
  {
    auto bad = clean;
    bad[12345 * 2] = std::numeric_limits<float>::quiet_NaN();
    const auto m = analyze_stereo(bad);
    CHECK_MSG(m.nan_count == 1 && m.has_nan_or_inf(), format_dsp_report(m));
  }
  // Mutation B: +Inf and -Inf
  {
    auto bad = clean;
    bad[1000 * 2] = std::numeric_limits<float>::infinity();
    bad[2000 * 2 + 1] = -std::numeric_limits<float>::infinity();
    const auto m = analyze_stereo(bad);
    CHECK_MSG(m.inf_count == 2 && m.has_nan_or_inf(), format_dsp_report(m));
  }
  // Mutation C: DC offset injection (+0.15)
  {
    auto bad = clean;
    for (float& s : bad) s += 0.15f;
    const auto m = analyze_stereo(bad);
    CHECK_MSG(m.max_abs_dc > 0.13f, format_dsp_report(m));
  }
  // Mutation D: Silence anomaly
  {
    std::vector<float> zero(clean.size(), 0.0f);
    const auto m = analyze_stereo(zero);
    CHECK_MSG(m.rms_total == 0.0f && m.active_ratio == 0.0, format_dsp_report(m));
  }
  // Mutation E: Single-sample click/pop spike at frame 30000
  {
    auto bad = clean;
    bad[30000 * 2] += 0.65f;
    const auto m = analyze_stereo(bad);
    CHECK_MSG(m.max_sample_diff > 0.55f, format_dsp_report(m));
    CHECK_MSG(m.max_second_diff > 1.15f, format_dsp_report(m));
    CHECK_MSG(m.max_impulse_click > 0.55f && m.max_impulse_frame == 30000, format_dsp_report(m));
    CHECK_MSG(m.max_local_spike_ratio > 15.0f, format_dsp_report(m));
    CHECK_MSG(m.max_diff_frame == 30000 || m.max_diff_frame == 30001, format_dsp_report(m));
  }
  // Mutation F: Step discontinuity at slice seam (frame 48000)
  {
    auto bad = clean;
    for (size_t i = 48000; i < 48512; ++i) {
      bad[i * 2] += 0.55f;
      bad[i * 2 + 1] += 0.55f;
    }
    const auto m = analyze_stereo(bad, Engine::kSampleRate, seams);
    CHECK_MSG(m.max_seam_diff > 0.45f, format_dsp_report(m));
    CHECK_MSG(m.max_seam_spike_ratio > 15.0f, format_dsp_report(m));
    CHECK_MSG(m.worst_seam_frame == 48000, format_dsp_report(m));
  }
  // Mutation G: Energy-envelope drop across seam (frame 72000)
  {
    auto bad = clean;
    for (size_t i = 72000; i < clean.size() / 2; ++i) {
      bad[i * 2] *= 0.02f;
      bad[i * 2 + 1] *= 0.02f;
    }
    const auto m = analyze_stereo(bad, Engine::kSampleRate, seams);
    CHECK_MSG(m.max_seam_energy_jump_db > 20.0f, format_dsp_report(m));
  }
  // Mutation H: 1-sample frame-count offset detection
  {
    auto bad = clean;
    bad.push_back(0.0f);
    bad.push_back(0.0f);
    const auto m = analyze_stereo(bad);
    CHECK(m.frames == size_t(total_frames) + 1);
    CHECK(int(m.frames) != expected_frames_for_ticks(p.tempo, p.bar_ticks()));
  }
}

// ---------------------------------------------------------------------------
// 1. Engine Lifecycle: All 6 Engine Modes + Dynamic Switching + Clean Voices
// ---------------------------------------------------------------------------

void test_all_engine_modes_and_clean_switching() {
  std::printf("[TEST] 1. All 6 engine modes, clean switching & voice release\n");

  HarnessConfig cfg;
  cfg.block_size = 512;
  cfg.max_voices = 32;
  cfg.max_tracks = 8;
  OfflineEngineDriver driver(cfg);
  const auto assets = driver.mount_mixed_engine_assets();

  // 1A: Verify each of the 6 modes independently produces valid, non-silent audio.
  const Project full_mix = make_mixed_engines_project(assets, 120.0f, 4, 4);
  CHECK(full_mix.tracks.size() == 6);

  for (size_t ti = 0; ti < full_mix.tracks.size(); ++ti) {
    Project solo_p = full_mix;
    for (size_t k = 0; k < solo_p.tracks.size(); ++k) {
      solo_p.tracks[k].mute = (k != ti);
    }
    const uint64_t rev = driver.submit_project(solo_p, nullptr, uint64_t(ti + 10));
    CHECK(rev > 0);
    driver.engine().locate(0);
    driver.engine().play();

    std::vector<float> audio;
    driver.render_blocks(96, &audio);  // ~1.024s at 512/48k
    driver.engine().stop();
    driver.render_blocks(16, nullptr);

    const auto m = analyze_stereo(audio);
    const std::string tag = "track[" + std::to_string(ti) + ":" + solo_p.tracks[ti].name + "] " + format_dsp_report(m);
    CHECK_MSG(!m.has_nan_or_inf(), tag);
    CHECK_MSG(m.rms_total > 0.005f, tag);
    CHECK_MSG(m.peak_abs > 0.02f && m.peak_abs <= 1.2f, tag);
    CHECK_MSG(m.max_abs_dc < 0.08f, tag);
    const bool is_drums = (ti == 3);
    CHECK_MSG(m.max_sample_diff < (is_drums ? 0.75f : 0.40f), tag);
    CHECK_MSG(m.max_second_diff < (is_drums ? 0.90f : 0.50f), tag);
    CHECK_MSG(m.max_impulse_click < (is_drums ? 0.45f : 0.25f), tag);
    CHECK_MSG(m.max_local_spike_ratio < 20.0f, tag);
  }

  // 1B: Exercise multiple Plaits macro synth engines (VA, FM, Chord, WaveTerrain, String, Modal).
  const int synth_engines[] = {0, 8, 10, 12, 16, 20};
  for (int eng_idx : synth_engines) {
    Project sp;
    sp.tempo = 120.0f;
    Track t;
    t.name = "Plaits" + std::to_string(eng_idx);
    t.instrument = InstrumentType::Macro;
    t.voices = 2;
    t.macro.engine = eng_idx;
    t.tone.amp_mode = 1;
    t.tone.attack = 0.02f;
    t.tone.release = 0.15f;
    sp.tracks.push_back(t);
    Clip& c = sp.add_clip(0, sp.bar_ticks());
    c.notes.push_back(make_note(c.next_note_id++, 0, kTicksPerQuarter, 60, 100));
    c.notes.push_back(make_note(c.next_note_id++, kTicksPerQuarter, kTicksPerQuarter, 67, 100));
    sp.tracks[0].arrangement.push_back({0, c.id, 0, sp.bar_ticks()});

    CHECK(driver.submit_project(sp, nullptr, uint64_t(100 + eng_idx)) > 0);
    driver.engine().locate(0);
    driver.engine().play();
    std::vector<float> audio;
    driver.render_blocks(64, &audio);
    driver.engine().stop();
    driver.render_blocks(8, nullptr);

    const auto m = analyze_stereo(audio);
    CHECK_MSG(!m.has_nan_or_inf() && m.rms_total > 0.002f,
              "plaits[" + std::to_string(eng_idx) + "] " + format_dsp_report(m));
  }

  // 1C: Hot-switch a single playing track across all 6 modes consecutively (no crashes, no stale voices).
  {
    Project sw;
    sw.tempo = 128.0f;
    sw.loop = true;
    sw.loop_end = sw.bar_ticks();
    Track t;
    t.name = "Switcher";
    t.voices = 4;
    sw.tracks.push_back(t);
    Clip& c = sw.add_clip(0, sw.bar_ticks());
    for (int i = 0; i < 8; ++i) {
      c.notes.push_back(make_note(c.next_note_id++, i * (kTicksPerQuarter / 2),
                                  kTicksPerQuarter / 2, uint8_t(36 + (i % 4)), 100));
      c.notes.push_back(make_note(c.next_note_id++, i * (kTicksPerQuarter / 2),
                                  kTicksPerQuarter / 2, uint8_t(60 + (i % 4)), 96));
    }
    c.sort();
    sw.tracks[0].arrangement.push_back({0, c.id, 0, sw.bar_ticks()});

    driver.engine().locate(0);
    driver.engine().play();
    std::vector<float> switch_audio;

    auto apply_mode = [&](InstrumentType inst, SamplerMode sm, int macro_eng) {
      Track& tr = sw.tracks[0];
      tr.instrument = inst;
      tr.macro.engine = macro_eng;
      tr.sampler = SamplerSettings{};
      tr.sampler.mode = sm;
      tr.sampler.root = 60;
      if (sm == SamplerMode::Single) tr.sampler.sample = assets.single_wav;
      if (sm == SamplerMode::Slice) {
        tr.sampler.sample = assets.slice_wav;
        tr.sampler.slices = 8;
        tr.sampler.slice_transients = true;  // also exercises transient slicing!
      }
      if (sm == SamplerMode::Kit) {
        for (size_t k = 0; k < assets.kit_wavs.size(); ++k) tr.sampler.kit[k].sample = assets.kit_wavs[k];
      }
      if (sm == SamplerMode::Multi) tr.sampler.preset = assets.sfz_preset;
      if (sm == SamplerMode::Grain) tr.sampler.sample = assets.grain_wav;
      const uint64_t rev = driver.submit_project(sw, nullptr, 500);
      CHECK(rev > 0);
      driver.render_blocks(32, &switch_audio);
      CHECK(driver.engine().playing_revision() >= rev);
    };

    apply_mode(InstrumentType::Macro, SamplerMode::Single, 8);
    apply_mode(InstrumentType::Sampler, SamplerMode::Single, 8);
    apply_mode(InstrumentType::Sampler, SamplerMode::Slice, 8);
    apply_mode(InstrumentType::Sampler, SamplerMode::Kit, 8);
    apply_mode(InstrumentType::Sampler, SamplerMode::Multi, 8);
    apply_mode(InstrumentType::Sampler, SamplerMode::Grain, 8);
    apply_mode(InstrumentType::Macro, SamplerMode::Single, 12);

    const auto m = analyze_stereo(switch_audio);
    CHECK_MSG(!m.has_nan_or_inf() && m.rms_total > 0.01f && m.max_abs_dc < 0.03f &&
                  m.max_second_diff < 0.90f && m.max_impulse_click < 0.40f,
              "hot_switch " + format_dsp_report(m));

    // Stop and render tail until voices cleanly drop to 0 (including Modal resonator ring-out).
    driver.engine().stop();
    driver.render_blocks(300, nullptr);  // ~3.2s release tail
    CHECK_MSG(driver.engine().active_voices() == 0,
              "stale voices after stop: " + std::to_string(driver.engine().active_voices()));
  }
}

// ---------------------------------------------------------------------------
// 2. Block Sizes (128/256/512/1024) & Helper Thread (0..3) Determinism
// ---------------------------------------------------------------------------

void test_block_sizes_and_worker_thread_determinism() {
  std::printf("[TEST] 2. Block sizes (128/256/512/1024) & worker threads (0..3) determinism\n");

  const int total_frames = 48000;  // 1.0 s of 6-track mixed-engine audio
  auto render_config = [&](int bs, int wc) {
    HarnessConfig cfg;
    cfg.block_size = bs;
    cfg.worker_threads = wc;
    cfg.max_voices = 32;
    // CRITICAL: Engine::render_block skips parallel worker dispatch when observer_ != nullptr!
    cfg.enable_observer = false;
    OfflineEngineDriver driver(cfg);
    CHECK(driver.engine().workers() == wc);
    const auto assets = driver.mount_mixed_engine_assets();
    const Project p = make_mixed_engines_project(assets, 124.0f, 4, 4, 62, SwingGrid::Sixteenths);
    CHECK(driver.submit_project(p) > 0);
    driver.engine().locate(0);
    driver.engine().play();
    std::vector<float> audio;
    int peak_voices = 0;
    driver.render_frames(total_frames, audio, nullptr, [&](int, float*, int) {
      peak_voices = std::max(peak_voices, driver.engine().active_voices());
    });
    // Guarantee n_jobs_ >= parallel_min (2 on macOS) so render_jobs() genuinely dispatches to workers!
    CHECK_MSG(peak_voices >= 4, "expected >=4 active voices to trigger parallel worker dispatch, got " +
                                    std::to_string(peak_voices));
    return audio;
  };

  // Baseline: block=512, workers=0
  const std::vector<float> ref_512 = render_config(512, 0);
  const auto ref_m = analyze_stereo(ref_512);
  CHECK_MSG(!ref_m.has_nan_or_inf() && ref_m.rms_total > 0.02f &&
                ref_m.max_second_diff < 0.95f && ref_m.max_impulse_click < 0.45f &&
                ref_m.max_local_spike_ratio < 20.0f,
            format_dsp_report(ref_m));

  // Test all standard block sizes (128, 256, 512, 1024) x worker counts (0, 1, 2, 3):
  //   - For any fixed block size, workers=1/2/3 MUST be bit-exact identical to workers=0!
  //   - Across non-subblock-aligned block sizes (mod 12 != 0), output stays tightly consistent.
  const int block_sizes[] = {128, 256, 512, 1024};
  for (int bs : block_sizes) {
    const std::vector<float> base_bs = (bs == 512) ? ref_512 : render_config(bs, 0);
    const auto base_m = analyze_stereo(base_bs);
    const float cross_bs_diff = max_buffer_diff(ref_512, base_bs);
    const std::string bs_tag = "bs=" + std::to_string(bs) + " crossDiff=" + std::to_string(cross_bs_diff) +
                               " " + format_dsp_report(base_m);
    CHECK_MSG(!base_m.has_nan_or_inf() && base_m.frames == size_t(total_frames), bs_tag);
    CHECK_MSG(base_m.max_second_diff < 0.95f && base_m.max_impulse_click < 0.45f &&
                  base_m.max_local_spike_ratio < 20.0f, bs_tag);
    CHECK_MSG(cross_bs_diff < 0.02f && std::fabs(base_m.rms_total - ref_m.rms_total) < 0.002f, bs_tag);

    for (int wc = 1; wc <= 3; ++wc) {
      const std::vector<float> audio = render_config(bs, wc);
      const float worker_diff = max_buffer_diff(base_bs, audio);
      CHECK_MSG(worker_diff == 0.0f,
                "worker determinism mismatch bs=" + std::to_string(bs) + " workers=" + std::to_string(wc) +
                    " maxDiff=" + std::to_string(worker_diff));
    }
  }

  // Sub-block-aligned block sizes (multiples of kSubBlock=12: 192, 768) are sample-exact across block sizes!
  const std::vector<float> aligned_192 = render_config(192, 0);
  const std::vector<float> aligned_768 = render_config(768, 3);
  CHECK_MSG(max_buffer_diff(aligned_192, aligned_768) < 1e-5f,
            "subblock-aligned block sizes diverged: maxDiff=" +
                std::to_string(max_buffer_diff(aligned_192, aligned_768)));
}

// ---------------------------------------------------------------------------
// 3. Swing Edge Values (Off, 50%, 66%, 75%, 1/16 & 1/8, per-track override)
// ---------------------------------------------------------------------------

void test_swing_edge_values_and_per_track_override() {
  std::printf("[TEST] 3. Swing edge values (Off/50/66/75, 1/16 & 1/8, per-track override)\n");

  const int swing_values[] = {kSwingStraight, 58, 66, kSwingMax};
  const SwingGrid grids[] = {SwingGrid::Sixteenths, SwingGrid::Eighths};

  for (SwingGrid grid : grids) {
    for (int sw : swing_values) {
      Project p;
      p.name = "SwingTest";
      p.tempo = 120.0f;  // 2 beats/sec -> 1920 ticks/sec -> 25 samples/tick exact!
      p.set_time_signature(4, 4);
      p.swing = sw;
      p.swing_grid = grid;
      p.loop = false;

      // Track 0 follows song swing (kSwingSong == -1).
      Track t0;
      t0.name = "SongSwing";
      t0.instrument = InstrumentType::Macro;
      t0.swing = kSwingSong;
      p.tracks.push_back(t0);

      // Track 1 overrides swing explicitly: straight if song swung, 75% if song straight.
      Track t1;
      t1.name = "OverrideSwing";
      t1.instrument = InstrumentType::Macro;
      t1.swing = (sw == kSwingStraight) ? kSwingMax : kSwingStraight;
      p.tracks.push_back(t1);

      const Tick unit = swing_unit(grid);
      for (int ti = 0; ti < 2; ++ti) {
        Clip& c = p.add_clip(ti, p.bar_ticks());
        // Place 4 consecutive steps (0, 1*unit, 2*unit, 3*unit): steps 1 and 3 are off-beats!
        for (int s = 0; s < 4; ++s) {
          c.notes.push_back(make_note(c.next_note_id++, s * unit, unit / 2, uint8_t(60 + s), 100));
        }
        p.tracks[size_t(ti)].arrangement.push_back({0, c.id, 0, p.bar_ticks()});
      }

      // ProjectFile serialization round-trip check!
      const auto bytes = save_project(p);
      CHECK(!bytes.empty());
      Project loaded;
      std::string err;
      CHECK_MSG(load_project(bytes.data(), bytes.size(), loaded, err), err);
      CHECK(loaded == p);
      CHECK(loaded.swing == sw);
      CHECK(loaded.swing_grid == grid);
      CHECK(loaded.tracks[0].swing == kSwingSong);
      CHECK(loaded.tracks[1].swing == t1.swing);

      // Render loaded project through real Engine and verify exact swung sample timestamps!
      HarnessConfig cfg;
      cfg.block_size = 256;
      OfflineEngineDriver driver(cfg);
      CHECK(driver.submit_project(loaded) > 0);
      driver.engine().locate(0);
      driver.engine().play();

      std::vector<float> audio;
      driver.render_frames(expected_frames_for_ticks(loaded.tempo, loaded.bar_ticks()), audio);
      const auto m = analyze_stereo(audio);
      CHECK_MSG(!m.has_nan_or_inf() && m.rms_total > 0.005f &&
                    m.max_second_diff < 0.60f && m.max_impulse_click < 0.35f,
                format_dsp_report(m));

      // Verify exact timestamps via EventRecorder (at 120 BPM, 1 tick = 25 samples exact).
      constexpr double kSamplesPerTick = 48000.0 * 60.0 / (120.0 * kTicksPerQuarter);  // 25.0
      for (int ti = 0; ti < 2; ++ti) {
        const int eff_swing = (loaded.tracks[size_t(ti)].swing == kSwingSong)
                                  ? loaded.swing
                                  : loaded.tracks[size_t(ti)].swing;
        const auto notes = driver.events().notes_for_track(ti);
        CHECK_MSG(notes.size() == 4,
                  "grid=" + std::to_string(int(grid)) + " sw=" + std::to_string(sw) +
                      " ti=" + std::to_string(ti) + " got=" + std::to_string(notes.size()));
        for (size_t s = 0; s < std::min<size_t>(4, notes.size()); ++s) {
          const double expected_tick = swing_tick(double(s) * double(unit), eff_swing, unit, loaded.bar_ticks());
          const uint64_t expected_sample = uint64_t(std::llround(expected_tick * kSamplesPerTick));
          const int64_t delta = int64_t(notes[s].sample) - int64_t(expected_sample);
          // Scheduler resolves on kSubBlock (12-sample) grid.
          CHECK_MSG(std::llabs(delta) <= Engine::kSubBlock,
                    "swing timing mismatch: grid=" + std::to_string(int(grid)) +
                        " effSw=" + std::to_string(eff_swing) + " step=" + std::to_string(s) +
                        " got=" + std::to_string(notes[s].sample) +
                        " exp=" + std::to_string(expected_sample));
        }
      }
    }
  }
}

// ---------------------------------------------------------------------------
// 4. Non-4/4 Time Signatures Round-Trip & Render (3/4, 5/4, 7/8, 10/8, 15/16)
// ---------------------------------------------------------------------------

void test_non_4_4_time_signatures_roundtrip_and_render() {
  std::printf("[TEST] 4. Non-4/4 time signatures (3/4, 5/4, 7/8, 10/8, 15/16) round-trip & render\n");

  struct MeterCase {
    int num;
    int den;
    Tick expected_bar_ticks;
    int swing;
    SwingGrid grid;
  };
  const MeterCase cases[] = {
      {3, 4, 3 * 960, 66, SwingGrid::Sixteenths},
      {5, 4, 5 * 960, 68, SwingGrid::Sixteenths},
      {7, 8, 7 * 480, 72, SwingGrid::Eighths},     // odd number of 8ths: last step stays straight!
      {10, 8, 10 * 480, 66, SwingGrid::Eighths},
      {15, 16, 15 * 240, 75, SwingGrid::Sixteenths},  // odd number of 16ths: last step stays straight!
  };

  for (const auto& mc : cases) {
    HarnessConfig cfg;
    cfg.block_size = 512;
    cfg.max_voices = 32;
    OfflineEngineDriver driver(cfg);
    const auto assets = driver.mount_mixed_engine_assets();

    Project p = make_mixed_engines_project(assets, 120.0f, mc.num, mc.den, mc.swing, mc.grid);
    CHECK(p.time_sig_num == mc.num && p.time_sig_den == mc.den);
    CHECK(p.bar_ticks() == mc.expected_bar_ticks);

    SessionGrid grid;
    grid.install(p);
    grid.refresh(p, 8);
    const SessionFileLayout layout = grid.file_layout(p);

    // Save -> Load round-trip
    const auto bytes = save_project(p, &layout);
    CHECK(!bytes.empty());
    Project loaded;
    SessionFileLayout loaded_layout;
    std::string err;
    CHECK_MSG(load_project(bytes.data(), bytes.size(), loaded, err, &loaded_layout), err);
    CHECK(loaded == p);
    CHECK(loaded.time_sig_num == mc.num && loaded.time_sig_den == mc.den);
    CHECK(loaded.bar_ticks() == mc.expected_bar_ticks);
    CHECK(loaded.swing == mc.swing && loaded.swing_grid == mc.grid);

    // Render 2 full bars and check bar-2 downbeat sample alignment + DSP quality.
    const uint64_t rev = driver.submit_project(loaded);
    CHECK(rev > 0);
    driver.engine().locate(0);
    driver.engine().play();

    const int two_bars_frames = expected_frames_for_ticks(loaded.tempo, loaded.bar_ticks() * 2);
    const int one_bar_frames = expected_frames_for_ticks(loaded.tempo, loaded.bar_ticks());
    std::vector<float> audio;
    driver.render_frames(two_bars_frames, audio);

    const std::vector<size_t> seams = {size_t(one_bar_frames)};
    const auto m = analyze_stereo(audio, Engine::kSampleRate, seams);
    const std::string tag = std::to_string(mc.num) + "/" + std::to_string(mc.den) + " " + format_dsp_report(m);
    CHECK_MSG(!m.has_nan_or_inf(), tag);
    CHECK_MSG(m.frames == size_t(two_bars_frames), tag);
    CHECK_MSG(m.rms_total > 0.02f, tag);
    CHECK_MSG(m.max_abs_dc < 0.08f, tag);
    CHECK_MSG(m.max_second_diff < 0.95f && m.max_impulse_click < 0.45f && m.max_local_spike_ratio < 20.0f, tag);

    // Track 0 has a downbeat note at local tick 0 -> must trigger at sample 0 and sample one_bar_frames!
    CHECK_MSG(driver.events().has_note(0, 60, 0, Engine::kSubBlock), tag + " missing bar-1 downbeat");
    CHECK_MSG(driver.events().has_note(0, 60, uint64_t(one_bar_frames - Engine::kSubBlock),
                                       uint64_t(one_bar_frames + Engine::kSubBlock)),
              tag + " missing bar-2 downbeat at " + std::to_string(one_bar_frames));
  }
}

// ---------------------------------------------------------------------------
// 5. Deterministic Offline Bounce Assertions (Slicer & Sampler via real AppBounce)
// ---------------------------------------------------------------------------

Project make_bounce_source_project(float tempo, int num, int den, int bars) {
  Project p;
  p.name = "BounceSource";
  p.tempo = tempo;
  p.set_time_signature(num, den);
  const Tick bar = p.bar_ticks();
  const Tick clip_len = bar * bars;
  p.loop = true;
  p.loop_start = 0;
  p.loop_end = clip_len;

  // Track 0: rich Plaits synth source to bounce
  Track src;
  src.name = "LeadSrc";
  src.instrument = InstrumentType::Macro;
  src.voices = 4;
  src.macro.engine = 8;  // VA
  src.macro.harmonics = 0.4f;
  src.macro.timbre = 0.45f;
  src.macro.morph = 0.25f;
  src.tone.filter = FilterType::LowPass;
  src.tone.cutoff = 0.72f;
  src.tone.amp_mode = 1;
  src.tone.attack = 0.04f;
  src.tone.sustain = 0.8f;
  src.tone.release = 0.15f;
  src.level = 0.8f;
  p.tracks.push_back(src);

  // Tracks 1..3: empty audible landing tracks for consecutive bounces
  for (int i = 1; i <= 3; ++i) {
    Track empty;
    empty.name = "Target" + std::to_string(i);
    empty.instrument = InstrumentType::Macro;
    empty.level = 0.8f;
    p.tracks.push_back(empty);
  }

  Clip& clip = p.add_clip(0, clip_len);
  const Tick beat = p.beat_ticks();
  const uint8_t melody[8] = {60, 62, 64, 67, 69, 67, 64, 62};
  int idx = 0;
  for (Tick pos = 0; pos < clip_len; pos += beat) {
    const Tick len = std::min(beat * 3 / 4, clip_len - pos);
    clip.notes.push_back(make_note(clip.next_note_id++, pos, len, melody[idx % 8], 100));
    ++idx;
  }
  clip.sort();
  p.tracks[0].arrangement.push_back({0, clip.id, 0, clip_len});
  return p;
}

void test_bounce_to_slicer_and_sampler_real_app() {
  std::printf("[TEST] 5. Deterministic offline bounce (Slicer & Sampler) via real AppBounce\n");

  struct BounceCase {
    const char* label;
    float tempo;
    int num;
    int den;
    int bars;
    bool to_sampler;
  };
  const BounceCase cases[] = {
      {"4/4_120_1bar_Slicer", 120.0f, 4, 4, 1, false},
      {"4/4_120_2bar_Sampler", 120.0f, 4, 4, 2, true},
      {"5/4_135_1bar_Slicer", 135.0f, 5, 4, 1, false},
      {"7/8_142.5_2bar_Sampler", 142.5f, 7, 8, 2, true},
      {"3/4_90_1bar_Slicer", 90.0f, 3, 4, 1, false},
  };

  for (const auto& bc : cases) {
    HarnessConfig cfg;
    cfg.block_size = 512;
    cfg.max_voices = 16;
    HeadlessAppSession session(cfg, true, true);
    CHECK(session.platform().portable_root_fd() >= 0);

    Project init = make_bounce_source_project(bc.tempo, bc.num, bc.den, bc.bars);
    const ClipId src_clip_id = init.clips[0].id;
    const Tick expected_ticks = init.clips[0].length;
    const int expected_frames = App::bounce_frames(init, expected_ticks);
    CHECK(expected_frames > 0);
    CHECK(expected_frames == expected_frames_for_ticks(bc.tempo, expected_ticks));

    session.platform().files[App::kAutosaveName] = save_project(init);
    CHECK(session.start());
    CHECK(!session.engine().playing());

    // Trigger REAL App::bounce_clip!
    const bool bounced = session.app().bounce_clip(0, src_clip_id, bc.to_sampler);
    CHECK_MSG(bounced, std::string(bc.label) + " msg=" + session.app().message_text());
    if (!bounced) continue;

    // Verify source muted & target track populated as Slicer or Sampler.
    CHECK(session.project().tracks[0].mute == true);
    const Track& dst = session.project().tracks[1];
    CHECK(dst.instrument == InstrumentType::Sampler);
    CHECK(dst.sampler.mode == (bc.to_sampler ? SamplerMode::Single : SamplerMode::Slice));
    CHECK(dst.sampler.root == 60);
    if (!bc.to_sampler) CHECK(dst.sampler.slices == 8);
    CHECK(!dst.sampler.sample.empty());

    // Load the published SampleData and verify exact frame count & DSP cleanliness!
    std::string load_err;
    auto sample = session.app().load_sample(dst.sampler.sample, &load_err);
    CHECK_MSG(sample != nullptr, std::string(bc.label) + " load_err=" + load_err);
    if (!sample) continue;

    CHECK_MSG(sample->frames == expected_frames,
              std::string(bc.label) + " frames=" + std::to_string(sample->frames) +
                  " exp=" + std::to_string(expected_frames));
    CHECK(sample->channels == 2);

    std::vector<size_t> slice_seams;
    for (int k = 1; k < 8; ++k) {
      slice_seams.push_back(size_t(sample->frames) * size_t(k) / 8);
    }
    const auto sm = analyze_sample_data(*sample, slice_seams);
    const std::string tag = std::string(bc.label) + " bounced_wav " + format_dsp_report(sm);
    CHECK_MSG(!sm.has_nan_or_inf(), tag);
    CHECK_MSG(sm.rms_total > 0.01f, tag);
    CHECK_MSG(sm.peak_abs > 0.05f && sm.peak_abs <= 1.001f, tag);
    CHECK_MSG(sm.max_abs_dc < 0.02f, tag);
    CHECK_MSG(sm.max_sample_diff < 0.35f, tag);
    CHECK_MSG(sm.max_second_diff < 0.40f, tag);
    CHECK_MSG(sm.max_impulse_click < 0.25f, tag);
    CHECK_MSG(sm.max_local_spike_ratio < 15.0f, tag);

    // Re-playback test: sequence all 8 slices (or pitched sampler notes) on the bounced target track
    // and check slice/resample boundary continuity in rendered audio!
    {
      Project play_p = session.project();
      play_p.tracks[1].voices = 1;  // mono retrigger exercises 5ms cut crossfade across slice seams
      const Tick step = play_p.bar_ticks() / 8;
      Clip& play_clip = play_p.add_clip(1, play_p.bar_ticks());
      for (int s = 0; s < 8; ++s) {
        const uint8_t pitch = bc.to_sampler ? uint8_t(60 + (s % 4) * 2) : uint8_t(60 + s);
        play_clip.notes.push_back(make_note(play_clip.next_note_id++, s * step, step, pitch, 100));
      }
      play_p.tracks[1].arrangement.push_back({0, play_clip.id, 0, play_p.bar_ticks()});

      OfflineEngineDriver re_driver(cfg);
      re_driver.register_sample(dst.sampler.sample, sample);
      CHECK(re_driver.submit_project(play_p) > 0);
      re_driver.engine().locate(0);
      re_driver.engine().play();

      const int re_frames = expected_frames_for_ticks(play_p.tempo, play_p.bar_ticks());
      std::vector<float> re_audio;
      re_driver.render_frames(re_frames, re_audio);

      std::vector<size_t> re_seams;
      for (int k = 1; k < 8; ++k) {
        re_seams.push_back(size_t(expected_frames_for_ticks(play_p.tempo, step * k)));
      }
      const auto rm = analyze_stereo(re_audio, Engine::kSampleRate, re_seams);
      const std::string rtag = std::string(bc.label) + " re_play " + format_dsp_report(rm);
      CHECK_MSG(!rm.has_nan_or_inf(), rtag);
      CHECK_MSG(rm.rms_total > 0.01f, rtag);
      CHECK_MSG(rm.max_abs_dc < 0.02f, rtag);
      // With 5ms cut fade-out, slice transitions and full playback must be click/pop-free.
      CHECK_MSG(rm.max_sample_diff < 0.35f, rtag);
      CHECK_MSG(rm.max_second_diff < 0.35f, rtag);
      CHECK_MSG(rm.max_impulse_click < 0.25f, rtag);
      CHECK_MSG(rm.max_seam_diff < 0.45f, rtag);
      CHECK_MSG(rm.max_seam_spike_ratio < 18.0f, rtag);
      CHECK_MSG(rm.max_seam_energy_jump_db < 24.0f, rtag);
    }

    // Determinism check: save post-bounce project, then undo in ONE step and re-bounce -> bit-identical PCM!
    const auto post_bounce_bytes = save_project(session.project());
    const std::vector<int16_t> first_pcm = sample->pcm;
    CHECK(session.history().undo());
    CHECK(session.project().tracks[0].mute == false);
    CHECK(session.project().tracks[1].instrument == InstrumentType::Macro);

    CHECK(session.app().bounce_clip(0, src_clip_id, bc.to_sampler));
    auto sample2 = session.app().load_sample(session.project().tracks[1].sampler.sample);
    CHECK(sample2 != nullptr);
    if (sample2) {
      CHECK_MSG(sample2->pcm == first_pcm, std::string(bc.label) + " non-deterministic bounce PCM!");
    }

    // Reload persistence check: reload saved post-bounce project in a second App sharing disk root.
    {
      Project reloaded;
      std::string err;
      CHECK_MSG(load_project(post_bounce_bytes.data(), post_bounce_bytes.size(), reloaded, err), err);
      std::vector<uint8_t> wav_from_disk;
      CHECK_MSG(session.platform().read_file(reloaded.tracks[1].sampler.sample.c_str(), wav_from_disk),
                std::string(bc.label) + " disk read failed for " + reloaded.tracks[1].sampler.sample);
      CHECK(wav_from_disk.size() > 44);
    }

    session.stop();
  }
}

// ---------------------------------------------------------------------------
// 6. Protected Customization Contract A: Performance Macro & Performance Axes
// ---------------------------------------------------------------------------

void test_performance_macro_contracts() {
  std::printf("[TEST] 6. Protected customization: Performance Macro & Axes contracts\n");

  // 6A: Full AppPerformanceMacro + PerformanceMacroDsp lifecycle via real App UI/input
  {
    HarnessConfig cfg;
    cfg.block_size = 512;
    HeadlessAppSession session(cfg, true, true);
    const auto assets = session.mount_mixed_engine_assets();
    Project init = make_mixed_engines_project(assets, 120.0f, 4, 4);
    session.platform().files[App::kAutosaveName] = save_project(init);
    CHECK(session.start());

    const auto baseline_bytes = save_project(session.project());
    CHECK(!baseline_bytes.empty());

    // Start Arrangement playback and capture dry baseline audio
    session.app().show(App::View::Arrangement);
    session.step_frame(0);
    session.app().start_or_stop();
    CHECK(session.engine().playing() || session.engine().play_start_pending());
    session.step_frame(0, 16, nullptr, 4);
    CHECK(session.engine().playing());
    CHECK(!session.engine().performance_macro_busy());

    std::vector<float> dry_audio;
    session.render_audio_blocks(48, &dry_audio);
    const auto dry_m = analyze_stereo(dry_audio);
    CHECK_MSG(!dry_m.has_nan_or_inf() && dry_m.rms_total > 0.02f &&
                  dry_m.max_second_diff < 0.95f && dry_m.max_local_spike_ratio < 20.0f,
              format_dsp_report(dry_m));

    // Enter Performance Macro overlay via real R2+Y chord
    CHECK(session.tap(kR2 | kY));
    CHECK(session.app().performance_macro_open());

    // Exercise Bank 1 FX: Y = HighPass, A = LowPass, X = Stutter, B = TapeStop
    auto run_fx_hold = [&](uint32_t btn, const char* name, std::vector<float>& out) {
      out.clear();
      // Hold for 16 frames (~0.25s UI, 32 audio blocks ~0.34s)
      for (int i = 0; i < 16; ++i) session.step_frame(btn, 16, &out, 2);
      CHECK_MSG(session.engine().performance_macro_busy(), std::string("busy expected for ") + name);
      // Release and let ramp settle
      for (int i = 0; i < 12; ++i) session.step_frame(0, 16, &out, 2);
      const auto m = analyze_stereo(out);
      CHECK_MSG(!m.has_nan_or_inf() && m.max_abs_dc < 0.08f &&
                    m.max_second_diff < 0.95f && m.max_local_spike_ratio < 20.0f,
                std::string("fx ") + name + " " + format_dsp_report(m));
    };

    std::vector<float> hp_audio, lp_audio, stutter_audio, tape_audio, half_audio, wash_audio;
    run_fx_hold(kY, "HighPass", hp_audio);
    run_fx_hold(kA, "LowPass", lp_audio);
    run_fx_hold(kX, "Stutter", stutter_audio);
    run_fx_hold(kB, "TapeStop", tape_audio);

    // HighPass should be brighter than LowPass!
    const float hp_bright = spectral_brightness(hp_audio);
    const float lp_bright = spectral_brightness(lp_audio);
    CHECK_MSG(hp_bright > lp_bright * 1.15f,
              "HP brightness=" + std::to_string(hp_bright) + " LP brightness=" + std::to_string(lp_bright));

    // Flip FX bank with R1 tap -> Bank 2: Y = HalfTime, A = Wash
    CHECK(session.tap(kR));
    run_fx_hold(kY, "HalfTime", half_audio);
    run_fx_hold(kA, "Wash", wash_audio);

    // Toggle temporary Group A mute (Down) and Group B mute (Left) and hold Track Solo (Up)
    CHECK(session.tap(kDown));
    CHECK(session.engine().performance_macro_busy());
    CHECK(session.tap(kLeft));
    std::vector<float> muted_audio;
    for (int i = 0; i < 8; ++i) session.step_frame(0, 16, &muted_audio, 2);
    // Both groups A & B muted -> all 6 tracks are in groups 1 & 2, so output must drop near silence!
    const auto muted_m = analyze_stereo(muted_audio);
    CHECK_MSG(!muted_m.has_nan_or_inf() && muted_m.rms_total < dry_m.rms_total * 0.25f,
              "temp group mute failed: " + format_dsp_report(muted_m));

    // Exit Performance Macro overlay via R2+Y -> MUST cleanly reset without mutating permanent mixer!
    CHECK(session.tap(kR2 | kY));
    CHECK(!session.app().performance_macro_open());
    for (int i = 0; i < 8; ++i) session.step_frame(0, 16, nullptr, 2);
    CHECK(!session.engine().performance_macro_busy());

    // Permanent Project / mixer state must be byte-for-byte identical to baseline!
    const auto after_bytes = save_project(session.project());
    CHECK_MSG(after_bytes == baseline_bytes, "Performance Macro mutated permanent project/mixer state!");

    // 6B: Record Performance FX actions into Arrangement & verify clean Undo
    CHECK(session.tap(kR2 | kY));
    CHECK(session.app().performance_macro_open());
    CHECK(session.app().set_perform_action_recording(true));
    for (int i = 0; i < 10; ++i) session.step_frame(kY, 16, nullptr, 2);
    for (int i = 0; i < 6; ++i) session.step_frame(kA, 16, nullptr, 2);
    CHECK(session.app().set_perform_action_recording(false));
    CHECK(!session.project().actions.empty());
    CHECK(valid_actions(session.project().actions));

    // Exit macro overlay and undo -> actions return empty and project matches baseline!
    CHECK(session.tap(kR2 | kY));
    CHECK(session.history().undo());
    CHECK(session.project().actions.empty());
    CHECK(save_project(session.project()) == baseline_bytes);

    session.stop();
  }

  // 6C: PerformanceMapping stability, bounds clamping & monotonic parameter sweep via EnginePerformance
  {
    // Mapping swap & undo stability
    Project p;
    p.tempo = 120.0f;
    Track t;
    t.name = "SweepSynth";
    t.instrument = InstrumentType::Macro;
    t.voices = 2;
    t.macro.engine = 8;  // VA
    t.macro.harmonics = 0.5f;
    t.macro.timbre = 0.5f;
    t.macro.morph = 0.5f;
    t.tone.filter = FilterType::LowPass;
    t.tone.cutoff = 0.5f;  // midpoint so -1..+1 macro sweep moves cutoff across [0..1]
    t.tone.amp_mode = 1;
    t.tone.attack = 0.01f;
    t.tone.sustain = 1.0f;
    t.tone.release = 0.2f;
    t.level = 0.75f;
    // Route Macro1 -> Filter Cutoff via Mod Matrix
    t.matrix.routes[0].source = MMacro1;
    t.matrix.routes[0].dest = kParamCutoff;
    t.matrix.routes[0].depth = 0.85f;
    p.tracks.push_back(t);

    Clip& c = p.add_clip(0, p.bar_ticks() * 4);
    c.notes.push_back(make_note(c.next_note_id++, 0, p.bar_ticks() * 4, 48, 100));  // sustained saw-like C3
    p.tracks[0].arrangement.push_back({0, c.id, 0, p.bar_ticks() * 4});

    SessionGrid grid;
    grid.install(p);
    grid.refresh(p, 8);
    EditHistory hist(p, &grid);

    // PerformanceMapping swap invariants + undo/redo
    const PerformanceMapping orig_map = p.performance_axes;
    CHECK(hist.set_performance_axis(0, PerformanceTarget::PitchBend));  // swaps with axis 3!
    CHECK(p.performance_axes.target(0) == PerformanceTarget::PitchBend);
    CHECK(p.performance_axes.target(3) == PerformanceTarget::Macro1);
    CHECK(hist.undo());
    CHECK(p.performance_axes == orig_map);
    CHECK(hist.redo());
    CHECK(p.performance_axes.target(0) == PerformanceTarget::PitchBend);
    CHECK(hist.undo());

    // Bounds & NaN/Inf clamping contract
    CHECK(performance_value(-5.0f) == -1.0f);
    CHECK(performance_value(+5.0f) == +1.0f);
    CHECK(performance_value(std::numeric_limits<float>::quiet_NaN()) == 0.0f);
    CHECK(performance_value(std::numeric_limits<float>::infinity()) == 0.0f);

    // Continuous monotonic sweep of Macro1 from -1.0 -> -0.5 -> 0.0 -> +0.5 -> +1.0
    HarnessConfig cfg;
    cfg.block_size = 512;
    OfflineEngineDriver driver(cfg);
    CHECK(driver.submit_project(p, &grid, 77) > 0);
    driver.engine().locate(0);
    driver.engine().play();

    // Let note attack settle
    driver.render_blocks(16, nullptr);

    const float sweep_vals[5] = {-1.0f, -0.5f, 0.0f, 0.5f, 1.0f};
    float brightness[5] = {};
    const SessionSlotKey target_key{grid.epoch, 0, p.tracks[0].session_id};

    for (int i = 0; i < 5; ++i) {
      std::array<float, kPerformanceDestinationCount> vals{};
      vals[2] = sweep_vals[i];  // index 2 = Macro1 in EnginePerformance semantic order
      driver.engine().set_performance_axes(target_key, vals);
      driver.render_blocks(8, nullptr);  // settle filter state
      std::vector<float> seg;
      driver.render_blocks(24, &seg);
      const auto m = analyze_stereo(seg);
      CHECK_MSG(!m.has_nan_or_inf() && m.rms_total > 0.001f &&
                    m.max_second_diff < 0.35f && m.max_impulse_click < 0.25f,
                format_dsp_report(m));
      brightness[i] = spectral_brightness(seg);
    }

    // Monotonicity check: as Macro1 sweeps cutoff from -1 to +1, spectral brightness must increase!
    for (int i = 1; i < 5; ++i) {
      CHECK_MSG(brightness[i] >= brightness[i - 1] * 0.99f,
                "non-monotonic macro sweep at step " + std::to_string(i) + ": " +
                    std::to_string(brightness[i - 1]) + " -> " + std::to_string(brightness[i]));
    }
    CHECK_MSG(brightness[4] > brightness[0] * 1.4f,
              "macro sweep range too narrow: low=" + std::to_string(brightness[0]) +
                  " high=" + std::to_string(brightness[4]));

    // Reset back to neutral (all zeros) and verify clean return to baseline without mutating Track!
    driver.engine().set_performance_axes({}, {});
    driver.render_blocks(8, nullptr);
    std::vector<float> post_reset;
    driver.render_blocks(24, &post_reset);
    const float reset_bright = spectral_brightness(post_reset);
    CHECK_MSG(std::fabs(reset_bright - brightness[2]) < 0.05f,
              "reset brightness=" + std::to_string(reset_bright) + " mid=" + std::to_string(brightness[2]));
    CHECK(p.tracks[0].tone.cutoff == 0.5f);
    CHECK(p.tracks[0].matrix.macro[0] == 0.0f);
  }
}

// ---------------------------------------------------------------------------
// 7. Protected Customization Contract B: 8x3 Fill Scenes (5/4 & 7/8 + 66-75% Swing)
// ---------------------------------------------------------------------------

void test_fill_scenes_8x3_non44_and_high_swing() {
  std::printf("[TEST] 7. Protected customization: 8x3 Fill Scenes under 5/4 & 7/8 + high swing\n");

  struct FillCase {
    const char* name;
    int num;
    int den;
    int swing;
    SwingGrid grid;
    uint8_t fill_bars;
    int fill_row;
    bool early_release;
  };
  const FillCase cases[] = {
      {"5/4_swing66_16th_1bar_full", 5, 4, 66, SwingGrid::Sixteenths, 1, 0, false},
      {"7/8_swing75_8th_2bar_full", 7, 8, 75, SwingGrid::Eighths, 2, 1, false},
      {"7/8_swing70_16th_2bar_early", 7, 8, 70, SwingGrid::Sixteenths, 2, 2, true},
      {"5/4_swing75_16th_1bar_early", 5, 4, 75, SwingGrid::Sixteenths, 1, 0, true},
  };

  for (const auto& fc : cases) {
    HarnessConfig cfg;
    cfg.block_size = 256;
    cfg.max_voices = 32;
    OfflineEngineDriver driver(cfg);
    driver.load_factory_samples("samples/factory/");

    Project p;
    p.name = fc.name;
    p.tempo = 120.0f;  // 1 tick = 25 samples exact
    p.set_time_signature(fc.num, fc.den);
    p.swing = fc.swing;
    p.swing_grid = fc.grid;

    const Tick beat = p.beat_ticks();
    const Tick bar = p.bar_ticks();
    const Tick unit = swing_unit(fc.grid);
    p.loop = true;
    p.loop_start = 0;
    p.loop_end = bar;

    // Track 0: Macro Synth (participates in Fill)
    Track t0;
    t0.name = "FillSynth";
    t0.instrument = InstrumentType::Macro;
    t0.voices = 4;
    t0.macro.engine = 8;
    t0.level = 0.7f;
    p.tracks.push_back(t0);

    // Track 1: Drum Kit (participates in Fill)
    Track t1;
    t1.name = "FillDrums";
    t1.instrument = InstrumentType::Sampler;
    t1.voices = 4;
    t1.sampler.mode = SamplerMode::Kit;
    t1.sampler.kit[0].sample = "samples/factory/36 Kick.wav";
    t1.sampler.kit[1].sample = "samples/factory/38 Snare.wav";
    t1.level = 0.75f;
    p.tracks.push_back(t1);

    // Track 2: Background Synth (NOT in Fill -> must continue undisturbed!)
    Track t2;
    t2.name = "SteadyBg";
    t2.instrument = InstrumentType::Macro;
    t2.voices = 2;
    t2.macro.engine = 8;
    t2.level = 0.6f;
    p.tracks.push_back(t2);

    SessionGrid sgrid;
    sgrid.install(p);
    sgrid.refresh(p, 8);
    CHECK(sgrid.set_fill_bars(fc.fill_row, fc.fill_bars));

    // Base Session Scene 0 clips on all 3 tracks (pitches 40..49 on tr0, 36 on tr1, 55 on tr2)
    auto add_session_clip = [&](int tr, std::initializer_list<Note> notes) -> ClipId {
      Clip& c = p.add_clip(tr, bar);
      c.session_only = true;
      for (Note n : notes) {
        n.id = c.next_note_id++;
        c.notes.push_back(n);
      }
      c.sort();
      return c.id;
    };

    const ClipId base0 = add_session_clip(0, {
        make_note(0, 0, beat / 2, 40, 100),
        make_note(0, beat, beat / 2, 41, 100),
        make_note(0, 2 * beat, beat / 2, 42, 100),
        make_note(0, 3 * beat, beat / 2, 43, 100),
    });
    const ClipId base1 = add_session_clip(1, {
        make_note(0, 0, beat / 2, 36, 100),
        make_note(0, 2 * beat, beat / 2, 36, 100),
    });
    const ClipId base2 = add_session_clip(2, {
        make_note(0, 0, beat / 2, 55, 100),
        make_note(0, 2 * beat, beat / 2, 56, 100),
        make_note(0, 3 * beat, beat / 2, 57, 100),
    });
    CHECK(sgrid.bind(p, 0, 0, base0));
    CHECK(sgrid.bind(p, 0, 1, base1));
    CHECK(sgrid.bind(p, 0, 2, base2));

    // Fill clips on columns 0 and 1 for row `fc.fill_row` (column 2 intentionally empty!)
    const Tick fill_len = sgrid.fill_length(p, fc.fill_row);
    CHECK(fill_len == bar * fc.fill_bars);

    // Put an early note at tick 0 (must NOT fire on mid-bar punch-in),
    // a swung off-beat note at 2*beat + unit, and a note at 3*beat.
    Clip& fill0 = p.add_clip(0, fill_len);
    const ClipId fill0_id = fill0.id;
    fill0.session_only = true;
    fill0.notes.push_back(make_note(fill0.next_note_id++, 0, beat / 4, 80, 100));
    const Tick swung_note_tick = 2 * beat + unit;
    fill0.notes.push_back(make_note(fill0.next_note_id++, swung_note_tick, beat / 2, 81, 100));
    fill0.notes.push_back(make_note(fill0.next_note_id++, 3 * beat, beat / 2, 82, 100));
    if (fc.fill_bars == 2) {
      fill0.notes.push_back(make_note(fill0.next_note_id++, bar + beat, beat / 2, 83, 100));
    }
    fill0.sort();

    Clip& fill1 = p.add_clip(1, fill_len);
    const ClipId fill1_id = fill1.id;
    fill1.session_only = true;
    fill1.notes.push_back(make_note(fill1.next_note_id++, 2 * beat, beat / 2, 37, 110));
    fill1.sort();

    CHECK(sgrid.set_slot(sgrid.fill_key(fc.fill_row, 0), {fill0_id, false}));
    CHECK(sgrid.set_slot(sgrid.fill_key(fc.fill_row, 1), {fill1_id, false}));

    // Verify 8x3 Fill layout survives ProjectFile serialization round-trip!
    const SessionFileLayout file_layout = sgrid.file_layout(p);
    CHECK(file_layout.has_fill() && file_layout.valid_fill(p));
    const auto saved_bytes = save_project(p, &file_layout);
    CHECK(!saved_bytes.empty());
    Project roundtrip_p;
    SessionFileLayout roundtrip_layout;
    std::string err;
    CHECK_MSG(load_project(saved_bytes.data(), saved_bytes.size(), roundtrip_p, err, &roundtrip_layout), err);
    CHECK(roundtrip_layout.fill_bars[size_t(fc.fill_row)] == fc.fill_bars);
    CHECK(roundtrip_layout.fill_tracks[0][size_t(fc.fill_row)] == fill0_id);
    CHECK(roundtrip_layout.fill_tracks[1][size_t(fc.fill_row)] == fill1_id);

    // Submit & launch Session Scene 0
    constexpr uint64_t kGen = 99;
    const uint64_t rev = driver.submit_project(p, &sgrid, kGen);
    CHECK(rev > 0);
    CHECK(driver.wait_for_revision(rev));

    // Enter Session mode and launch Scene 0 immediately
    Engine::SessionRequest enter{};
    enter.action = Engine::SessionAction::Enter;
    enter.epoch = sgrid.epoch;
    enter.version = rev;
    enter.generation = sgrid.generation;
    CHECK(driver.engine().request_session(enter) != 0);

    Engine::SessionRequest launch{};
    launch.action = Engine::SessionAction::LaunchScene;
    launch.epoch = sgrid.epoch;
    launch.version = rev;
    launch.generation = sgrid.generation;
    launch.scene = sgrid.scenes[0];
    launch.immediate = true;
    CHECK(driver.engine().request_session(launch) != 0);

    std::vector<float> audio;
    const int beat_samples = expected_frames_for_ticks(p.tempo, beat);
    const int bar_samples = expected_frames_for_ticks(p.tempo, bar);

    // Advance 12 samples to adopt launch, record launch sample anchor
    std::vector<float> boot;
    driver.render_frames(Engine::kSubBlock, boot);
    audio.insert(audio.end(), boot.begin(), boot.end());
    CHECK_MSG(driver.engine().playing() && driver.engine().session_mode(), fc.name);
    const uint64_t start_sample = driver.engine().frames() - Engine::kSubBlock;

    // Advance to 2*beat - 24 samples (just before beat 2) and punch in Fill!
    const int pre_punch_frames = 2 * beat_samples - 2 * Engine::kSubBlock;
    std::vector<float> seg;
    driver.render_frames(pre_punch_frames, seg);
    audio.insert(audio.end(), seg.begin(), seg.end());

    const uint64_t punch_sample = driver.engine().frames();
    PerformanceMacroRequest req{};
    req.project = kGen;
    req.stop = driver.engine().stop_generation();
    req.fill_token = 1;
    req.fill_epoch = sgrid.epoch;
    req.fill_layout = sgrid.generation;
    req.fill_row = fc.fill_row;
    driver.engine().set_performance_macro(req);

    // Render 2 sub-blocks to engage Fill
    driver.render_frames(2 * Engine::kSubBlock, seg);
    audio.insert(audio.end(), seg.begin(), seg.end());
    const auto st = driver.engine().fill_status();
    CHECK_MSG(st.result == Engine::FillResult::Playing && st.row == fc.fill_row && st.mask == 0x03,
              std::string(fc.name) + " status=" + std::to_string(int(st.result)) +
                  " mask=" + std::to_string(st.mask));

    // Historical Fill note at tick 0 (pitch 80) must NOT have fired!
    CHECK_MSG(driver.events().count_notes(0, 80) == 0, std::string(fc.name) + " replayed historical fill note 80!");

    if (fc.early_release) {
      // Advance past swung_note_tick, verify Fill note 81 fired at exact swung sample, then release before 3*beat!
      const int until_release = int(start_sample + uint64_t(3 * beat_samples) - 3 * Engine::kSubBlock - driver.engine().frames());
      if (until_release > 0) {
        driver.render_frames(until_release, seg);
        audio.insert(audio.end(), seg.begin(), seg.end());
      }
      // Release Fill early
      const uint64_t rel_sample = driver.engine().frames();
      driver.engine().set_performance_macro({});
      driver.render_frames(beat_samples + bar_samples / 2, seg);
      audio.insert(audio.end(), seg.begin(), seg.end());

      const auto after_st = driver.engine().fill_status();
      CHECK_MSG(after_st.result == Engine::FillResult::Finished && after_st.mask == 0,
                std::string(fc.name) + " early release did not finish");
      // Fill note 82 at 3*beat must NOT fire after early release, while base note 43 at 3*beat MUST resume!
      CHECK_MSG(driver.events().count_notes(0, 82) == 0, std::string(fc.name) + " fill note 82 fired after release");
      CHECK_MSG(driver.events().has_note(0, 43, start_sample + uint64_t(3 * beat_samples) - Engine::kSubBlock,
                                         start_sample + uint64_t(3 * beat_samples) + Engine::kSubBlock),
                std::string(fc.name) + " base note 43 did not resume at 3*beat");
      (void)rel_sample;
    } else {
      // Let Fill play naturally to exact fill_end (fill_bars * bar_samples), then continue 1 more bar
      // while Fill key stays held (must NOT auto-repeat!).
      const uint64_t fill_end_sample = start_sample + uint64_t(bar_samples) * uint64_t(fc.fill_bars);
      const int remaining = int(fill_end_sample + uint64_t(bar_samples) - driver.engine().frames());
      driver.render_frames(remaining, seg);
      audio.insert(audio.end(), seg.begin(), seg.end());

      const auto end_st = driver.engine().fill_status();
      CHECK_MSG(end_st.result == Engine::FillResult::Finished && end_st.mask == 0,
                std::string(fc.name) + " natural end did not finish");

      // Underlying Session clip MUST resume cleanly on the downbeat at fill_end_sample (pitch 40)!
      CHECK_MSG(driver.events().has_note(0, 40, fill_end_sample - Engine::kSubBlock,
                                         fill_end_sample + Engine::kSubBlock),
                std::string(fc.name) + " base note 40 did not hand back at fill_end=" + std::to_string(fill_end_sample));
      // Fill must NOT auto-repeat while held -> pitch 80 still 0!
      CHECK_MSG(driver.events().count_notes(0, 80) == 0, std::string(fc.name) + " fill auto-repeated!");
    }

    // Verify exact current EngineFill timing contract (unhedged):
    // EngineFill::schedule_fill_notes() schedules Fill notes on the straight unwrapped fill_.origin
    // tick grid (ignoring Track::swing; see Audit D5 regarding future Session/Fill swing parity),
    // while strictly honoring non-4/4 bar_ticks() length and bar-boundary handoff!
    const uint64_t expected_fill81_straight = start_sample + uint64_t(std::llround(double(swung_note_tick) * 25.0));
    const bool fired_straight = driver.events().has_note(0, 81,
        expected_fill81_straight - Engine::kSubBlock, expected_fill81_straight + Engine::kSubBlock);
    CHECK_MSG(fired_straight,
              std::string(fc.name) + " fill note 81 missed straight contract! expStraight=" +
                  std::to_string(expected_fill81_straight));
    // Track 1 drum fill note 37 at 2*beat fired!
    CHECK_MSG(driver.events().count_notes(1, 37) >= 1, std::string(fc.name) + " fill drum note 37 missing");
    // Track 2 (unpopulated in Fill) kept playing its base note 56 at 2*beat undisturbed!
    CHECK_MSG(driver.events().count_notes(2, 56) >= 1, std::string(fc.name) + " background track 2 interrupted!");

    // DSP cleanliness across punch-in seam and full playback
    const auto m = analyze_stereo(audio, Engine::kSampleRate, {size_t(punch_sample)});
    CHECK_MSG(!m.has_nan_or_inf() && m.rms_total > 0.01f && m.max_abs_dc < 0.08f &&
                  m.max_second_diff < 0.90f && m.max_impulse_click < 0.40f,
              std::string(fc.name) + " " + format_dsp_report(m));
  }

  // 7B: Real end-to-end AppFill UI authoring on App's live session_grid_ under 7/8 + 70% swing:
  //   Session kX menu -> "Edit Fill Scenes" -> create Fill clip (kA) -> edit notes in Fill PianoRoll (kA) ->
  //   resize_fill_row to 2 bars (kX menu + confirm) -> Arm Fill 2 (kX menu) ->
  //   live trigger via Performance Macro (R2+Y + hold Right) -> verify audible Fill playback ->
  //   Clear Fill clip (kX menu + confirm) & Undo restoration!
  {
    HarnessConfig cfg;
    cfg.block_size = 512;
    HeadlessAppSession session(cfg, true, true);
    Project init = make_bounce_source_project(128.0f, 7, 8, 1);
    init.swing = 70;
    init.swing_grid = SwingGrid::Eighths;
    session.platform().files[App::kAutosaveName] = save_project(init);
    CHECK(session.start());

    auto select_and_press_inspector = [&](const std::string& label_prefix, int presses = 1) -> bool {
      const auto& fields = session.app().inspector_fields();
      for (size_t i = 0; i < fields.size(); ++i) {
        if (fields[i].label.rfind(label_prefix, 0) == 0) {
          session.app().select_inspector_row(int(i));
          session.step_frame(0);
          for (int k = 0; k < presses; ++k) session.tap(kA);
          return true;
        }
      }
      return false;
    };

    auto open_fill_edit_ui = [&]() -> bool {
      session.app().show(App::View::Session);
      session.step_frame(0);
      session.tap(kX);  // opens Session cell/scenes inspector containing "Edit Fill Scenes"
      if (!session.app().inspector_open()) return false;
      return select_and_press_inspector("Edit Fill Scenes", 1);
    };

    // 1. Open real AppFill editor via Session screen menu
    CHECK(open_fill_edit_ui());
    CHECK(!session.app().inspector_open());

    // 2. Move to Fill row 1, col 0 and create a real Fill clip on App's live session_grid_!
    const size_t clips_before = session.project().clips.size();
    CHECK(session.tap(kDown));  // row 0 -> row 1
    CHECK(session.tap(kA));     // App::use_fill_cell -> history_.create_session_clip(...)
    CHECK_MSG(session.project().clips.size() == clips_before + 1,
              "AppFill did not create clip; msg=" + session.app().message_text());
    const ClipId created_fill_id = session.project().clips.back().id;
    CHECK(session.project().clips.back().session_only);
    CHECK(session.project().clips.back().length == session.project().bar_ticks());

    // 3. Press A again to open the Fill clip in real Fill PianoRoll and add playable notes!
    CHECK(session.tap(kA));
    CHECK(session.app().fill_roll());
    const Tick beat = session.project().beat_ticks();
    for (int b = 0; b < 7; ++b) {
      CHECK(session.app().add_editor_note(created_fill_id, make_note(0, b * beat, beat / 2, uint8_t(64 + b), 105)) != 0);
    }
    session.app().return_fill_scenes();
    session.step_frame(0);

    // 4. Open Fill menu (kX) -> resize row 1 to 2 bars (confirm twice) -> verify 2 * bar_ticks() in 7/8!
    CHECK(session.tap(kX));
    CHECK(session.app().inspector_open());
    CHECK(select_and_press_inspector("2 bars", 2));
    CHECK(!session.app().inspector_open());
    const Clip* resized = session.project().find_clip(created_fill_id);
    CHECK(resized != nullptr && resized->length == session.project().bar_ticks() * 2);

    // 5. Open Fill menu (kX) -> Arm Fill 2!
    CHECK(session.tap(kX));
    CHECK(session.app().inspector_open());
    CHECK(select_and_press_inspector("Arm Fill 2", 1));
    CHECK(!session.app().inspector_open());

    // 6. Leave Fill Edit (kB) back to Session, start playback, enter Performance Macro (R2+Y),
    //    and hold kRight to trigger our authored Fill 2 live through AppPerformanceMacro -> EngineFill!
    CHECK(session.tap(kB));
    session.app().start_or_stop();
    for (int i = 0; i < 4; ++i) session.step_frame(0, 16, nullptr, 2);
    CHECK(session.engine().playing());

    CHECK(session.tap(kR2 | kY));
    CHECK(session.app().performance_macro_open());
    std::vector<float> fill_audio;
    // Hold kRight for 16 frames (~0.34s audio) to play the live authored Fill!
    for (int i = 0; i < 16; ++i) session.step_frame(kRight, 16, &fill_audio, 2);
    const auto live_st = session.engine().fill_status();
    CHECK_MSG(live_st.result == Engine::FillResult::Playing && live_st.row == 1 && live_st.mask == 1,
              "AppFill live trigger failed: result=" + std::to_string(int(live_st.result)) +
                  " row=" + std::to_string(live_st.row) + " mask=" + std::to_string(live_st.mask) +
                  " msg=" + session.app().message_text());
    const auto am = analyze_stereo(fill_audio);
    CHECK_MSG(!am.has_nan_or_inf() && am.rms_total > 0.005f && am.max_abs_dc < 0.05f &&
                  am.max_second_diff < 0.90f && am.max_impulse_click < 0.40f,
              "app_fill_7_8 " + format_dsp_report(am));

    // Release kRight, exit Performance Macro, stop playback cleanly
    session.step_frame(0, 16, nullptr, 2);
    CHECK(session.tap(kR2 | kY));
    CHECK(!session.app().performance_macro_open());
    session.engine().stop();
    for (int i = 0; i < 4; ++i) session.step_frame(0, 16, nullptr, 2);
    CHECK(!session.engine().playing());

    // 7. Re-enter Fill Edit and erase the Fill clip via real Fill menu ("Clear Fill clip", confirm twice),
    //    then verify Undo restores it!
    CHECK(open_fill_edit_ui());
    CHECK(session.tap(kX));
    CHECK(session.app().inspector_open());
    CHECK(select_and_press_inspector("Clear Fill clip", 2));
    CHECK(!session.app().inspector_open());
    CHECK(session.project().find_clip(created_fill_id) == nullptr);
    CHECK(session.history().undo());
    CHECK(session.project().find_clip(created_fill_id) != nullptr);

    session.stop();
  }
}

// ---------------------------------------------------------------------------
// 8. Fuzz & Edge Cases
// ---------------------------------------------------------------------------

void test_fuzz_and_edge_cases() {
  std::printf("[TEST] 8. Fuzz & edge cases (extreme BPMs, empty clip, degenerate slices, rapid bounce, concurrent Fill+Macro)\n");

  // 8A: Extreme BPMs (20 BPM & 300 BPM) + live tempo override sweeps
  {
    const float extreme_bpms[] = {20.0f, 300.0f};
    for (float bpm : extreme_bpms) {
      HarnessConfig cfg;
      cfg.block_size = 512;
      OfflineEngineDriver driver(cfg);
      const auto assets = driver.mount_mixed_engine_assets();
      Project p = make_mixed_engines_project(assets, bpm, 7, 8, 75, SwingGrid::Sixteenths);
      CHECK(driver.submit_project(p) > 0);
      driver.engine().locate(0);
      driver.engine().play();

      std::vector<float> audio;
      driver.render_blocks(48, &audio);
      // Dynamic live tempo override jump to opposite extreme mid-playback!
      driver.engine().set_tempo_override(bpm < 100.0f ? 300.0 : 20.0);
      driver.render_blocks(48, &audio);
      driver.engine().set_tempo_override(0.0);
      driver.render_blocks(24, &audio);

      const auto m = analyze_stereo(audio);
      CHECK_MSG(!m.has_nan_or_inf() && m.rms_total > 0.01f && m.max_abs_dc < 0.08f &&
                    m.max_second_diff < 0.95f && m.max_local_spike_ratio < 20.0f,
                "extreme_bpm=" + std::to_string(bpm) + " " + format_dsp_report(m));
    }
  }

  // 8B: Empty clip playback & bounce refusal
  {
    HarnessConfig cfg;
    cfg.block_size = 256;
    HeadlessAppSession session(cfg, true, true);
    Project p;
    p.tempo = 120.0f;
    Track t0, t1;
    t0.name = "EmptySrc";
    t1.name = "EmptyDst";
    p.tracks.push_back(t0);
    p.tracks.push_back(t1);
    Clip& empty_clip = p.add_clip(0, p.bar_ticks());
    p.tracks[0].arrangement.push_back({0, empty_clip.id, 0, p.bar_ticks()});
    const ClipId cid = empty_clip.id;

    session.platform().files[App::kAutosaveName] = save_project(p);
    CHECK(session.start());
    const auto before_bytes = save_project(session.project());

    // Bounce MUST reject empty clip cleanly without mutating project!
    CHECK(!session.app().bounce_clip(0, cid, false));
    CHECK(!session.app().bounce_clip(0, cid, true));
    CHECK(save_project(session.project()) == before_bytes);

    // Playback of empty clip renders clean zero silence (0 NaN/Inf, 0 DC).
    session.engine().locate(0);
    session.engine().play();
    std::vector<float> silence;
    session.render_audio_blocks(32, &silence);
    const auto m = analyze_stereo(silence);
    CHECK_MSG(!m.has_nan_or_inf() && m.peak_abs == 0.0f && m.max_abs_dc == 0.0f,
              "empty_clip " + format_dsp_report(m));
    session.stop();
  }

  // 8C: Zero-length / degenerate slices, inverted start/end, tiny 4-frame sample, 0-tick notes
  {
    HarnessConfig cfg;
    cfg.block_size = 256;
    OfflineEngineDriver driver(cfg);

    // Tiny 4-frame sample & flat zero sample (0 onsets for transient slicer)
    auto tiny = make_sample_data("tiny.wav", {0.2f, 0.2f, -0.2f, -0.2f, 0.1f, 0.1f, 0.0f, 0.0f}, 2);
    auto flat = make_sample_data("flat.wav", std::vector<float>(4096, 0.0f), 2);
    driver.register_sample("tiny.wav", tiny);
    driver.register_sample("flat.wav", flat);

    Project p;
    p.tempo = 140.0f;
    // Track 0: start == end (zero-length slice!)
    {
      Track t;
      t.name = "ZeroSlice";
      t.instrument = InstrumentType::Sampler;
      t.sampler.mode = SamplerMode::Slice;
      t.sampler.sample = "tiny.wav";
      t.sampler.start = 0.5f;
      t.sampler.end = 0.5f;
      t.sampler.slices = 16;
      p.tracks.push_back(t);
    }
    // Track 1: start > end (inverted bounds!) + reverse + Forward loop
    {
      Track t;
      t.name = "InvertedBounds";
      t.instrument = InstrumentType::Sampler;
      t.sampler.mode = SamplerMode::Single;
      t.sampler.sample = "tiny.wav";
      t.sampler.start = 0.9f;
      t.sampler.end = 0.1f;
      t.sampler.loop = LoopMode::PingPong;
      t.sampler.loop_start = 0.8f;
      t.sampler.loop_end = 0.2f;
      t.sampler.reverse = true;
      p.tracks.push_back(t);
    }
    // Track 2: transient slicer on silent flat sample (0 onsets)
    {
      Track t;
      t.name = "NoOnsetsSlice";
      t.instrument = InstrumentType::Sampler;
      t.sampler.mode = SamplerMode::Slice;
      t.sampler.sample = "flat.wav";
      t.sampler.slice_transients = true;
      t.sampler.slices = 16;
      p.tracks.push_back(t);
    }
    // Track 3: Grain on tiny 4-frame sample with extreme density & spray
    {
      Track t;
      t.name = "TinyGrain";
      t.instrument = InstrumentType::Sampler;
      t.sampler.mode = SamplerMode::Grain;
      t.sampler.sample = "tiny.wav";
      t.sampler.grain_size = 0.0f;
      t.sampler.grain_density = 1.0f;
      t.sampler.grain_spray = 1.0f;
      t.sampler.grain_scatter = 1.0f;
      p.tracks.push_back(t);
    }

    for (int ti = 0; ti < 4; ++ti) {
      Clip& c = p.add_clip(ti, p.bar_ticks());
      // Include zero-length note (length=0) and out-of-range slice pitches!
      c.notes.push_back(make_note(c.next_note_id++, 0, 0, 60, 100));
      c.notes.push_back(make_note(c.next_note_id++, 240, 240, 65, 100));
      c.notes.push_back(make_note(c.next_note_id++, 480, 240, 127, 100));
      p.tracks[size_t(ti)].arrangement.push_back({0, c.id, 0, p.bar_ticks()});
    }

    CHECK(driver.submit_project(p) > 0);
    driver.engine().locate(0);
    driver.engine().play();
    std::vector<float> audio;
    driver.render_blocks(64, &audio);
    const auto m = analyze_stereo(audio);
    CHECK_MSG(!m.has_nan_or_inf() && m.peak_abs <= 1.5f,
              "degenerate_slices " + format_dsp_report(m));
  }

  // 8D: Rapid consecutive bounce triggers (Track 0 -> Track 1 Slicer -> Track 2 Sampler -> Track 3 Slicer)
  {
    HarnessConfig cfg;
    cfg.block_size = 512;
    HeadlessAppSession session(cfg, true, true);
    Project init = make_bounce_source_project(125.0f, 5, 4, 1);
    const ClipId c0 = init.clips[0].id;
    session.platform().files[App::kAutosaveName] = save_project(init);
    CHECK(session.start());

    // Independent frame-count oracle (never circularly derived from App::bounce_frames!)
    const int expected = expected_frames_for_ticks(init.tempo, init.bar_ticks());
    CHECK(App::bounce_frames(init, init.bar_ticks()) == expected);
    // Bounce 1: Track 0 -> Track 1 (Slicer)
    CHECK_MSG(session.app().bounce_clip(0, c0, false), session.app().message_text());
    CHECK(session.project().tracks[1].sampler.mode == SamplerMode::Slice);

    // Place slice notes on Track 1 so we can bounce Track 1 -> Track 2 (Sampler)!
    const ClipId c1 = session.history().add_clip(1, session.project().bar_ticks(), 0);
    CHECK(c1 != 0);
    const Tick step = session.project().bar_ticks() / 4;
    for (int i = 0; i < 4; ++i) {
      session.history().add_note(c1, make_note(0, i * step, step, uint8_t(60 + i), 100));
    }
    session.step_frame(0);

    // Bounce 2: Track 1 -> Track 2 (Sampler)
    CHECK_MSG(session.app().bounce_clip(1, c1, true), session.app().message_text());
    CHECK(session.project().tracks[2].sampler.mode == SamplerMode::Single);

    // Place melodic notes on Track 2 and bounce Track 2 -> Track 3 (Slicer)!
    const ClipId c2 = session.history().add_clip(2, session.project().bar_ticks(), 0);
    CHECK(c2 != 0);
    session.history().add_note(c2, make_note(0, 0, session.project().bar_ticks() / 2, 60, 100));
    session.history().add_note(c2, make_note(0, session.project().bar_ticks() / 2,
                                             session.project().bar_ticks() / 2, 64, 100));
    session.step_frame(0);

    // Bounce 3: Track 2 -> Track 3 (Slicer)
    CHECK_MSG(session.app().bounce_clip(2, c2, false), session.app().message_text());
    CHECK(session.project().tracks[3].sampler.mode == SamplerMode::Slice);

    for (int ti = 1; ti <= 3; ++ti) {
      auto s = session.app().load_sample(session.project().tracks[size_t(ti)].sampler.sample);
      CHECK(s != nullptr);
      if (s) {
        CHECK(s->frames == expected);
        const auto m = analyze_sample_data(*s);
        CHECK_MSG(!m.has_nan_or_inf() && m.rms_total > 0.005f,
                  "chain_bounce tr" + std::to_string(ti) + " " + format_dsp_report(m));
      }
    }
    session.stop();
  }

  // 8E: Simultaneous Fill Scene switching + Performance Macro FX + Performance Axes sweep (workers=2, 7/8, 72% swing)
  {
    HarnessConfig cfg;
    cfg.block_size = 512;
    cfg.max_voices = 32;
    cfg.worker_threads = 2;
    // Disable observer so Engine::render_jobs() genuinely dispatches across the 2 worker threads!
    cfg.enable_observer = false;
    OfflineEngineDriver driver(cfg);
    const auto assets = driver.mount_mixed_engine_assets();

    Project p = make_mixed_engines_project(assets, 138.0f, 7, 8, 72, SwingGrid::Sixteenths);
    SessionGrid sgrid;
    sgrid.install(p);
    sgrid.refresh(p, 8);
    sgrid.seed(p);

    // Populate all 3 Fill rows across tracks 0, 1, 3
    for (int row = 0; row < kFillRows; ++row) {
      CHECK(sgrid.set_fill_bars(row, uint8_t(row == 1 ? 2 : 1)));
      const Tick flen = sgrid.fill_length(p, row);
      for (int col : {0, 1, 3}) {
        Clip& fc = p.add_clip(col, flen);
        fc.session_only = true;
        const Tick step = p.beat_ticks() / 2;
        for (Tick pos = 0; pos < flen; pos += step) {
          const uint8_t pitch = (col == 3) ? uint8_t(36 + ((pos / step + row) % 4))
                                           : uint8_t(60 + ((pos / step + row * 3) % 12));
          fc.notes.push_back(make_note(fc.next_note_id++, pos, step, pitch, 100));
        }
        fc.sort();
        CHECK(sgrid.set_slot(sgrid.fill_key(row, col), {fc.id, false}));
      }
    }

    constexpr uint64_t kGen = 777;
    const uint64_t rev = driver.submit_project(p, &sgrid, kGen);
    CHECK(rev > 0);
    CHECK(driver.wait_for_revision(rev));

    // Launch Scene 0
    Engine::SessionRequest enter{Engine::SessionAction::Enter, sgrid.epoch, rev, sgrid.generation, 0, 0, true};
    Engine::SessionRequest launch{Engine::SessionAction::LaunchScene, sgrid.epoch, rev, sgrid.generation, 0, sgrid.scenes[0], true};
    CHECK(driver.engine().request_session(enter) != 0);
    CHECK(driver.engine().request_session(launch) != 0);
    driver.render_blocks(4, nullptr);
    CHECK(driver.engine().playing() && driver.engine().session_mode());

    const PerformanceFilter filters[] = {
        PerformanceFilter::Off,      PerformanceFilter::HighPass, PerformanceFilter::LowPass,
        PerformanceFilter::Stutter,  PerformanceFilter::TapeStop, PerformanceFilter::HalfTime,
        PerformanceFilter::Wash,
    };

    std::vector<float> storm_audio;
    int peak_voices = 0;
    uint64_t fill_tok = 1;
    const SessionSlotKey axis_key{sgrid.epoch, 0, p.tracks[0].session_id};

    // 120 iterations * 4 blocks = 480 blocks (~5.12s simulated audio) of simultaneous chaos!
    for (int step = 0; step < 120; ++step) {
      PerformanceMacroRequest req{};
      req.project = kGen;
      req.stop = driver.engine().stop_generation();
      req.filter = filters[step % 7];
      req.muted_groups = uint8_t((step / 5) & 3);
      req.solo = (step % 11 == 0) ? p.tracks[0].session_id : 0;
      if (step % 4 != 3) {
        req.fill_token = fill_tok;
        req.fill_epoch = sgrid.epoch;
        req.fill_layout = sgrid.generation;
        req.fill_row = (step / 4) % kFillRows;
      } else {
        ++fill_tok;
      }
      driver.engine().set_performance_macro(req);

      const float phase = float(step) * 0.25f;
      std::array<float, kPerformanceDestinationCount> axes = {
          std::sin(phase), std::fabs(std::cos(phase)),
          std::sin(phase * 1.3f), std::cos(phase * 0.7f),
          std::sin(phase * 0.5f), std::cos(phase * 1.1f),
      };
      driver.engine().set_performance_axes(axis_key, axes);
      driver.render_blocks(4, &storm_audio, nullptr, [&](int, float*, int) {
        peak_voices = std::max(peak_voices, driver.engine().active_voices());
      });
    }
    CHECK_MSG(peak_voices >= 4, "storm peak_voices=" + std::to_string(peak_voices) + " too low for worker dispatch");

    // Clear all live macros/axes, stop, and verify clean release!
    driver.engine().set_performance_macro({});
    driver.engine().set_performance_axes({}, {});
    driver.engine().stop();
    driver.render_blocks(120, nullptr);

    const auto m = analyze_stereo(storm_audio);
    CHECK_MSG(!m.has_nan_or_inf() && m.rms_total > 0.01f && m.max_abs_dc < 0.08f &&
                  m.peak_abs <= 1.5f && m.max_second_diff < 0.95f && m.max_impulse_click < 0.45f,
              "fill_macro_storm " + format_dsp_report(m));
    CHECK_MSG(driver.engine().active_voices() == 0,
              "storm left stale voices: " + std::to_string(driver.engine().active_voices()));
  }
}

}  // namespace

int main() {
  std::printf("=== TwillMove macOS Headless DSP Test Suite ===\n");
  test_dsp_analyzer_adversarial_mutations();
  test_all_engine_modes_and_clean_switching();
  test_block_sizes_and_worker_thread_determinism();
  test_swing_edge_values_and_per_track_override();
  test_non_4_4_time_signatures_roundtrip_and_render();
  test_bounce_to_slicer_and_sampler_real_app();
  test_performance_macro_contracts();
  test_fill_scenes_8x3_non44_and_high_swing();
  test_fuzz_and_edge_cases();

  std::printf("=== Summary: %d checks, %d failures ===\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
