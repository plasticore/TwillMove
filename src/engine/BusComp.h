// Stereo feedback bus compressor. Float32 audio; two linked control capacitors, no lookahead.
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>

namespace twill {

// Construct once, on the snapshot producer (never in render). Both hot log/antilog
// curves interpolate one octave; their storage is shared by all three possible buses.
struct BusCompCurves {
  static constexpr int kSize = 32;
  static constexpr float kDbOctave = 6.020599913f;
  std::array<float, kSize+1> log_mant{}, octave_gain{}, knee_db{}, knee_norm{};

  BusCompCurves() noexcept {
    for (int i = 0; i <= kSize; ++i) {
      const double t = double(i) / kSize;
      log_mant[i] = float(20 * std::log10(1+t));
      octave_gain[i] = float(std::exp2(-t));
      // Standard *input-referred* 6 dB parabolic knee at 3:1:
      // z = input_dB - T + 3, GR = z²/18, sensed output plus 3 = z - GR.
      // Invert the monotonic knee, so the feedback detector joins at T-3 and T+1.
      const double u = 4*t, z = 2*u/(1 + std::sqrt(1 - 2*u/9));
      knee_db[i] = float(z-u);
      knee_norm[i] = float(1 - z/9);  // inverse loop gain; 1 ... 1/3
    }
  }
  static float lerp(const std::array<float, kSize+1>& table, int i, float f) noexcept {
    return table[i] + f * (table[i+1] - table[i]);
  }
  // Called only for finite normal floats above the knee floor (minimum ~0.011).
  float peak_db(float peak) const noexcept {
    static_assert(sizeof(float)==4 && std::numeric_limits<float>::is_iec559, "Float32 DSP");
    uint32_t bits; std::memcpy(&bits, &peak, sizeof bits);
    const int octave = int(bits >> 23) - 127;
    const int segment = int((bits >> 18) & 31u);
    return octave*kDbOctave + lerp(log_mant, segment, float(bits & 0x3ffffu) / 262144.f);
  }
  float gain_for(float gr) const noexcept {
    const float oct = gr / kDbOctave;
    const int whole = int(oct);
    const float ix = (oct - whole) * kSize;
    // Exact binary scale 2^-whole; no transcendental or libm call per frame.
    const uint32_t bits = whole < 127 ? uint32_t(127-whole) << 23 :
                          whole <= 149 ? uint32_t(1) << (149-whole) : 0;
    float scale; std::memcpy(&scale, &bits, sizeof scale);
    return scale * lerp(octave_gain, int(ix), ix - int(ix));
  }
};

struct BusCompState {
  float fast_db = 0, slow_db = 0;
  float next(float peak, float dry_floor, float threshold_db, float attack,
             const BusCompCurves& curve) noexcept {
    float target = 0, norm = 1;
    if (peak > dry_floor) {
      // Peak after the last stereo VCA gain, in dB. Negative feedback uses *output*
      // overshoot, not a conventional feed-forward threshold/lookahead detector.
      const float q = curve.peak_db(peak) - threshold_db - std::max(fast_db, slow_db);
      if (q >= 1.f) {
        // Output-domain slope 2: GR=2*(input-GR-T) => output rises 1 dB per 3 dB input.
        target = 2*q; norm = 1.f/3;
      } else if (q > -3.f) {
        const float ix = (q+3.f) * (BusCompCurves::kSize / 4.f);
        const int i = std::min(int(ix), BusCompCurves::kSize-1);
        target = BusCompCurves::lerp(curve.knee_db, i, ix-i);
        norm = BusCompCurves::lerp(curve.knee_norm, i, ix-i);
      }
    }
    // One fast RC with selectable attack and 40 ms recovery. The slow reservoir
    // charges from *actual* reduction over 400 ms and discharges over 5 s: a
    // single transient cannot command a full slow release. Constants at 48 kHz.
    constexpr float fast_release = .0005206977232f;
    constexpr float slow_charge = .00005208197702f, slow_release = .000004166657986f;
    fast_db += norm * (target > fast_db ? attack : fast_release) * (target-fast_db);
    // Do not charge the slow reservoir from the fast RC's own release after a transient.
    const float held = std::min(fast_db, target);
    slow_db += (held > slow_db ? slow_charge : slow_release) * (held-slow_db);
    if (fast_db < 1e-5f) fast_db = 0;
    if (slow_db < 1e-5f) slow_db = 0;
    const float reduction = std::max(fast_db, slow_db);
    return reduction > 0 ? curve.gain_for(reduction) : 1.f;
  }
};

}  // namespace twill
