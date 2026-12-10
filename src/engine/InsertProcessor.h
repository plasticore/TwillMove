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
           bus_threshold_db == o.bus_threshold_db && bus_attack == o.bus_attack;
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
  void process(float* io, int frames) noexcept {
    if (frames <= 0 || !active()) return;
    pristine_ = false;
    for (int i = 0; i < frames; ++i) {
      const float l = io[2 * i], r = io[2 * i + 1];
      float a = l, b = r;
      current_.frame(a, b);
      if (phase_ < kFadeFrames) {
        float c = l, d = r;
        next_.frame(c, d);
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

    void reset(const InsertPlan& p) noexcept { *this = {}; plan = p; }

    bool history() const noexcept {
      return low[0] != 0. || low[1] != 0. || wide[0] != 0. || wide[1] != 0. ||
          peak_env != 0.f || gain != 1.f || bus.fast_db != 0 || bus.slow_db != 0;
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
      const int k = int(index);
      const float y = plan.fraction_gain[k];
      float g = y + float(index - k) * (plan.fraction_gain[k + 1] - y);
      unsigned oct = unsigned(exponent - 1);
      for (std::size_t bit = 0; oct; ++bit, oct >>= 1u)
        if (oct & 1u) g *= plan.octave_gain[bit];
      return g;
    }

    void frame(float& l, float& r) noexcept {
      if (plan.type == InsertFxType::EQ) { l = eq(l, 0); r = eq(r, 1); return; }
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
