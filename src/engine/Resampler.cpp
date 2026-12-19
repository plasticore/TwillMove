#include "engine/Resampler.h"
#include "engine/Sample.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace twill {

namespace {
constexpr double kPi = 3.14159265358979323846;

// The Kaiser window's I0, by its series.
double bessel_i0(double x) {
  double sum = 1, term = 1;
  for (int k = 1; k < 32; ++k) {
    term *= (x / (2 * k)) * (x / (2 * k));
    sum += term;
    if (term < sum * 1e-12) break;
  }
  return sum;
}
}  // namespace

void Resampler::reset(int in_rate, int out_rate) {
  in_rate_ = std::max(1, in_rate);
  out_rate_ = std::max(1, out_rate);
  step_ = double(in_rate_) / double(out_rate_);
  // Cutoff, as a fraction of the input's Nyquist: below the output's when going down, with room for
  // the filter's slope (about 20 kHz at 44.1 kHz out).
  const double cutoff = std::min(1.0, 1.0 / step_) * 0.91;
  const double beta = 8.0, norm = bessel_i0(beta);
  const int taps = 2 * kHalfTaps;
  table_.assign(size_t(kPhases + 1) * size_t(taps), 0.0f);
  for (int p = 0; p <= kPhases; ++p) {
    const double frac = double(p) / kPhases;  // the output point, this far past input frame 0
    float* row = &table_[size_t(p) * size_t(taps)];
    double sum = 0;
    for (int k = 0; k < taps; ++k) {
      const double x = double(k - (kHalfTaps - 1)) - frac;  // tap k's input frame, from the point
      const double s = x == 0 ? 1.0 : std::sin(kPi * cutoff * x) / (kPi * cutoff * x);
      const double w = x / kHalfTaps;
      const double win = std::fabs(w) >= 1 ? 0.0 : bessel_i0(beta * std::sqrt(1 - w * w)) / norm;
      row[k] = float(s * win);
      sum += s * win;
    }
    for (int k = 0; k < taps; ++k) row[k] = float(row[k] / sum);  // unity gain at every phase
  }
  // Room for what one block can ask for, at most, plus the taps; it grows if a block is longer.
  in_.assign(size_t(8192 + 2 * taps + kChunk) * 2, 0.0f);
  have_ = size_t(kHalfTaps);  // silence before the start
  pos_ = double(kHalfTaps - 1);
}

void Resampler::process(float* out, int frames, Pull pull, void* user) {
  const int taps = 2 * kHalfTaps;
  for (int i = 0; i < frames; ++i) {
    const size_t base = size_t(pos_);  // the input frame at or before the point
    // Each tap from base - (kHalfTaps - 1) to base + kHalfTaps must be in hand.
    while (base + size_t(kHalfTaps) >= have_) {
      if ((have_ + kChunk) * 2 > in_.size()) in_.resize((have_ + kChunk) * 2 * 2, 0.0f);  // a very long block
      pull(user, &in_[have_ * 2], kChunk);
      have_ += size_t(kChunk);
    }
    const double f = (pos_ - double(base)) * kPhases;
    const int p = std::min(kPhases - 1, int(f));
    const float t = float(f - p);
    const float* r0 = &table_[size_t(p) * size_t(taps)];
    const float* r1 = r0 + taps;
    const float* x = &in_[(base - size_t(kHalfTaps - 1)) * 2];
    float l = 0, r = 0;
    for (int k = 0; k < taps; ++k) {
      const float c = r0[k] + (r1[k] - r0[k]) * t;
      l += c * x[2 * k];
      r += c * x[2 * k + 1];
    }
    out[2 * i] = l;
    out[2 * i + 1] = r;
    pos_ += step_;
  }
  // Drop what no tap will need again, keeping kHalfTaps frames of history.
  const size_t base = size_t(pos_);
  if (base > size_t(kHalfTaps)) {
    const size_t drop = base - size_t(kHalfTaps - 1);
    std::memmove(in_.data(), in_.data() + drop * 2, (have_ - drop) * 2 * sizeof(float));
    have_ -= drop;
    pos_ -= double(drop);
  }
}

std::vector<float> Resampler::time_stretch_ola(const SampleData& src, int begin, int end, int target_frames) {
  if (target_frames <= 0 || src.frames <= 0) return {};
  begin = std::clamp(begin, 0, src.frames);
  end = std::clamp(end, 0, src.frames);
  const int src_len = end - begin;
  if (src_len <= 0) return std::vector<float>(size_t(target_frames) * 2, 0.0f);

  constexpr int kWin = 1024;
  constexpr int kHop = 512;
  constexpr int kSearch = 128;

  std::vector<float> win(kWin);
  for (int i = 0; i < kWin; ++i) {
    win[size_t(i)] = 0.5f * (1.0f - float(std::cos(2.0 * kPi * double(i) / double(kWin))));
  }

  std::vector<float> out(size_t(target_frames) * 2, 0.0f);
  std::vector<float> norm(size_t(target_frames), 0.0f);

  const double ratio = double(src_len) / double(target_frames);
  const int num_hops = (target_frames + kHop - 1) / kHop;
  int prev_src_pos = begin;

  for (int h = 0; h < num_hops; ++h) {
    const int out_pos = h * kHop;
    const int nominal = begin + int(std::llround(double(out_pos) * ratio));
    int best_src = std::clamp(nominal, begin, std::max(begin, end - 1));

    if (h > 0 && src_len > kWin) {
      const int max_start = end - kWin;
      const int s_lo = std::clamp(nominal - kSearch, begin, max_start);
      const int s_hi = std::clamp(nominal + kSearch, begin, max_start);
      const int ref_start = std::clamp(prev_src_pos + kHop, begin, max_start);
      float best_corr = -1e30f;
      best_src = std::clamp(nominal, begin, max_start);

      for (int cand = s_lo; cand <= s_hi; ++cand) {
        float corr = 0.0f;
        for (int i = 0; i < kHop; ++i) {
          const float rl = src.left(ref_start + i);
          const float rr = src.right(ref_start + i);
          const float cl = src.left(cand + i);
          const float cr = src.right(cand + i);
          corr += rl * cl + rr * cr;
        }
        if (corr > best_corr) {
          best_corr = corr;
          best_src = cand;
        }
      }
    }

    for (int i = 0; i < kWin; ++i) {
      const int oi = out_pos + i;
      if (oi >= target_frames) break;
      const int si = best_src + i;
      if (si < begin || si >= end) break;
      const float w = win[size_t(i)];
      out[size_t(oi) * 2] += src.left(si) * w;
      out[size_t(oi) * 2 + 1] += src.right(si) * w;
      norm[size_t(oi)] += w;
    }
    prev_src_pos = best_src;
  }

  for (int i = 0; i < target_frames; ++i) {
    const float n = norm[size_t(i)];
    if (n > 1e-6f) {
      const float inv = 1.0f / n;
      out[size_t(i) * 2] *= inv;
      out[size_t(i) * 2 + 1] *= inv;
    }
  }
  return out;
}

}  // namespace twill
