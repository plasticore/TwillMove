// Live performance arpeggiation. Independent of both the chiptune oscillator's ArpRate
// and the Project file format. These small values cross the UI/audio boundary by copy.
#pragma once

#include <array>
#include <cstdint>

#include "model/Project.h"

namespace twill {

enum class PerfArpMode : uint8_t { Off, Up, Down, UpDown, Random, Pattern, kCount };
enum class PerfArpRate : uint8_t { Eighth, Sixteenth, ThirtySecond, kCount };
enum class PerfArpPattern : uint8_t { Pulse, Skip, kCount };

struct PerfArpSettings {
  PerfArpMode mode = PerfArpMode::Off;
  PerfArpRate rate = PerfArpRate::Sixteenth;
  int gate_percent = 50;  // 1..100; a full gate ends exactly at the following grid boundary
  PerfArpPattern pattern = PerfArpPattern::Pulse;

  bool operator==(const PerfArpSettings& o) const noexcept {
    return mode == o.mode && rate == o.rate && gate_percent == o.gate_percent && pattern == o.pattern;
  }
  bool operator!=(const PerfArpSettings& o) const noexcept { return !(*this == o); }
};

bool perf_arp_valid(const PerfArpSettings& settings) noexcept;
const char* perf_arp_name(PerfArpMode mode) noexcept;
const char* perf_arp_name(PerfArpRate rate) noexcept;
const char* perf_arp_name(PerfArpPattern pattern) noexcept;
// Straight nominal clip ticks only. A malformed rate/setting returns zero, not a silently
// substituted clock. The engine owns transport phase, including tempo changes and stops.
Tick perf_arp_step_ticks(PerfArpRate rate) noexcept;
Tick perf_arp_gate_ticks(const PerfArpSettings& settings) noexcept;

struct PerfArpNote {
  uint8_t pitch = 0;
  uint8_t velocity = 0;  // 0 = rest, not MIDI pitch 0 (which is playable)
};

// Physical owner indices 0..135 are distinct even when notes share a pitch. The engine
// maps sources to these indices, and only passes accepted inputs for the armed route.
// The pool contains at most 128 unique MIDI pitches, in numeric order, with the maximum
// still-held velocity. No source order, pointers, heap allocation or project ownership.
class PerfArpHeld {
 public:
  static constexpr unsigned kOwners = 136;  // room for 128 external owners + 8 physical pads
  // Positive velocity acquires/replaces this owner. Invalid On never releases its old
  // note. Velocity 0 releases by owner, regardless of the pitch reported on the Off.
  bool set(unsigned owner, int pitch, int velocity) noexcept;
  bool release(unsigned owner) noexcept;  // false when out of range or already released
  void clear() noexcept;
  int size() const noexcept { return size_; }
  PerfArpNote at(int ordinal) const noexcept;  // invalid ordinal = rest

 private:
  struct PitchState { uint8_t owners = 0, peak = 0; };
  static_assert(kOwners <= 255, "owner count must fit in PitchState");
  std::array<PerfArpNote, kOwners> owners_{};
  std::array<PitchState, 128> pitches_{};
  std::array<uint8_t, 128> ascending_{};
  int size_ = 0;
};

// The caller advances this once per nominal grid occurrence (including pattern rests).
// Changes to a nonempty chord never restart the grid. Rewind on the *transition* to no
// owners even if the chord is re-pressed between two grid steps. No probability RNG
// is shared with the synth, sampler, note scheduler, other arps or other takes.
class PerfArpCursor {
 public:
  static constexpr uint32_t kDefaultSeed = 0x6d2b79f5u;
  void reset(uint32_t seed = kDefaultSeed) noexcept;
  void rewind() noexcept;  // first ordinal and first draw for this seed
  PerfArpNote next(const PerfArpSettings& settings, const PerfArpHeld& held) noexcept;

 private:
  uint64_t occurrence_ = 0;
  uint32_t seed_ = kDefaultSeed;
  uint32_t random_ = kDefaultSeed;
};

// Stable target at capture time. scene/run may be 0 for a stopped, edit-target audition.
// A nonzero live binding is not a track index, scene row or broadly applicable clip ID.
struct PerfArpTarget {
  uint64_t epoch = 0, track = 0, scene = 0, run = 0;
  ClipId clip = 0;
  Tick length = 0;
  bool operator==(const PerfArpTarget& o) const noexcept {
    return epoch == o.epoch && track == o.track && scene == o.scene && run == o.run &&
           clip == o.clip && length == o.length;
  }
  bool operator!=(const PerfArpTarget& o) const noexcept { return !(*this == o); }
};

struct PerfArpReceipt {
  uint64_t take = 0;  // zero is not a delivered take
  Tick start = 0, length = 0;  // clip-local, half-open; only emitted once the audible gate closes
  uint8_t pitch = 0, velocity = 0;
  PerfArpTarget target{};  // alternatively validate a single bound target accompanying the batch
  // Explicitly pass the captured loop length. Avoid signed addition overflow even if a
  // malformed receipt was handed to the commit path. Identity checks belong to the caller.
  bool fits(Tick loop) const noexcept {
    return take != 0 && pitch <= 127 && velocity > 0 && velocity <= 127 &&
           start >= 0 && length > 0 && length <= loop && start <= loop - length;
  }
};

}  // namespace twill
