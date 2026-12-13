// Native portable projects. The root FD is borrowed from Platform; all I/O stays off the audio
// callback. No operation accepts an arbitrary absolute path or follows a container symlink.
#pragma once
#include "model/PortableProject.h"

namespace twill {

struct PortableBlob { std::string token; std::vector<uint8_t> bytes; };
struct PortableBundle {
  PortableManifest manifest;  // canonicalized by portable_encode_manifest before commit
  std::vector<uint8_t> song;
  std::vector<PortableBlob> blobs;  // one per unique manifest entry
};

enum class PortableCommit { Saved, Failed, Uncertain };
// Per-call optional fault / short-transfer seam for deterministic I/O verification. No environment
// variables, production-global state or overrides of path authority. Return a POSIX errno to fail.
enum class PortablePoint {
  Read, Write, FileSync, DirectorySync, AssetPublish, GenerationPublish, LastGoodPublish, HeadPublish,
  AfterHeadRename, ContainerPublish, AfterContainerRename
};
struct PortableIo {
  void* context = nullptr;
  int (*error)(void*, PortablePoint) = nullptr;
  size_t max_chunk = 0;
};

bool portable_leaf(const std::string& leaf); // ASCII/basic Chinese display basename WITHOUT ".twillmove"
bool portable_list(int root, std::vector<std::string>& leaves, std::string& error);
// Presence of a syntactically valid pointer only. Opening still verifies the full generation.
bool portable_previous_available(int root, const std::string& leaf);
// "previous" selects LAST_GOOD only, including if HEAD is corrupt; no implicit fallback or repair.
bool portable_open(int root, const std::string& leaf, bool previous, PortableBundle& out,
                   std::string& error, const PortableIo* io = nullptr);
// Empty expectedHead = create-only. NEVER overwrites an existing container on Save As. An uncertain
// result means the public pointer/first container was renamed but durability is unknown: reopen it.
PortableCommit portable_commit(int root, const std::string& leaf, const std::string& expectedHead,
                               const PortableBundle& in, std::string& error, const PortableIo* io = nullptr);
// Explicit legacy import: only ordinary files under samples/ inside the pinned fork data root.
// Relative paths are literal. No traversal, aliases, absolute paths, legacy or external fallback.
bool portable_read_source(int root, const std::string& relative, std::vector<uint8_t>& out,
                          std::string& error, const PortableIo* io = nullptr);
// The caller may resolve only a token from its already verified active manifest. No HEAD lookup,
// cwd or global sound library fallback; identify the bytes by the content address every time.
bool portable_read_asset(int root, const std::string& leaf, const std::string& token,
                         std::vector<uint8_t>& out, std::string& error, const PortableIo* io = nullptr);

}  // namespace twill
