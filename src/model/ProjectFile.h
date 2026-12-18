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
//         u16 version=1, 2 or 3, u8 groups=2, u8 tracks; each group: f32 level, f32 pan,
//         u8 flags (bit 0 mute, bit 1 solo); one u8 group ID (0..2) per TRAK, in file order.
//         v2 adds one fixed 22-byte insert per TRAK, then per group, then Master:
//         u8 type (0 Empty, 1 EQ, 2 Compressor), u8 bypass (0 or 1),
//         f32 low/mid/high EQ dB, f32 threshold dB, f32 ratio. Even inactive settings survive.
//         v3 additionally allows type 3 (Bus Comp) on buses only; after all v2 inserts,
//         append u8 COMP (0..100) + u8 ATTACK (index 0..5) for each group then Master.
//
// Every chunk payload starts with its own u16 version. Readers skip chunks they don't know, and
// ignore bytes past the fields they know at the end of a chunk, so newer files still open in older
// builds as far as they can. Routes or inserts use required file format 2 / ROUT data.
// A reader without these features refuses the file rather than flattening the mix.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "model/Project.h"

namespace twill {

inline constexpr uint32_t kProjectFormatLegacy = 1;
inline constexpr uint32_t kProjectFormatRouting = 2;
inline constexpr uint32_t kProjectFormatFill = 3;
inline constexpr uint32_t kProjectFormatGrain = 5;  // TRAK v16 required; older readers must reject
inline constexpr uint32_t kProjectFormatActions = 4;  // ACTN required; old readers reject instead of losing macros
inline constexpr uint16_t kMixRoutingChunkVersion = 1;
inline constexpr uint16_t kMixRoutingChunkVersionWithInserts = 2;
inline constexpr uint16_t kMixRoutingChunkWithBusComp = 3;
constexpr bool supported_mix_routing_chunk(uint16_t version) {
  return version >= kMixRoutingChunkVersion && version <= kMixRoutingChunkWithBusComp;
}
struct SessionFileLayout;
std::vector<uint8_t> save_project(const Project& p);
// Invalid Song layout, mixer settings or performance arp defaults return no bytes; keep a previous save.
std::vector<uint8_t> save_project(const Project& p, const SessionFileLayout* session);
// On failure returns false, leaves `out` untouched and puts a reason in `error`.
bool load_project(const uint8_t* data, size_t size, Project& out, std::string& error);
bool load_project(const uint8_t* data, size_t size, Project& out, std::string& error, SessionFileLayout* session);

// Sound presets and kits (.twillsound, .twillkit): a project file holding one track, its sound
// (copy_sound()) and its name, with no clips. So they're read and written by the same code as
// songs. They copy only sound fields, not musical input configuration or live playback state.
std::vector<uint8_t> save_sound(const Track& t, const std::string& name);
// The sound and name into `out`, preserving its performance and mix settings; false on failure.
bool load_sound(const uint8_t* data, size_t size, Track& out, std::string& error);

}  // namespace twill
