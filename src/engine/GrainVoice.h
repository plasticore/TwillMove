// SPDX-License-Identifier: GPL-3.0-only
// Fixed pool, interpolated Hann window and overlap compensation adapted from
// Felucca/SLOOP v2.8.5 eng_grain.c. Copyright (C) 2026 Leo Kuroshita, Hügelton
// Instruments. PCM scheduling and ownership integration for Twill Move.
// See Docs/GRAIN_SAMPLER.md for source and license.
#pragma once

#include "engine/Sample.h"
#include <algorithm>
#include <array>
#include <cmath>

namespace twill {

struct GrainVoice {
  static constexpr int kMaxGrains = 4;
  void reset() noexcept { *this = {}; }

  void render(const SampleData& sample, int begin, int end, bool reverse, double rate, float position, float size,
              float density, bool emit, float* left, float* right, int n, float spray = 0, float scatter = 0,
              float spread = 0) noexcept {
    constexpr int sample_rate = 48000;
    const int interval = int(sample_rate / (2.f + 78.f * std::clamp(density, 0.f, 1.f)));
    // Bound pitch excursions; clamp grain duration so every interpolated read stays in the region.
    const double inc = std::clamp(rate, 0.0625, 8.0);
    const int duration = std::min(int(sample_rate * (0.010f + 0.380f * std::clamp(size, 0.f, 1.f))),
                                  int(std::min(1.0 + double(end - begin - 1) / inc, double(sample_rate))));
    constexpr float overlap[kMaxGrains + 1] = {0.f, 1.f, .70710678f, .57735027f, .5f};
    const int count = std::clamp((duration + interval - 1) / interval, 1, kMaxGrains);
    for (int i = 0; i < n; ++i) {
      if (emit && countdown_ <= 0) {
        countdown_ = interval;
        if (duration >= 3) {
          for (auto& g : grains_) {
            if (g.left) continue;
            const auto noise = [this]() {
              seed_ = seed_ * 1664525u + 1013904223u;
              return float(seed_ >> 8) / 8388608.f - 1;
            };
            const double speed =
                scatter == 0 ? inc
                             : std::clamp(inc * std::exp2(std::clamp(scatter, -1.f, 1.f) * noise()), .0625, 8.);
            const float pan = spread == 0 ? 0 : std::clamp(spread, -1.f, 1.f) * noise();
            g.left_gain = 1 - std::max(pan, 0.f);
            g.right_gain = 1 + std::min(pan, 0.f);
            const double travel = std::min(double(end - begin - 1), (duration - 1) * speed);
            const float centre_pos = position + (spray == 0 ? 0 : noise() * spray);
            const double centre = begin + double(std::clamp(centre_pos, 0.f, 1.f)) * (end - begin - 1);
            const double first = std::clamp(centre - travel * .5, double(begin),
                                           std::max(double(begin), double(end - 1) - travel));
            g.pos = first + (reverse ? travel : 0);
            g.step = (reverse ? -1 : 1) * std::min(speed, travel / (duration - 1));
            g.left = duration;
            g.win = 0;
            g.win_step = 64.f / (duration - 1);
            g.gain = overlap[count];
            break;   // bounded overload: skip a spawn, never steal a grain mid-window
          }
        }
      }
      if (countdown_ > 0) --countdown_;
      float l = 0, r = 0;
      for (auto& g : grains_) {
        if (!g.left) continue;
        const double pos = std::clamp(g.pos, double(begin), double(end - 1));
        const int a = int(pos), b = std::min(end - 1, a + 1);
        const float frac = float(pos - a);
        const int w = std::min(63, int(g.win));
        const float hann = g.left == 1 ? 0.f :
            (window_[w] + (window_[w + 1] - window_[w]) * (g.win - w)) * (1.f / 32767.f);
        const float gain = hann * g.gain;
        const float a_l = sample.left(a), a_r = sample.right(a);
        l += gain * g.left_gain * (a_l + (sample.left(b) - a_l) * frac);
        r += gain * g.right_gain * (a_r + (sample.right(b) - a_r) * frac);
        g.pos += g.step;
        g.win += g.win_step;
        --g.left;
      }
      left[i] = l;
      right[i] = r;
    }
  }

 private:
  uint32_t seed_ = 0x92d68ca2u;
  struct Grain {
    float left_gain = 1, right_gain = 1;
    double pos = 0, step = 0;
    int left = 0;
    float win = 0, win_step = 0, gain = 0;
  };
  std::array<Grain, kMaxGrains> grains_{};
  int countdown_ = 0;
  static constexpr int16_t window_[65] = {
      0, 79, 315, 705, 1247, 1935, 2761, 3719,
      4799, 5990, 7281, 8660, 10114, 11628, 13187, 14778,
      16383, 17989, 19580, 21139, 22653, 24107, 25486, 26777,
      27968, 29048, 30006, 30832, 31520, 32062, 32452, 32688,
      32767, 32688, 32452, 32062, 31520, 30832, 30006, 29048,
      27968, 26777, 25486, 24107, 22653, 21139, 19580, 17989,
      16384, 14778, 13187, 11628, 10114, 8660, 7281, 5990,
      4799, 3719, 2761, 1935, 1247, 705, 315, 79,
      0
  };
};
}  // namespace twill
