// Verified, content-addressed generations. Native POSIX only; I/O never runs on an audio thread.
#include "platform/PortableStore.h"

#include <algorithm>
#include <map>
#include <utility>

#if (defined(__APPLE__) || defined(__linux__)) && !defined(__EMSCRIPTEN__)
#define TWILL_PORTABLE_POSIX 1
#include "model/Session.h"
#include "platform/sdl2/AppStorage.h"  // reuse the guarded root's descriptor ownership helpers
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <sys/file.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
#endif

namespace twill {
namespace {
bool bad(std::string& error, const std::string& why) { error = why; return false; }
bool alnum(char c) { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }
}  // namespace

bool portable_leaf(const std::string& s) {
  // The on-device name editor is ASCII, but a directory renamed in Finder may use Chinese.
  // Accept ordinary interoperable names, not arbitrary Unicode separators, controls or bidi.
  if (s.empty() || s.size() > 3 * 48 || s.back() == ' ') return false;
  std::string upper;
  size_t count = 0;
  for (size_t pos = 0; pos < s.size();) {
    if (++count > 48) return false;
    const auto c = static_cast<unsigned char>(s[pos++]);
    if (c < 128) {
      if (!alnum(char(c)) && (count == 1 || (c != '-' && c != '_' && c != ' '))) return false;
      upper += (c >= 'a' && c <= 'z') ? char(c - 'a' + 'A') : char(c);
    } else {
      if ((c & 0xf0) != 0xe0 || pos + 2 > s.size()) return false;
      const auto b = static_cast<unsigned char>(s[pos++]), d = static_cast<unsigned char>(s[pos++]);
      if ((b & 0xc0) != 0x80 || (d & 0xc0) != 0x80) return false;
      const unsigned cp = ((c & 15u) << 12) | ((b & 63u) << 6) | (d & 63u);
      if (!((cp >= 0x3400 && cp <= 0x4dbf) || (cp >= 0x4e00 && cp <= 0x9fff))) return false;
      upper += '#';  // a Chinese name cannot be a DOS device
    }
  }
  return upper != "CON" && upper != "PRN" && upper != "NUL" && upper != "AUX" &&
         !(upper.size() == 4 && (upper.compare(0, 3, "COM") == 0 || upper.compare(0, 3, "LPT") == 0) &&
           upper.back() >= '0' && upper.back() <= '9');
}

#ifdef TWILL_PORTABLE_POSIX
namespace {
using storage::Fd;
using Bytes = std::vector<uint8_t>;
constexpr char kSuffix[] = ".twillmove";
constexpr char kPointer[] = "TWILLMOVE-POINTER 1\n";
constexpr size_t kPointerLen = sizeof(kPointer) - 1 + 64 + 1;
constexpr size_t kNoSize = size_t(-1);

bool os_bad(std::string& err, const std::string& operation) {
  const int why = errno;
  return bad(err, operation + ": " + std::strerror(why));
}
bool gate(const PortableIo* io, PortablePoint p, const char* op, std::string& err) {
  const int e = io && io->error ? io->error(io->context, p) : 0;
  if (!e) return true;
  errno = e;
  return os_bad(err, op);
}
size_t chunk(size_t left, const PortableIo* io) {
  const size_t normal = std::min<size_t>(left, 64u << 10);
  return io && io->max_chunk ? std::min(normal, io->max_chunk) : normal;
}
bool sync_fd(int fd, bool directory, std::string& err, const PortableIo* io) {
  const char* why = directory ? "Sync directory" : "Sync file";
  if (!gate(io, directory ? PortablePoint::DirectorySync : PortablePoint::FileSync, why, err)) return false;
  int rc;
  do { rc = ::fsync(fd); } while (rc < 0 && errno == EINTR);
  return rc == 0 || os_bad(err, why);
}

bool same_node(const struct stat& a, const struct stat& b) {
  return a.st_dev == b.st_dev && a.st_ino == b.st_ino && (a.st_mode & S_IFMT) == (b.st_mode & S_IFMT);
}
bool stable_file(const struct stat& a, const struct stat& b) {
  if (!same_node(a, b) || !S_ISREG(a.st_mode) || a.st_nlink != 1 || b.st_nlink != 1 || a.st_size != b.st_size)
    return false;
#if defined(__APPLE__)
  const timespec am = a.st_mtimespec, bm = b.st_mtimespec, ac = a.st_ctimespec, bc = b.st_ctimespec;
#else
  const timespec am = a.st_mtim, bm = b.st_mtim, ac = a.st_ctim, bc = b.st_ctim;
#endif
  return am.tv_sec == bm.tv_sec && am.tv_nsec == bm.tv_nsec && ac.tv_sec == bc.tv_sec && ac.tv_nsec == bc.tv_nsec;
}
bool bound(int parent, const std::string& name, int fd) {
  struct stat a{}, b{};
  return ::fstat(fd, &a) == 0 && ::fstatat(parent, name.c_str(), &b, AT_SYMLINK_NOFOLLOW) == 0 && same_node(a, b);
}
enum class Entry { Absent, Present, Error };
Entry probe(int parent, const std::string& name, struct stat& st) {
  if (::fstatat(parent, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0) return Entry::Present;
  return errno == ENOENT ? Entry::Absent : Entry::Error;
}
bool same_volume(int parent, const struct stat& a) {
  struct stat p{};
  return ::fstat(parent, &p) == 0 && S_ISDIR(p.st_mode) && a.st_dev == p.st_dev;
}
Fd directory(int parent, const std::string& leaf, std::string& err) {
  Fd fd(::openat(parent, leaf.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
  struct stat st{};
  if (!fd) os_bad(err, "Open directory " + leaf);
  else if (::fstat(fd.get(), &st) == 0 && S_ISDIR(st.st_mode) && same_volume(parent, st) && bound(parent, leaf, fd.get()))
    return fd;
  else bad(err, "Directory moved or is a different volume: " + leaf);
  return Fd{};
}
Fd ensure_dir(int parent, const std::string& leaf, std::string& err, const PortableIo* io, bool exclusive = false) {
  if (::mkdirat(parent, leaf.c_str(), 0700) != 0) {
    if (exclusive || errno != EEXIST) { os_bad(err, "Create directory " + leaf); return Fd{}; }
  } else if (!sync_fd(parent, true, err, io)) return Fd{};
  return directory(parent, leaf, err);
}
bool lock_writer(int fd, std::string& err) {
  int rc;
  do { rc = ::flock(fd, LOCK_EX | LOCK_NB); } while (rc != 0 && errno == EINTR);
  return rc == 0 || os_bad(err, "Another writer or unsupported filesystem (exclusive lock)");
}

bool read_regular(int parent, const std::string& name, size_t maximum, size_t exact, Bytes& out,
                  std::string& err, const PortableIo* io, struct stat* evidence = nullptr) {
  struct stat path{}, opened{}, end{}, current{};
  if (probe(parent, name, path) != Entry::Present) return os_bad(err, "Read " + name);
  if (!S_ISREG(path.st_mode) || path.st_nlink != 1 || !same_volume(parent, path))
    return bad(err, "Not a single-link regular file on this volume: " + name);
  Fd fd(::openat(parent, name.c_str(), O_RDONLY | O_NONBLOCK | O_NOCTTY | O_NOFOLLOW | O_CLOEXEC));
  if (!fd || ::fstat(fd.get(), &opened) != 0) return os_bad(err, "Open " + name);
  if (!stable_file(path, opened) || opened.st_size < 0 || uint64_t(opened.st_size) > maximum ||
      (exact != kNoSize && uint64_t(opened.st_size) != exact)) return bad(err, "Changed or invalid file size: " + name);
  Bytes result(size_t(opened.st_size));
  size_t n = 0;
  while (n < result.size()) {
    if (!gate(io, PortablePoint::Read, "Read file", err)) return false;
    const ssize_t got = ::read(fd.get(), result.data() + n, chunk(result.size() - n, io));
    if (got < 0 && errno == EINTR) continue;
    if (got < 0) return os_bad(err, "Read " + name);
    if (got == 0) return bad(err, "Unexpected end of file: " + name);
    n += size_t(got);
  }
  if (::fstat(fd.get(), &end) != 0 || ::fstatat(parent, name.c_str(), &current, AT_SYMLINK_NOFOLLOW) != 0 ||
      !stable_file(opened, end) || !stable_file(opened, current))
    return bad(err, "Source changed during read: " + name);
  if (evidence) *evidence = current;
  out.swap(result);
  return true;
}

// Never remove anyone else's name, even on failure. A crashed transaction can leave a hidden
// unique staging object; no reader enumerates staging or infers the current generation from it.
std::atomic<uint64_t> sequence{0};
std::string scratch_name() {
  return ".twillmove-stage-" + std::to_string(::getpid()) + "-" + std::to_string(++sequence);
}
struct OwnedName {
  int parent = -1;
  std::string name;
  struct stat node{};
  bool remove = false;
  void track(int dir, const std::string& n, int fd) {
    parent = dir; name = n; remove = ::fstat(fd, &node) == 0;
  }
  bool still_owned() const {
    struct stat at{};
    return remove && probe(parent, name, at) == Entry::Present && same_node(at, node);
  }
  void clear() {
    if (still_owned())
      ::unlinkat(parent, name.c_str(), S_ISDIR(node.st_mode) ? AT_REMOVEDIR : 0);
    remove = false;
  }
  ~OwnedName() { clear(); }
};

Fd scratch_dir(int parent, OwnedName& name, std::string& err) {
  for (unsigned i = 0; i != 64; ++i) {
    const auto s = scratch_name();
    if (::mkdirat(parent, s.c_str(), 0700) != 0) {
      if (errno == EEXIST) continue;
      os_bad(err, "Create private staging directory"); return Fd{};
    }
    auto fd = directory(parent, s, err);
    if (fd) name.track(parent, s, fd.get());
    return fd;
  }
  bad(err, "No private staging directory available"); return Fd{};
}
bool write_named(int parent, const std::string& name, const Bytes& bytes, OwnedName& owner,
                 std::string& err, const PortableIo* io) {
  Fd file(::openat(parent, name.c_str(), O_WRONLY | O_CLOEXEC | O_NOFOLLOW | O_CREAT | O_EXCL, 0600));
  if (!file) return os_bad(err, "Create " + name);
  owner.track(parent, name, file.get());
  if (!owner.remove) return bad(err, "Cannot pin staged file");
  size_t n = 0;
  while (n < bytes.size()) {
    if (!gate(io, PortablePoint::Write, "Write staged file", err)) return false;
    const ssize_t result = ::write(file.get(), bytes.data() + n, chunk(bytes.size() - n, io));
    if (result < 0 && errno == EINTR) continue;
    if (result < 0) return os_bad(err, "Write " + name);
    if (!result) return bad(err, "No progress writing " + name);
    n += size_t(result);
  }
  if (!sync_fd(file.get(), false, err, io)) return false;
  if (::close(file.release()) != 0) return os_bad(err, "Close " + name);
  return true;
}
bool scratch_file(int parent, const Bytes& bytes, OwnedName& owner, std::string& err, const PortableIo* io) {
  for (unsigned i = 0; i != 64; ++i) {
    if (write_named(parent, scratch_name(), bytes, owner, err, io)) return true;
    if (owner.remove || errno != EEXIST) return false;
  }
  return bad(err, "No private staging file available");
}
bool rename_new(int parent, const std::string& from, const std::string& to, std::string& err) {
  // Do not emulate NOREPLACE with stat + rename: another program may have claimed that name.
  // FAT filesystems and Linux kernels that do not implement the primitive fail closed.
#ifdef __APPLE__
  if (::renameatx_np(parent, from.c_str(), parent, to.c_str(), RENAME_EXCL) == 0) return true;
#elif defined(SYS_renameat2)
  constexpr unsigned no_replace = 1u;  // Linux RENAME_NOREPLACE
  if (::syscall(SYS_renameat2, parent, from.c_str(), parent, to.c_str(), no_replace) == 0) return true;
#else
  errno = ENOTSUP;
#endif
  return os_bad(err, "Publish without replacing " + to);
}

bool pointer_read(int pkg, const char* which, std::string& gen, std::string& err, const PortableIo* io) {
  Bytes text;
  if (!read_regular(pkg, which, kPointerLen, kPointerLen, text, err, io)) return false;
  const std::string s(text.begin(), text.end());
  const auto id = s.substr(sizeof(kPointer) - 1, 64);
  if (s.compare(0, sizeof(kPointer) - 1, kPointer) || s.back() != '\n' || !portable_digest(id))
    return bad(err, std::string("Invalid ") + which + " pointer");
  gen = id;
  return true;
}
template<class Ready>
bool pointer_write(int pkg, const char* which, const std::string& gen, PortablePoint point, bool existed,
                   std::string& err, const PortableIo* io, Ready&& ready) {
  const auto str = std::string(kPointer) + gen + "\n";
  const Bytes expected(str.begin(), str.end());
  Bytes reread;
  OwnedName tmp;
  if (!scratch_file(pkg, expected, tmp, err, io) || !gate(io, point, which, err) ||
      !read_regular(pkg, tmp.name, kPointerLen, kPointerLen, reread, err, io)) return false;
  if (reread != expected || !tmp.still_owned()) return bad(err, "Staged pointer changed");
  if (!ready()) return false;
  if (existed) {
    struct stat old{};
    if (probe(pkg, which, old) != Entry::Present || !S_ISREG(old.st_mode) || old.st_nlink != 1 ||
        !same_volume(pkg, old)) return bad(err, std::string("Invalid replacement target: ") + which);
    if (::renameat(pkg, tmp.name.c_str(), pkg, which) != 0) return os_bad(err, std::string("Replace ") + which);
  } else if (!rename_new(pkg, tmp.name, which, err)) return false;
  tmp.remove = false;
  return true;
}

using BlobIndex = std::map<std::string, const PortableBlob*>;
bool check_blob(const PortableAsset& item, const Bytes& b, uint64_t& decoded, std::string& err) {
  if (!portable_token(item.token) || b.empty() || b.size() != item.bytes || b.size() > kPortableMaxAssetBytes ||
      item.token.compare(7, 64, portable_sha256(b.data(), b.size())))
    return bad(err, "Incorrect bytes or digest: " + item.token);
  PortableAudioInfo info;
  if (!portable_inspect_audio(b, info, err)) { err = item.token + ": " + err; return false; }
  if (item.token.substr(72) != info.extension) return bad(err, "Wrong audio format: " + item.token);
  if (info.pcm_bytes > kPortableMaxDecodedTotal - decoded) return bad(err, "Project exceeds decoded audio budget");
  decoded += info.pcm_bytes;
  return true;
}
bool check_song(const Bytes& b, const PortableManifest& m, std::string& err) {
  Project p;
  SessionFileLayout s;
  return portable_check_song(b, m, p, s, err);
}
bool input_ok(const PortableBundle& in, Bytes& manifest, BlobIndex& by_token, std::string& err) {
  if (in.blobs.size() > kPortableMaxAssets || in.song.size() > kPortableMaxSongBytes ||
      in.manifest.assets.size() != in.blobs.size()) return bad(err, "Input exceeds portable limits or references mismatch");
  auto canonical = in.manifest;
  if (!portable_encode_manifest(canonical, manifest, err)) return false;
  if (in.manifest.generation != canonical.generation) return bad(err, "Incoming generation is not canonical");
  if (!check_song(in.song, canonical, err)) return false;
  for (const auto& b : in.blobs)
    if (!portable_token(b.token) || !by_token.emplace(b.token, &b).second) return bad(err, "Invalid or duplicate asset supplied");
  uint64_t decoded = 0;
  for (const auto& asset : canonical.assets) {
    const auto it = by_token.find(asset.token);
    if (it == by_token.end()) return bad(err, "Missing asset: " + asset.token);
    if (!check_blob(asset, it->second->bytes, decoded, err)) return false;
  }
  return true;
}

// Remember verified names and metadata so an external edit during a long save cannot silently
// promote the changed generation. This is not a signature against a hostile filesystem.
struct ReadSet {
  struct File { bool asset; std::string name; struct stat st; };
  std::vector<File> files;
  bool unchanged(int gen, int assets, std::string& err) const {
    for (const auto& f : files) {
      struct stat now{};
      if (probe(f.asset ? assets : gen, f.name, now) != Entry::Present || !stable_file(f.st, now))
        return bad(err, "Previously verified file changed: " + f.name);
    }
    return true;
  }
};
// For verification-only readers retain at most one raw asset plus a bounded song, not another full bundle.
bool read_generation(int gen, int assets, const std::string& id, PortableBundle* out, const BlobIndex* expected,
                     const Bytes* expect_song, std::string& err, const PortableIo* io, ReadSet* proof = nullptr) {
  ReadSet verified;
  struct stat m{}, song{}, blob{};
  Bytes metadata;
  PortableBundle b;
  if (!read_regular(gen, "manifest", kPortableMaxManifestBytes, kNoSize, metadata, err, io, &m) ||
      !portable_parse_manifest(metadata, id, b.manifest, err) ||
      !read_regular(gen, "song.twill", kPortableMaxSongBytes, size_t(b.manifest.song_bytes), b.song, err, io, &song) ||
      !check_song(b.song, b.manifest, err)) return false;
  verified.files.push_back({false, "manifest", m});
  verified.files.push_back({false, "song.twill", song});
  if (expect_song && *expect_song != b.song) return bad(err, "Existing generation has different song bytes");
  uint64_t decoded = 0;
  for (const auto& item : b.manifest.assets) {
    Bytes bytes;
    if (!read_regular(assets, item.token.substr(7), kPortableMaxAssetBytes, size_t(item.bytes), bytes, err, io, &blob) ||
        !check_blob(item, bytes, decoded, err)) return false;
    verified.files.push_back({true, item.token.substr(7), blob});
    if (expected) {
      const auto it = expected->find(item.token);
      if (it == expected->end() || bytes != it->second->bytes) return bad(err, "Existing asset collision: " + item.token);
    }
    if (out) b.blobs.push_back({item.token, std::move(bytes)});
  }
  if (!verified.unchanged(gen, assets, err)) return false;
  if (proof) *proof = std::move(verified);
  if (out) *out = std::move(b);
  return true;
}
bool check_head(int pkg, const std::string& expected, std::string& err, const PortableIo* io) {
  std::string disk;
  return pointer_read(pkg, "HEAD", disk, err, io) &&
         (disk == expected || bad(err, "HEAD changed; reopen before saving"));
}

// On an ordinary failed first save remove only exact inodes *this transaction* put inside its
// private directory, in reverse publication order. Never recursively delete an arbitrary entry.
// A crash may leave the hidden staging tree; it is uncommitted and never chosen for recovery.
struct PrivateContents {
  int root = -1;
  struct Item { std::string path; struct stat node{}; };
  std::vector<Item> items;
  void record(int parent, const std::string& name, const std::string& path) {
    if (root < 0) return;
    Item it{path, {}};
    if (probe(parent, name, it.node) == Entry::Present) items.push_back(std::move(it));
  }
  ~PrivateContents() {
    if (root < 0) return;
    for (auto it = items.rbegin(); it != items.rend(); ++it) {
      auto parent = Fd(::openat(root, ".", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
      size_t pos = 0;
      for (size_t slash; parent && (slash = it->path.find('/', pos)) != std::string::npos; pos = slash + 1)
        parent = Fd(::openat(parent.get(), it->path.substr(pos, slash - pos).c_str(),
                             O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
      const auto leaf = it->path.substr(pos);
      struct stat at{};
      if (parent && probe(parent.get(), leaf, at) == Entry::Present && same_node(it->node, at))
        ::unlinkat(parent.get(), leaf.c_str(), S_ISDIR(at.st_mode) ? AT_REMOVEDIR : 0);
    }
  }
};

bool put_blob(int assets, const PortableBlob& blob, PrivateContents& owned, std::string& err, const PortableIo* io) {
  const auto file = blob.token.substr(7);
  struct stat st{};
  switch (probe(assets, file, st)) {
  case Entry::Error: return os_bad(err, "Inspect " + file);
  case Entry::Present: {
    Bytes existing;
    return read_regular(assets, file, kPortableMaxAssetBytes, blob.bytes.size(), existing, err, io) &&
           (existing == blob.bytes || bad(err, "Existing immutable asset has different contents: " + file));
  }
  case Entry::Absent: break;
  }
  OwnedName tmp;
  if (!scratch_file(assets, blob.bytes, tmp, err, io)) return false;
  Bytes stored;
  if (!read_regular(assets, tmp.name, kPortableMaxAssetBytes, blob.bytes.size(), stored, err, io) ||
      stored != blob.bytes) return bad(err, "Staged asset failed read-back: " + file);
  if (!gate(io, PortablePoint::AssetPublish, "Publish asset", err)) return false;
  if (!tmp.still_owned()) return bad(err, "Staged asset moved");
  if (!rename_new(assets, tmp.name, file, err)) return false;
  tmp.remove = false;
  owned.record(assets, file, blob.token);
  return true;
}
bool put_generation(int gens, int assets, const PortableBundle& in, const Bytes& metadata, const BlobIndex& by_token,
                    PrivateContents& owned, ReadSet& proof, std::string& err, const PortableIo* io) {
  const auto& id = in.manifest.generation;
  struct stat st{};
  switch (probe(gens, id, st)) {
  case Entry::Error: return os_bad(err, "Inspect generation");
  case Entry::Present: {
    auto dir = directory(gens, id, err);
    return dir && read_generation(dir.get(), assets, id, nullptr, &by_token, &in.song, err, io, &proof);
  }
  case Entry::Absent: break;
  }
  OwnedName stage;
  auto dir = scratch_dir(gens, stage, err);
  if (!dir) return false;
  OwnedName song, manifest;
  if (!write_named(dir.get(), "song.twill", in.song, song, err, io) ||
      !write_named(dir.get(), "manifest", metadata, manifest, err, io) ||
      !read_generation(dir.get(), assets, id, nullptr, &by_token, &in.song, err, io, &proof) ||
      !sync_fd(dir.get(), true, err, io) || !gate(io, PortablePoint::GenerationPublish, "Publish generation", err)) return false;
  if (!stage.still_owned()) return bad(err, "Staged generation moved");
  if (!proof.unchanged(dir.get(), assets, err) || !rename_new(gens, stage.name, id, err)) return false;
  song.remove = manifest.remove = stage.remove = false;  // immutable, never unlink through these FDs after publish
  const auto path = "generations/" + id;
  owned.record(gens, id, path);
  owned.record(dir.get(), "song.twill", path + "/song.twill");
  owned.record(dir.get(), "manifest", path + "/manifest");
  return true;
}
bool source_path(const std::string& path) {
  if (path.size() > 1024 || path.compare(0, 8, "samples/") != 0 || path.size() == 8 || path.back() == '/' ||
      path.find('\0') != std::string::npos || path.find(':') != std::string::npos || !storage::safe_parts(path))
    return false;
  unsigned depth = 0;
  for (size_t pos = 0; pos < path.size();) {
    const auto next = path.find('/', pos);
    const auto len = (next == std::string::npos ? path.size() : next) - pos;
    if (len == 0 || len > 255 || path[pos] == '.' || ++depth > 32) return false;
    if (next == std::string::npos) break;
    pos = next + 1;
  }
  return true;
}
bool valid_root(int root, std::string& err) {
  struct stat st{};
  return (root >= 0 && ::fstat(root, &st) == 0 && S_ISDIR(st.st_mode)) ||
         bad(err, "Portable projects are not available on this platform or data root");
}
}  // namespace

bool portable_read_source(int root, const std::string& relative, Bytes& out, std::string& err, const PortableIo* io) {
  err.clear();
  if (!valid_root(root, err)) return false;
  if (!source_path(relative)) return bad(err, "Only files inside the fork's samples/ folder can be bundled");
  int parent = root;
  size_t pos = 0;
  std::vector<std::pair<std::string, Fd>> chain;
  for (size_t slash; (slash = relative.find('/', pos)) != std::string::npos; pos = slash + 1) {
    const auto name = relative.substr(pos, slash - pos);
    auto fd = directory(parent, name, err);
    if (!fd) return false;
    parent = fd.get();
    chain.emplace_back(name, std::move(fd));
  }
  Bytes bytes;
  if (!read_regular(parent, relative.substr(pos), kPortableMaxAssetBytes, kNoSize, bytes, err, io)) return false;
  if (bytes.empty()) return bad(err, "Empty source sample");
  parent = root;
  for (const auto& d : chain) {
    if (!bound(parent, d.first, d.second.get())) return bad(err, "Sample folder moved during import");
    parent = d.second.get();
  }
  out.swap(bytes);
  return true;
}

bool portable_read_asset(int root, const std::string& leaf, const std::string& token, Bytes& out,
                         std::string& err, const PortableIo* io) {
  err.clear();
  if (!valid_root(root, err)) return false;
  if (!portable_leaf(leaf) || !portable_token(token)) return bad(err, "Invalid portable asset name");
  auto shelf = directory(root, "portable", err);
  if (!shelf) return false;
  auto pkg = directory(shelf.get(), leaf + kSuffix, err);
  if (!pkg) return false;
  auto assets = directory(pkg.get(), "assets", err);
  Bytes bytes;
  uint64_t decoded = 0;
  if (!assets || !read_regular(assets.get(), token.substr(7), kPortableMaxAssetBytes, kNoSize, bytes, err, io) ||
      !check_blob({token, bytes.size()}, bytes, decoded, err)) return false;
  if (!bound(root, "portable", shelf.get()) || !bound(shelf.get(), leaf + kSuffix, pkg.get()) ||
      !bound(pkg.get(), "assets", assets.get())) return bad(err, "Container moved during asset read");
  out.swap(bytes);
  return true;
}

bool portable_list(int root, std::vector<std::string>& out, std::string& err) {
  err.clear();
  if (!valid_root(root, err)) return false;
  struct stat st{};
  if (probe(root, "portable", st) == Entry::Absent) { out.clear(); return true; }
  auto shelf = directory(root, "portable", err);
  if (!shelf) return false;
  DIR* listing = ::fdopendir(shelf.get());
  if (!listing) return os_bad(err, "List portable projects");
  const int parent = shelf.release();  // fdopendir owns this FD
  std::vector<std::string> names;
  size_t scanned = 0;
  for (;;) {
    errno = 0;
    auto* entry = ::readdir(listing);
    if (!entry) {
      const int e = errno;
      ::closedir(listing);
      if (e) { errno = e; return os_bad(err, "Read project listing"); }
      break;
    }
    if (++scanned > 8192) { ::closedir(listing); return bad(err, "Too many entries in portable/"); }
    std::string name = entry->d_name;
    const size_t suffix = sizeof(kSuffix) - 1;
    if (name.size() <= suffix || name.compare(name.size() - suffix, suffix, kSuffix)) continue;
    const std::string leaf = name.substr(0, name.size() - suffix);
    if (portable_leaf(leaf) && probe(parent, name, st) == Entry::Present && S_ISDIR(st.st_mode) && same_volume(parent, st))
      names.push_back(leaf);
    if (names.size() > 1024) { ::closedir(listing); return bad(err, "Too many portable projects"); }
  }
  std::sort(names.begin(), names.end());
  out.swap(names);
  return true;
}

bool portable_previous_available(int root, const std::string& leaf) {
  std::string error, id;
  if (!valid_root(root, error) || !portable_leaf(leaf)) return false;
  auto shelf = directory(root, "portable", error);
  if (!shelf) return false;
  auto pkg = directory(shelf.get(), leaf + kSuffix, error);
  return pkg && pointer_read(pkg.get(), "LAST_GOOD", id, error, nullptr);
}

bool portable_open(int root, const std::string& leaf, bool previous, PortableBundle& out,
                   std::string& err, const PortableIo* io) {
  err.clear();
  if (!valid_root(root, err)) return false;
  if (!portable_leaf(leaf)) return bad(err, "Invalid portable project name");
  auto shelf = directory(root, "portable", err);
  if (!shelf) return false;
  const auto name = leaf + kSuffix;
  auto pkg = directory(shelf.get(), name, err);
  if (!pkg) return false;
  std::string generation;
  if (!pointer_read(pkg.get(), previous ? "LAST_GOOD" : "HEAD", generation, err, io)) return false;
  auto gens = directory(pkg.get(), "generations", err);
  if (!gens) return false;
  auto gen = directory(gens.get(), generation, err);
  if (!gen) return false;
  auto assets = directory(pkg.get(), "assets", err);
  PortableBundle b;
  if (!assets || !read_generation(gen.get(), assets.get(), generation, &b, nullptr, nullptr, err, io)) return false;
  if (!bound(root, "portable", shelf.get()) || !bound(shelf.get(), name, pkg.get()) ||
      !bound(pkg.get(), "assets", assets.get()) || !bound(pkg.get(), "generations", gens.get()) ||
      !bound(gens.get(), generation, gen.get())) return bad(err, "Container moved while opening");
  out = std::move(b);
  return true;
}

PortableCommit portable_commit(int root, const std::string& leaf, const std::string& expectedHead,
                               const PortableBundle& in, std::string& err, const PortableIo* io) {
  using R = PortableCommit;
  err.clear();
  if (!valid_root(root, err)) return R::Failed;
  if (!portable_leaf(leaf) || (!expectedHead.empty() && !portable_digest(expectedHead))) {
    bad(err, "Invalid portable project name or expected version"); return R::Failed;
  }
  Bytes meta;
  BlobIndex by_token;
  if (!input_ok(in, meta, by_token, err)) return R::Failed;
  const bool creating = expectedHead.empty();
  auto shelf = creating ? ensure_dir(root, "portable", err, io) : directory(root, "portable", err);
  if (!shelf) return R::Failed;
  const auto name = leaf + kSuffix;
  struct stat entry{};
  OwnedName stage;
  Fd pkg;
  if (creating) {
    if (!lock_writer(shelf.get(), err)) return R::Failed;
    if (probe(shelf.get(), name, entry) != Entry::Absent) {
      bad(err, "Project name already exists or is inaccessible; choose another"); return R::Failed;
    }
    // Also persist a shelf created during an earlier interrupted first save.
    if (!sync_fd(root, true, err, io)) return R::Failed;
    pkg = scratch_dir(shelf.get(), stage, err);
  } else {
    pkg = directory(shelf.get(), name, err);  // NEVER recreate a moved/missing associated project
  }
  if (!pkg || !lock_writer(pkg.get(), err)) return R::Failed;
  const auto pkg_name = creating ? stage.name : name;
  PrivateContents owned;
  if (creating) owned.root = pkg.get();
  auto assets = creating ? ensure_dir(pkg.get(), "assets", err, io, true) : directory(pkg.get(), "assets", err);
  if (!assets) return R::Failed;
  if (creating) owned.record(pkg.get(), "assets", "assets");
  auto gens = creating ? ensure_dir(pkg.get(), "generations", err, io, true) : directory(pkg.get(), "generations", err);
  if (!gens) return R::Failed;
  if (creating) owned.record(pkg.get(), "generations", "generations");

  auto still_here = [&]() {
    return (bound(root, "portable", shelf.get()) && bound(shelf.get(), pkg_name, pkg.get()) &&
            bound(pkg.get(), "assets", assets.get()) && bound(pkg.get(), "generations", gens.get())) ||
           bad(err, "Project folder changed; reopen before saving");
  };
  const auto& id = in.manifest.generation;
  Fd prior;
  ReadSet old_verified, new_verified;
  if (!creating) {
    if (!check_head(pkg.get(), expectedHead, err, io)) return R::Failed;
    prior = directory(gens.get(), expectedHead, err);
    const bool identical = expectedHead == id;
    if (!prior || !read_generation(prior.get(), assets.get(), expectedHead, nullptr,
                                  identical ? &by_token : nullptr, identical ? &in.song : nullptr, err, io, &old_verified))
      return R::Failed;  // never promote a damaged current HEAD to LAST_GOOD
    if (identical)
      return still_here() && (bound(gens.get(), id, prior.get()) || bad(err, "Current generation moved")) &&
             check_head(pkg.get(), id, err, io) && old_verified.unchanged(prior.get(), assets.get(), err)
                 ? R::Saved : R::Failed;  // no churn or loss of the last distinct version
  }

  for (const auto& blob : in.blobs)
    if (!put_blob(assets.get(), blob, owned, err, io)) return R::Failed;
  if (!sync_fd(assets.get(), true, err, io) || !put_generation(gens.get(), assets.get(), in, meta, by_token, owned, new_verified, err, io) ||
      !sync_fd(gens.get(), true, err, io)) return R::Failed;
  auto candidate = directory(gens.get(), id, err);
  if (!candidate) return R::Failed;
  // Tested again immediately before each pointer rename, not merely at the start of a long copy.
  // Cooperating writers are mutually exclusive; filesystem clients that ignore flock are not a CAS API.
  auto ready = [&]() {
    if (!still_here()) return false;
    if (!bound(gens.get(), id, candidate.get())) return bad(err, "New generation moved before publish");
    if (!new_verified.unchanged(candidate.get(), assets.get(), err)) return false;
    if (creating) {
      return probe(pkg.get(), "HEAD", entry) == Entry::Absent || bad(err, "Unexpected HEAD in private staging");
    }
    return (bound(gens.get(), expectedHead, prior.get()) || bad(err, "Previous generation moved before publish")) &&
           check_head(pkg.get(), expectedHead, err, io) && old_verified.unchanged(prior.get(), assets.get(), err);
  };
  if (!ready()) return R::Failed;
  if (!creating) {
    const auto existing = probe(pkg.get(), "LAST_GOOD", entry);
    if (existing == Entry::Error) { os_bad(err, "Inspect LAST_GOOD"); return R::Failed; }
    if (existing == Entry::Present) {
      std::string old_previous;
      if (!pointer_read(pkg.get(), "LAST_GOOD", old_previous, err, io)) return R::Failed;
    }
    if (!pointer_write(pkg.get(), "LAST_GOOD", expectedHead, PortablePoint::LastGoodPublish,
                       existing == Entry::Present, err, io, ready) || !sync_fd(pkg.get(), true, err, io))
      return R::Failed;
  }
  if (!pointer_write(pkg.get(), "HEAD", id, PortablePoint::HeadPublish, !creating, err, io, ready)) return R::Failed;
  if (creating) owned.record(pkg.get(), "HEAD", "HEAD");
  if (!gate(io, PortablePoint::AfterHeadRename, "After HEAD rename", err) || !sync_fd(pkg.get(), true, err, io) ||
      !still_here()) {
    if (creating) return R::Failed;  // only a PRIVATE staging HEAD existed
    err = "HEAD was renamed; reopen to confirm the result: " + err; return R::Uncertain;
  }
  if (creating) {
    if (!gate(io, PortablePoint::ContainerPublish, "Publish first container", err) || !still_here() ||
        !rename_new(shelf.get(), stage.name, name, err)) return R::Failed;
    stage.remove = false;
    owned.root = -1;  // public now, even if the following sync fails: NEVER clean up after this
    if (!gate(io, PortablePoint::AfterContainerRename, "After first container rename", err) ||
        !sync_fd(shelf.get(), true, err, io) || !bound(root, "portable", shelf.get()) || !bound(shelf.get(), name, pkg.get())) {
      err = "Container was renamed; reopen to confirm the result" + (err.empty() ? std::string() : ": " + err);
      return R::Uncertain;
    }
  }
  return R::Saved;
}

#else  // Anything without the POSIX primitives fails closed, without mounting or touching legacy data.
namespace {
bool unsupported(std::string& error) { return bad(error, "Portable projects are not available on this platform"); }
}
bool portable_previous_available(int, const std::string&) { return false; }
bool portable_open(int, const std::string&, bool, PortableBundle&, std::string& e, const PortableIo*) { return unsupported(e); }
PortableCommit portable_commit(int, const std::string&, const std::string&, const PortableBundle&, std::string& e,
                               const PortableIo*) { unsupported(e); return PortableCommit::Failed; }
bool portable_list(int, std::vector<std::string>&, std::string& e) { return unsupported(e); }
bool portable_read_source(int, const std::string&, std::vector<uint8_t>&, std::string& e, const PortableIo*) { return unsupported(e); }
bool portable_read_asset(int, const std::string&, const std::string&, std::vector<uint8_t>&, std::string& e,
                         const PortableIo*) { return unsupported(e); }
#endif
}  // namespace twill
