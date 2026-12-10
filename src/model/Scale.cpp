#include "model/Scale.h"

#include <algorithm>
#include <initializer_list>

namespace twill {
namespace {
struct ScaleDef {
  const char* name;
  uint16_t mask;  // bit n set: n semitones above the root is in the scale
};
constexpr uint16_t bits(std::initializer_list<int> steps) {
  uint16_t m = 0;
  for (int s : steps) m |= uint16_t(1u << s);
  return m;
}
constexpr ScaleDef kScales[] = {
    {"Chromatic", 0x0fff},
    {"Major", bits({0, 2, 4, 5, 7, 9, 11})},
    {"Natural Minor", bits({0, 2, 3, 5, 7, 8, 10})},
    {"Dorian", bits({0, 2, 3, 5, 7, 9, 10})},
    {"Phrygian", bits({0, 1, 3, 5, 7, 8, 10})},
    {"Lydian", bits({0, 2, 4, 6, 7, 9, 11})},
    {"Mixolydian", bits({0, 2, 4, 5, 7, 9, 10})},
    {"Harmonic Minor", bits({0, 2, 3, 5, 7, 8, 11})},
    {"Major Pentatonic", bits({0, 2, 4, 7, 9})},
    {"Minor Pentatonic", bits({0, 3, 5, 7, 10})},
    {"Blues", bits({0, 3, 5, 6, 7, 10})},  // minor blues
    {"Locrian", bits({0, 1, 3, 5, 6, 8, 10})},
    {"Melodic Minor", bits({0, 2, 3, 5, 7, 9, 11})},  // fixed ascending/jazz form in either direction
};
using S = ScaleType;
constexpr S kMenuOrder[] = {S::Chromatic, S::Major, S::NaturalMinor, S::Dorian, S::Phrygian,
                            S::Lydian, S::Mixolydian, S::Locrian, S::MajorPentatonic,
                            S::MinorPentatonic, S::HarmonicMinor, S::MelodicMinor, S::Blues};
constexpr int kCount = int(S::kCount);
static_assert(sizeof kScales / sizeof *kScales == kCount && sizeof kMenuOrder / sizeof *kMenuOrder == kCount,
              "Supply an interval mask and a menu entry for every scale");
const char* const kKeys[12] = {"C", "C#", "D", "Eb", "E", "F", "F#", "G", "Ab", "A", "Bb", "B"};
int pc(int p) { return (p % 12 + 12) % 12; }
int midi(int p) { return std::clamp(p, 0, 127); }
uint16_t mask(S s) { return kScales[int(s) < kCount ? int(s) : 0].mask; }
}  // namespace

const char* scale_name(ScaleType s) { return int(s) < kCount ? kScales[int(s)].name : "?"; }
const char* key_name(int key) { return kKeys[pc(key)]; }

ScaleType cycle_scale(ScaleType s, int delta) {
  int i = 0;
  while (i < kCount && kMenuOrder[i] != s) ++i;
  return kMenuOrder[(i + delta % kCount + kCount) % kCount];
}

bool in_scale(int note, int key, ScaleType s) {
  return (mask(s) & (1u << pc(pc(note) - pc(key)))) != 0;
}

bool ScaleContext::contains(int pitch) const { return in_scale(pitch, root, mode); }

int ScaleContext::snap(int pitch) const {
  pitch = midi(pitch);
  for (int distance = 0; distance < 12; ++distance) {
    const int below = pitch - distance, above = pitch + distance;
    if (below >= 0 && contains(below)) return below;
    if (above <= 127 && contains(above)) return above;
  }
  return pitch;  // every 12-pitch octave contains at least the root
}

int ScaleContext::input_pitch(int pitch) const { return locked ? snap(pitch) : midi(pitch); }

int ScaleContext::step(int pitch, int degrees) const {
  pitch = midi(pitch);
  if (!degrees) return pitch;
  const int direction = degrees > 0 ? 1 : -1;
  for (int p = pitch + direction; p >= 0 && p <= 127; p += direction) {
    if (!contains(p)) continue;
    degrees -= direction;
    if (!degrees) return p;
  }
  return snap(direction > 0 ? 127 : 0);
}

int ScaleContext::degree_pitch(int octave_reference, int degree) const {
  const uint16_t intervals = mask(mode);
  int offsets[12], count = 0;
  for (int i = 0; i < 12; ++i)
    if (intervals & (1u << i)) offsets[count++] = i;
  // Floor division, so e.g. degree -1 is the last degree of the preceding octave.
  int64_t octaves = int64_t(degree) / count;
  int index = degree % count;
  if (index < 0) { index += count; --octaves; }
  const int tonic = midi(octave_reference) / 12 * 12 + pc(root);
  const int64_t pitch = tonic + 12 * octaves + offsets[index];
  if (pitch < 0) return snap(0);
  if (pitch > 127) return snap(127);
  return int(pitch);
}

}  // namespace twill
