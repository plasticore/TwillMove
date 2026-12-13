#include "app/CaptureFile.h"
#include "platform/Platform.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <utility>

#if (defined(__APPLE__) || defined(__linux__)) && !defined(__EMSCRIPTEN__)
#define TWILL_CAPTURE_FD 1
#include "platform/PortableStore.h"  // the shared safe filename policy
#include "platform/sdl2/AppStorage.h"
#include <atomic>
#include <cerrno>
#include <cstdio>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
#define DR_WAV_NO_STDIO
#include "dr_wav.h"
#endif

namespace twill {
namespace {
bool bad(std::string& error, const std::string& reason) { error = reason; return false; }
constexpr char kUnsupported[] = "Safe recording storage is unavailable on this platform or data root";

#ifdef TWILL_CAPTURE_FD
using storage::Fd;
constexpr char kSamples[] = "samples", kRecorded[] = "Recorded", kRenders[] = "renders";
constexpr char kPrefix[] = "samples/Recorded/";
constexpr size_t kBlockBytes = 8192;
constexpr uint64_t kHashStart = UINT64_C(14695981039346656037);

void put16(uint8_t* p, uint16_t x) { for (int i = 0; i < 2; ++i) p[i] = uint8_t(x >> (8 * i)); }
void put32(uint8_t* p, uint32_t x) { for (int i = 0; i < 4; ++i) p[i] = uint8_t(x >> (8 * i)); }
uint16_t get16(const uint8_t* p) { return uint16_t(p[0] | (uint16_t(p[1]) << 8)); }
uint32_t get32(const uint8_t* p) {
  return p[0] | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
using FloatHeader = std::array<uint8_t, kCaptureFloatHeaderBytes>;
FloatHeader float_header(uint32_t frames) {
  const uint32_t pcm = frames * 8;
  FloatHeader h{};
  std::memcpy(h.data(), "RIFF", 4); put32(&h[4], pcm + 50);
  std::memcpy(&h[8], "WAVEfmt ", 8); put32(&h[16], 18);
  put16(&h[20], 3); put16(&h[22], 2);
  put32(&h[24], kCaptureFileRate); put32(&h[28], kCaptureFileRate * 8);
  put16(&h[32], 8); put16(&h[34], 32);  // WAVE_FORMAT_IEEE_FLOAT; zero cbSize at 36
  std::memcpy(&h[38], "fact", 4); put32(&h[42], 4); put32(&h[46], frames);
  std::memcpy(&h[50], "data", 4); put32(&h[54], pcm);
  return h;
}

uint64_t hash_bytes(uint64_t hash, const uint8_t* data, size_t size) {
  // FNV-1a is a streaming I/O integrity check, not a trust or portable asset identifier.
  for (size_t i = 0; i < size; ++i) hash = (hash ^ data[i]) * UINT64_C(1099511628211);
  return hash;
}

bool os_bad(std::string& error, const char* action, int code) {
  return bad(error, std::string(action) + ": " + std::strerror(code));
}
int injected(const CaptureIo& io, CapturePoint point) {
  return io.error ? io.error(io.context, point) : 0;
}
size_t transfer(size_t count, const CaptureIo& io) {
  const size_t n = std::min(count, kBlockBytes);
  return io.max_chunk ? std::min(n, io.max_chunk) : n;
}

bool sync_fd(int fd, const CaptureIo& io, CapturePoint point, const char* action, std::string& error) {
  if (const int e = injected(io, point)) return os_bad(error, action, e);
  int rc;
  do { rc = ::fsync(fd); } while (rc < 0 && errno == EINTR);
  return rc == 0 || os_bad(error, action, errno);
}

bool same_inode(const struct stat& a, const struct stat& b) {
  return a.st_dev == b.st_dev && a.st_ino == b.st_ino && (a.st_mode & S_IFMT) == (b.st_mode & S_IFMT);
}
bool valid_file(const struct stat& s, uint64_t bytes) {
  return S_ISREG(s.st_mode) && s.st_nlink == 1 && s.st_size >= 0 && uint64_t(s.st_size) == bytes;
}
bool same_contents(const struct stat& a, const struct stat& b, bool renamed = false) {
  if (!same_inode(a, b) || a.st_size < 0 || !valid_file(a, uint64_t(a.st_size)) ||
      !valid_file(b, uint64_t(a.st_size))) return false;
#if defined(__APPLE__)
  const auto am = a.st_mtimespec, bm = b.st_mtimespec, ac = a.st_ctimespec, bc = b.st_ctimespec;
#else
  const auto am = a.st_mtim, bm = b.st_mtim, ac = a.st_ctim, bc = b.st_ctim;
#endif
  return am.tv_sec == bm.tv_sec && am.tv_nsec == bm.tv_nsec &&
      (renamed || (ac.tv_sec == bc.tv_sec && ac.tv_nsec == bc.tv_nsec));
}
bool bound(int parent, const char* leaf, int fd) {
  struct stat pinned{}, entry{};
  return ::fstat(fd, &pinned) == 0 && ::fstatat(parent, leaf, &entry, AT_SYMLINK_NOFOLLOW) == 0 &&
         same_inode(pinned, entry);
}
Fd ensure_dir(int parent, const char* leaf, const CaptureIo& io, std::string& error) {
  if (::mkdirat(parent, leaf, 0700) == 0) {
    if (!sync_fd(parent, io, CapturePoint::ParentSync, "Sync recording parent directory", error)) return Fd{};
  } else if (errno != EEXIST) {
    os_bad(error, "Create recording directory", errno);
    return Fd{};
  }
  Fd dir(::openat(parent, leaf, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
  if (!dir) {
    os_bad(error, "Open protected recording directory", errno);
    return Fd{};
  }
  struct stat p{}, a{};
  if (::fstat(parent, &p) != 0 || ::fstat(dir.get(), &a) != 0 || p.st_dev != a.st_dev ||
      !S_ISDIR(p.st_mode) || !S_ISDIR(a.st_mode) || !bound(parent, leaf, dir.get())) {
    bad(error, "Recording directory changed or is on another volume");
    return Fd{};
  }
  return dir;
}

bool write_at(int fd, const uint8_t* data, size_t count, uint64_t offset, const CaptureIo& io,
              CapturePoint where, std::string& error) {
  const char* action = where == CapturePoint::HeaderWrite ? "Write WAV header" : "Write recorded audio";
  size_t done = 0;
  while (done < count) {
    if (const int e = injected(io, where)) return os_bad(error, action, e);
    const auto n = ::pwrite(fd, data + done, transfer(count - done, io), off_t(offset + done));
    if (n < 0 && errno == EINTR) continue;
    if (n < 0) return os_bad(error, action, errno);
    if (!n) return bad(error, "No progress writing recording");
    done += size_t(n);
  }
  return true;
}

bool read_at(int fd, uint8_t* data, size_t count, uint64_t offset, const CaptureIo& io, std::string& error) {
  size_t done = 0;
  while (done < count) {
    if (const int e = injected(io, CapturePoint::Readback)) return os_bad(error, "Verify recorded audio", e);
    const auto n = ::pread(fd, data + done, transfer(count - done, io), off_t(offset + done));
    if (n < 0 && errno == EINTR) continue;
    if (n < 0) return os_bad(error, "Read recording", errno);
    if (!n) return bad(error, "Unexpected end of recording");
    done += size_t(n);
  }
  return true;
}

struct WavFormat {
  uint64_t frames = 0;
  unsigned rate = 0, channels = 0, bits = 0, encoding = 0;
};

struct DecoderCursor {
  int fd;
  uint64_t limit, at = 0;
};
size_t wav_read(void* user, void* out, size_t bytes) {
  auto& cur = *static_cast<DecoderCursor*>(user);
  const size_t count = size_t(std::min<uint64_t>(bytes, cur.limit - cur.at));
  size_t done = 0;
  while (done < count) {
    const auto n = ::pread(cur.fd, static_cast<uint8_t*>(out) + done, count - done, off_t(cur.at + done));
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    done += size_t(n);
  }
  cur.at += done;
  return done;
}
drwav_bool32 wav_seek(void* user, int move, drwav_seek_origin origin) {
  auto& cur = *static_cast<DecoderCursor*>(user);
  int64_t at = (origin == DRWAV_SEEK_SET ? 0 : origin == DRWAV_SEEK_CUR ? int64_t(cur.at) : int64_t(cur.limit)) + move;
  if (at < 0 || uint64_t(at) > cur.limit) return DRWAV_FALSE;
  cur.at = uint64_t(at);
  return DRWAV_TRUE;
}
drwav_bool32 wav_tell(void* user, drwav_int64* out) {
  *out = drwav_int64(static_cast<DecoderCursor*>(user)->at);
  return DRWAV_TRUE;
}
bool wav_decodable(int fd, uint64_t bytes, WavFormat fmt, std::string& error) {
  DecoderCursor input{fd, bytes};
  drwav decoder{};
  if (!drwav_init(&decoder, wav_read, wav_seek, wav_tell, &input, nullptr))
    return bad(error, "Recorded WAV header is not decodable");
  // Byte-for-byte streaming verification already checked the payload. Read the first
  // and last frame too, with the same decoder Twill uses, without allocating a take.
  float frame[2] = {};
  const bool ok = decoder.totalPCMFrameCount == fmt.frames && decoder.channels == fmt.channels &&
      decoder.sampleRate == fmt.rate && decoder.bitsPerSample == fmt.bits &&
      decoder.translatedFormatTag == fmt.encoding &&
      drwav_read_pcm_frames_f32(&decoder, 1, frame) == 1 && std::isfinite(frame[0]) && std::isfinite(frame[1]) &&
      drwav_seek_to_pcm_frame(&decoder, fmt.frames - 1) &&
      drwav_read_pcm_frames_f32(&decoder, 1, frame) == 1 && std::isfinite(frame[0]) && std::isfinite(frame[1]);
  drwav_uninit(&decoder);
  return ok || bad(error, "Recorded WAV frame count or format cannot be decoded");
}

int rename_create_only(int fd, const char* source, const char* dest) {
#ifdef __APPLE__
  return ::renameatx_np(fd, source, fd, dest, RENAME_EXCL);
#elif defined(SYS_renameat2)
  constexpr unsigned no_replace = 1;
  return int(::syscall(SYS_renameat2, fd, source, fd, dest, no_replace));
#else
  (void)fd;
  (void)source;
  (void)dest;
  errno = ENOTSUP;
  return -1;
#endif
}

std::atomic<uint64_t> stage_sequence{0};

class Stage {
 public:
  ~Stage() {
    // Only the exclusively created, still-identical unpublished staging inode is ours
    // to remove. A final name is never a cleanup target, even after an ambiguous rename.
    if (!temporary.empty() && owns_temporary()) ::unlinkat(recorded.get(), temporary.c_str(), 0);
  }
  Stage() = default;
  Stage(const Stage&) = delete;
  Stage& operator=(const Stage&) = delete;

  bool create(int root_fd, const CaptureIo* faults, std::string& error,
              CaptureDestination destination = CaptureDestination::RecordedSample) {
    if (!capture_file_supported(root_fd)) return bad(error, kUnsupported);
    if (faults) io = *faults;
    root = Fd(::openat(root_fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!root) return os_bad(error, "Pin recording data root", errno);
    loop = destination == CaptureDestination::LoopRender || destination == CaptureDestination::SongRender;
    if (loop) {
      recorded = ensure_dir(root.get(), kRenders, io, error);
    } else {
      samples = ensure_dir(root.get(), kSamples, io, error);
      if (!samples) return false;
      recorded = ensure_dir(samples.get(), kRecorded, io, error);
    }
    if (!recorded) return false;
    if (!linked()) return bad(error, "Recording directory moved");
    for (unsigned i = 0; i < 64; ++i) {
      if (const int e = injected(io, CapturePoint::CreateTemporary))
        return os_bad(error, "Create private recording stage", e);
      std::string name = ".twillmove-capture-" + std::to_string(::getpid()) +
                         "-" + std::to_string(stage_sequence.fetch_add(1, std::memory_order_relaxed));
      Fd temp(::openat(recorded.get(), name.c_str(), O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
      if (!temp) {
        if (errno == EEXIST) continue;
        return os_bad(error, "Create private recording stage", errno);
      }
      if (::fstat(temp.get(), &owned) != 0 || !valid_file(owned, 0))
        return bad(error, "Private recording stage could not be identified");
      file = std::move(temp);
      temporary = std::move(name);
      return owns_temporary() || bad(error, "Private recording stage was moved");
    }
    return bad(error, "No unique private recording stage is available");
  }

  bool write(const uint8_t* data, size_t count, uint64_t off, CapturePoint point, std::string& error) const {
    if (!linked() || !owns_temporary()) return bad(error, "Recording stage or directory moved");
    return write_at(file.get(), data, count, off, io, point, error);
  }

  bool finish(const uint8_t* header, size_t header_size, uint64_t body_size, uint64_t body_hash,
              WavFormat fmt, std::string& error) {
    if (header_size > expected_header.size() || !linked() || !owns_temporary())
      return bad(error, "Recording stage changed during finalization");
    std::copy_n(header, header_size, expected_header.begin());
    header_bytes = header_size;
    bytes = header_size + body_size;
    hash = body_hash;
    if (!sync_fd(file.get(), io, CapturePoint::FileSync, "Sync recording WAV", error)) return false;
    if (::fstat(file.get(), &sealed_node) != 0 || !valid_file(sealed_node, bytes))
      return bad(error, "Recorded WAV size does not match its frame count");
    if (!verify_bytes(error) || !wav_decodable(file.get(), bytes, fmt, error)) return false;
    if (!still_sealed() || !owns_temporary() || !linked())
      return bad(error, "Recorded WAV changed during verification");
    ready = true;
    error.clear();
    return true;
  }

  bool review(std::vector<uint8_t>& out, size_t max_bytes, std::string& error) const {
    if (!ready || terminal || !still_sealed() || !owns_temporary() || !linked())
      return bad(error, "No verified recording is ready for review");
    if (bytes > max_bytes) return bad(error, "Recording exceeds the review memory budget");
    std::vector<uint8_t> copy(static_cast<size_t>(bytes));
    if (!read_at(file.get(), copy.data(), copy.size(), 0, io, error)) return false;
    if (std::memcmp(copy.data(), expected_header.data(), header_bytes) != 0 ||
        hash_bytes(kHashStart, copy.data() + header_bytes, copy.size() - header_bytes) != hash ||
        !still_sealed() || !owns_temporary() || !linked()) return bad(error, "Recording changed during review");
    out.swap(copy);
    error.clear();
    return true;
  }

  CapturePublish publish(const std::string& base, std::string& relative, std::string& error) {
    relative.clear();
    error.clear();
    if (!ready || terminal || !file) {
      bad(error, "No completed unpublished recording");
      return CapturePublish::Failed;
    }
    if (!portable_leaf(base)) {
      bad(error, "Recording name must be a safe basename without .wav");
      return CapturePublish::Failed;
    }
    for (unsigned i = 1; i <= 100; ++i) {
      if (!still_sealed() || !owns_temporary() || !linked()) {
        bad(error, "Recording stage or directory moved before publication");
        return CapturePublish::Failed;
      }
      const auto leaf = base + (i == 1 ? "" : " " + std::to_string(i)) + ".wav";
      if (const int e = injected(io, CapturePoint::Rename)) {
        os_bad(error, "Publish recording without replacing", e);
        return CapturePublish::Failed;  // no syscall occurred
      }
      if (rename_create_only(recorded.get(), temporary.c_str(), leaf.c_str()) != 0) {
        const int e = errno;
        // A definite conflict is safe to retry; never inspect a target's data or replace it.
        if (owns_temporary()) {
          if (e == EEXIST) continue;
          os_bad(error, "Publish recording without replacing", e);
          return CapturePublish::Failed;
        }
        // Some filesystems may return a failed rename after moving the name. Treat loss
        // of the source as uncertain and expose a pathname only if it is verified as ours.
        os_bad(error, "Recording publication could not be confirmed", e);
        return uncertain(leaf, relative, error);
      }
      terminal = true;
      temporary.clear();
      if (const int e = injected(io, CapturePoint::AfterRename)) {
        os_bad(error, "Recording was published but could not be confirmed", e);
        return uncertain(leaf, relative, error);
      }
      if (!sync_fd(recorded.get(), io, CapturePoint::DirectorySync, "Sync published recording directory", error))
        return uncertain(leaf, relative, error);
      if (!published_as(leaf)) {
        bad(error, "Published recording moved or changed before its name was confirmed");
        return uncertain(leaf, relative, error);
      }
      // No writes remain after the verified fsync. If close itself reports an error, do
      // not claim success; reopen by the safe destination and verify if it is still there.
      if (::close(file.release()) != 0) {
        os_bad(error, "Close published WAV", errno);
        file = Fd(::openat(recorded.get(), leaf.c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC));
        return uncertain(leaf, relative, error);
      }
      relative = std::string(loop ? "renders/" : kPrefix) + leaf;
      return CapturePublish::Saved;
    }
    bad(error, "All recording name suffixes are already taken");
    return CapturePublish::Failed;
  }

 private:
  bool linked() const {
    if (loop) return bound(root.get(), kRenders, recorded.get());
    return bound(root.get(), kSamples, samples.get()) && bound(samples.get(), kRecorded, recorded.get());
  }
  bool owns_temporary() const {
    struct stat s{};
    return !temporary.empty() && ::fstatat(recorded.get(), temporary.c_str(), &s, AT_SYMLINK_NOFOLLOW) == 0 &&
           S_ISREG(s.st_mode) && s.st_nlink == 1 && same_inode(owned, s);
  }
  bool still_sealed() const {
    struct stat st{};
    return ::fstat(file.get(), &st) == 0 && same_contents(sealed_node, st);
  }
  bool published_as(const std::string& leaf) const {
    struct stat st{}, at{};
    return linked() && ::fstat(file.get(), &st) == 0 &&
           ::fstatat(recorded.get(), leaf.c_str(), &at, AT_SYMLINK_NOFOLLOW) == 0 &&
           same_contents(sealed_node, st, true) && same_contents(st, at);
  }
  bool verify_bytes(std::string& error) const {
    std::array<uint8_t, kBlockBytes> buf;
    if (!read_at(file.get(), buf.data(), header_bytes, 0, io, error)) return false;
    if (std::memcmp(buf.data(), expected_header.data(), header_bytes) != 0)
      return bad(error, "Recorded WAV header differs from its expected bytes");
    uint64_t actual = kHashStart;
    for (uint64_t off = header_bytes; off < bytes;) {
      const size_t n = size_t(std::min<uint64_t>(buf.size(), bytes - off));
      if (!read_at(file.get(), buf.data(), n, off, io, error)) return false;
      actual = hash_bytes(actual, buf.data(), n);
      off += n;
    }
    return actual == hash || bad(error, "Recorded WAV failed its read-back integrity check");
  }
  CapturePublish uncertain(const std::string& leaf, std::string& relative, std::string& error) {
    terminal = true;
    const auto why = error;
    std::string verify;
    if (published_as(leaf) && verify_bytes(verify) && published_as(leaf)) {
      relative = std::string(loop ? "renders/" : kPrefix) + leaf;
      error = why + ". WAV verified at that path; safe recovery is not confirmed";
    } else {
      error = why + ". No published WAV could be verified";
    }
    return CapturePublish::Uncertain;
  }

  Fd root, samples, recorded, file;
  struct stat owned{}, sealed_node{};
  std::string temporary;
  CaptureIo io{};
  std::array<uint8_t, kCaptureFloatHeaderBytes> expected_header{};
  size_t header_bytes = 0;
  uint64_t bytes = 0, hash = kHashStart;
  bool ready = false, terminal = false, loop = false;
};

bool checked_pcm16(const std::vector<uint8_t>& wav, WavFormat& fmt, std::string& error, bool arrangement = false) {
  const auto* h = wav.data();
  if (wav.size() < 44 || std::memcmp(h, "RIFF", 4) != 0 || std::memcmp(h + 8, "WAVEfmt ", 8) != 0 ||
      get32(h + 16) != 16 || get16(h + 20) != 1 || get16(h + 34) != 16 || std::memcmp(h + 36, "data", 4) != 0)
    return bad(error, "Expected a complete device PCM16 WAV");
  const auto channels = get16(h + 22);
  const auto rate = get32(h + 24);
  const unsigned block = channels * 2u;
  const auto bytes = get32(h + 40);
  if ((channels != 1 && channels != 2) || rate < 8000 || rate > 192000 || get32(h + 28) != rate * block ||
      get16(h + 32) != block || bytes == 0 || bytes % block != 0 ||
      (arrangement ? (channels != 2 || rate != kCaptureFileRate) : bytes / block > uint64_t(rate) * 30) ||
      size_t(bytes) != wav.size() - 44 || size_t(get32(h + 4)) != wav.size() - 8)
    return bad(error, "Device WAV has an invalid rate, frame count, or stereo layout");
  fmt = WavFormat{bytes / block, rate, channels, 16, 1};
  return true;
}
#endif
}  // namespace

struct CaptureFile::State {
  CaptureOverview overview;
  uint64_t limit = kCaptureFileMaxFrames;
#ifdef TWILL_CAPTURE_FD
  Stage stage;
  uint64_t first = 0, hash = kHashStart;
  bool failed = false, sealed = false;
#endif
};

CaptureFile::CaptureFile() = default;
CaptureFile::~CaptureFile() = default;

bool capture_file_supported(int root_fd) {
#if defined(TWILL_CAPTURE_FD) && (defined(__APPLE__) || defined(SYS_renameat2))
  struct stat root{};
  return root_fd >= 0 && ::fstat(root_fd, &root) == 0 && S_ISDIR(root.st_mode);
#else
  (void)root_fd;
  return false;
#endif
}

bool CaptureFile::begin(int root_fd, std::string& error, const CaptureIo* io, CaptureDestination destination) {
#ifdef TWILL_CAPTURE_FD
  if (state_) return bad(error, "Discard the previous recording before starting another");
  auto state = std::make_unique<State>();
  if (!state->stage.create(root_fd, io, error, destination)) return false;
  if (destination == CaptureDestination::SongRender) state->limit = kSongFileMaxFrames;
  const auto placeholder = float_header(0);
  if (!state->stage.write(placeholder.data(), placeholder.size(), 0, CapturePoint::HeaderWrite, error)) return false;
  state_ = std::move(state);
  error.clear();
  return true;
#else
  (void)root_fd;
  (void)io;
  (void)destination;
  return bad(error, kUnsupported);
#endif
}

bool CaptureFile::append(uint64_t first_frame, const float* stereo, size_t frames, std::string& error) {
#ifdef TWILL_CAPTURE_FD
  static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
  if (!state_ || state_->sealed || state_->failed) return bad(error, "Recording stream is not open");
  auto& state = *state_;
  auto& shape = state.overview;
  if (!frames) { error.clear(); return true; }
  if (!shape.frames) state.first = first_frame;
  if (!stereo || frames > state.limit - shape.frames || first_frame != state.first + shape.frames ||
      first_frame > UINT64_MAX - frames) {
    state.failed = true;
    return bad(error, state.limit == kSongFileMaxFrames ? "Song stream discontinuity or one-hour WAV limit" :
                      "Audio capture skipped frames, overflowed, or exceeded 30 seconds");
  }
  std::array<uint8_t, kBlockBytes> block;
  for (size_t at = 0; at < frames;) {
    const size_t take = std::min(frames - at, block.size() / 8);
    for (size_t f = 0; f < take; ++f) {
      const uint64_t frame = shape.frames + at + f;
      if (frame / shape.bucket_frames >= shape.waveform.size()) {
        for (size_t i = 0; i < shape.waveform.size() / 2; ++i)
          for (size_t c = 0; c < 2; ++c)
            shape.waveform[i][c] = std::max(shape.waveform[i * 2][c], shape.waveform[i * 2 + 1][c]);
        std::fill(shape.waveform.begin() + shape.waveform.size() / 2, shape.waveform.end(), std::array<float, 2>{});
        shape.bucket_frames *= 2;
      }
      const size_t b = size_t(frame / shape.bucket_frames);
      shape.buckets = b + 1;
      for (size_t c = 0; c < 2; ++c) {
        const float x = stereo[(at + f) * 2 + c];
        if (!std::isfinite(x)) {
          state.failed = true;
          return bad(error, "Audio capture contains a nonfinite sample");
        }
        uint32_t bits;
        std::memcpy(&bits, &x, sizeof bits);
        put32(&block[f * 8 + c * 4], bits);
        const float peak = std::fabs(x);
        shape.waveform[b][c] = std::max(shape.waveform[b][c], peak);
        shape.peak[c] = std::max(shape.peak[c], peak);
      }
    }
    const size_t bytes = take * 8;
    if (!state.stage.write(block.data(), bytes, kCaptureFloatHeaderBytes + (shape.frames + at) * 8,
                           CapturePoint::DataWrite, error)) {
      state.failed = true;
      return false;
    }
    state.hash = hash_bytes(state.hash, block.data(), bytes);
    at += take;
  }
  shape.frames += frames;
  error.clear();
  return true;
#else
  (void)first_frame;
  (void)stereo;
  (void)frames;
  return bad(error, kUnsupported);
#endif
}

bool CaptureFile::seal(uint64_t begin_frame, uint64_t end_exclusive, std::string& error) {
#ifdef TWILL_CAPTURE_FD
  if (!state_ || state_->sealed || state_->failed) return bad(error, "Recording stream cannot be finalized");
  auto& state = *state_;
  const auto frames = state.overview.frames;
  if (!frames || begin_frame != state.first || end_exclusive < begin_frame || end_exclusive - begin_frame != frames) {
    state.failed = true;
    return bad(error, "Audio capture boundary does not match the complete recorded frames");
  }
  const auto header = float_header(uint32_t(frames));
  if (!state.stage.write(header.data(), header.size(), 0, CapturePoint::HeaderWrite, error) ||
      !state.stage.finish(header.data(), header.size(), frames * 8, state.hash,
                          WavFormat{frames, kCaptureFileRate, 2, 32, 3}, error)) {
    state.failed = true;
    return false;
  }
  state.sealed = true;
  error.clear();
  return true;
#else
  (void)begin_frame;
  (void)end_exclusive;
  return bad(error, kUnsupported);
#endif
}

const CaptureOverview& CaptureFile::overview() const {
  static const CaptureOverview empty{};
  return state_ ? state_->overview : empty;
}

bool CaptureFile::read_sealed(std::vector<uint8_t>& out, size_t maximum, std::string& error) const {
#ifdef TWILL_CAPTURE_FD
  if (!state_ || !state_->sealed || state_->failed) return bad(error, "No verified recording is ready for review");
  return state_->stage.review(out, maximum, error);
#else
  (void)out;
  (void)maximum;
  return bad(error, kUnsupported);
#endif
}

CapturePublish CaptureFile::publish(const std::string& base, std::string& relative, std::string& error) {
#ifdef TWILL_CAPTURE_FD
  if (state_ && state_->sealed && !state_->failed) return state_->stage.publish(base, relative, error);
  relative.clear();
  bad(error, "No completed unpublished recording");
#else
  (void)base;
  relative.clear();
  bad(error, kUnsupported);
#endif
  return CapturePublish::Failed;
}

void CaptureFile::discard() noexcept { state_.reset(); }

CapturePublish publish_recorded_wav(int root_fd, const std::string& base, const std::vector<uint8_t>& wav,
                                   std::string& relative, std::string& error, const CaptureIo* io) {
  relative.clear();
#ifdef TWILL_CAPTURE_FD
  WavFormat fmt;
  if (!checked_pcm16(wav, fmt, error)) return CapturePublish::Failed;
  Stage stage;
  constexpr size_t header = 44;
  const auto payload = wav.size() - header;
  if (!stage.create(root_fd, io, error) ||
      !stage.write(wav.data(), header, 0, CapturePoint::HeaderWrite, error) ||
      !stage.write(wav.data() + header, payload, header, CapturePoint::DataWrite, error) ||
      !stage.finish(wav.data(), header, payload, hash_bytes(kHashStart, wav.data() + header, payload), fmt, error))
    return CapturePublish::Failed;
  return stage.publish(base, relative, error);
#else
  (void)root_fd;
  (void)base;
  (void)wav;
  (void)io;
  bad(error, kUnsupported);
  return CapturePublish::Failed;
#endif
}

namespace {
std::string numbered(const std::string& base, int i) {
  return i == 1 ? base : base + " " + std::to_string(i);
}

// A virtual file platform has no pinned root. Its create_checkpoint() is still
// create-only; a directory listing is only a hint, never authority to replace.
std::string virtual_target(Platform& p, const std::string& base, const char* ext) {
  std::vector<Platform::DirEntry> items;
  if (!p.make_dir("renders") || !p.list_dir("renders", items)) return {};
  for (int i = 1; i <= 100; ++i) {
    const auto leaf = numbered(base, i) + ext;
    if (std::none_of(items.begin(), items.end(), [&](const auto& f) { return f.name == leaf; }))
      return "renders/" + leaf;
  }
  return {};
}
}  // namespace

CapturePublish publish_arrangement_wav(Platform& p, const std::string& base, const std::vector<uint8_t>& wav,
                                       std::string& path, std::string& error) {
  path.clear();
#ifdef TWILL_CAPTURE_FD
  if (p.portable_root_fd() >= 0) {
    WavFormat fmt;
    if (!checked_pcm16(wav, fmt, error, true)) return CapturePublish::Failed;
    Stage stage;
    const size_t payload = wav.size() - 44;
    if (!stage.create(p.portable_root_fd(), nullptr, error, CaptureDestination::SongRender) ||
        !stage.write(wav.data(), 44, 0, CapturePoint::HeaderWrite, error) ||
        !stage.write(wav.data() + 44, payload, 44, CapturePoint::DataWrite, error) ||
        !stage.finish(wav.data(), 44, payload, hash_bytes(kHashStart, wav.data() + 44, payload), fmt, error))
      return CapturePublish::Failed;
    // Also support titles starting with punctuation or reserved DOS device names.
    const auto name = portable_leaf(base) ? base : "Mix " + base.substr(0, 44);
    return stage.publish(name, path, error);
  }
#endif
  const auto target = virtual_target(p, base, ".wav");
  if (target.empty() || !p.create_checkpoint(target.c_str(), wav)) {
    error = "Cannot create a new Arrangement WAV"; return CapturePublish::Failed;
  }
  path = target;
  return CapturePublish::Saved;
}

struct StemSet::State {
  Platform* platform = nullptr;
  std::string base, folder;
  bool published = false;
  std::vector<std::string> names;
#ifdef TWILL_CAPTURE_FD
  Fd root, renders, stage;
  std::vector<struct stat> owned;
  bool linked() const {
    return bound(root.get(), kRenders, renders.get()) && bound(renders.get(), folder.c_str(), stage.get());
  }
#endif
  ~State() {
    if (published) return;
#ifdef TWILL_CAPTURE_FD
    if (stage) {
      if (!linked()) return;
      for (size_t i = 0; i < names.size(); ++i) {
        struct stat st{};
        if (::fstatat(stage.get(), names[i].c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0 && same_inode(owned[i], st))
          ::unlinkat(stage.get(), names[i].c_str(), 0);
      }
      if (linked()) ::unlinkat(renders.get(), folder.c_str(), AT_REMOVEDIR);
      return;
    }
#endif
    // Only files that this private in-memory attempt actually created.
    if (platform && !platform->real_time())
      for (const auto& leaf : names) platform->remove_file((folder + "/" + leaf).c_str());
  }
};

StemSet::StemSet() = default;
StemSet::~StemSet() = default;

bool StemSet::begin(Platform& p, const std::string& base, std::string& error) {
  if (state_ || base.empty() || base.find_first_of("/\\") != std::string::npos || base == "." || base == "..")
    return bad(error, "Invalid stem folder");
  state_ = std::make_unique<State>();
  auto& s = *state_;
  s.platform = &p;
  s.base = base;
#ifdef TWILL_CAPTURE_FD
  if (p.portable_root_fd() >= 0) {
    s.root = Fd(::openat(p.portable_root_fd(), ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!s.root) return os_bad(error, "Pin render root", errno);
    s.renders = ensure_dir(s.root.get(), kRenders, {}, error);
    if (!s.renders) return false;
    for (int i = 0; i < 64; ++i) {
      s.folder = ".twillmove-stems-" + std::to_string(::getpid()) + "-" +
                 std::to_string(stage_sequence.fetch_add(1, std::memory_order_relaxed));
      if (::mkdirat(s.renders.get(), s.folder.c_str(), 0700) != 0) {
        if (errno == EEXIST) continue;
        return os_bad(error, "Create private stem set", errno);
      }
      s.stage = Fd(::openat(s.renders.get(), s.folder.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
      return (s.stage && s.linked()) || bad(error, "Cannot pin private stem set");
    }
    return bad(error, "No private stem folder available");
  }
#endif
  s.folder = virtual_target(p, base, "");
  return (!s.folder.empty() && p.make_dir(s.folder.c_str())) || bad(error, "Cannot create new stem folder");
}

bool StemSet::write(const std::string& leaf, const std::vector<uint8_t>& bytes, std::string& error) {
  if (!state_ || state_->published || leaf.empty() || leaf.find_first_of("/\\") != std::string::npos ||
      leaf == "." || leaf == ".." || bytes.empty()) return bad(error, "Invalid stem file");
  auto& s = *state_;
#ifdef TWILL_CAPTURE_FD
  if (s.stage) {
    if (!s.linked()) return bad(error, "Stem folder changed");
    Fd f(::openat(s.stage.get(), leaf.c_str(), O_RDWR | O_NOFOLLOW | O_CLOEXEC | O_CREAT | O_EXCL, 0600));
    struct stat info{};
    if (!f || ::fstat(f.get(), &info) || !valid_file(info, 0)) return os_bad(error, "Create stem file", errno);
    s.names.push_back(leaf);
    s.owned.push_back(info);
    if (!write_at(f.get(), bytes.data(), bytes.size(), 0, {}, CapturePoint::DataWrite, error) ||
        !sync_fd(f.get(), {}, CapturePoint::FileSync, "Sync stem file", error)) return false;
    std::array<uint8_t, kBlockBytes> copy;
    for (size_t pos = 0; pos < bytes.size(); pos += copy.size()) {
      const size_t n = std::min(bytes.size() - pos, copy.size());
      if (!read_at(f.get(), copy.data(), n, pos, {}, error) || std::memcmp(copy.data(), bytes.data() + pos, n))
        return bad(error, "Stem failed read-back");
    }
    if (leaf != "manifest.txt" && (bytes.size() <= kCaptureFloatHeaderBytes ||
        !wav_decodable(f.get(), bytes.size(), {(bytes.size() - kCaptureFloatHeaderBytes) / 8,
                                               kCaptureFileRate, 2, 32, 3}, error))) return false;
    if (::fstat(f.get(), &info) || !valid_file(info, bytes.size()) || !same_inode(info, s.owned.back()) ||
        ::close(f.release()) != 0) return bad(error, "Stem file changed or close failed");
    s.owned.back() = info;
    return true;
  }
#endif
  if (!s.platform->create_checkpoint((s.folder + "/" + leaf).c_str(), bytes))
    return bad(error, "Cannot create stem file: " + leaf);
  s.names.push_back(leaf);
  return true;
}

CapturePublish StemSet::publish(const std::string& manifest, std::string& path, std::string& error) {
  path.clear();
  if (!state_ || state_->names.empty() || !write("manifest.txt", {manifest.begin(), manifest.end()}, error))
    return CapturePublish::Failed;
  auto& s = *state_;
#ifdef TWILL_CAPTURE_FD
  if (s.stage) {
    if (!sync_fd(s.stage.get(), {}, CapturePoint::DirectorySync, "Sync stem set", error))
      return CapturePublish::Failed;
    for (size_t i = 0; i < s.names.size(); ++i) {
      struct stat st{};
      if (::fstatat(s.stage.get(), s.names[i].c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0 ||
          !same_contents(st, s.owned[i])) {
        error = "Stem set changed before publish"; return CapturePublish::Failed;
      }
    }
    for (int i = 1; i <= 100; ++i) {
      const auto target = numbered(s.base, i);
      if (!s.linked()) { error = "Stem folder moved"; return CapturePublish::Failed; }
      if (rename_create_only(s.renders.get(), s.folder.c_str(), target.c_str()) != 0) {
        const int e = errno;
        if (!s.linked()) { error = "Verify renders folder before retrying"; return CapturePublish::Uncertain; }
        if (e == EEXIST || e == ENOTEMPTY) continue;
        os_bad(error, "Publish stem set", e); return CapturePublish::Failed;
      }
      s.published = true;
      s.folder = target;
      if (!storage::sync_file(s.renders.get()) || !s.linked()) {
        error = "Check renders: stem publication uncertain"; return CapturePublish::Uncertain;
      }
      path = "renders/" + target;
      return CapturePublish::Saved;
    }
    error = "Stem folder names exhausted"; return CapturePublish::Failed;
  }
#endif
  s.published = true;
  path = s.folder;
  return CapturePublish::Saved;
}

}  // namespace twill
