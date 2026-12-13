// Non-audio-thread storage for the native SDL and web ports. Pin the selected directory rather
// than checking a string and then reopening it through the current working directory.
#pragma once

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <limits.h>
#include <string>
#include <sys/stat.h>
#if defined(__linux__) && !defined(__EMSCRIPTEN__)
#include <sys/syscall.h>
#endif
#include <unistd.h>
#include <utility>
#include <vector>

namespace twill {
namespace storage {
class Fd {
 public:
  explicit Fd(int fd = -1) : fd_(fd) {}
  ~Fd() { if (fd_ >= 0) ::close(fd_); }
  Fd(Fd&& other) noexcept : fd_(other.release()) {}
  Fd& operator=(Fd&& other) noexcept {
    if (this != &other) { if (fd_ >= 0) ::close(fd_); fd_ = other.release(); }
    return *this;
  }
  Fd(const Fd&) = delete;
  Fd& operator=(const Fd&) = delete;
  int get() const { return fd_; }
  int release() { const int f = fd_; fd_ = -1; return f; }
  explicit operator bool() const { return fd_ >= 0; }
 private:
  int fd_;
};

inline bool within(const std::string& path, const std::string& root) {
  return path == root || (path.size() > root.size() && path[root.size()] == '/' &&
                           path.compare(0, root.size(), root) == 0);
}

// Only exact OS-defined aliases, never an arbitrary link in an app-selected path.
inline std::string absolute(const char* value) {
  if (!value || value[0] != '/') return {};
  std::string path = value;
  if (path.find("//") != std::string::npos) return {};
  while (path.size() > 1 && path.back() == '/') path.pop_back();
  for (unsigned char c : path) if (c < 32 || c == 127 || c == '\\') return {};
  if (path.find("/./") != std::string::npos ||
      path.find("/../") != std::string::npos ||
      (path.size() >= 2 && path.compare(path.size() - 2, 2, "/.") == 0) ||
      (path.size() >= 3 && path.compare(path.size() - 3, 3, "/..") == 0)) return {};
#ifdef __APPLE__
  for (const char* part : {"/tmp", "/var", "/etc"}) {
    if (!within(path, part)) continue;
    char dest[80] = {};
    const auto n = ::readlink(part, dest, sizeof(dest) - 1);
    const std::string expected = std::string("private") + part;
    if (n > 0 && (dest == expected || dest == "/" + expected)) path = "/private" + path;
    break;
  }
#endif
  return path;
}

inline std::string fold_ascii(std::string name) {
  for (char& c : name) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
  return name;
}

inline bool legacy_name(const std::string& name) {
  const auto plain = fold_ascii(name);
  return plain == "twill" || plain == "twillstudio" || plain == "twill studio" ||
         plain == "twill-studio" || plain == "twillstudio.pak" || plain == "twill studio.pak" ||
         plain == "fluorescent";
}

inline bool safe_parts(const std::string& rel) {
  size_t pos = 0;
  while (pos < rel.size()) {
    const size_t next = rel.find('/', pos);
    const std::string part = rel.substr(pos, next - pos);
    if (part.empty() || part == "." || part == ".." || legacy_name(part)) return false;
    for (unsigned char c : part) if (c < 32 || c == 127 || c == '\\') return false;
    if (next == std::string::npos) break;
    pos = next + 1;
  }
  return true;
}

inline Fd dir_child(int parent, const std::string& leaf, bool create) {
  // Do not substitute stat(): a symlink to an existing dir must not be traversed.
  struct stat st{};
  if (::fstatat(parent, leaf.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
    if (errno != ENOENT || !create) return Fd{};
    if (::mkdirat(parent, leaf.c_str(), 0755) != 0 && errno != EEXIST) return Fd{};
  } else if (!S_ISDIR(st.st_mode)) return Fd{};
  return Fd(::openat(parent, leaf.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
}

inline Fd walk_dirs(Fd at, const std::string& rel, bool create) {
  for (size_t pos = 0; at && pos < rel.size();) {
    const size_t next = rel.find('/', pos);
    at = dir_child(at.get(), rel.substr(pos, next - pos), create);
    if (next == std::string::npos) break;
    pos = next + 1;
  }
  return at;
}

inline Fd open_abs_dir(const std::string& abs) {
  if (abs.empty() || abs[0] != '/' || !safe_parts(abs.substr(1))) return Fd{};
  return walk_dirs(Fd(::open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC)), abs.substr(1), false);
}

inline bool write_all(int fd, const void* bytes, size_t size) {
  const auto* p = static_cast<const uint8_t*>(bytes);
  while (size) {
    const ssize_t n = ::write(fd, p, size);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    p += n;
    size -= size_t(n);
  }
  return true;
}

inline bool sync_file(int fd) {
  int rc;
  do { rc = ::fsync(fd); } while (rc < 0 && errno == EINTR);
  return rc == 0;
}

// SFZ / Decent Sampler packages routinely reference ../Samples from a Presets subdirectory.
// Normalize that syntax for READS only. A relative lookup still cannot ascend above the pin.
inline bool read_path(const char* name, std::string& out) {
  if (!name) return false;
  std::string path = name;
  const bool abs = !path.empty() && path.front() == '/';
  std::vector<std::string> parts;
  for (size_t pos = 0; pos < path.size();) {
    const size_t next = path.find('/', pos);
    auto part = path.substr(pos, next - pos);
    for (unsigned char c : part) if (c < 32 || c == 127 || c == '\\') return false;
    if (part == "..") {
      if (!parts.empty()) parts.pop_back();
      else if (!abs) return false;
    } else if (!part.empty() && part != ".") {
      parts.push_back(std::move(part));
    }
    if (next == std::string::npos) break;
    pos = next + 1;
  }
  out = abs ? "/" : "";
  for (size_t i = 0; i < parts.size(); ++i) { if (i) out += '/'; out += parts[i]; }
  if (abs) out = absolute(out.c_str());
  return true;
}

inline std::string up(const std::string& path) {
  const auto slash = path.rfind('/');
  return slash == 0 ? "/" : path.substr(0, slash);
}
inline std::string child_path(const std::string& base, const std::string& child) {
  return base == "/" ? "/" + child : base + "/" + child;
}

// Resolve existing ancestors, including reverse aliases (old dir -> proposed new dir). This
// also works BEFORE first launch when the target of such an alias has not been made yet.
inline std::string physical(const std::string& path, int followed = 0) {
  if (path.empty() || followed > 32) return {};
  std::string part = path, rest;
  for (;;) {
    char* real = ::realpath(part.c_str(), nullptr);
    if (real) {
      std::string out(real);
      std::free(real);
      return rest.empty() ? out : child_path(out, rest);
    }
    if (errno != ENOENT && errno != ENOTDIR) return {};
    struct stat st{};
    if (::lstat(part.c_str(), &st) == 0) {
      if (!S_ISLNK(st.st_mode)) return {};
      char target[PATH_MAX + 1] = {};
      const auto n = ::readlink(part.c_str(), target, PATH_MAX);
      if (n <= 0 || n >= PATH_MAX) return {};
      std::string next, raw = target[0] == '/' ? target : child_path(up(part), target);
      if (!rest.empty()) raw = child_path(raw, rest);
      if (!read_path(raw.c_str(), next)) return {};
      return physical(next, followed + 1);
    }
    if (part == "/") return {};
    const auto name = part.substr(part.rfind('/') + 1);
    rest = rest.empty() ? name : name + "/" + rest;
    part = up(part);
  }
}

inline bool same_dir(const struct stat& a, const struct stat& b) {
  return S_ISDIR(a.st_mode) && S_ISDIR(b.st_mode) && a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}
inline bool has_ancestor(std::string path, const struct stat* ancestor) {
  if (!ancestor) return false;
  for (;;) {
    struct stat node{};
    if (::stat(path.c_str(), &node) == 0 && same_dir(node, *ancestor)) return true;
    if (path == "/") return false;
    path = up(path);
  }
}

// Inspect namespace metadata only; never load or migrate an original project's contents.
inline bool overlaps_old(const std::string& old, const std::string& candidate, const struct stat* existing) {
  struct stat entry{}, target{};
  if (::lstat(old.c_str(), &entry) != 0) return errno != ENOENT && errno != ENOTDIR;
  if (!S_ISDIR(entry.st_mode) && !S_ISLNK(entry.st_mode)) return false;
  const auto canonical = physical(old);
  if (canonical.empty()) return true;
  if (within(canonical, candidate) || within(candidate, canonical)) return true;
  const bool exists = ::stat(canonical.c_str(), &target) == 0;
  if ((exists && has_ancestor(candidate, &target)) || has_ancestor(canonical, existing)) return true;
  // A dangling link and a prospective directory have no inode to compare: reject just the
  // overlapping spelling, folded for removable/case-insensitive media, not unrelated roots.
  if (!exists || !existing) {
    const auto a = fold_ascii(canonical), b = fold_ascii(candidate);
    return within(a, b) || within(b, a);
  }
  return false;
}

// Refuse common mount/storage umbrellas and both directions of any known legacy alias. Path
// spellings alone aren't identity on macOS or case-insensitive SD volumes.
inline bool dedicated(const std::string& root) {
  if (root.size() < 2 || !safe_parts(root.substr(1))) return false;
  if (root.find('/', 1) == std::string::npos && root != "/twill-move") return false;
  const auto lower = fold_ascii(root), leaf = lower.substr(lower.rfind('/') + 1);
  if (leaf == "ports" || leaf == "apps" || leaf == "tools" || leaf == "sdcard" ||
      leaf == "application support" || lower == "/private/tmp" || lower == "/private/var" ||
      lower == "/private/etc" || up(lower) == "/volumes") return false;
  const auto candidate = physical(root);
  if (candidate.empty()) return false;
  struct stat st{};
  const auto* existing = ::stat(root.c_str(), &st) == 0 ? &st : nullptr;
  const auto home = absolute(std::getenv("HOME")), xdg = absolute(std::getenv("XDG_DATA_HOME"));
  for (const auto& base : {home, xdg, home.empty() ? "" : home + "/Library/Application Support",
                           home.empty() ? "" : home + "/.local/share"}) {
    if (base.empty()) continue;
    const auto shared = physical(base);
    if (within(base, root) || (!shared.empty() && has_ancestor(shared, existing))) return false;
    if (overlaps_old(base + "/Twill Studio", candidate, existing) ||
        overlaps_old(base + "/TwillStudio", candidate, existing)) return false;
  }
  for (std::string base = root;; base = up(base)) {
    for (const char* old : {"Twill Studio", "TwillStudio", "twill-studio", "twill", "Fluorescent",
                            "TwillStudio.pak", "Twill Studio.pak", "ports/twill", "Apps/Twill"}) {
      if (overlaps_old(child_path(base, old), candidate, existing)) return false;
    }
    if (base == "/") break;
  }
  for (const char* old : {"/mnt/SDCARD/TwillStudio", "/userdata/roms/ports/twill", "/roms/ports/twill"})
    if (overlaps_old(old, candidate, existing)) return false;
  return true;
}

class AppStorage {
 public:
  // The base must already exist; only the final dedicated directory can be created. In particular
  // an absent card mount is never reconstructed by recursively making directories on the host.
  bool select(const std::string& candidate, bool create = true) {
    const auto root = absolute(candidate.c_str());
    if (!dedicated(root)) return false;
    const auto slash = root.rfind('/');
    Fd parent = open_abs_dir(slash == 0 ? "/" : root.substr(0, slash));
    if (!parent) return false;
    Fd dir = dir_child(parent.get(), root.substr(slash + 1), create);
    struct stat st{}, base_stat{};
    if (!dir || ::fstat(dir.get(), &st) != 0 || ::fstat(parent.get(), &base_stat) != 0 ||
        !(st.st_mode & 0222)) return false;
#ifndef __EMSCRIPTEN__
    if (st.st_dev != base_stat.st_dev) return false;
#endif
    // Check actual access (ACLs, read-only mounts), without opening or truncating any old file.
    std::string tmp;
    Fd probe = temp(dir.get(), tmp);
    if (!probe || ::unlinkat(dir.get(), tmp.c_str(), 0) != 0) return false;
    root_ = root;
    fd_ = std::move(dir);
    return true;
  }

  const std::string& root() const { return root_; }
  int root_fd() const { return fd_.get(); }  // borrowed, never close or change its directory offset

  bool is_external_read(const char* name) const {
    if (!name || name[0] != '/' || !fd_) return false;
    const std::string abs = absolute(name);
    return !abs.empty() && !within(abs, root_);
  }

  Fd read(const char* name) const {
    std::string path, leaf;
    if (!read_path(name, path)) return Fd{};
    // Absolute paths outside the data root are read-only source files picked in the browser.
    if (is_external_read(path.c_str())) return Fd(::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
    auto parent = parent_of(path.c_str(), leaf);
    if (!parent) return Fd{};
    Fd file(::openat(parent.get(), leaf.c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC));
    struct stat st{};
    if (!file || ::fstat(file.get(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_nlink != 1) return Fd{};
    return file;
  }

  Fd directory(const char* name, bool create) const {
    std::string rel;
    if (!relative(name, rel)) return Fd{};
    return walk_dirs(fresh_root(), rel, create);
  }

  bool replace(const char* name, const std::vector<uint8_t>& bytes, bool checkpoint = false,
               bool create_only = false, const std::vector<uint8_t>* expected = nullptr) {
    std::string leaf, tmp;
    Fd parent = parent_of(name, leaf);
    if (!parent || !regular_target(parent.get(), leaf, true)) return false;
    Fd scratch = temp(parent.get(), tmp);
    if (!scratch) return false;
    const bool wrote = write_all(scratch.get(), bytes.data(), bytes.size()) &&
                       (!checkpoint || sync_file(scratch.get()));
    const bool closed = ::close(scratch.release()) == 0;
    if (wrote && closed && regular_target(parent.get(), leaf, true) &&
        (!expected || matches(parent.get(), leaf.c_str(), *expected)) &&
        (create_only ? publish_new(parent.get(), tmp.c_str(), leaf.c_str())
                     : ::renameat(parent.get(), tmp.c_str(), parent.get(), leaf.c_str()) == 0))
      return !checkpoint || sync_file(parent.get());
    ::unlinkat(parent.get(), tmp.c_str(), 0);
    return false;
  }

  bool remove(const char* name) {
    std::string leaf;
    Fd parent = parent_of(name, leaf);
    return parent && regular_target(parent.get(), leaf, false) && ::unlinkat(parent.get(), leaf.c_str(), 0) == 0;
  }

 private:
  // Compare against the previously loaded bytes *after* the possibly slow SD write.
  // Use a bounded buffer and verify that the path still names the file we just read.
  static bool matches(int parent, const char* leaf, const std::vector<uint8_t>& bytes) {
    Fd file(::openat(parent, leaf, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC));
    struct stat first{}, last{};
    if (!file || ::fstat(file.get(), &first) || !S_ISREG(first.st_mode) || first.st_nlink != 1 ||
        first.st_size != off_t(bytes.size())) return false;
    uint8_t buf[8192];
    for (size_t i = 0; i < bytes.size();) {
      const auto n = ::read(file.get(), buf, sizeof buf);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0 || size_t(n) > bytes.size() - i || std::memcmp(buf, bytes.data() + i, size_t(n))) return false;
      i += size_t(n);
    }
    return !::fstatat(parent, leaf, &last, AT_SYMLINK_NOFOLLOW) && last.st_dev == first.st_dev &&
           last.st_ino == first.st_ino && last.st_size == first.st_size && last.st_nlink == 1;
  }

  static bool publish_new(int parent, const char* temp, const char* leaf) {
#if defined(__APPLE__)
    return ::renameatx_np(parent, temp, parent, leaf, RENAME_EXCL) == 0;
#elif defined(SYS_renameat2) && !defined(__EMSCRIPTEN__)
    return ::syscall(SYS_renameat2, parent, temp, parent, leaf, 1u /* RENAME_NOREPLACE */) == 0;
#elif defined(__EMSCRIPTEN__)
    // The web port's in-memory filesystem has a single synchronous writer.
    struct stat st{};
    return ::fstatat(parent, leaf, &st, AT_SYMLINK_NOFOLLOW) < 0 && errno == ENOENT &&
           ::renameat(parent, temp, parent, leaf) == 0;
#else
    return false;
#endif
  }

  bool relative(const char* name, std::string& result) const {
    if (!fd_ || !name) return false;
    if (name[0] == '/') {
      const auto abs = absolute(name);
      if (!within(abs, root_)) return false;
      result = abs == root_ ? "" : abs.substr(root_.size() + 1);
    } else {
      result = name;
      if (result.find("//") != std::string::npos) return false;
      if (!result.empty() && result.back() == '/') result.pop_back();
    }
    return safe_parts(result);
  }

  Fd fresh_root() const {
    // dup would share the directory stream position, so a second list of the root would be empty.
    return Fd(::openat(fd_.get(), ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
  }

  Fd parent_of(const char* name, std::string& leaf) const {
    if (!name || !*name || name[std::strlen(name) - 1] == '/') return Fd{};
    std::string rel;
    if (!relative(name, rel) || rel.empty()) return Fd{};
    const size_t i = rel.rfind('/');
    leaf = i == std::string::npos ? rel : rel.substr(i + 1);
    if (leaf.empty()) return Fd{};
    return walk_dirs(fresh_root(), i == std::string::npos ? "" : rel.substr(0, i), false);
  }

  static bool regular_target(int parent, const std::string& leaf, bool absent_ok) {
    struct stat st{};
    if (::fstatat(parent, leaf.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0)
      return absent_ok && errno == ENOENT;
    return S_ISREG(st.st_mode) && st.st_nlink == 1 && (st.st_mode & 0222);
  }

  Fd temp(int parent, std::string& name) {
    for (int i = 0; i != 64; ++i) {
      name = ".twill-move-" + std::to_string(::getpid()) + "-" + std::to_string(++serial_);
      Fd file(::openat(parent, name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
      if (file || errno != EEXIST) return file;
    }
    return Fd{};
  }

  Fd fd_;
  std::string root_;
  unsigned serial_ = 0;  // UI thread only
};
}  // namespace storage
}  // namespace twill
