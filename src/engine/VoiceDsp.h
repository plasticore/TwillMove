// Building blocks for voices: the amp envelope and the filter and drive every instrument shares
// (design §6, "Instruments"). Real-time safe: no allocation, no locks.
#pragma once
#include <algorithm>
#include <cmath>

#include "model/Project.h"
#include "stmlib/dsp/filter.h"

namespace twill {

// ADSR with linear attack and exponential decay and release, updated once per block and ramped
// across it.
class Adsr {
 public:
  enum Stage { kIdle, kDuck, kAttack, kDecay, kRelease };
  static constexpr float kDuckSeconds = 0.003f;  // a retriggered note's dip to silence, at most

  void gate_on() { stage_ = kAttack; }
  // Legato: a releasing envelope goes back to its decay/sustain from where it is.
  void resume() {
    if (stage_ == kRelease && force_release_ == 0) stage_ = kDecay;
  }
  void gate_off() {
    if (stage_ != kIdle) stage_ = kRelease;
  }
  void kill(float seconds) {  // a fast release, for chokes and stolen voices
    if (stage_ == kIdle) return;
    stage_ = kRelease;
    force_release_ = seconds;
  }
  void reset() {
    stage_ = kIdle;
    level_ = 0;
    force_release_ = 0;
  }
  // A new note on a sounding voice: attack from zero, after a straight dip from the current level
  // (3 ms from full), so it doesn't click.
  void retrigger() {
    const float was = level_;
    reset();
    if (was > 1e-4f) {
      level_ = was;
      stage_ = kDuck;
    } else {
      stage_ = kAttack;
    }
  }
  bool idle() const { return stage_ == kIdle; }
  float level() const { return level_; }

  // Advances `n` samples; returns the level at the start of the block (ramp from it to level()).
  float advance(const ToneSettings& t, int n, float sample_rate) {
    const float start = level_;
    const float dt = n / sample_rate;
    // Cache only the coefficient, never the envelope level. Locks and modulation
    // can change times at every grid boundary, including during a forced release.
    if (stage_ >= kAttack) {
      const float time = stage_ == kAttack ? t.attack : stage_ == kDecay ? t.decay : t.release;
      if (stage_ != cached_stage_ || time != time_ || dt != dt_ || force_release_ != forced_) {
        cached_stage_ = stage_;
        time_ = time;
        dt_ = dt;
        forced_ = force_release_;
        if (stage_ == kAttack) {
          coefficient_ = dt / std::max(1e-4f, env_seconds(time));
        } else {
          const float seconds = stage_ == kRelease && forced_ > 0 ? forced_ : env_seconds(time);
          coefficient_ = std::exp(-4.6f * dt / seconds);
        }
      }
    }
    switch (stage_) {
      case kIdle:
        break;
      case kDuck:
        level_ -= dt / kDuckSeconds;
        if (level_ <= 0) {
          level_ = 0;
          stage_ = kAttack;
        }
        break;
      case kAttack: {
        level_ += coefficient_;
        if (level_ >= 1) {
          level_ = 1;
          stage_ = kDecay;
        }
        break;
      }
      case kDecay: {
        // Towards the sustain level, about 99% of the way in the decay time.
        const float k = coefficient_;
        level_ = t.sustain + (level_ - t.sustain) * k;
        break;
      }
      case kRelease: {
        level_ *= coefficient_;
        if (level_ < 1e-4f) {
          level_ = 0;
          stage_ = kIdle;
          force_release_ = 0;
        }
        break;
      }
    }
    return start;
  }

 private:
  Stage stage_ = kIdle, cached_stage_ = kIdle;
  float time_ = 0, dt_ = 0, forced_ = 0, coefficient_ = 0;
  float level_ = 0;
  float force_release_ = 0;
};

// tanh, within 0.0001 of it (a [7/6] Pade approximant, which reaches 1 at about 4.97): std::tanh
// costs a voice on a handheld's CPU as much as everything else it does put together.
inline float fast_tanh(float x) {
  const float x2 = x * x;
  const float v = x * (135135.0f + x2 * (17325.0f + x2 * (378.0f + x2))) /
                  (135135.0f + x2 * (62370.0f + x2 * (3150.0f + 28.0f * x2)));
  return std::max(-1.0f, std::min(1.0f, v));
}

// Filter (state-variable, 12 dB/octave) and drive, on a stereo pair. Low + high-pass runs a second
// pair of filters after the first, both at a Q of 0.707 (no resonance), so a cutoff left at its end
// leaves its side flat.
class ToneStage {
 public:
  void reset() {
    for (auto& f : svf_) f.Init();
    for (auto& f : hp_) f.Init();
    rate_ = 0;
    mono_history_ = true;
  }
  void set(const ToneSettings& t, float sample_rate) {
    if (drive_ != t.drive) {
      drive_ = t.drive;
      if (drive_ > 0.001f) {
        gain_ = 1 + drive_ * 9;
        makeup_ = 1.0f / std::tanh(gain_);
      }
    }
    if (type_ == t.filter && rate_ == sample_rate && cutoff_ == t.cutoff &&
        hp_cutoff_ == t.hp_cutoff && resonance_ == t.resonance) return;
    if (resonance_ != t.resonance) {
      resonance_ = t.resonance;
      q_ = 0.5f * std::pow(40.0f, t.resonance);
    }
    rate_ = sample_rate;
    cutoff_ = t.cutoff;
    hp_cutoff_ = t.hp_cutoff;
    type_ = t.filter;
    if (type_ == FilterType::Off) return;
    const float f = std::min(0.45f, cutoff_hz(t.cutoff) / sample_rate);
    if (type_ == FilterType::LowHighPass) {
      const float hf = std::min(0.45f, cutoff_hz(t.hp_cutoff) / sample_rate);
      for (auto& s : svf_) s.set_f_q<stmlib::FREQUENCY_FAST>(f, 0.7071f);
      for (auto& s : hp_) s.set_f_q<stmlib::FREQUENCY_FAST>(hf, 0.7071f);
      return;
    }
    if (type_ == FilterType::LowPass24) {
      const float q24 = std::max(0.7071f, std::sqrt(q_));
      for (auto& s : svf_) s.set_f_q<stmlib::FREQUENCY_FAST>(f, q24);
      for (auto& s : hp_) s.set_f_q<stmlib::FREQUENCY_FAST>(f, q24);
      return;
    }
    const float q = q_;  // 0.5 to 20
    for (auto& s : svf_) s.set_f_q<stmlib::FREQUENCY_FAST>(f, q);
  }
  // Engine resets the filters before starting any stereo sampler. A synth
  // reusing a sampler voice can still have unequal tails, so keep both channels
  // in that case until the next reset.
  void process(float* l, float* r, int n, bool synth = false) {
    mono_history_ &= synth;
    if (type_ == FilterType::Off && drive_ <= 0.001f) return;
    channel(l, n, 0);
    if (mono_history_) std::copy_n(l, n, r);
    else channel(r, n, 1);
  }

 private:
  void channel(float* x, int n, int c) {
    auto& s = svf_[c];
    switch (type_) {
      case FilterType::LowPass:
        for (int i = 0; i < n; ++i) x[i] = s.Process<stmlib::FILTER_MODE_LOW_PASS>(x[i]);
        break;
      case FilterType::BandPass:
        for (int i = 0; i < n; ++i) x[i] = s.Process<stmlib::FILTER_MODE_BAND_PASS_NORMALIZED>(x[i]);
        break;
      case FilterType::HighPass:
        for (int i = 0; i < n; ++i) x[i] = s.Process<stmlib::FILTER_MODE_HIGH_PASS>(x[i]);
        break;
      case FilterType::LowHighPass:
        for (int i = 0; i < n; ++i)
          x[i] = hp_[c].Process<stmlib::FILTER_MODE_HIGH_PASS>(s.Process<stmlib::FILTER_MODE_LOW_PASS>(x[i]));
        break;
      case FilterType::LowPass24:
        for (int i = 0; i < n; ++i)
          x[i] = hp_[c].Process<stmlib::FILTER_MODE_LOW_PASS>(svf_[c].Process<stmlib::FILTER_MODE_LOW_PASS>(x[i]));
        break;
      case FilterType::Off:
        break;
    }
    if (drive_ > 0.001f)
      for (int i = 0; i < n; ++i) x[i] = fast_tanh(x[i] * gain_) * makeup_;
  }

  bool mono_history_ = true;
  float gain_ = 1, makeup_ = 1, q_ = 0.5f;
  float rate_ = 0, cutoff_ = 0, hp_cutoff_ = 0, resonance_ = 0;
  stmlib::Svf svf_[2];
  stmlib::Svf hp_[2];  // low + high-pass: the high-pass half
  FilterType type_ = FilterType::Off;
  float drive_ = 0;
};

// 4-point Hermite interpolation.
inline float hermite4(float xm1, float x0, float x1, float x2, float t) {
  const float c = (x1 - xm1) * 0.5f;
  const float v = x0 - x1;
  const float w = c + v;
  const float a = w + v + (x2 - x0) * 0.5f;
  const float b = w + a;
  return ((a * t - b) * t + c) * t + x0;
}

}  // namespace twill
