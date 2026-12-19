// One fixed stereo music insert. prepare_insert runs on the snapshot producer;
// InsertProcessor belongs to the audio thread. No allocation, I/O, or look-ahead.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cmath>
#include <limits>

#include "model/InsertFx.h"
#include "engine/BusComp.h"

namespace twill {

struct InsertContext {
  double beat_phase = -1.0;  // [0, 1) within quarter note while playing, < 0 when stopped
  bool kick_trigger = false; // true on sub-block where any Kit slot 0 (Kick) starts
};

// Empty also represents audible identity (authored bypass, flat EQ, 1:1 comp).
// The model, not this projection, retains all dormant/bypassed parameters.
class InsertPlan {
 public:
  InsertPlan() = default;
  bool bus_only() const noexcept { return type == InsertFxType::BusComp; }
  bool bus_wire() const noexcept { return bus_only() && bus_threshold_db == 0; }
  bool active() const noexcept { return type != InsertFxType::Empty && !bus_wire(); }
  bool operator==(const InsertPlan& o) const noexcept {
    // The tables are a pure function of slope. Re-submitting the same settings must
    // not restart either the signal history or the transition.
    return type == o.type && low == o.low && mid == o.mid && high == o.high &&
           threshold == o.threshold && slope == o.slope &&
           bus_threshold_db == o.bus_threshold_db && bus_attack == o.bus_attack &&
           fx_mode == o.fx_mode && fx_a == o.fx_a && fx_b == o.fx_b &&
           fx_c == o.fx_c && fx_mix == o.fx_mix;
  }

 private:
  friend class InsertProcessor;
  friend InsertPlan prepare_insert(const InsertFxSettings&) noexcept;
  // Only factory-validated finite coefficients/tables can enter a Snapshot.
  InsertFxType type = InsertFxType::Empty;
  float low = 1, mid = 1, high = 1;  // linear band gains
  float threshold = 1, slope = 0;    // linear peak threshold and 1 - 1/ratio
  double inv_threshold = 1;
  const BusCompCurves* bus_curves = nullptr;
  float bus_threshold_db = 0, bus_attack = 0;
  uint8_t fx_mode = 0;
  float fx_a = 0.5f, fx_b = 0.5f, fx_c = 0.f, fx_mix = 1.f;
  float fx_p1 = 0.f, fx_p2 = 0.f, fx_p3 = 0.f;
  static constexpr int kSegments = 16;
  std::array<float, kSegments + 1> fraction_gain{};
  std::array<float, 8> octave_gain{};
};

inline InsertPlan prepare_insert(const InsertFxSettings& s) noexcept {
  InsertPlan p;
  if (!insert_fx_valid(s)) return p;
  if (s.type == InsertFxType::BusComp && s.bus_comp == 0) {
    p.type = s.type;  // hard wire, including the very first sample after COMP reaches zero
    return p;
  }
  if (!s.active()) return p;
  if (s.type == InsertFxType::EQ) {
    if (s.low_db == 0 && s.mid_db == 0 && s.high_db == 0) return p;
    p.type = s.type;
    p.low = std::pow(10.f, s.low_db / 20.f);
    p.mid = std::pow(10.f, s.mid_db / 20.f);
    p.high = std::pow(10.f, s.high_db / 20.f);
  } else if (s.type == InsertFxType::BusComp) {
    static const BusCompCurves curve;  // initialized only on the control thread
    p.type = s.type;
    p.bus_curves = &curve;
    p.bus_threshold_db = -36.f * (float(s.bus_comp) / 100.f);
    p.threshold = std::pow(10.f, (p.bus_threshold_db - 3.f) / 20.f);  // lower knee
    p.bus_attack = -std::expm1(-1.f / (48.f * kBusAttackMs[s.bus_attack]));
  } else if (s.type == InsertFxType::Compressor && s.ratio > 1) {
    p.type = s.type;
    p.threshold = std::pow(10.f, s.threshold_db / 20.f);
    p.inv_threshold = 1. / p.threshold;
    p.slope = 1.f - 1.f / s.ratio;
    // Above threshold, gain = (peak / threshold)^(-slope). Split into an integer
    // octave and a fractional mantissa. Only interpolations/products in the render
    // loop, no per-frame transcendental curves and no high-level saturation.
    for (int i = 0; i <= InsertPlan::kSegments; ++i)
      p.fraction_gain[i] = std::pow(1.f + float(i) / InsertPlan::kSegments, -p.slope);
    for (unsigned i = 0; i < p.octave_gain.size(); ++i)
      p.octave_gain[i] = std::exp2(-double(p.slope) * (1u << i));
  } else if (s.type >= InsertFxType::Duck && s.type <= InsertFxType::DualFilter) {
    p.type = s.type;
    p.fx_mode = s.fx_mode;
    p.fx_a = s.fx_a;
    p.fx_b = s.fx_b;
    p.fx_c = s.fx_c;
    p.fx_mix = s.fx_mix;
    if (s.type == InsertFxType::Duck) {
      p.fx_p1 = -std::expm1(-1.f / (48.f * 2.f));  // 2 ms attack
      const float rel_ms = 45.f + 340.f * s.fx_b;
      p.fx_p2 = -std::expm1(-1.f / (48.f * rel_ms));
    } else if (s.type == InsertFxType::LoFi) {
      p.fx_p1 = std::pow(2.f, 15.f - 12.f * s.fx_a);  // quantization levels
      p.fx_p2 = std::max(0.03f, std::pow(1.f - 0.96f * s.fx_b, 2.f));  // rate step
      const float hz = 20000.f * std::pow(300.f / 20000.f, 1.f - std::clamp(0.5f + 0.5f * s.fx_c, 0.f, 1.f));
      p.fx_p3 = 1.f - std::exp(-6.2831853f * hz / 48000.f);  // LP tone
    } else if (s.type == InsertFxType::Saturator) {
      p.fx_p1 = 1.f + s.fx_a * 10.f;  // drive gain
      p.fx_p2 = 1.f / std::tanh(p.fx_p1);  // makeup
      const float hz = 800.f * std::pow(20000.f / 800.f, s.fx_b);
      p.fx_p3 = 1.f - std::exp(-6.2831853f * hz / 48000.f);
    } else if (s.type == InsertFxType::ModFx) {
      p.fx_p1 = (0.1f * std::pow(60.f, s.fx_a)) / 48000.f;  // LFO phase inc per sample
      p.fx_p2 = s.fx_b;
    } else if (s.type == InsertFxType::DualFilter) {
      const float hpf = 20.f * std::pow(400.f, s.fx_a);
      p.fx_p1 = 1.f - std::exp(-6.2831853f * hpf / 48000.f);
      const float lpf = 120.f * std::pow(20000.f / 120.f, s.fx_b);
      p.fx_p2 = 1.f - std::exp(-6.2831853f * lpf / 48000.f);
      p.fx_p3 = 1.f - std::exp(-6.2831853f * 1000.f / 48000.f);  // 1 kHz tilt split
    }
  }
  return p;
}

class InsertProcessor {
 public:
  static constexpr int kFadeFrames = 240;  // 5 ms at the engine's fixed 48 kHz

  // On replacement/uncertain ownership, make the new source's plan effective at its
  // *first* sample. Within a source, crossfade changes. During a fade, keep only the
  // latest requested setting and start it at the next fade boundary (two cores max).
  void adopt(const InsertPlan& plan, bool hard_reset) noexcept {
    if (hard_reset || plan.bus_wire()) {
      target_ = plan;
      clear();
    } else if (!(target_ == plan)) {
      target_ = plan;
      if (phase_ == kFadeFrames) start_fade();
    }
  }

  bool active() const noexcept { return phase_ < kFadeFrames || current_.plan.active(); }

  // Provenance, not extra DSP. An exact reset, a zero state or a retired bank makes
  // previous audition audio unavailable to the capture path.
  void mark_audition() noexcept { if (active()) recent_audition_ = true; }
  bool audition_history() const noexcept {
    return recent_audition_ && (current_.history() || (phase_ < kFadeFrames && next_.history()));
  }

  void clear() noexcept {
    recent_audition_ = false;
    if (pristine_ && phase_ == kFadeFrames && current_.plan == target_) return;
    current_.reset(target_);
    next_.reset(InsertPlan{});
    phase_ = kFadeFrames;
    pristine_ = true;
  }

  // Interleaved LR, in-place. A settled identity is a true no-touch wire (also for
  // signed zero); a filter with no incoming voices can still have a short local tail.
  void process(float* io, int frames, const InsertContext& ctx = {}) noexcept {
    if (frames <= 0 || !active()) return;
    pristine_ = false;
    const double duck_p2 = ctx.beat_phase >= 0.0 ? std::fmod(ctx.beat_phase * 2.0, 1.0) : -1.0;
    for (int i = 0; i < frames; ++i) {
      const InsertContext frame_ctx{ctx.beat_phase, i == 0 && ctx.kick_trigger};
      const float l = io[2 * i], r = io[2 * i + 1];
      float a = l, b = r;
      current_.frame(a, b, frame_ctx, duck_p2);
      if (phase_ < kFadeFrames) {
        float c = l, d = r;
        next_.frame(c, d, frame_ctx, duck_p2);
        if (++phase_ == kFadeFrames) {
          a = c; b = d;
          current_ = next_;
          if (!(target_ == current_.plan)) start_fade();
        } else {
          const float w = float(phase_) / kFadeFrames;
          a = (1.f - w) * a + w * c;
          b = (1.f - w) * b + w * d;
        }
      }
      io[2 * i] = a; io[2 * i + 1] = b;
      if (!active()) break;  // remaining samples already contain the unmodified input
    }
    if (recent_audition_ && !audition_history()) recent_audition_ = false;
  }

  // Positive dB of compressor attenuation; no implicit makeup gain. Reporting, not a
  // per-sample log. During a type change, weight both dynamics readouts by the blend.
  float gain_reduction_db() const noexcept {
    float g = current_.gain;
    if (phase_ < kFadeFrames) {
      const float w = float(phase_) / kFadeFrames;
      g = (1.f - w) * g + w * next_.gain;
    }
    return g < 1.f ? -20.f * std::log10(std::max(g, std::numeric_limits<float>::min())) : 0.f;
  }

 private:
  struct Core {
    InsertPlan plan{};
    double low[2]{}, wide[2]{};
    float peak_env = 0, gain = 1;
    BusCompState bus;
    float duck_env = 0.f;
    double prev_beat = -1.0;
    float hold_phase = 0.f, hold_l = 0.f, hold_r = 0.f;
    float tone_lp[2]{}, hpf_lp[2]{}, lpf_lp[2]{}, tilt_lp[2]{};
    float mod_phase = 0.f;
    float ap_z[2][4]{};
    float phaser_fb[2]{};
    static constexpr int kModBuf = 512;
    float mod_buf[2][kModBuf]{};
    int mod_pos = 0;

    static float pade_tanh(float x) noexcept {
      if (x < -3.f) return -1.f;
      if (x > 3.f) return 1.f;
      const float x2 = x * x;
      return x * (27.f + x2) / (27.f + 9.f * x2);
    }

    void reset(const InsertPlan& p) noexcept {
      const bool need_mod_buf = p.type == InsertFxType::ModFx || plan.type == InsertFxType::ModFx;
      plan = p;
      low[0] = low[1] = wide[0] = wide[1] = 0.;
      peak_env = 0.f;
      gain = 1.f;
      bus = {};
      duck_env = 0.f;
      prev_beat = -1.0;
      hold_phase = hold_l = hold_r = 0.f;
      tone_lp[0] = tone_lp[1] = 0.f;
      hpf_lp[0] = hpf_lp[1] = 0.f;
      lpf_lp[0] = lpf_lp[1] = 0.f;
      tilt_lp[0] = tilt_lp[1] = 0.f;
      mod_phase = 0.f;
      for (int c = 0; c < 2; ++c)
        for (int s = 0; s < 4; ++s) ap_z[c][s] = 0.f;
      phaser_fb[0] = phaser_fb[1] = 0.f;
      if (need_mod_buf) {
        std::fill_n(mod_buf[0], kModBuf, 0.f);
        std::fill_n(mod_buf[1], kModBuf, 0.f);
      }
      mod_pos = 0;
    }

    bool history() const noexcept {
      return low[0] != 0. || low[1] != 0. || wide[0] != 0. || wide[1] != 0. ||
          peak_env != 0.f || gain != 1.f || bus.fast_db != 0 || bus.slow_db != 0 ||
          duck_env != 0.f || hold_l != 0.f || hold_r != 0.f ||
          tone_lp[0] != 0.f || tone_lp[1] != 0.f ||
          hpf_lp[0] != 0.f || hpf_lp[1] != 0.f ||
          lpf_lp[0] != 0.f || lpf_lp[1] != 0.f ||
          tilt_lp[0] != 0.f || tilt_lp[1] != 0.f ||
          phaser_fb[0] != 0.f || phaser_fb[1] != 0.f;
    }

    float eq(float in, int c) noexcept {
      // Complementary bands: low = LP250(x), middle = LP2500(x)-low, high =
      // x-LP2500(x). Derive both from the same sample; no crossover delay/latency.
      // Constants are 1-exp(-2*pi*f/48000). Keep tiny decaying states out of the
      // denormal range; do not clip the signal at nominal full scale.
      constexpr double a250 = 0.03219525665731726, a2500 = 0.2790959537047836;
      if (!std::isfinite(in)) { low[c] = wide[c] = 0; return 0; }
      low[c] += a250 * (double(in) - low[c]);
      wide[c] += a2500 * (double(in) - wide[c]);
      if (std::abs(low[c]) < 1e-30) low[c] = 0;
      if (std::abs(wide[c]) < 1e-30) wide[c] = 0;
      const double out = double(plan.high) * in + (plan.mid - plan.high) * wide[c] +
                         (plan.low - plan.mid) * low[c];
      // A value outside the sample type is a numerical fault, not a musical limiter.
      return std::abs(out) <= std::numeric_limits<float>::max() ? float(out) : 0.f;
    }

    float comp_gain() const noexcept {
      if (peak_env <= plan.threshold) return 1;
      int exponent;
      const double u = std::frexp(double(peak_env) * plan.inv_threshold, &exponent);
      // x = 2^(exponent-1) * (2*u), 1 <= 2*u < 2. Across all finite float
      // samples and the -48 dB minimum threshold, exponent-1 fits in 8 bits.
      const double index = (2. * u - 1.) * InsertPlan::kSegments;
      const int k = std::clamp(int(index), 0, InsertPlan::kSegments - 1);
      const float y = plan.fraction_gain[k];
      float g = y + float(index - k) * (plan.fraction_gain[k + 1] - y);
      unsigned oct = unsigned(exponent - 1);
      for (std::size_t bit = 0; oct && bit < plan.octave_gain.size(); ++bit, oct >>= 1u)
        if (oct & 1u) g *= plan.octave_gain[bit];
      return g;
    }

    void frame(float& l, float& r, const InsertContext& ctx, double duck_p2 = -1.0) noexcept {
      if (plan.type == InsertFxType::EQ) { l = eq(l, 0); r = eq(r, 1); return; }
      if (plan.type == InsertFxType::Duck) {
        if (!std::isfinite(l)) l = 0;
        if (!std::isfinite(r)) r = 0;
        bool trig = false;
        if (plan.fx_mode == 2) {
          trig = ctx.kick_trigger;
        } else if (plan.fx_mode == 1) {
          if (duck_p2 >= 0.0) {
            trig = (prev_beat >= 0.0 && duck_p2 < prev_beat) || (prev_beat < 0.0 && duck_p2 < 0.05);
            prev_beat = duck_p2;
          } else {
            prev_beat = -1.0;
          }
        } else {
          if (ctx.beat_phase >= 0.0) {
            trig = (prev_beat >= 0.0 && ctx.beat_phase < prev_beat) || (prev_beat < 0.0 && ctx.beat_phase < 0.05);
            prev_beat = ctx.beat_phase;
          } else {
            prev_beat = -1.0;
          }
        }
        if (trig) duck_env = 1.f;
        else duck_env += plan.fx_p2 * (0.f - duck_env);
        if (duck_env < 1e-6f) duck_env = 0.f;
        gain = 1.f - plan.fx_a * duck_env;
        l *= gain; r *= gain;
        return;
      }
      if (plan.type == InsertFxType::LoFi) {
        if (!std::isfinite(l)) l = 0;
        if (!std::isfinite(r)) r = 0;
        hold_phase += plan.fx_p2;
        if (hold_phase >= 1.f) {
          hold_phase -= 1.f;
          hold_l = std::round(l * plan.fx_p1) / plan.fx_p1;
          hold_r = std::round(r * plan.fx_p1) / plan.fx_p1;
        }
        tone_lp[0] += plan.fx_p3 * (hold_l - tone_lp[0]);
        tone_lp[1] += plan.fx_p3 * (hold_r - tone_lp[1]);
        if (std::fabs(tone_lp[0]) < 1e-20f) tone_lp[0] = 0.f;
        if (std::fabs(tone_lp[1]) < 1e-20f) tone_lp[1] = 0.f;
        l = l + plan.fx_mix * (tone_lp[0] - l);
        r = r + plan.fx_mix * (tone_lp[1] - r);
        return;
      }
      if (plan.type == InsertFxType::Saturator) {
        if (!std::isfinite(l)) l = 0;
        if (!std::isfinite(r)) r = 0;
        const float g = plan.fx_p1, mk = plan.fx_p2;
        float x[2] = {l, r};
        for (int c = 0; c < 2; ++c) {
          float w;
          if (plan.fx_mode == 1) {
            w = pade_tanh(x[c] * g * (1.f + 0.2f * std::fabs(x[c]))) * mk;
          } else if (plan.fx_mode == 2) {
            w = std::sin(std::clamp(x[c] * g, -3.f, 3.f) * 1.5707963f);
          } else {
            w = pade_tanh((x[c] + 0.08f * x[c] * x[c]) * g) * mk;
          }
          tone_lp[c] += plan.fx_p3 * (w - tone_lp[c]);
          if (std::fabs(tone_lp[c]) < 1e-20f) tone_lp[c] = 0.f;
          x[c] = x[c] + plan.fx_mix * (tone_lp[c] - x[c]);
        }
        l = x[0]; r = x[1];
        return;
      }
      if (plan.type == InsertFxType::ModFx) {
        if (!std::isfinite(l)) l = 0;
        if (!std::isfinite(r)) r = 0;
        mod_phase += plan.fx_p1;
        if (mod_phase >= 1.f) mod_phase -= 1.f;
        const float s0 = std::sin(6.2831853f * mod_phase);
        const float s1 = std::cos(6.2831853f * mod_phase);
        const float depth = plan.fx_p2;
        float x[2] = {l, r};
        float wet[2] = {l, r};
        if (plan.fx_mode == 1) {
          for (int c = 0; c < 2; ++c) {
            const float lfo = 0.5f + 0.5f * (c ? s1 : s0);
            const float w = 0.04f + 0.51f * depth * lfo;
            const float a = (1.f - w) / (1.f + w);
            float y = std::clamp(x[c] + 0.38f * phaser_fb[c], -4.f, 4.f);
            for (int st = 0; st < 4; ++st) {
              const float ap = a * y + ap_z[c][st];
              ap_z[c][st] = y - a * ap;
              if (std::fabs(ap_z[c][st]) < 1e-20f) ap_z[c][st] = 0.f;
              y = ap;
            }
            phaser_fb[c] = y;
            wet[c] = 0.5f * (x[c] + y);
          }
        } else {
          for (int c = 0; c < 2; ++c) {
            const float mod = c ? s1 : s0;
            const float delay = plan.fx_mode == 2
                                    ? 24.f + 140.f * depth * (0.5f + 0.5f * mod)
                                    : 180.f + 110.f * depth * mod;
            float rpos = float(mod_pos) - delay;
            if (rpos < 0.f) rpos += float(kModBuf);
            const int i0 = int(rpos) & (kModBuf - 1);
            const int i1 = (i0 + 1) & (kModBuf - 1);
            const float frac = rpos - std::floor(rpos);
            const float d = mod_buf[c][i0] + frac * (mod_buf[c][i1] - mod_buf[c][i0]);
            if (plan.fx_mode == 2) {
              mod_buf[c][mod_pos] = std::clamp(x[c] + 0.42f * d, -4.f, 4.f);
            } else {
              mod_buf[c][mod_pos] = x[c];
            }
            wet[c] = d;
          }
        }
        mod_pos = (mod_pos + 1) & (kModBuf - 1);
        l = x[0] + plan.fx_mix * (wet[0] - x[0]);
        r = x[1] + plan.fx_mix * (wet[1] - x[1]);
        return;
      }
      if (plan.type == InsertFxType::DualFilter) {
        if (!std::isfinite(l)) l = 0;
        if (!std::isfinite(r)) r = 0;
        float x[2] = {l, r};
        const bool do_hpf = plan.fx_a > 0.005f;
        const bool do_lpf = plan.fx_b < 0.995f;
        const bool do_tilt = std::abs(plan.fx_c) > 0.005f;
        for (int c = 0; c < 2; ++c) {
          float y = x[c];
          hpf_lp[c] += plan.fx_p1 * (y - hpf_lp[c]);
          if (std::fabs(hpf_lp[c]) < 1e-20f) hpf_lp[c] = 0.f;
          if (do_hpf) y -= hpf_lp[c];
          lpf_lp[c] += plan.fx_p2 * (y - lpf_lp[c]);
          if (std::fabs(lpf_lp[c]) < 1e-20f) lpf_lp[c] = 0.f;
          if (do_lpf) y = lpf_lp[c];
          if (do_tilt) {
            tilt_lp[c] += plan.fx_p3 * (y - tilt_lp[c]);
            if (std::fabs(tilt_lp[c]) < 1e-20f) tilt_lp[c] = 0.f;
            y = tilt_lp[c] * (1.f - 0.5f * plan.fx_c) + (y - tilt_lp[c]) * (1.f + 0.5f * plan.fx_c);
          }
          x[c] = x[c] + plan.fx_mix * (y - x[c]);
        }
        l = x[0]; r = x[1];
        return;
      }
      if (plan.type != InsertFxType::Compressor && !(plan.bus_only() && plan.active())) return;
      if (!std::isfinite(l)) l = 0;
      if (!std::isfinite(r)) r = 0;
      const float peak = std::max(std::fabs(l), std::fabs(r));
      if (plan.bus_only()) {
        gain = bus.next(peak, plan.threshold, plan.bus_threshold_db, plan.bus_attack, *plan.bus_curves);
        l *= gain; r *= gain;
        return;
      }
      // Linked stereo peak detector. Fixed 5 ms attack, 100 ms release (one-pole
      // time constants); no programme-dependent gain, makeup, ceiling or look-ahead.
      constexpr float attack = 0.004157998154890041f, release = 0.0002083116334513635f;
      peak_env += (peak > peak_env ? attack : release) * (peak - peak_env);
      if (peak_env < 1e-30f) peak_env = 0;
      gain = comp_gain();
      l *= gain; r *= gain;
    }
  };

  void start_fade() noexcept {
    if (current_.plan == target_) return;
    if (current_.plan.type == target_.type) {
      // The split filters/detector are independent of gain/threshold/ratio; keep
      // their actual control history rather than cold-starting every knob tick.
      next_ = current_;
      next_.plan = target_;
    } else {
      next_.reset(target_);
    }
    phase_ = 0;
  }

  Core current_{}, next_{};
  InsertPlan target_{};
  int phase_ = kFadeFrames;
  bool pristine_ = true, recent_audition_ = false;
};

}  // namespace twill
