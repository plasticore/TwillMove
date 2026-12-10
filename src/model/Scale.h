// Project-scale pitch mappings for editors and performance input. Playback keeps the stored pitches.
#pragma once
#include <cstdint>

namespace twill {

// These numeric IDs are stored in TWIL/PROJ files. Append new modes; menu order is independent.
enum class ScaleType : uint8_t {
  Chromatic = 0, Major = 1, Minor = 2, NaturalMinor = Minor,
  Dorian = 3, Phrygian = 4, Lydian = 5, Mixolydian = 6, HarmonicMinor = 7,
  MajorPentatonic = 8, MinorPentatonic = 9, Blues = 10, Locrian = 11, MelodicMinor = 12,
  kCount = 13
};

const char* scale_name(ScaleType s);
const char* key_name(int key);  // 0 = C ... 11 = B
ScaleType cycle_scale(ScaleType s, int delta);  // UI order, including the legacy Chromatic option
bool in_scale(int note, int key, ScaleType s);

// A value, not a reference to a Project. No allocations or note/clip edits. Pitched-input clients
// may retain it for the duration of a gesture; drum-pad/kit callers bypass it.
struct ScaleContext {
  int root = 0;
  ScaleType mode = ScaleType::Chromatic;
  bool locked = false;

  bool contains(int pitch) const;  // octave-independent membership
  int snap(int pitch) const;       // nearest scale member in MIDI 0–127; ties favor lower pitch
  int input_pitch(int pitch) const;  // snap only when locked, otherwise just bound to MIDI range
  // Move by signed scale degrees irrespective of lock. First movement from a chromatic passing
  // note goes to the first strictly higher/lower member. Zero preserves pitch, bounds saturate.
  int step(int pitch, int degrees) const;
  // Degree 0 = root in the reference MIDI note's octave (60 = middle-C octave), negative degrees
  // reach into prior octaves. Result saturates at the lowest/highest playable scale member.
  int degree_pitch(int octave_reference, int degree) const;
};

}  // namespace twill
