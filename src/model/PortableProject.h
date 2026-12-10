// Portable v1 directories: pure, bounded control-thread operations. No filesystem calls, global
// state or changes to the normal TWIL reader. Generation IDs and asset names are content hashes,
// not authentication. Never run hashing, walking, validation or decoding in an audio callback.
#pragma once

#include "model/Project.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace twill {

struct SessionFileLayout;

inline constexpr size_t kPortableMaxAssets = kMaxTracks * (kKitSlots + 1);
inline constexpr size_t kPortableMaxManifestBytes = 64u << 10;
inline constexpr size_t kPortableMaxSongBytes = 4u << 20;
inline constexpr size_t kPortableMaxAssetBytes = 16u << 20;
inline constexpr size_t kPortableMaxAssetTotal = 48u << 20;
inline constexpr size_t kPortableMaxDecodedTotal = 48u << 20;
inline constexpr size_t kPortableMaxDecodePeak = 48u << 20;

struct PortableAsset {
  std::string token;  // exactly assets/<lowercase SHA-256>.<wav|aiff|flac>
  uint64_t bytes = 0;
};

struct PortableManifest {
  std::string generation, song_sha256;
  uint64_t song_bytes = 0;
  std::vector<PortableAsset> assets;
};

// SHA-256 over precisely the supplied bytes; nullptr is valid only for an empty message.
std::string portable_sha256(const uint8_t* data, size_t size);
bool portable_digest(const std::string& hex);
bool portable_token(const std::string& token);

// Canonical LF-only ASCII. The generation line occurs once at the very end:
//   TWILLMOVE-MANIFEST 1\n
//   song <size> <sha256>\n
//   assets <count>\n
//   asset <token> <size>\n   (sorted bytewise by token, repeated exactly count times)
//   generation <sha256 of all bytes preceding this line>\n
// Numbers are unsigned canonical decimal; no signs, blanks, leading zeroes or extra lines.
// Encoder sets generation and sorts assets only on success. Parser requires the pointer's
// exact expected_generation; a manifest cannot name a different generation or extra asset.
bool portable_encode_manifest(PortableManifest& manifest, std::vector<uint8_t>& out, std::string& error);
bool portable_parse_manifest(const std::vector<uint8_t>& bytes, const std::string& expected_generation,
                             PortableManifest& out, std::string& error);

struct PortableReference {
  size_t track = 0;
  int slot = -1;  // -1 = sampler.sample, 0..15 = corresponding kit slot, including inactive slots.
  std::string path;
};

// The normal .twill loader may drop PLUG or clamp an unsupported instrument on a build without
// plugins. Probe original in-memory bytes at load time, before that provenance disappears. This
// only governs conversion, never the normal load/save path; older known TWIL/FLUO chunks pass.
bool portable_source_supported(const std::vector<uint8_t>& legacy_bytes, std::string& error);
bool portable_references(const Project& project, std::vector<PortableReference>& out, std::string& error);
// Every distinct path must map to one safe token; unexpected map keys are rejected. All other
// project fields (clip IDs, all performance settings, inactive state, etc.) are copied untouched.
bool portable_rewrite(const Project& project, const std::map<std::string, std::string>& by_path,
                      Project& out, std::string& error);
bool portable_verify_project(const Project& project, const PortableManifest& manifest, std::string& error);
// Bind content-hashed bytes and decode TWIL with its matching SessionFileLayout. Fail closed rather than
// normalizing away unsupported tracks/chunks. The live project and both outputs stay untouched
// on failure. Legacy .twill uses its own (unchanged, permissive) reader.
bool portable_check_song(const std::vector<uint8_t>& bytes, const PortableManifest& manifest, Project& out,
                         SessionFileLayout& session, std::string& error);

struct PortableAudioInfo {
  std::string extension;       // wav / aiff / flac; from representation, never inferred from path
  uint64_t frames = 0;         // expected complete PCM frames at source rate
  uint64_t pcm_bytes = 0;      // resampled 48 kHz 16-bit PCM bytes, for whole-project budgeting
  uint32_t rate = 0, channels = 0;
};

// Preflight BEFORE decode_sample: reject unsupported containers/codecs, truncated declared
// frames and allocation-heavy metadata. Uses the actual in-memory upstream decoder, small reads,
// and independent physical length/format checks. Caller budgets pcm_bytes across UNIQUE blobs.
bool portable_inspect_audio(const std::vector<uint8_t>& bytes, PortableAudioInfo& out, std::string& error);

}  // namespace twill
