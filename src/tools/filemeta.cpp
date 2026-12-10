// POSIX launcher metadata/log binding. TrimUI's small BusyBox lacks stat and mv -T.
// This tool is a sibling of the signed-off application, not a runtime/system installer.
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

struct Directory {
  int fd = -1;
  Directory() = default;
  ~Directory() { if (fd >= 0) close(fd); }
  Directory(const Directory&) = delete;
  Directory& operator=(const Directory&) = delete;
};

bool component(const char* p, size_t n) {
  return n > 0 && n <= NAME_MAX && !(n == 1 && p[0] == '.') &&
         !(n == 2 && p[0] == '.' && p[1] == '.');
}

// Pin each directory component without ever following a symlink. A path must be
// absolute and canonical; the caller cannot redirect work through a different mount.
bool open_parent(const char* path, Directory& dir, const char*& leaf) {
  if (!path || path[0] != '/' || std::strlen(path) >= PATH_MAX) return false;
  const int flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW;
  dir.fd = open("/", flags);
  if (dir.fd < 0) return false;
  for (const char* p = path + 1;;) {
    const char* slash = std::strchr(p, '/');
    const size_t n = slash ? size_t(slash - p) : std::strlen(p);
    if (!component(p, n)) return false;
    if (!slash) { leaf = p; return true; }
    char name[NAME_MAX + 1];
    std::memcpy(name, p, n);
    name[n] = '\0';
    const int next = openat(dir.fd, name, flags);
    if (next < 0) return false;
    close(dir.fd);
    dir.fd = next;
    p = slash + 1;
  }
}

bool same(const struct stat& a, const struct stat& b) {
  return a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

bool writable_single_file(const struct stat& s) {
  return S_ISREG(s.st_mode) && s.st_nlink == 1 && (s.st_mode & 0222);
}

bool match_fd(int dir, const char* leaf, struct stat& fd) {
  struct stat path{};
  const int flags = fcntl(STDIN_FILENO, F_GETFL);
  return flags >= 0 && (flags & O_ACCMODE) != O_RDONLY &&
         fstat(STDIN_FILENO, &fd) == 0 && writable_single_file(fd) &&
         fstatat(dir, leaf, &path, AT_SYMLINK_NOFOLLOW) == 0 &&
         writable_single_file(path) && same(fd, path);
}

void print_inode(const struct stat& s) {
  std::printf("%ju:%ju\n", uintmax_t(s.st_dev), uintmax_t(s.st_ino));
}

bool metadata(const char* what, const char* path) {
  Directory dir;
  const char* leaf;
  struct stat s{};
  if (!open_parent(path, dir, leaf) || fstatat(dir.fd, leaf, &s, AT_SYMLINK_NOFOLLOW) != 0 ||
      S_ISLNK(s.st_mode)) return false;
  if (std::strcmp(what, "links") == 0) std::printf("%ju\n", uintmax_t(s.st_nlink));
  else if (std::strcmp(what, "mode") == 0) std::printf("%jo\n", uintmax_t(s.st_mode & 07777));
  else if (std::strcmp(what, "inode") == 0) print_inode(s);
  else return false;
  return true;
}

bool match(const char* path) {
  Directory dir;
  const char* leaf;
  struct stat fd{};
  if (!open_parent(path, dir, leaf) || !match_fd(dir.fd, leaf, fd)) return false;
  print_inode(fd);
  return true;
}

bool publish(const char* from, const char* to) {
  Directory dir;
  const char* leaf;
  constexpr char temp_prefix[] = ".twill-move-log.";
  if (!open_parent(from, dir, leaf) || std::strncmp(leaf, temp_prefix, sizeof(temp_prefix) - 1) != 0 ||
      !leaf[sizeof(temp_prefix) - 1]) return false;
  if (std::strncmp(from, to, size_t(leaf - from)) != 0) return false;
  const char* dest = to + (leaf - from);
  if (std::strcmp(dest, "log.txt") != 0 && std::strcmp(dest, "sdk-log.txt") != 0) return false;
  struct stat fd{}, existing{};
  if (!match_fd(dir.fd, leaf, fd) || fd.st_size != 0) return false;
  if (fstatat(dir.fd, dest, &existing, AT_SYMLINK_NOFOLLOW) == 0) {
    if (!writable_single_file(existing)) return false;
  } else if (errno != ENOENT) return false;
  // renameat changes the final directory entry; it cannot descend into a directory or
  // follow a destination link. Recheck our still-open inode before the shell writes.
  return renameat(dir.fd, leaf, dir.fd, dest) == 0 && match_fd(dir.fd, dest, fd);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc == 4 && std::strcmp(argv[1], "metadata") == 0) return !metadata(argv[2], argv[3]);
  if (argc == 3 && std::strcmp(argv[1], "match") == 0) return !match(argv[2]);
  if (argc == 4 && std::strcmp(argv[1], "publish") == 0) return !publish(argv[2], argv[3]);
  return 2;
}
