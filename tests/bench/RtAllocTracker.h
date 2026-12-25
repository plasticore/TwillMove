#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace twill_bench {

struct RtAllocStats {
  uint64_t alloc_count = 0;
  uint64_t alloc_bytes = 0;
  uint64_t free_count = 0;
  uint64_t global_alloc_count = 0;
  uint64_t global_alloc_bytes = 0;
  bool tracking_enabled = false;
  bool malloc_hook_active = false;
};

struct MemorySnapshot {
  double phys_footprint_mb = 0.0;
  double resident_mb = 0.0;
  double ru_maxrss_mb = 0.0;
};

// Install macOS malloc_logger hook (no-op under ASan/TSan). Call once at startup.
void init_rt_alloc_tracker();

// Verify that the tracker genuinely detects C++ operator new[], C malloc, C calloc,
// and respects NonRtThreadGuard exclusions.
bool self_test_rt_alloc_tracker();

// Capture current process memory footprint (Mach task_vm_info + getrusage).
MemorySnapshot sample_memory();

// Snapshot current accumulated RT counters and optionally reset them.
RtAllocStats read_rt_alloc_stats(bool reset = false);

// RAII guard marking a known non-RT thread (e.g. concurrent UI control or background offline
// resample thread) so its legal heap allocations are excluded while Engine worker threads remain
// monitored during an active RtAllocScope.
class NonRtThreadGuard {
 public:
  NonRtThreadGuard() noexcept;
  ~NonRtThreadGuard() noexcept;
  NonRtThreadGuard(const NonRtThreadGuard&) = delete;
  NonRtThreadGuard& operator=(const NonRtThreadGuard&) = delete;

 private:
  int slot_ = -1;
};

// RAII scope guard marking the current audio callback as real-time.
// When track_global is true, allocations on BOTH the audio thread AND any non-excluded helper
// worker thread (e.g. Engine::worker_main) are counted in rt_alloc_count & global_alloc_count.
class RtAllocScope {
 public:
  explicit RtAllocScope(bool track_global = true) noexcept;
  ~RtAllocScope() noexcept;
  RtAllocScope(const RtAllocScope&) = delete;
  RtAllocScope& operator=(const RtAllocScope&) = delete;

 private:
  bool prev_local_ = false;
  bool track_global_ = false;
};

}  // namespace twill_bench
