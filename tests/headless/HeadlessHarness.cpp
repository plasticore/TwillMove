#include "HeadlessHarness.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>

namespace twill::headless {

namespace {

constexpr double kPi = 3.14159265358979323846;

float compute_window_rms(const float* interleaved, size_t total_frames,
                         size_t start_frame, size_t end_frame) {
  if (start_frame >= end_frame || end_frame > total_frames) return 0.0f;
  double sum_sq = 0.0;
  size_t count = 0;
  for (size_t i = start_frame; i < end_frame; ++i) {
    const float l = interleaved[i * 2];
    const float r = interleaved[i * 2 + 1];
    if (std::isfinite(l) && std::isfinite(r)) {
      sum_sq += double(l) * double(l) + double(r) * double(r);
      count += 2;
    }
  }
  return count > 0 ? float(std::sqrt(sum_sq / double(count))) : 0.0f;
}

float local_mean_diff(const float* interleaved, size_t total_frames, size_t center, int ch) {
  // Average |x[k] - x[k-1]| in [-32..-3] U [+3..+32] around center.
  constexpr size_t kRadius = 32;
  constexpr size_t kGuard = 2;
  double sum = 0.0;
  size_t count = 0;
  const size_t lo = center > kRadius ? center - kRadius : 1;
  const size_t hi = std::min(total_frames - 1, center + kRadius);
  for (size_t k = lo; k <= hi; ++k) {
    if (k + kGuard >= center && k <= center + kGuard) continue;
    const float a = interleaved[k * 2 + size_t(ch)];
    const float b = interleaved[(k - 1) * 2 + size_t(ch)];
    if (std::isfinite(a) && std::isfinite(b)) {
      sum += std::fabs(double(a) - double(b));
      ++count;
    }
  }
  return count > 0 ? float(sum / double(count)) : 0.0f;
}

std::vector<float> make_multisample_zone_audio(int frames, float freq_hz) {
  // Warm saw-like band-limited additive tone with smooth attack/release.
  std::vector<float> out(size_t(frames) * 2, 0.0f);
  const int fade = std::min(128, frames / 8);
  for (int i = 0; i < frames; ++i) {
    const double t = double(i) / double(Engine::kSampleRate);
    double env = 1.0;
    if (fade > 0 && i < fade) env = double(i) / double(fade);
    if (fade > 0 && i >= frames - fade) env = std::min(env, double(frames - 1 - i) / double(fade));
    const double s = 0.35 * std::sin(2.0 * kPi * freq_hz * t) +
                     0.15 * std::sin(2.0 * kPi * freq_hz * 2.0 * t) +
                     0.08 * std::sin(2.0 * kPi * freq_hz * 3.0 * t);
    const float v = float(s * env);
    out[size_t(i) * 2] = v;
    out[size_t(i) * 2 + 1] = v;
  }
  return out;
}

}  // namespace

// ---------------------------------------------------------------------------
// DSP Analyzers
// ---------------------------------------------------------------------------

DspMetrics analyze_stereo(const float* interleaved, size_t frames, int sample_rate,
                          const std::vector<size_t>& seam_frames) {
  DspMetrics m;
  m.frames = frames;
  m.sample_rate = sample_rate > 0 ? sample_rate : Engine::kSampleRate;
  m.duration_sec = double(frames) / double(m.sample_rate);
  if (!interleaved || frames == 0) return m;

  double sum_l = 0.0, sum_r = 0.0;
  double sq_l = 0.0, sq_r = 0.0;
  size_t finite_frames = 0;

  // First pass: NaN/Inf, peak, RMS, DC, silence, max first & second diff.
  for (size_t i = 0; i < frames; ++i) {
    const float l = interleaved[i * 2];
    const float r = interleaved[i * 2 + 1];
    const bool l_nan = std::isnan(l), r_nan = std::isnan(r);
    const bool l_inf = std::isinf(l), r_inf = std::isinf(r);
    m.nan_count += size_t(l_nan) + size_t(r_nan);
    m.inf_count += size_t(l_inf) + size_t(r_inf);
    if (l_nan || r_nan || l_inf || r_inf) continue;

    ++finite_frames;
    sum_l += double(l);
    sum_r += double(r);
    sq_l += double(l) * double(l);
    sq_r += double(r) * double(r);

    const float al = std::fabs(l);
    const float ar = std::fabs(r);
    const float frame_peak = std::max(al, ar);
    if (frame_peak > m.peak_abs) m.peak_abs = frame_peak;
    if (frame_peak < 1e-6f) ++m.silent_frames;

    if (i >= 1) {
      const float pl = interleaved[(i - 1) * 2];
      const float pr = interleaved[(i - 1) * 2 + 1];
      if (std::isfinite(pl) && std::isfinite(pr)) {
        const float dl = std::fabs(l - pl);
        const float dr = std::fabs(r - pr);
        const float d = std::max(dl, dr);
        if (d > m.max_sample_diff) {
          m.max_sample_diff = d;
          m.max_diff_frame = i;
        }
        if (i >= 2) {
          const float ppl = interleaved[(i - 2) * 2];
          const float ppr = interleaved[(i - 2) * 2 + 1];
          if (std::isfinite(ppl) && std::isfinite(ppr)) {
            const float d2l = std::fabs(l - 2.0f * pl + ppl);
            const float d2r = std::fabs(r - 2.0f * pr + ppr);
            const float d2 = std::max(d2l, d2r);
            if (d2 > m.max_second_diff) {
              m.max_second_diff = d2;
              m.max_second_diff_frame = i;
            }
            // Isolated single-sample impulse click detector at frame (i - 1):
            // Both adjacent differences have opposite signs (up-then-down or down-then-up),
            // distinguishing a 1-sample pop from a clean sawtooth edge or crisp note onset.
            const float prev_dl = pl - ppl, next_dl = l - pl;
            const float prev_dr = pr - ppr, next_dr = r - pr;
            float imp = 0.0f;
            if ((prev_dl > 0.0f && next_dl < 0.0f) || (prev_dl < 0.0f && next_dl > 0.0f)) {
              imp = std::max(imp, std::min(std::fabs(prev_dl), std::fabs(next_dl)));
            }
            if ((prev_dr > 0.0f && next_dr < 0.0f) || (prev_dr < 0.0f && next_dr > 0.0f)) {
              imp = std::max(imp, std::min(std::fabs(prev_dr), std::fabs(next_dr)));
            }
            if (imp > m.max_impulse_click) {
              m.max_impulse_click = imp;
              m.max_impulse_frame = i - 1;
            }
          }
        }
      }
    }
  }

  if (finite_frames > 0) {
    m.dc_offset_l = float(sum_l / double(finite_frames));
    m.dc_offset_r = float(sum_r / double(finite_frames));
    m.max_abs_dc = std::max(std::fabs(m.dc_offset_l), std::fabs(m.dc_offset_r));
    m.rms_l = float(std::sqrt(sq_l / double(finite_frames)));
    m.rms_r = float(std::sqrt(sq_r / double(finite_frames)));
    m.rms_total = float(std::sqrt((sq_l + sq_r) / double(finite_frames * 2)));
    m.active_ratio = double(finite_frames - m.silent_frames) / double(finite_frames);
  }

  // Second pass: sliding-window local spike ratio detector (catches isolated clicks/pops).
  // Uses O(N) prefix sums of |x[k] - x[k-1]| per channel for speed even on long renders.
  if (frames >= 4) {
    std::vector<double> diff_prefix_l(frames, 0.0);
    std::vector<double> diff_prefix_r(frames, 0.0);
    for (size_t i = 1; i < frames; ++i) {
      const float l0 = interleaved[(i - 1) * 2], l1 = interleaved[i * 2];
      const float r0 = interleaved[(i - 1) * 2 + 1], r1 = interleaved[i * 2 + 1];
      const double dl = (std::isfinite(l0) && std::isfinite(l1)) ? std::fabs(double(l1) - double(l0)) : 0.0;
      const double dr = (std::isfinite(r0) && std::isfinite(r1)) ? std::fabs(double(r1) - double(r0)) : 0.0;
      diff_prefix_l[i] = diff_prefix_l[i - 1] + dl;
      diff_prefix_r[i] = diff_prefix_r[i - 1] + dr;
    }
    constexpr size_t kWin = 32;
    constexpr size_t kGuard = 2;
    constexpr double kNoiseFloor = 1e-3;  // prevents false positives on silence->attack edges
    for (size_t i = 1; i < frames; ++i) {
      const float l0 = interleaved[(i - 1) * 2], l1 = interleaved[i * 2];
      const float r0 = interleaved[(i - 1) * 2 + 1], r1 = interleaved[i * 2 + 1];
      if (!std::isfinite(l0) || !std::isfinite(l1) || !std::isfinite(r0) || !std::isfinite(r1)) continue;
      const double dl = std::fabs(double(l1) - double(l0));
      const double dr = std::fabs(double(r1) - double(r0));
      if (dl < kNoiseFloor && dr < kNoiseFloor) continue;

      const size_t lo = i > kWin ? i - kWin : 1;
      const size_t hi = std::min(frames - 1, i + kWin);
      const size_t glo = i > kGuard ? i - kGuard : 1;
      const size_t ghi = std::min(frames - 1, i + kGuard);
      const size_t total_n = hi >= lo ? (hi - lo + 1) : 0;
      const size_t guard_n = ghi >= glo ? (ghi - glo + 1) : 0;
      const size_t outer_n = total_n > guard_n ? (total_n - guard_n) : 1;

      const double sum_l_win = (diff_prefix_l[hi] - diff_prefix_l[lo - 1]) -
                               (diff_prefix_l[ghi] - diff_prefix_l[glo - 1]);
      const double sum_r_win = (diff_prefix_r[hi] - diff_prefix_r[lo - 1]) -
                               (diff_prefix_r[ghi] - diff_prefix_r[glo - 1]);
      const double mean_l = std::max(0.0, sum_l_win) / double(outer_n);
      const double mean_r = std::max(0.0, sum_r_win) / double(outer_n);
      const float ratio = float(std::max(dl / (mean_l + kNoiseFloor), dr / (mean_r + kNoiseFloor)));
      if (ratio > m.max_local_spike_ratio) {
        m.max_local_spike_ratio = ratio;
        m.max_spike_frame = i;
      }
    }
  }

  // Seam-specific inspection (slice edges, loop wraps, bounce joins).
  for (size_t seam : seam_frames) {
    if (seam == 0 || seam >= frames) continue;
    const size_t s_lo = seam > 2 ? seam - 2 : 1;
    const size_t s_hi = std::min(frames - 1, seam + 2);
    for (size_t k = s_lo; k <= s_hi; ++k) {
      for (int ch = 0; ch < 2; ++ch) {
        const float a = interleaved[k * 2 + size_t(ch)];
        const float b = interleaved[(k - 1) * 2 + size_t(ch)];
        if (!std::isfinite(a) || !std::isfinite(b)) continue;
        const float d = std::fabs(a - b);
        if (d > m.max_seam_diff) {
          m.max_seam_diff = d;
          m.worst_seam_frame = seam;
        }
        const float lm = local_mean_diff(interleaved, frames, k, ch);
        const float ratio = d / (lm + 1e-3f);
        if (ratio > m.max_seam_spike_ratio) {
          m.max_seam_spike_ratio = ratio;
          m.worst_seam_frame = seam;
        }
      }
    }

    // Energy envelope jump across the seam (64-frame pre vs 64-frame post RMS).
    constexpr size_t kEnvWin = 64;
    if (seam >= kEnvWin && seam + kEnvWin <= frames) {
      const float pre_rms = compute_window_rms(interleaved, frames, seam - kEnvWin, seam);
      const float post_rms = compute_window_rms(interleaved, frames, seam, seam + kEnvWin);
      constexpr float kEps = 1e-4f;
      const float jump_db = float(std::fabs(20.0 * std::log10(double(post_rms + kEps) / double(pre_rms + kEps))));
      if (jump_db > m.max_seam_energy_jump_db) {
        m.max_seam_energy_jump_db = jump_db;
        m.worst_seam_frame = seam;
      }
    }
  }

  return m;
}

DspMetrics analyze_stereo(const std::vector<float>& interleaved, int sample_rate,
                          const std::vector<size_t>& seam_frames) {
  return analyze_stereo(interleaved.data(), interleaved.size() / 2, sample_rate, seam_frames);
}

DspMetrics analyze_sample_data(const SampleData& sample, const std::vector<size_t>& seam_frames) {
  std::vector<float> stereo(size_t(sample.frames) * 2);
  for (int i = 0; i < sample.frames; ++i) {
    stereo[size_t(i) * 2] = sample.left(i);
    stereo[size_t(i) * 2 + 1] = sample.right(i);
  }
  return analyze_stereo(stereo, Engine::kSampleRate, seam_frames);
}

int expected_frames_for_ticks(float tempo_bpm, Tick ticks, int sample_rate) {
  if (!(tempo_bpm > 0.0f) || !std::isfinite(tempo_bpm) || ticks <= 0 || sample_rate <= 0) return 0;
  const double frames = double(ticks) / double(kTicksPerQuarter) * 60.0 / double(tempo_bpm) * double(sample_rate);
  return frames <= double(std::numeric_limits<int>::max()) ? int(std::llround(frames)) : 0;
}

std::string format_dsp_report(const DspMetrics& m) {
  char buf[512];
  std::snprintf(buf, sizeof(buf),
                "frames=%zu (%.3fs) nan=%zu inf=%zu peak=%.4f rms=%.5f dc=%.5f active=%.2f%% "
                "maxDiff=%.4f@%zu maxD2=%.4f@%zu maxImp=%.4f@%zu maxSpike=%.2f@%zu "
                "seamDiff=%.4f seamSpike=%.2f seamJump=%.2fdB@%zu",
                m.frames, m.duration_sec, m.nan_count, m.inf_count,
                m.peak_abs, m.rms_total, m.max_abs_dc, m.active_ratio * 100.0,
                m.max_sample_diff, m.max_diff_frame,
                m.max_second_diff, m.max_second_diff_frame,
                m.max_impulse_click, m.max_impulse_frame,
                m.max_local_spike_ratio, m.max_spike_frame,
                m.max_seam_diff, m.max_seam_spike_ratio, m.max_seam_energy_jump_db, m.worst_seam_frame);
  return std::string(buf);
}

// ---------------------------------------------------------------------------
// Synthetic PCM / Sample / WAV Generators
// ---------------------------------------------------------------------------

std::vector<float> make_sine_stereo(int frames, float freq_hz, float amplitude,
                                    int sample_rate, int fade_frames) {
  std::vector<float> out(size_t(std::max(0, frames)) * 2, 0.0f);
  const int fade = std::min(fade_frames, frames / 2);
  for (int i = 0; i < frames; ++i) {
    double env = 1.0;
    if (fade > 0 && i < fade) env = 0.5 - 0.5 * std::cos(kPi * double(i) / double(fade));
    if (fade > 0 && i >= frames - fade)
      env = std::min(env, 0.5 - 0.5 * std::cos(kPi * double(frames - 1 - i) / double(fade)));
    const float s = float(double(amplitude) * env *
                          std::sin(2.0 * kPi * double(freq_hz) * double(i) / double(sample_rate)));
    out[size_t(i) * 2] = s;
    out[size_t(i) * 2 + 1] = s;
  }
  return out;
}

std::vector<float> make_chord_stereo(int frames, float base_hz, float amplitude,
                                     int sample_rate, int fade_frames) {
  std::vector<float> out(size_t(std::max(0, frames)) * 2, 0.0f);
  const int fade = std::min(fade_frames, frames / 2);
  const double f1 = base_hz;
  const double f2 = base_hz * 1.25;  // major 3rd
  const double f3 = base_hz * 1.5;   // fifth
  for (int i = 0; i < frames; ++i) {
    double env = 1.0;
    if (fade > 0 && i < fade) env = 0.5 - 0.5 * std::cos(kPi * double(i) / double(fade));
    if (fade > 0 && i >= frames - fade)
      env = std::min(env, 0.5 - 0.5 * std::cos(kPi * double(frames - 1 - i) / double(fade)));
    const double t = double(i) / double(sample_rate);
    const double l = (0.50 * std::sin(2.0 * kPi * f1 * t) +
                      0.30 * std::sin(2.0 * kPi * f2 * t) +
                      0.20 * std::sin(2.0 * kPi * f3 * t));
    const double r = (0.50 * std::sin(2.0 * kPi * f1 * t) +
                      0.20 * std::sin(2.0 * kPi * f2 * t + 0.3) +
                      0.30 * std::sin(2.0 * kPi * f3 * t + 0.5));
    out[size_t(i) * 2] = float(double(amplitude) * env * l);
    out[size_t(i) * 2 + 1] = float(double(amplitude) * env * r);
  }
  return out;
}

std::vector<float> make_segmented_loop_stereo(int frames, int segments, float base_hz,
                                              float amplitude, int sample_rate) {
  std::vector<float> out(size_t(std::max(0, frames)) * 2, 0.0f);
  if (frames <= 0 || segments <= 0) return out;
  const int seg_len = std::max(1, frames / segments);
  const int fade = std::min(192, seg_len / 4);
  constexpr double kRatios[8] = {1.0, 1.125, 1.25, 1.3333, 1.5, 1.6667, 1.875, 2.0};
  for (int i = 0; i < frames; ++i) {
    const int seg = std::min(segments - 1, i / seg_len);
    const int local = i - seg * seg_len;
    const int cur_len = (seg == segments - 1) ? (frames - seg * seg_len) : seg_len;
    double env = 1.0;
    if (fade > 0 && local < fade) env = 0.5 - 0.5 * std::cos(kPi * double(local) / double(fade));
    if (fade > 0 && local >= cur_len - fade)
      env = std::min(env, 0.5 - 0.5 * std::cos(kPi * double(cur_len - 1 - local) / double(fade)));
    const double freq = double(base_hz) * kRatios[seg % 8];
    const double t = double(local) / double(sample_rate);
    const float s = float(double(amplitude) * env * std::sin(2.0 * kPi * freq * t));
    out[size_t(i) * 2] = s;
    out[size_t(i) * 2 + 1] = s;
  }
  return out;
}

std::shared_ptr<SampleData> make_sample_data(const std::string& name,
                                             const std::vector<float>& interleaved,
                                             int channels) {
  auto s = std::make_shared<SampleData>();
  s->name = name;
  s->source_rate = Engine::kSampleRate;
  s->source_channels = channels;
  s->set_from_float(interleaved, channels);
  s->onsets = find_onsets(*s);
  return s;
}

std::vector<uint8_t> make_wav16_bytes(const std::vector<float>& stereo_interleaved,
                                      int sample_rate) {
  const int frames = int(stereo_interleaved.size() / 2);
  return encode_wav16(stereo_interleaved.data(), frames, sample_rate);
}

// ---------------------------------------------------------------------------
// EventRecorder
// ---------------------------------------------------------------------------

EventRecorder::EventRecorder()
    : notes_(kMaxNoteEvents), sessions_(kMaxSessionEvents) {}

void EventRecorder::note_on(int track, uint8_t pitch, uint64_t sample, const MacroParams& params) {
  const size_t idx = note_count_.fetch_add(1, std::memory_order_acq_rel);
  if (idx < kMaxNoteEvents) {
    notes_[idx] = NoteRecord{track, pitch, sample, params.engine};
  } else {
    note_count_.store(kMaxNoteEvents, std::memory_order_release);
    overflow_.store(true, std::memory_order_release);
  }
}

void EventRecorder::session_event(const Engine::SessionEvent& ev) {
  const size_t idx = session_count_.fetch_add(1, std::memory_order_acq_rel);
  if (idx < kMaxSessionEvents) {
    sessions_[idx] = ev;
  } else {
    session_count_.store(kMaxSessionEvents, std::memory_order_release);
    overflow_.store(true, std::memory_order_release);
  }
}

void EventRecorder::clear() {
  note_count_.store(0, std::memory_order_release);
  session_count_.store(0, std::memory_order_release);
  overflow_.store(false, std::memory_order_release);
}

std::vector<EventRecorder::NoteRecord> EventRecorder::notes_for_track(int track) const {
  std::vector<NoteRecord> res;
  const size_t n = std::min(note_count(), kMaxNoteEvents);
  for (size_t i = 0; i < n; ++i) {
    if (notes_[i].track == track) res.push_back(notes_[i]);
  }
  return res;
}

bool EventRecorder::has_note(int track, uint8_t pitch, uint64_t min_sample, uint64_t max_sample) const {
  const size_t n = std::min(note_count(), kMaxNoteEvents);
  for (size_t i = 0; i < n; ++i) {
    const auto& r = notes_[i];
    if (r.track == track && r.pitch == pitch && r.sample >= min_sample && r.sample <= max_sample)
      return true;
  }
  return false;
}

size_t EventRecorder::count_notes(int track, uint8_t pitch) const {
  size_t c = 0;
  const size_t n = std::min(note_count(), kMaxNoteEvents);
  for (size_t i = 0; i < n; ++i) {
    if (notes_[i].track == track && notes_[i].pitch == pitch) ++c;
  }
  return c;
}

// ---------------------------------------------------------------------------
// HeadlessPlatform
// ---------------------------------------------------------------------------

HeadlessPlatform::HeadlessPlatform(bool create_temp_root,
                                   int max_tracks_limit,
                                   int max_voices_limit,
                                   int block_size)
    : max_tracks_(max_tracks_limit),
      max_voices_(max_voices_limit),
      block_size_(block_size) {
  if (create_temp_root) {
    const char* tmp = std::getenv("TMPDIR");
    std::string tmpl = std::string(tmp && *tmp ? tmp : "/tmp") + "/twill-headless-XXXXXX";
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    if (::mkdtemp(buf.data()) != nullptr) {
      root_dir_.assign(buf.data());
      root_fd_ = ::open(root_dir_.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    }
  }
}

HeadlessPlatform::~HeadlessPlatform() {
  if (root_fd_ >= 0) {
    ::close(root_fd_);
    root_fd_ = -1;
  }
  if (!root_dir_.empty()) {
    std::error_code ec;
    std::filesystem::remove_all(root_dir_, ec);
  }
}

bool HeadlessPlatform::read_file(const char* name, std::vector<uint8_t>& out) {
  if (NullPlatform::read_file(name, out)) return true;
  if (root_dir_.empty() || !name) return false;

  std::string relative = rel(name);
  if (relative.empty()) return false;
  std::string full = relative[0] == '/' ? relative : (root_dir_ + "/" + relative);

  std::lock_guard<std::mutex> hold(files_lock);
  std::ifstream in(full, std::ios::binary | std::ios::ate);
  if (!in) return false;
  const std::streamsize sz = in.tellg();
  if (sz < 0) return false;
  in.seekg(0, std::ios::beg);
  out.resize(size_t(sz));
  if (sz > 0 && !in.read(reinterpret_cast<char*>(out.data()), sz)) {
    out.clear();
    return false;
  }
  return true;
}

void HeadlessPlatform::mount_factory_samples(const std::string& prefix) {
  std::lock_guard<std::mutex> hold(files_lock);
  for (int i = 0; i < kNumFactoryFiles; ++i) {
    const auto& f = kFactoryFiles[i];
    std::string key = prefix + f.name;
    files[key].assign(f.data, f.data + f.size);
  }
}

void HeadlessPlatform::mount_synthetic_wav(const std::string& path,
                                           const std::vector<float>& stereo) {
  auto wav = make_wav16_bytes(stereo, Engine::kSampleRate);
  std::lock_guard<std::mutex> hold(files_lock);
  files[rel(path.c_str())] = std::move(wav);
}

void HeadlessPlatform::mount_synthetic_sfz(const std::string& sfz_path,
                                           const std::string& sample_dir) {
  const std::string dir = (!sample_dir.empty() && sample_dir.back() == '/') ? sample_dir : (sample_dir + "/");
  mount_synthetic_wav(dir + "zone_low.wav", make_multisample_zone_audio(24000, 130.81f));   // C3
  mount_synthetic_wav(dir + "zone_mid.wav", make_multisample_zone_audio(24000, 261.63f));   // C4
  mount_synthetic_wav(dir + "zone_high.wav", make_multisample_zone_audio(24000, 523.25f));  // C5

  // Compute relative paths from sfz_path's folder if same dir, otherwise use absolute-like path
  // SFZ resolves relative paths against the SFZ file's own folder. Put SFZ inside sample_dir
  // or write relative path cleanly.
  const std::string sfz_text =
      "<global>\n"
      "ampeg_attack=0.004\n"
      "ampeg_decay=0.3\n"
      "ampeg_sustain=70\n"
      "ampeg_release=0.12\n"
      "<region> sample=zone_low.wav lokey=0 hikey=53 pitch_keycenter=48\n"
      "<region> sample=zone_mid.wav lokey=54 hikey=66 pitch_keycenter=60\n"
      "<region> sample=zone_high.wav lokey=67 hikey=127 pitch_keycenter=72\n";

  std::lock_guard<std::mutex> hold(files_lock);
  files[rel(sfz_path.c_str())].assign(sfz_text.begin(), sfz_text.end());
}

// ---------------------------------------------------------------------------
// Mixed-Engine Project Builder
// ---------------------------------------------------------------------------

Project make_mixed_engines_project(const MixedEngineAssets& assets,
                                   float tempo,
                                   int time_sig_num,
                                   int time_sig_den,
                                   int swing,
                                   SwingGrid swing_grid) {
  Project p;
  p.name = "Headless Mixed Engines";
  p.tempo = tempo;
  p.set_time_signature(time_sig_num, time_sig_den);
  p.swing = swing;
  p.swing_grid = swing_grid;

  const Tick beat = p.beat_ticks();
  const Tick bar = p.bar_ticks();
  const Tick step = kTicksPerQuarter / 4;  // 16th note
  p.loop = true;
  p.loop_start = 0;
  p.loop_end = bar * 2;

  auto add_placed_clip = [&](int track_idx, Tick length) -> Clip& {
    Clip& c = p.add_clip(track_idx, length);
    p.tracks[size_t(track_idx)].arrangement.push_back(Placement{0, c.id, 0, p.loop_end});
    return c;
  };
  auto push_note = [](Clip& c, Tick start, Tick len, uint8_t pitch, uint8_t vel = 100) {
    Note n;
    n.id = c.next_note_id++;
    n.start = start;
    n.length = std::max<Tick>(1, len);
    n.pitch = pitch;
    n.velocity = vel;
    c.notes.push_back(n);
  };

  // Track 0: Plaits Macro Synth (polyphonic)
  {
    Track t;
    t.name = "Synth";
    t.instrument = InstrumentType::Macro;
    t.voices = 4;
    t.macro.engine = 8;  // VA
    t.macro.harmonics = 0.45f;
    t.macro.timbre = 0.55f;
    t.macro.morph = 0.35f;
    t.tone.filter = FilterType::LowPass;
    t.tone.cutoff = 0.75f;
    t.tone.amp_mode = 1;
    t.tone.attack = 0.05f;
    t.tone.release = 0.25f;
    t.level = 0.65f;
    t.pan = -0.2f;
    t.send_reverb = 0.2f;
    t.mix_group = 1;
    p.tracks.push_back(t);

    Clip& c = add_placed_clip(0, bar);
    for (Tick pos = 0; pos < bar; pos += beat) {
      push_note(c, pos, beat / 2, uint8_t(60 + ((pos / beat) % 4) * 2), 96);
      push_note(c, pos, beat / 2, uint8_t(64 + ((pos / beat) % 4) * 2), 84);
    }
    c.sort();
  }

  // Track 1: Sampler (Single)
  {
    Track t;
    t.name = "Sampler";
    t.instrument = InstrumentType::Sampler;
    t.voices = 4;
    t.sampler.mode = SamplerMode::Single;
    t.sampler.sample = assets.single_wav;
    t.sampler.root = 60;
    t.tone.attack = 0.02f;
    t.tone.release = 0.2f;
    t.level = 0.60f;
    t.pan = 0.2f;
    t.send_delay = 0.15f;
    t.mix_group = 1;
    p.tracks.push_back(t);

    Clip& c = add_placed_clip(1, bar);
    for (Tick pos = 0; pos < bar; pos += beat) {
      push_note(c, pos, beat * 3 / 4, uint8_t(57 + ((pos / beat) % 3) * 3), 95);
    }
    c.sort();
  }

  // Track 2: Slicer (SamplerMode::Slice)
  {
    Track t;
    t.name = "Slicer";
    t.instrument = InstrumentType::Sampler;
    t.voices = 2;
    t.sampler.mode = SamplerMode::Slice;
    t.sampler.sample = assets.slice_wav;
    t.sampler.root = 60;
    t.sampler.slices = 8;
    t.sampler.slice_transients = false;
    t.tone.release = 0.1f;
    t.level = 0.60f;
    t.pan = -0.35f;
    t.mix_group = 2;
    p.tracks.push_back(t);

    Clip& c = add_placed_clip(2, bar);
    int idx = 0;
    for (Tick pos = 0; pos < bar; pos += step * 2) {
      push_note(c, pos, step * 2, uint8_t(60 + (idx % 8)), 100);
      ++idx;
    }
    c.sort();
  }

  // Track 3: Drum Kit (SamplerMode::Kit)
  {
    Track t;
    t.name = "Drums";
    t.instrument = InstrumentType::Sampler;
    t.voices = 6;
    t.sampler.mode = SamplerMode::Kit;
    for (size_t i = 0; i < assets.kit_wavs.size(); ++i) {
      t.sampler.kit[i].sample = assets.kit_wavs[i];
      t.sampler.kit[i].level = 0.9f;
    }
    t.sampler.kit[2].choke = 1;
    t.sampler.kit[3].choke = 1;
    t.level = 0.75f;
    t.mix_group = 2;
    p.tracks.push_back(t);

    Clip& c = add_placed_clip(3, bar);
    int step_idx = 0;
    for (Tick pos = 0; pos < bar; pos += step) {
      if (step_idx % 4 == 0) push_note(c, pos, step, kKitFirstNote + 0, 110);  // Kick
      if (step_idx % 4 == 2) push_note(c, pos, step, kKitFirstNote + 1, 100);  // Snare
      push_note(c, pos, step / 2, uint8_t(kKitFirstNote + ((step_idx % 2 == 0) ? 2 : 3)), 80);  // Hats
      ++step_idx;
    }
    c.sort();
  }

  // Track 4: Multisampler (SamplerMode::Multi)
  {
    Track t;
    t.name = "Multi";
    t.instrument = InstrumentType::Sampler;
    t.voices = 4;
    t.sampler.mode = SamplerMode::Multi;
    t.sampler.preset = assets.sfz_preset;
    t.tone.attack = 0.04f;
    t.tone.release = 0.25f;
    t.level = 0.55f;
    t.pan = 0.35f;
    t.send_chorus = 0.25f;
    t.mix_group = 1;
    p.tracks.push_back(t);

    Clip& c = add_placed_clip(4, bar);
    const uint8_t chord[3] = {48, 60, 72};  // hits all 3 SFZ zones!
    for (int k = 0; k < 3; ++k) push_note(c, 0, bar / 2, chord[k], 90);
    if (bar >= beat * 2) {
      for (int k = 0; k < 3; ++k) push_note(c, bar / 2, bar / 2, uint8_t(chord[k] + 2), 88);
    }
    c.sort();
  }

  // Track 5: Grain (SamplerMode::Grain)
  {
    Track t;
    t.name = "Grain";
    t.instrument = InstrumentType::Sampler;
    t.voices = 3;
    t.sampler.mode = SamplerMode::Grain;
    t.sampler.sample = assets.grain_wav;
    t.sampler.root = 60;
    t.sampler.grain_position = 0.35f;
    t.sampler.grain_size = 0.25f;
    t.sampler.grain_density = 0.50f;
    t.sampler.grain_spray = 0.15f;
    t.sampler.grain_spread = 0.4f;
    t.tone.attack = 0.08f;
    t.tone.release = 0.35f;
    t.level = 0.50f;
    t.send_reverb = 0.3f;
    t.mix_group = 1;
    p.tracks.push_back(t);

    Clip& c = add_placed_clip(5, bar);
    push_note(c, 0, bar, 60, 92);
    push_note(c, 0, bar, 67, 82);
    c.sort();
  }

  return p;
}

// ---------------------------------------------------------------------------
// OfflineEngineDriver
// ---------------------------------------------------------------------------

OfflineEngineDriver::OfflineEngineDriver(const HarnessConfig& cfg)
    : cfg_(cfg), engine_(cfg.max_voices, cfg.max_synth_voices) {
  engine_.set_master_bypass(cfg_.master_bypass);
  if (cfg_.enable_observer) {
    engine_.set_observer(&recorder_);
  }
  if (cfg_.worker_threads > 0) {
    engine_.start_workers(std::min(cfg_.worker_threads, 3));
  }
}

void OfflineEngineDriver::set_observer_enabled(bool enabled) {
  cfg_.enable_observer = enabled;
  engine_.set_observer(enabled ? &recorder_ : nullptr);
}

void OfflineEngineDriver::load_factory_samples(const std::string& prefix) {
  for (int i = 0; i < kNumFactoryFiles; ++i) {
    const auto& f = kFactoryFiles[i];
    std::string err;
    auto decoded = decode_sample(f.data, f.size, f.name, err);
    if (decoded) {
      samples_[prefix + f.name] = std::move(decoded);
    }
  }
}

const SampleData* OfflineEngineDriver::register_sample(const std::string& path,
                                                       std::shared_ptr<const SampleData> sample) {
  const SampleData* raw = sample.get();
  samples_[path] = std::move(sample);
  return raw;
}

const SampleData* OfflineEngineDriver::register_synthetic_sine(const std::string& path, int frames,
                                                               float freq_hz, float amplitude) {
  auto pcm = make_sine_stereo(frames, freq_hz, amplitude, Engine::kSampleRate, std::min(128, frames / 4));
  return register_sample(path, make_sample_data(path, pcm, 2));
}

const Multisample* OfflineEngineDriver::register_synthetic_multisample(const std::string& preset_path) {
  const std::string dir = [&]() -> std::string {
    const auto slash = preset_path.find_last_of('/');
    return slash == std::string::npos ? std::string() : preset_path.substr(0, slash + 1);
  }();

  register_sample(dir + "zone_low.wav",
                  make_sample_data("zone_low.wav", make_multisample_zone_audio(24000, 130.81f), 2));
  register_sample(dir + "zone_mid.wav",
                  make_sample_data("zone_mid.wav", make_multisample_zone_audio(24000, 261.63f), 2));
  register_sample(dir + "zone_high.wav",
                  make_sample_data("zone_high.wav", make_multisample_zone_audio(24000, 523.25f), 2));

  const std::string sfz_text =
      "<global>\n"
      "ampeg_attack=0.004\n"
      "ampeg_decay=0.3\n"
      "ampeg_sustain=70\n"
      "ampeg_release=0.12\n"
      "<region> sample=zone_low.wav lokey=0 hikey=53 pitch_keycenter=48\n"
      "<region> sample=zone_mid.wav lokey=54 hikey=66 pitch_keycenter=60\n"
      "<region> sample=zone_high.wav lokey=67 hikey=127 pitch_keycenter=72\n";

  auto multi = std::make_shared<Multisample>();
  std::string err;
  if (!read_sfz(sfz_text, dir, *multi, err)) return nullptr;
  const Multisample* raw = multi.get();
  multisamples_[preset_path] = std::move(multi);
  return raw;
}

const SampleData* OfflineEngineDriver::find_sample(const std::string& path) const {
  auto it = samples_.find(path);
  return it == samples_.end() ? nullptr : it->second.get();
}

const Multisample* OfflineEngineDriver::find_multisample(const std::string& path) const {
  auto it = multisamples_.find(path);
  return it == multisamples_.end() ? nullptr : it->second.get();
}

uint64_t OfflineEngineDriver::submit_project(const Project& project,
                                             const SessionGrid* grid,
                                             uint64_t mix_project_generation) {
  const uint64_t rev = ++revision_;
  auto snap = build_snapshot(
      project, cfg_.max_tracks, rev,
      [this](const std::string& path) { return find_sample(path); },
      [this](const std::string& path) { return find_multisample(path); });
  snap->mix_project_generation = mix_project_generation;
  if (grid) project_session(*snap, project, *grid);
  if (!engine_.submit(std::move(snap))) return 0;
  return rev;
}

bool OfflineEngineDriver::wait_for_revision(uint64_t rev, int max_blocks) {
  std::vector<float> scratch(size_t(cfg_.block_size) * 2, 0.0f);
  for (int i = 0; i < max_blocks; ++i) {
    if (engine_.playing_revision() >= rev) return true;
    engine_.render(scratch.data(), cfg_.block_size);
    engine_.collect_garbage();
  }
  return engine_.playing_revision() >= rev;
}

void OfflineEngineDriver::render_single_block(float* out_stereo, int frames) {
  engine_.render(out_stereo, frames);
}

void OfflineEngineDriver::render_blocks(int num_blocks, std::vector<float>* out_stereo,
                                        const BlockHook& before_block,
                                        const BlockHook& after_block) {
  const int bs = std::max(1, cfg_.block_size);
  std::vector<float> buf(size_t(bs) * 2, 0.0f);
  if (out_stereo) out_stereo->reserve(out_stereo->size() + size_t(num_blocks) * size_t(bs) * 2);
  for (int b = 0; b < num_blocks; ++b) {
    if (before_block) before_block(b, buf.data(), bs);
    engine_.render(buf.data(), bs);
    if (after_block) after_block(b, buf.data(), bs);
    if (out_stereo) out_stereo->insert(out_stereo->end(), buf.begin(), buf.end());
  }
  engine_.collect_garbage();
}

void OfflineEngineDriver::render_frames(int total_frames, std::vector<float>& out_stereo,
                                        const BlockHook& before_block,
                                        const BlockHook& after_block) {
  out_stereo.resize(size_t(std::max(0, total_frames)) * 2, 0.0f);
  const int bs = std::max(1, cfg_.block_size);
  int pos = 0;
  int b = 0;
  while (pos < total_frames) {
    const int n = std::min(bs, total_frames - pos);
    float* ptr = &out_stereo[size_t(pos) * 2];
    if (before_block) before_block(b, ptr, n);
    engine_.render(ptr, n);
    if (after_block) after_block(b, ptr, n);
    pos += n;
    ++b;
  }
  engine_.collect_garbage();
}

MixedEngineAssets OfflineEngineDriver::mount_mixed_engine_assets() {
  load_factory_samples("samples/factory/");
  MixedEngineAssets assets;
  assets.single_wav = "samples/synth/single_chord.wav";
  assets.slice_wav = "samples/synth/slice_loop.wav";
  assets.grain_wav = "samples/synth/grain_pad.wav";
  assets.sfz_preset = "samples/synth_multi/keys.sfz";
  assets.kit_wavs = {
      "samples/factory/36 Kick.wav",
      "samples/factory/38 Snare.wav",
      "samples/factory/42 Closed Hat.wav",
      "samples/factory/46 Open Hat Short.wav",
  };

  register_sample(assets.single_wav,
                  make_sample_data("single_chord.wav", make_chord_stereo(48000, 220.0f, 0.45f), 2));
  register_sample(assets.slice_wav,
                  make_sample_data("slice_loop.wav", make_segmented_loop_stereo(96000, 8, 220.0f, 0.45f), 2));
  register_sample(assets.grain_wav,
                  make_sample_data("grain_pad.wav", make_chord_stereo(96000, 196.0f, 0.45f), 2));
  register_synthetic_multisample(assets.sfz_preset);
  return assets;
}

// ---------------------------------------------------------------------------
// HeadlessAppSession
// ---------------------------------------------------------------------------

HeadlessAppSession::HeadlessAppSession(const HarnessConfig& cfg,
                                       bool session_prototype,
                                       bool create_temp_root)
    : cfg_(cfg),
      platform_(create_temp_root, cfg.max_tracks, cfg.max_voices, cfg.block_size),
      app_(std::make_unique<App>(platform_, session_prototype)) {
  canvas_.resize(1024, 768);
}

HeadlessAppSession::~HeadlessAppSession() {
  stop();
}

bool HeadlessAppSession::start() {
  if (started_) return true;
  if (!app_->start()) return false;
  started_ = true;
  if (cfg_.worker_threads > 0) {
    app_->engine().start_workers(std::min(cfg_.worker_threads, 3));
  }
  step_frame(0, 16, nullptr, 2);
  return true;
}

void HeadlessAppSession::stop() {
  if (!started_) return;
  app_->stop();
  started_ = false;
}

bool HeadlessAppSession::step_frame(uint32_t held_buttons, uint64_t advance_ms,
                                    std::vector<float>* out_audio, int audio_blocks) {
  InputState input;
  input.held = held_buttons;
  return step_input(input, advance_ms, out_audio, audio_blocks);
}

bool HeadlessAppSession::step_input(const InputState& input, uint64_t advance_ms,
                                    std::vector<float>* out_audio, int audio_blocks) {
  platform_.advance_ms(advance_ms);
  const bool live = app_->frame(input, canvas_);
  if (audio_blocks > 0) render_audio_blocks(audio_blocks, out_audio);
  return live;
}

bool HeadlessAppSession::tap(uint32_t buttons, int hold_frames, int release_frames,
                             std::vector<float>* out_audio) {
  bool ok = true;
  for (int i = 0; i < hold_frames; ++i) ok &= step_frame(buttons, 16, out_audio, 1);
  for (int i = 0; i < release_frames; ++i) ok &= step_frame(0, 16, out_audio, 1);
  return ok;
}

void HeadlessAppSession::render_audio_blocks(int num_blocks, std::vector<float>* out_audio) {
  if (!platform_.audio_cb || num_blocks <= 0) return;
  const int bs = std::max(1, cfg_.block_size);
  std::vector<float> buf(size_t(bs) * 2, 0.0f);
  if (out_audio) out_audio->reserve(out_audio->size() + size_t(num_blocks) * size_t(bs) * 2);
  for (int i = 0; i < num_blocks; ++i) {
    platform_.audio_cb(platform_.audio_user, buf.data(), bs);
    if (out_audio) out_audio->insert(out_audio->end(), buf.begin(), buf.end());
  }
}

MixedEngineAssets HeadlessAppSession::mount_mixed_engine_assets() {
  platform_.mount_factory_samples("samples/factory/");
  MixedEngineAssets assets;
  assets.single_wav = "samples/synth/single_chord.wav";
  assets.slice_wav = "samples/synth/slice_loop.wav";
  assets.grain_wav = "samples/synth/grain_pad.wav";
  assets.sfz_preset = "samples/synth_multi/keys.sfz";
  assets.kit_wavs = {
      "samples/factory/36 Kick.wav",
      "samples/factory/38 Snare.wav",
      "samples/factory/42 Closed Hat.wav",
      "samples/factory/46 Open Hat Short.wav",
  };
  platform_.mount_synthetic_wav(assets.single_wav, make_chord_stereo(48000, 220.0f, 0.45f));
  platform_.mount_synthetic_wav(assets.slice_wav, make_segmented_loop_stereo(96000, 8, 220.0f, 0.45f));
  platform_.mount_synthetic_wav(assets.grain_wav, make_chord_stereo(96000, 196.0f, 0.45f));
  platform_.mount_synthetic_sfz(assets.sfz_preset, "samples/synth_multi/");
  return assets;
}

}  // namespace twill::headless
