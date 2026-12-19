// Authored per-track performance defaults only. Do not persist latch, input owners,
// generated audio/MIDI notes, transport phase, random state or take receipts.
#pragma once

#include <cstdint>

namespace twill {

enum class PerfArpMode : uint8_t { Off, Up, Down, UpDown, Random, Pattern, kCount };
enum class PerfArpRate : uint8_t { Eighth, Sixteenth, ThirtySecond, kCount };
enum class PerfArpPattern : uint8_t { Pulse, Skip, kCount };
enum class PerfArpChord : uint8_t {
  Off = 0,
  Major = 1,
  Minor = 2,
  LeadMajor = 3,
  LeadMinor = 4,
  Maj7Lead = 5,
  Min7Lead = 6,
  kCount
};

inline bool perf_arp_chord_voice_lead(PerfArpChord c) noexcept {
  return c == PerfArpChord::LeadMajor || c == PerfArpChord::LeadMinor ||
         c == PerfArpChord::Maj7Lead || c == PerfArpChord::Min7Lead;
}

struct PerfArpSettings {
  PerfArpMode mode = PerfArpMode::Off;
  PerfArpRate rate = PerfArpRate::Sixteenth;
  int gate_percent = 50;  // 1..100; a full gate ends exactly at the following grid boundary
  PerfArpPattern pattern = PerfArpPattern::Pulse;
  PerfArpChord chord = PerfArpChord::Off;  // explicit intervals; never quantize the generated third/fifth

  constexpr bool operator==(const PerfArpSettings& o) const noexcept {
    return mode == o.mode && rate == o.rate && gate_percent == o.gate_percent &&
           pattern == o.pattern && chord == o.chord;
  }
  constexpr bool operator!=(const PerfArpSettings& o) const noexcept { return !(*this == o); }
};

constexpr bool perf_arp_valid(const PerfArpSettings& s) noexcept {
  return s.mode < PerfArpMode::kCount && s.rate < PerfArpRate::kCount &&
         s.pattern < PerfArpPattern::kCount && s.chord < PerfArpChord::kCount &&
         s.gate_percent >= 1 && s.gate_percent <= 100;
}

}  // namespace twill
