// Project-owned audio routing, independent of Session/Arrangement playback and MIDI.
#pragma once
#include <cstdint>

namespace twill {

constexpr int kMixGroupCount = 2;
constexpr float kMixGroupMaxLevel = 1.5f;

// Stable IDs 1..kMixGroupCount identify two permanent stereo buses. A track's ID 0
// means direct to Master; no bus owns voices, a scheduler, or external MIDI notes.
struct MixGroupSettings {
  float level = 1.0f;  // linear, 0..1.5; 1 is unity
  float pan = 0.0f;    // stereo balance -1..1; centre preserves both channels
  bool mute = false, solo = false;

  constexpr bool operator==(const MixGroupSettings& o) const noexcept {
    return level == o.level && pan == o.pan && mute == o.mute && solo == o.solo;
  }
  constexpr bool operator!=(const MixGroupSettings& o) const noexcept { return !(*this == o); }
};

constexpr bool mix_group_valid(const MixGroupSettings& s) noexcept {
  // Comparisons intentionally reject both infinities and NaNs.
  return s.level >= 0 && s.level <= kMixGroupMaxLevel && s.pan >= -1 && s.pan <= 1;
}

struct Track;
struct Project;
bool track_supports_mix_group(const Track& t);  // internal synth/sampler only
bool valid_mix_routing(const Project& p);
bool has_mix_routing(const Project& p);  // nondefault bus OR a routed track, including empty buses

}  // namespace twill
