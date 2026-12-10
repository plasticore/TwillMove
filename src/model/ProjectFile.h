// Project files (design §8): a small chunked binary format, written to and read from memory so each
// platform decides where the bytes go.
//
//   "TWIL" u32 format-version ("FLUO" before the rename, still read), then chunks: 4-byte tag,
//   u32 payload size, payload.
//   PROJ  project settings          TRAK  one per track, in order (with its arrangement)
//   CLIP  arrangement/library clip; SCLP  standalone Session clip (same payload)
//   SESS  optional slot layout (file track order + Clip IDs; no live runtime identifiers)
//   SONG  optional v1 chain: nonempty list of (SESS row, repeats, UTF-8 caption)
//
// Every chunk payload starts with its own u16 version. Readers skip chunks they don't know, and
// ignore bytes past the fields they know at the end of a chunk, so newer files still open in older
// builds as far as they can, and older files always open in newer ones.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "model/Project.h"

namespace twill {

struct SessionFileLayout;
std::vector<uint8_t> save_project(const Project& p);
// An invalid Song layout (e.g. a replaced scene) returns no bytes: don't truncate a
// previous save. Fix or remove the missing section and try again.
std::vector<uint8_t> save_project(const Project& p, const SessionFileLayout* session);
// On failure returns false, leaves `out` untouched and puts a reason in `error`.
bool load_project(const uint8_t* data, size_t size, Project& out, std::string& error);
bool load_project(const uint8_t* data, size_t size, Project& out, std::string& error, SessionFileLayout* session);

// Sound presets and kits (.twillsound, .twillkit): a project file holding one track, its sound
// (copy_sound()) and its name, with no clips. So they're read and written by the same code as
// songs, and keep every setting a song does, in every version.
std::vector<uint8_t> save_sound(const Track& t, const std::string& name);
// The sound into `out` (its sound settings and name); false, with a reason, if it isn't one.
bool load_sound(const uint8_t* data, size_t size, Track& out, std::string& error);

}  // namespace twill
