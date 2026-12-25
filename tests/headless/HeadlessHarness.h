// Reusable macOS headless DSP test & benchmark harness over real production twill_core.
// Zero SDL, zero hardware I/O, deterministic null-clock rendering at 48 kHz.
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "app/App.h"
#include "app/FactoryData.h"
#include "engine/Engine.h"
#include "engine/Sample.h"
#include "engine/Snapshot.h"
#include "gfx/Canvas.h"
#include "model/Edit.h"
#include "model/Multisample.h"
#include "model/Project.h"
#include "model/ProjectFile.h"
#include "model/Session.h"
#include "platform/null/NullPlatform.h"

namespace twill::headless {

// ---------------------------------------------------------------------------
// DSP Quality Metrics & Analyzers
// ---------------------------------------------------------------------------

struct DspMetrics {
  size_t frames = 0;
  int sample_rate = Engine::kSampleRate;
  double duration_sec = 0.0;

  size_t nan_count = 0;
  size_t inf_count = 0;

  float peak_abs = 0.0f;
  float rms_l = 0.0f;
  float rms_r = 0.0f;
  float rms_total = 0.0f;

  float dc_offset_l = 0.0f;
  float dc_offset_r = 0.0f;
  float max_abs_dc = 0.0f;

  size_t silent_frames = 0;
  double active_ratio = 0.0;

  // Global discontinuity / click / pop indicators across L & R.
  float max_sample_diff = 0.0f;          // max |x[n] - x[n-1]|
  size_t max_diff_frame = 0;
  float max_second_diff = 0.0f;          // max |x[n] - 2*x[n-1] + x[n-2]|
  size_t max_second_diff_frame = 0;
  float max_impulse_click = 0.0f;        // max isolated 1-sample spike min(|d_prev|, |d_next|) w/ opposite signs
  size_t max_impulse_frame = 0;
  float max_local_spike_ratio = 0.0f;    // max |x[n] - x[n-1]| / (local_mean_diff + floor)
  size_t max_spike_frame = 0;

  // Seam-specific discontinuity & energy-envelope jump indicators (slice/loop/bounce edges).
  float max_seam_diff = 0.0f;            // max |x[s] - x[s-1]| within +-2 frames of any seam
  float max_seam_spike_ratio = 0.0f;     // max seam diff / surrounding local mean diff
  float max_seam_energy_jump_db = 0.0f;  // max |20*log10((rms_post+eps)/(rms_pre+eps))|
  size_t worst_seam_frame = 0;

  bool has_nan_or_inf() const { return nan_count > 0 || inf_count > 0; }
};

struct DspThresholds {
  float max_dc_offset = 0.02f;
  float min_rms = 1e-4f;
  float max_peak = 1.5f;
  float max_sample_diff = 0.85f;
  float max_seam_diff = 0.25f;
  float max_seam_spike_ratio = 12.0f;
  float max_seam_energy_jump_db = 18.0f;
};

DspMetrics analyze_stereo(const float* interleaved, size_t frames,
                          int sample_rate = Engine::kSampleRate,
                          const std::vector<size_t>& seam_frames = {});

DspMetrics analyze_stereo(const std::vector<float>& interleaved,
                          int sample_rate = Engine::kSampleRate,
                          const std::vector<size_t>& seam_frames = {});

DspMetrics analyze_sample_data(const SampleData& sample,
                               const std::vector<size_t>& seam_frames = {});

// Matches App::bounce_frames exact tick-to-sample conversion at the given sample rate.
int expected_frames_for_ticks(float tempo_bpm, Tick ticks,
                              int sample_rate = Engine::kSampleRate);

// Human-readable single-line diagnostic summary for failure output.
std::string format_dsp_report(const DspMetrics& m);

// ---------------------------------------------------------------------------
// Deterministic Synthetic PCM / Sample / WAV Builders
// ---------------------------------------------------------------------------

// Smoothly enveloped stereo sine wave (zero DC, click-free fade-in/fade-out).
std::vector<float> make_sine_stereo(int frames, float freq_hz, float amplitude = 0.5f,
                                    int sample_rate = Engine::kSampleRate,
                                    int fade_frames = 128);

// Smoothly enveloped harmonic triad chord (zero DC, click-free).
std::vector<float> make_chord_stereo(int frames, float base_hz, float amplitude = 0.4f,
                                     int sample_rate = Engine::kSampleRate,
                                     int fade_frames = 128);

// Multi-segment musical loop with crossfaded segment joins (ideal for Slicer & Grain).
std::vector<float> make_segmented_loop_stereo(int frames, int segments,
                                              float base_hz = 220.0f,
                                              float amplitude = 0.45f,
                                              int sample_rate = Engine::kSampleRate);

// Builds an in-memory 48 kHz SampleData (with onset detection run automatically).
std::shared_ptr<SampleData> make_sample_data(const std::string& name,
                                             const std::vector<float>& interleaved,
                                             int channels = 2);

// Encodes stereo interleaved floats into canonical 16-bit PCM WAV bytes.
std::vector<uint8_t> make_wav16_bytes(const std::vector<float>& stereo_interleaved,
                                      int sample_rate = Engine::kSampleRate);

// ---------------------------------------------------------------------------
// Lock-Free Audio-Thread Event Observer (zero heap allocation in callbacks)
// ---------------------------------------------------------------------------

class EventRecorder : public Engine::Observer {
 public:
  static constexpr size_t kMaxNoteEvents = 65536;
  static constexpr size_t kMaxSessionEvents = 65536;

  struct NoteRecord {
    int track = -1;
    uint8_t pitch = 0;
    uint64_t sample = 0;
    int engine = 0;
  };

  EventRecorder();

  void note_on(int track, uint8_t pitch, uint64_t sample, const MacroParams& params) override;
  void session_event(const Engine::SessionEvent& ev) override;

  void clear();

  size_t note_count() const { return note_count_.load(std::memory_order_acquire); }
  size_t session_count() const { return session_count_.load(std::memory_order_acquire); }
  bool overflowed() const { return overflow_.load(std::memory_order_acquire); }

  const NoteRecord& note_at(size_t i) const { return notes_[i]; }
  const Engine::SessionEvent& session_at(size_t i) const { return sessions_[i]; }

  std::vector<NoteRecord> notes_for_track(int track) const;
  bool has_note(int track, uint8_t pitch, uint64_t min_sample, uint64_t max_sample) const;
  size_t count_notes(int track, uint8_t pitch) const;

 private:
  std::vector<NoteRecord> notes_;
  std::vector<Engine::SessionEvent> sessions_;
  std::atomic<size_t> note_count_{0};
  std::atomic<size_t> session_count_{0};
  std::atomic<bool> overflow_{false};
};

// ---------------------------------------------------------------------------
// HeadlessPlatform: NullPlatform + Optional POSIX Temp Root for Bounce/Portable
// ---------------------------------------------------------------------------

class HeadlessPlatform : public NullPlatform {
 public:
  explicit HeadlessPlatform(bool create_temp_root = true,
                            int max_tracks_limit = 8,
                            int max_voices_limit = 16,
                            int block_size = 512);
  ~HeadlessPlatform() override;

  HeadlessPlatform(const HeadlessPlatform&) = delete;
  HeadlessPlatform& operator=(const HeadlessPlatform&) = delete;

  int portable_root_fd() const override { return root_fd_; }
  const std::string& temp_root_dir() const { return root_dir_; }

  int max_tracks() const override { return max_tracks_; }
  int max_voices() const override { return max_voices_; }
  AudioInfo audio_info() const override { return {audio_rate, block_size_}; }

  // Reads from in-memory NullPlatform::files first, then falls back to temp_root_dir.
  bool read_file(const char* name, std::vector<uint8_t>& out) override;

  // Mount all embedded factory kit WAVs under prefix (e.g. "samples/factory/36 Kick.wav").
  void mount_factory_samples(const std::string& prefix = "samples/factory/");

  // Encode stereo float buffer to WAV16 and store in memory at path.
  void mount_synthetic_wav(const std::string& path, const std::vector<float>& stereo);

  // Mount a real multi-zone SFZ preset + its 3 zone WAV files for Multisampler testing.
  void mount_synthetic_sfz(const std::string& sfz_path,
                           const std::string& sample_dir = "samples/synth_multi/");

 private:
  std::string root_dir_;
  int root_fd_ = -1;
  int max_tracks_ = 8;
  int max_voices_ = 16;
  int block_size_ = 512;
};

// ---------------------------------------------------------------------------
// Harness Configuration & Mixed-Engine Project Builder
// ---------------------------------------------------------------------------

struct HarnessConfig {
  int block_size = 512;       // supported: 128, 256, 512, 1024
  int max_voices = 32;
  int max_synth_voices = 0;   // 0 = same as max_voices
  int max_tracks = 8;
  int worker_threads = 0;     // 0..3 helper threads
  bool master_bypass = false;
  // NOTE: Engine::render_block disables parallel helper dispatch when observer_ != nullptr.
  // Set enable_observer = false when testing or benchmarking multi-worker voice rendering.
  bool enable_observer = true;
};

struct MixedEngineAssets {
  std::string single_wav;
  std::string slice_wav;
  std::string grain_wav;
  std::string sfz_preset;
  std::array<std::string, 4> kit_wavs;
};

// Builds a 6-track Project exercising all 6 real internal engine modes:
//   Track 0: Plaits Macro Synth
//   Track 1: Sampler (Single)
//   Track 2: Sampler (Slice / Slicer)
//   Track 3: Sampler (Kit / Drum kit with embedded factory WAVs)
//   Track 4: Sampler (Multi / SFZ Multisampler)
//   Track 5: Sampler (Grain)
Project make_mixed_engines_project(const MixedEngineAssets& assets,
                                   float tempo = 120.0f,
                                   int time_sig_num = 4,
                                   int time_sig_den = 4,
                                   int swing = kSwingStraight,
                                   SwingGrid swing_grid = SwingGrid::Sixteenths);

// ---------------------------------------------------------------------------
// OfflineEngineDriver: Direct Deterministic Engine Render Harness
// ---------------------------------------------------------------------------

class OfflineEngineDriver {
 public:
  using BlockHook = std::function<void(int block_index, float* out_stereo, int frames)>;

  explicit OfflineEngineDriver(const HarnessConfig& cfg = {});
  ~OfflineEngineDriver() = default;

  OfflineEngineDriver(const OfflineEngineDriver&) = delete;
  OfflineEngineDriver& operator=(const OfflineEngineDriver&) = delete;

  Engine& engine() { return engine_; }
  const Engine& engine() const { return engine_; }
  EventRecorder& events() { return recorder_; }
  const HarnessConfig& config() const { return cfg_; }
  void set_observer_enabled(bool enabled);

  // Sample & Multisample asset registration (lifetime safely pinned across snapshots).
  void load_factory_samples(const std::string& prefix = "samples/factory/");
  const SampleData* register_sample(const std::string& path,
                                    std::shared_ptr<const SampleData> sample);
  const SampleData* register_synthetic_sine(const std::string& path, int frames,
                                            float freq_hz, float amplitude = 0.5f);
  const Multisample* register_synthetic_multisample(const std::string& preset_path);
  const SampleData* find_sample(const std::string& path) const;
  const Multisample* find_multisample(const std::string& path) const;

  // Builds a real Snapshot (+ optional SessionGrid projection) and submits to Engine.
  // Returns the assigned revision (0 if Engine::submit rejected the snapshot).
  uint64_t submit_project(const Project& project,
                          const SessionGrid* grid = nullptr,
                          uint64_t mix_project_generation = 1);

  // Renders minimal blocks until Engine::playing_revision() >= rev.
  bool wait_for_revision(uint64_t rev, int max_blocks = 16);

  // Direct single-block render with zero std::function overhead (ideal for tight benchmark loops).
  void render_single_block(float* out_stereo, int frames);

  // Renders `num_blocks` of `cfg_.block_size` frames, optionally collecting stereo output
  // and invoking per-block hooks (e.g. RT allocation counter / block timer).
  void render_blocks(int num_blocks,
                     std::vector<float>* out_stereo = nullptr,
                     const BlockHook& before_block = nullptr,
                     const BlockHook& after_block = nullptr);

  // Renders exact `total_frames` in chunks of `cfg_.block_size`.
  void render_frames(int total_frames,
                     std::vector<float>& out_stereo,
                     const BlockHook& before_block = nullptr,
                     const BlockHook& after_block = nullptr);

  // Convenience: mounts all assets needed by make_mixed_engines_project().
  MixedEngineAssets mount_mixed_engine_assets();

 private:
  HarnessConfig cfg_;
  Engine engine_;
  EventRecorder recorder_;
  uint64_t revision_ = 0;
  std::map<std::string, std::shared_ptr<const SampleData>> samples_;
  std::map<std::string, std::shared_ptr<const Multisample>> multisamples_;
};

// ---------------------------------------------------------------------------
// HeadlessAppSession: Full Real App + NullPlatform + Engine Lifecycle Driver
// ---------------------------------------------------------------------------

class HeadlessAppSession {
 public:
  explicit HeadlessAppSession(const HarnessConfig& cfg = {},
                              bool session_prototype = true,
                              bool create_temp_root = true);
  ~HeadlessAppSession();

  HeadlessAppSession(const HeadlessAppSession&) = delete;
  HeadlessAppSession& operator=(const HeadlessAppSession&) = delete;

  bool start();
  void stop();

  HeadlessPlatform& platform() { return platform_; }
  App& app() { return *app_; }
  Engine& engine() { return app_->engine(); }
  Project& project() { return app_->project(); }
  EditHistory& history() { return app_->history(); }
  Canvas& canvas() { return canvas_; }
  const HarnessConfig& config() const { return cfg_; }

  // Advances one UI frame + deterministic audio callback(s).
  bool step_frame(uint32_t held_buttons = 0, uint64_t advance_ms = 16,
                  std::vector<float>* out_audio = nullptr, int audio_blocks = 1);

  bool step_input(const InputState& input, uint64_t advance_ms = 16,
                  std::vector<float>* out_audio = nullptr, int audio_blocks = 1);

  bool tap(uint32_t buttons, int hold_frames = 1, int release_frames = 1,
           std::vector<float>* out_audio = nullptr);

  // Drives platform_.audio_cb directly for `num_blocks` of `cfg_.block_size`.
  void render_audio_blocks(int num_blocks, std::vector<float>* out_audio = nullptr);

  // Convenience: mounts all assets needed by make_mixed_engines_project() into platform_.
  MixedEngineAssets mount_mixed_engine_assets();

 private:
  HarnessConfig cfg_;
  HeadlessPlatform platform_;
  Canvas canvas_;
  std::unique_ptr<App> app_;
  bool started_ = false;
};

}  // namespace twill::headless
