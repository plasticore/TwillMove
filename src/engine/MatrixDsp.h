#pragma once
#include "model/Matrix.h"
namespace twill {
struct MatrixOsc {
  float phase = 0, value = 0;
  uint32_t cycle = 0;
  static float noise(uint32_t x) {
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return float(x >> 8) / 8388608.f - 1;
  }
  void advance(const MatrixLfo& l, float dt, float hz, uint32_t seed, double song = -1) {
    if (song >= 0) {
      const double integral = std::floor(song);
      phase = float(song - integral);
      cycle = uint32_t(uint64_t(integral));
    } else {
      phase += dt * hz;
      if (phase >= 1) {
        phase -= 1;
        ++cycle;
      }
    }
    float p = phase + l.phase;
    auto k = cycle + seed;
    if (p >= 1) {
      p -= 1;
      k++;
    }
    const float x = matrix_wave(l, p, l.shape >= 6 ? noise(k) : 0, l.shape == 7 ? noise(k + 1) : 0);
    value += (x - value) * (l.smooth > 0 ? dt / (dt + .2f * l.smooth * l.smooth) : 1.f);
  }
};
struct MatrixFrame {
  MatrixOsc osc[3]{};
  float src[MCount]{};
  float rate = 1, amount = 1, hz[3]{};
  void controls(const Matrix& m, const std::array<float, 6>& axes) {
    src[MBend] = axes[0];
    src[MWheel] = std::max(0.f, axes[1]);
    for (int j = 0; j < kMatrixMacros; ++j)
      src[MMacro1 + j] = std::clamp(m.macro[size_t(j)] + axes[size_t(2 + j)], -1.f, 1.f);
    rate = amount = 1;
    for (const auto& a : m.routes)
      if (!a.bypass) {
        if (a.dest == MXRate) rate += a.depth * src[a.source];
        if (a.dest == MXDepth) amount += a.depth * src[a.source];
      }
    rate = std::clamp(rate, .05f, 3.f);
    amount = std::clamp(amount, 0.f, 2.f);
  }
};
struct MatrixVoice {
  MatrixOsc osc[3]{};
  float src[MCount]{}, held[2]{}, time[2]{};
  uint32_t seed = 0;
  uint8_t lfo_tick = 0;
  float phase[3]{};
  float elapsed = 0;
  void trigger(const Matrix& m, bool legato, float rnd) {
    if (!legato) {
      *this = {};
      seed = uint32_t((rnd + 1) * 8388608.f);
      src[MRandom] = rnd;
    }
    for (int j = 0; j < 2; j++)
      if (m.env[j].retrigger) time[j] = held[j] = 0;
  }
  void step(const Matrix& m, unsigned mask, const MatrixFrame& frame, float dt, float age, float release,
            float amp, float velocity, float key) {
    src[MAmp] = amp;
    src[MVelocity] = velocity;
    src[MKey] = key;
    for (int i = MWheel; i < MCount; i++) src[i] = frame.src[i];
    for (int j = 0; j < 2; j++)
      if (mask & (1u << (MEnv1 + j))) {
        const auto& e = m.env[j];
        float& t = time[j];
        if (e.mode == 2 && t >= e.attack + e.decay) t = std::fmod(t, e.attack + e.decay);
        float x = 0;
        if (release >= 0 && e.mode != 1)
          x = held[j] * std::max(0.f, 1 - release / e.release);
        else {
          const float s = e.mode == 0 ? e.sustain : 0;
          held[j] = x = t < e.attack ? t / e.attack : std::max(s, 1 - (1 - s) * (t - e.attack) / e.decay);
        }
        src[MEnv1 + j] = matrix_curve(x, e.curve);
        t += dt;
      }
    // Envelopes run at 4 kHz. Slow oscillators share a 1 kHz control clock.
    if (lfo_tick++ % 4) return;
    for (int j = 0; j < 3; j++)
      if (mask & (1u << (MLfo1 + j))) {
        const auto& l = m.lfo[j];
        if (l.retrigger) {
          osc[j].advance(l, 4 * dt, frame.hz[j], seed + 12347 * j);
        }
        const auto& o = l.retrigger ? osc[j] : frame.osc[j];
        phase[j] = o.phase;
        float x = o.value;
        if (l.unipolar) x = .5f + .5f * x;
        float fade = age < l.delay ? 0.f : l.fade > 0 ? std::min(1.f, (age - l.delay) / l.fade) : 1.f;
        src[MLfo1 + j] = x * fade * (j ? 1 : frame.amount);
      }
  }
};
}  // namespace twill
