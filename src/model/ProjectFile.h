// Project files (design §8): a small chunked binary format, written to and read from memory so each
// platform decides where the bytes go.
//
//   "TWIL" u32 format-version ("FLUO" before the rename, still read), then chunks: 4-byte tag,
//   u32 payload size, payload.
//   PROJ  project settings          TRAK  one per track, in order (with its arrangement)
//         TRAK v15 only for non-default performance arp: mode, rate, gate, pattern, chord.
//   CLIP  arrangement/library clip; SCLP  standalone Session clip (same payload)
//   SESS  optional slot layout (file track order + Clip IDs; no live runtime identifiers)
//   SONG  optional v1 chain: nonempty list of (SESS row, repeats, UTF-8 caption)
//   ROUT  required exactly once for format 2; absent for format 1:
//         u16 version=1, u8 groups=2, u8 tracks; each group: f32 level, f32 pan,
//         u8 flags (bit 0 mute, bit 1 solo); one u8 group ID (0..2) per TRAK, in file order.
//
// Every chunk payload starts with its own u16 version. Readers skip chunks they don't know, and
// ignore bytes past the fields they know at the end of a chunk, so newer files still open in older
// builds as far as they can. A project that uses routing opts in to file format 2 so a
// format-1 reader refuses rather than silently playing/saving it as an all-direct mix.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "model/Project.h"

namespace twill {

inline constexpr uint32_t kProjectFormatLegacy = 1;
inline constexpr uint32_t kProjectFormatRouting = 2;
inline constexpr uint16_t kMixRoutingChunkVersion = 1;
struct SessionFileLayout;
std::vector<uint8_t> save_project(const Project& p);
// Invalid Song layout, mix routing or performance arp defaults return no bytes; keep a previous save.
std::vector<uint8_t> save_project(const Project& p, const SessionFileLayout* session);
// On failure returns false, leaves `out` untouched and puts a reason in `error`.
bool load_project(const uint8_t* data, size_t size, Project& out, std::string& error);
bool load_project(const uint8_t* data, size_t size, Project& out, std::string& error, SessionFileLayout* session);

// Sound presets and kits (.twillsound, .twillkit): a project file holding one track, its sound
// (copy_sound()) and its name, with no clips. So they're read and written by the same code as
// songs. They copy only sound fields, not musical input configuration or live playback state.
std::vector<uint8_t> save_sound(const Track& t, const std::string& name);
// The sound and name into `out`, preserving its performance arp defaults and mix route; false on failure.
bool load_sound(const uint8_t* data, size_t size, Track& out, std::string& error);

}  // namespace twill
