#pragma once
#include <array>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <tuple>

namespace twill {
constexpr int kMatrixMacros = 4;
enum MatrixSource : uint8_t {
  MOff,
  MAmp,
  MEnv1,
  MEnv2,
  MLfo1,
  MLfo2,
  MLfo3,
  MVelocity,
  MKey,
  MRandom,
  MWheel,
  MBend,
  MMacro1,
  MMacro2,
  MMacro3,
  MMacro4,
  MCount
};
enum MatrixExtra : uint16_t { MXMix = 501, MXSpray, MXScatter, MXSpread, MXRate, MXDepth };
struct MatrixRoute {
  uint8_t source = 0;
  uint16_t dest = 41;
  float depth = .15f;
  bool bypass = false;
  bool operator==(const MatrixRoute& o) const {
    return std::tie(source, dest, depth, bypass) == std::tie(o.source, o.dest, o.depth, o.bypass);
  }
};
struct MatrixEnv {
  float attack = .01f, decay = .4f, sustain = .4f, release = .3f, curve = 0;
  uint8_t mode = 0;  // ADSR, AD, loop
  bool retrigger = true;
  bool operator==(const MatrixEnv& o) const {
    return std::tie(attack, decay, sustain, release, curve, mode, retrigger) ==
           std::tie(o.attack, o.decay, o.sustain, o.release, o.curve, o.mode, o.retrigger);
  }
};
struct MatrixLfo {
  float hz = 1, phase = 0, delay = 0, fade = 0, width = .3f, smooth = 0;
  uint8_t shape = 0, sync = 0;
  bool retrigger = true, unipolar = false;
  bool operator==(const MatrixLfo& o) const {
    return std::tie(hz, phase, delay, fade, width, smooth, shape, sync, retrigger, unipolar) ==
           std::tie(o.hz, o.phase, o.delay, o.fade, o.width, o.smooth, o.shape, o.sync, o.retrigger, o.unipolar);
  }
};
struct Matrix {
  std::array<MatrixRoute, 8> routes{};
  std::array<MatrixEnv, 2> env{};
  std::array<MatrixLfo, 3> lfo{};
  std::array<float, kMatrixMacros> macro{};
  std::array<std::string, kMatrixMacros> names{{"Macro 1", "Macro 2", "Macro 3", "Macro 4"}};
  float amp_curve = 0;
  bool amp_restart = false;
  bool operator==(const Matrix& o) const {
    return routes == o.routes && env == o.env && lfo == o.lfo && macro == o.macro && names == o.names &&
           amp_curve == o.amp_curve && amp_restart == o.amp_restart;
  }
  unsigned mask() const {
    unsigned flags = 0;
    for (const auto& r : routes)
      if (r.source && r.source < MCount && !r.bypass) flags |= 1u << r.source;
    return flags;
  }
  bool uses_extended_macros() const {
    if (macro[2] != 0.f || macro[3] != 0.f || names[2] != "Macro 3" || names[3] != "Macro 4") return true;
    for (const auto& r : routes)
      if (r.source == MMacro3 || r.source == MMacro4) return true;
    return false;
  }
};
inline constexpr const char* matrix_sync[] = {"Hz",    "8 bars", "4 bars", "2 bars", "1 bar", "1/2",
                                              "1/4",   "1/8",    "1/16",   "1/32",   "1/4T",  "1/8T",
                                              "1/16T", "1/4D",   "1/8D",   "1/16D"};
inline float matrix_beats(int i, float bar) {
  constexpr float beats[] = {1, 8, 4, 2, 1, 2, 1, .5f, .25f, .125f, 2.f / 3, 1.f / 3, 1.f / 6, 1.5f, .75f, .375f};
  return beats[i] * (i <= 4 ? bar : 1);
}
inline float matrix_curve(float x, float c) { return x + c * x * (1 - x); }
inline float matrix_wave(const MatrixLfo& l, float p, float last, float next) {
  switch (l.shape) {
    case 0:
      return std::sin(6.2831853f * p);
    case 1:
      return 1 - 4 * std::abs(p - .5f);
    case 2:
      return 2 * p - 1;
    case 3:
      return 1 - 2 * p;
    case 4:
      return p < .5f ? 1 : -1;
    case 5:
      return p < l.width ? 1 : -1;
    case 6:
      return last;
    default:
      return last + (next - last) * p * p * (3 - 2 * p);
  }
}
}  // namespace twill
