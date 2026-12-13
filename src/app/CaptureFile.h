// Non-real-time capture storage. Never called by the Engine or the audio callback.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace twill {

constexpr int kCaptureFileRate = 48000;
constexpr uint64_t kCaptureFileMaxFrames = uint64_t(kCaptureFileRate) * 30;
constexpr size_t kCaptureFloatHeaderBytes = 58;

enum class CapturePublish { Saved, Failed, Uncertain };
// Offline Song only: 48 kHz stereo float32, at most one hour (well below 2 GiB).
// The live take and loop-export windows retain their independent 30-second cap.
constexpr uint64_t kSongFileMaxFrames = uint64_t(kCaptureFileRate) * 3600;
enum class CaptureDestination { RecordedSample, LoopRender, SongRender };
// Scoped test seam for real I/O: optional errno injection at a concrete boundary and an
// upper bound on each read/write transfer. No global environment/authority overrides.
enum class CapturePoint {
  ParentSync, CreateTemporary, DataWrite, HeaderWrite, Readback, FileSync, Rename, AfterRename, DirectorySync
};
struct CaptureIo {
  void* context = nullptr;
  int (*error)(void*, CapturePoint) = nullptr;
  size_t max_chunk = 0;
};

struct CaptureOverview {
  uint64_t frames = 0, bucket_frames = 128;
  size_t buckets = 0;
  std::array<float, 2> peak{};
  // Peak magnitude for each stereo channel. Older buckets are compacted in pairs
  // when the fixed array fills; no extra copy of the PCM is kept.
  std::array<std::array<float, 2>, 256> waveform{};
};

// A usable native root FD and an atomic create-only primitive for this target, not a promise
// that the current volume implements it or that it has sufficient capacity.
bool capture_file_supported(int root_fd);

class CaptureFile {
 public:
  CaptureFile();
  ~CaptureFile();
  CaptureFile(const CaptureFile&) = delete;
  CaptureFile& operator=(const CaptureFile&) = delete;

  // Owned by a single non-RT consumer. Pins a copy of the Platform root; no borrowed App,
  // Engine, PCM, project, or pathname survives any call. The optional fault context must
  // remain valid if supplied. One writer instance per attempt; discard before reusing.
  bool begin(int root_fd, std::string& error, const CaptureIo* io = nullptr,
             CaptureDestination destination = CaptureDestination::RecordedSample);
  bool append(uint64_t first_frame, const float* stereo, size_t frames, std::string& error);
  bool seal(uint64_t begin_frame, uint64_t end_exclusive, std::string& error);
  const CaptureOverview& overview() const;
  // Optional review by the caller. Allocate at most max_bytes and leave out alone on failure.
  bool read_sealed(std::vector<uint8_t>& out, size_t max_bytes, std::string& error) const;
  // basename has no extension. The final relative path includes the actual collision-free
  // name under samples/Recorded or renders, selected at begin(). Uncertain never
  // authorizes a project assignment; relative
  // is then populated only if we re-read and verified that exact published file.
  CapturePublish publish(const std::string& basename, std::string& relative, std::string& error);
  void discard() noexcept;

 private:
  struct State;
  std::unique_ptr<State> state_;
};

// Shared atomic publication for the physical Recorder's existing canonical PCM16 WAV
// (mono/stereo with its real input rate). Retains its processed WAV exactly; no PCM copy.
CapturePublish publish_recorded_wav(int root_fd, const std::string& basename, const std::vector<uint8_t>& pcm16_wav,
                                   std::string& relative, std::string& error, const CaptureIo* io = nullptr);

class Platform;

// Offline Arrangement outputs. Never replace an existing file or merge with a
// previous stem set. Native sets are published in one create-only directory rename.
CapturePublish publish_arrangement_wav(Platform& platform, const std::string& base,
                                       const std::vector<uint8_t>& wav, std::string& path, std::string& error);
class StemSet {
 public:
  StemSet();
  ~StemSet();
  bool begin(Platform& platform, const std::string& base, std::string& error);
  bool write(const std::string& name, const std::vector<uint8_t>& wav, std::string& error);
  CapturePublish publish(const std::string& manifest, std::string& path, std::string& error);

 private:
  struct State;
  std::unique_ptr<State> state_;
};

}  // namespace twill
