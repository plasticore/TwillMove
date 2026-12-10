// Non-real-time state for the Music Capture screen and audio-file publication.
#pragma once
#include <atomic>
#include <memory>
#include <thread>

#include "app/App.h"
#include "app/CaptureFile.h"

namespace twill {

struct CaptureWork {
  ~CaptureWork() {
    abandoned.store(true, std::memory_order_release);
    join();
  }
  void join() { if (thread.joinable()) thread.join(); }
  void drain(const std::shared_ptr<MusicCapture>& reader, int root, uint64_t take,
             CaptureDestination destination = CaptureDestination::RecordedSample);
  void publish(int root, const std::string& base, const std::vector<uint8_t>& device_wav);

  // No borrowed App, Project, Engine or Platform pointer crosses into the worker. The drain's
  // channel is pinned, and a native root supplied by the App stays open until the worker joins.
  std::thread thread;
  std::atomic<bool> done{false}, abandoned{false};
  CaptureFile file;
  MusicCaptureInfo final;
  bool sealed = false;
  CapturePublish published = CapturePublish::Failed;
  size_t published_bytes = 0;
  std::string reason, path;
};

struct AppCaptureState {
  enum class Phase { Ready, Starting, Recording, Stopping, Review, Cancelling, Error, Saving };
  Phase phase = Phase::Ready;
  App::CaptureTarget target;
  uint64_t take = 0, last_redraw = 0;
  MusicCaptureInfo info;
  std::unique_ptr<CaptureWork> work;
  std::string notice, loop_basename;
  bool device = false, loop = false, assign = false, stop_posted = false;
  // Preview commands carry borrowed PCM. The previous owner lives until a committed replacement
  // or clear has drained. At most two owners, even when the command queue blocks.
  std::shared_ptr<const SampleData> preview, retired_preview;
  uint64_t preview_safe_after = 0;
  bool clear_preview = false;
};

}  // namespace twill
