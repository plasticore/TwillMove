#include "RtAllocTracker.h"

#include <cstdlib>
#include <new>

#if defined(__APPLE__)
#include <mach/mach.h>
#include <malloc/malloc.h>
#include <pthread.h>
#include <sys/resource.h>
#else
#include <pthread.h>
#include <sys/resource.h>
#endif

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define TWILL_BENCH_HAS_SANITIZER 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define TWILL_BENCH_HAS_SANITIZER 1
#endif
#endif

#if defined(__APPLE__) && !defined(TWILL_BENCH_HAS_SANITIZER)
// Apple's libsystem_malloc logging hook (used by Instruments / MallocStackLogging).
// Intercepts all malloc / calloc / realloc / valloc / free / operator new allocations.
typedef void(malloc_logger_t)(uint32_t type_flags, uintptr_t zone_ptr, uintptr_t arg2,
                              uintptr_t arg3, uintptr_t return_val, uint32_t num_hot_frames_to_skip);
extern "C" malloc_logger_t* malloc_logger;

namespace {
// Official Apple libsystem_malloc stack_logging flags:
//   malloc_logger_type_alloc   = 2   (0x02)
//   malloc_logger_type_dealloc = 4   (0x04)
//   malloc_logger_type_has_zone= 8   (0x08)
//   malloc_logger_type_cleared = 64  (0x40)  -- set by calloc (arg2=num_items, arg3=size)
constexpr uint32_t kMallocLogFlagAlloc = 2u;
constexpr uint32_t kMallocLogFlagDealloc = 4u;
constexpr uint32_t kMallocLogFlagCleared = 64u;
constexpr uint32_t kMallocLogTypeAlloc = kMallocLogFlagAlloc;
constexpr uint32_t kMallocLogTypeDealloc = kMallocLogFlagDealloc;
constexpr uint32_t kMallocLogTypeRealloc = kMallocLogFlagAlloc | kMallocLogFlagDealloc;
}  // namespace
#endif

namespace twill_bench {

namespace {

// Never use C++ thread_local inside malloc_logger: on macOS ARM64, first access to a TLV on a new
// thread invokes malloc() inside dyld, causing infinite recursion -> SIGBUS.
// pthread_self() is a single register read on ARM64 with zero allocations.
inline uintptr_t current_thread_id() noexcept {
  return reinterpret_cast<uintptr_t>(pthread_self());
}

constexpr int kMaxExcludedThreads = 8;
std::atomic<uintptr_t> g_excluded_threads[kMaxExcludedThreads]{};

inline bool is_excluded_thread(uintptr_t tid) noexcept {
  for (int i = 0; i < kMaxExcludedThreads; ++i) {
    if (g_excluded_threads[i].load(std::memory_order_acquire) == tid) return true;
  }
  return false;
}

std::atomic<uintptr_t> g_rt_thread{0};
std::atomic<int> g_global_rt_depth{0};

std::atomic<uint64_t> g_rt_alloc_count{0};
std::atomic<uint64_t> g_rt_alloc_bytes{0};
std::atomic<uint64_t> g_rt_free_count{0};
std::atomic<uint64_t> g_global_alloc_count{0};
std::atomic<uint64_t> g_global_alloc_bytes{0};

[[maybe_unused]] bool g_malloc_hook_active = false;

[[maybe_unused]] inline void record_alloc(size_t bytes) noexcept {
  const uintptr_t rt_tid = g_rt_thread.load(std::memory_order_relaxed);
  const int global_depth = g_global_rt_depth.load(std::memory_order_relaxed);
  if (rt_tid == 0 && global_depth == 0) return;

  const uintptr_t self = current_thread_id();
  if (is_excluded_thread(self)) return;

  const bool is_audio_thread = (rt_tid != 0 && self == rt_tid);
  if (is_audio_thread || global_depth > 0) {
    g_rt_alloc_count.fetch_add(1, std::memory_order_relaxed);
    g_rt_alloc_bytes.fetch_add(uint64_t(bytes), std::memory_order_relaxed);
  }
  if (global_depth > 0) {
    g_global_alloc_count.fetch_add(1, std::memory_order_relaxed);
    g_global_alloc_bytes.fetch_add(uint64_t(bytes), std::memory_order_relaxed);
  }
}

[[maybe_unused]] inline void record_free() noexcept {
  const uintptr_t rt_tid = g_rt_thread.load(std::memory_order_relaxed);
  const int global_depth = g_global_rt_depth.load(std::memory_order_relaxed);
  if (rt_tid == 0 && global_depth == 0) return;

  const uintptr_t self = current_thread_id();
  if (is_excluded_thread(self)) return;

  if ((rt_tid != 0 && self == rt_tid) || global_depth > 0) {
    g_rt_free_count.fetch_add(1, std::memory_order_relaxed);
  }
}

#if defined(__APPLE__) && !defined(TWILL_BENCH_HAS_SANITIZER)
malloc_logger_t* g_prev_logger = nullptr;

void bench_malloc_logger(uint32_t type_flags, uintptr_t zone_ptr, uintptr_t arg2,
                         uintptr_t arg3, uintptr_t return_val, uint32_t num_hot_frames_to_skip) {
  if (g_prev_logger) {
    g_prev_logger(type_flags, zone_ptr, arg2, arg3, return_val, num_hot_frames_to_skip);
  }
  const uintptr_t rt_tid = g_rt_thread.load(std::memory_order_relaxed);
  const int global_depth = g_global_rt_depth.load(std::memory_order_relaxed);
  if (rt_tid == 0 && global_depth == 0) return;

  const uint32_t masked = type_flags & (kMallocLogFlagAlloc | kMallocLogFlagDealloc);
  if (masked == kMallocLogTypeAlloc) {
    // calloc sets MALLOC_LOG_TYPE_CLEARED (64u) with arg2=count, arg3=size.
    // memalign/aligned_alloc has arg3!=0 (size) without cleared flag; plain malloc has arg2=size, arg3=0.
    const bool is_calloc = (type_flags & kMallocLogFlagCleared) != 0 && arg3 != 0;
    const size_t bytes = is_calloc ? (size_t(arg2) * size_t(arg3))
                                   : (arg3 != 0 ? size_t(arg3) : size_t(arg2));
    record_alloc(bytes);
  } else if (masked == kMallocLogTypeRealloc) {
    record_free();
    record_alloc(size_t(arg3));
  } else if (masked == kMallocLogTypeDealloc) {
    record_free();
  }
}
#endif

}  // namespace

void init_rt_alloc_tracker() {
#if defined(__APPLE__) && !defined(TWILL_BENCH_HAS_SANITIZER)
  if (!g_malloc_hook_active) {
    g_prev_logger = malloc_logger;
    malloc_logger = &bench_malloc_logger;
    g_malloc_hook_active = true;
  }
#endif
}

bool self_test_rt_alloc_tracker() {
#if defined(TWILL_BENCH_HAS_SANITIZER)
  return true;  // disabled intentionally under ASan/TSan
#else
  (void)read_rt_alloc_stats(true);
  // Test 1: C++ operator new[]
  {
    RtAllocScope scope(true);
    int* volatile p = new int[32];
    p[0] = 42;
    delete[] p;
  }
  const RtAllocStats st_cpp = read_rt_alloc_stats(true);
  // Test 2: C std::malloc (via macOS malloc_logger)
  {
    RtAllocScope scope(true);
    void* volatile q = std::malloc(256);
    if (q) {
      static_cast<volatile char*>(q)[0] = 1;
      std::free(q);
    }
  }
  const RtAllocStats st_c = read_rt_alloc_stats(true);
  // Test 3: C std::calloc (verifying kMallocLogFlagCleared=64u byte sizing)
  {
    RtAllocScope scope(true);
    void* volatile c = std::calloc(16, 32);
    if (c) {
      static_cast<volatile char*>(c)[0] = 2;
      std::free(c);
    }
  }
  const RtAllocStats st_calloc = read_rt_alloc_stats(true);
  // Test 4: NonRtThreadGuard exclusion
  {
    NonRtThreadGuard exclude;
    RtAllocScope scope(true);
    void* volatile e = std::malloc(128);
    if (e) {
      static_cast<volatile char*>(e)[0] = 3;
      std::free(e);
    }
  }
  const RtAllocStats st_excluded = read_rt_alloc_stats(true);

  const bool cpp_ok = st_cpp.alloc_count >= 1 && st_cpp.alloc_bytes >= 128;
  const bool c_ok = !st_c.malloc_hook_active || (st_c.alloc_count >= 1 && st_c.alloc_bytes >= 256);
  const bool calloc_ok =
      !st_calloc.malloc_hook_active || (st_calloc.alloc_count >= 1 && st_calloc.alloc_bytes == 512);
  const bool excl_ok = st_excluded.alloc_count == 0 && st_excluded.global_alloc_count == 0;
  return cpp_ok && c_ok && calloc_ok && excl_ok;
#endif
}

RtAllocStats read_rt_alloc_stats(bool reset) {
  RtAllocStats out;
#if defined(TWILL_BENCH_HAS_SANITIZER)
  out.tracking_enabled = false;
  out.malloc_hook_active = false;
#else
  out.tracking_enabled = true;
  out.malloc_hook_active = g_malloc_hook_active;
#endif
  if (reset) {
    out.alloc_count = g_rt_alloc_count.exchange(0, std::memory_order_relaxed);
    out.alloc_bytes = g_rt_alloc_bytes.exchange(0, std::memory_order_relaxed);
    out.free_count = g_rt_free_count.exchange(0, std::memory_order_relaxed);
    out.global_alloc_count = g_global_alloc_count.exchange(0, std::memory_order_relaxed);
    out.global_alloc_bytes = g_global_alloc_bytes.exchange(0, std::memory_order_relaxed);
  } else {
    out.alloc_count = g_rt_alloc_count.load(std::memory_order_relaxed);
    out.alloc_bytes = g_rt_alloc_bytes.load(std::memory_order_relaxed);
    out.free_count = g_rt_free_count.load(std::memory_order_relaxed);
    out.global_alloc_count = g_global_alloc_count.load(std::memory_order_relaxed);
    out.global_alloc_bytes = g_global_alloc_bytes.load(std::memory_order_relaxed);
  }
  return out;
}

NonRtThreadGuard::NonRtThreadGuard() noexcept {
  const uintptr_t self = current_thread_id();
  for (int i = 0; i < kMaxExcludedThreads; ++i) {
    uintptr_t expected = 0;
    if (g_excluded_threads[i].compare_exchange_strong(expected, self, std::memory_order_acq_rel)) {
      slot_ = i;
      break;
    }
  }
}

NonRtThreadGuard::~NonRtThreadGuard() noexcept {
  if (slot_ >= 0) {
    g_excluded_threads[slot_].store(0, std::memory_order_release);
  }
}

RtAllocScope::RtAllocScope(bool track_global) noexcept
    : prev_local_(false), track_global_(track_global) {
  const uintptr_t self = current_thread_id();
  prev_local_ = (g_rt_thread.load(std::memory_order_relaxed) == self);
  if (!prev_local_) {
    g_rt_thread.store(self, std::memory_order_release);
  }
  if (track_global_) {
    g_global_rt_depth.fetch_add(1, std::memory_order_acq_rel);
  }
}

RtAllocScope::~RtAllocScope() noexcept {
  if (track_global_) {
    g_global_rt_depth.fetch_sub(1, std::memory_order_acq_rel);
  }
  if (!prev_local_) {
    g_rt_thread.store(0, std::memory_order_release);
  }
}

MemorySnapshot sample_memory() {
  MemorySnapshot snap;
  struct rusage ru {};
  if (getrusage(RUSAGE_SELF, &ru) == 0) {
#if defined(__APPLE__)
    snap.ru_maxrss_mb = double(ru.ru_maxrss) / (1024.0 * 1024.0);
#else
    snap.ru_maxrss_mb = double(ru.ru_maxrss) / 1024.0;
#endif
  }
#if defined(__APPLE__)
  task_vm_info_data_t vm_info{};
  mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
  if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&vm_info), &count) == KERN_SUCCESS) {
    snap.phys_footprint_mb = double(vm_info.phys_footprint) / (1024.0 * 1024.0);
    snap.resident_mb = double(vm_info.resident_size) / (1024.0 * 1024.0);
  }
#endif
  return snap;
}

}  // namespace twill_bench

// On non-Apple platforms without malloc_logger, override global C++17 operator new/delete
// (including aligned & nothrow overloads). On Apple (non-sanitizer), malloc_logger intercepts
// BOTH C++ operator new and C malloc/calloc/realloc.
#if !defined(__APPLE__) && !defined(TWILL_BENCH_HAS_SANITIZER)
namespace {
void* non_apple_alloc(size_t sz) noexcept {
  const size_t actual = sz == 0 ? 1 : sz;
  twill_bench::record_alloc(actual);
  return std::malloc(actual);
}
void* non_apple_aligned_alloc(size_t sz, size_t al) noexcept {
  const size_t actual = sz == 0 ? 1 : sz;
  const size_t align = al < sizeof(void*) ? sizeof(void*) : al;
  twill_bench::record_alloc(actual);
  void* p = nullptr;
  if (posix_memalign(&p, align, actual) != 0) p = nullptr;
  return p;
}
void non_apple_free(void* p) noexcept {
  if (!p) return;
  twill_bench::record_free();
  std::free(p);
}
}  // namespace

void* operator new(size_t sz) { return non_apple_alloc(sz); }
void* operator new[](size_t sz) { return non_apple_alloc(sz); }
void* operator new(size_t sz, const std::nothrow_t&) noexcept { return non_apple_alloc(sz); }
void* operator new[](size_t sz, const std::nothrow_t&) noexcept { return non_apple_alloc(sz); }
void* operator new(size_t sz, std::align_val_t al) { return non_apple_aligned_alloc(sz, size_t(al)); }
void* operator new[](size_t sz, std::align_val_t al) { return non_apple_aligned_alloc(sz, size_t(al)); }
void* operator new(size_t sz, std::align_val_t al, const std::nothrow_t&) noexcept {
  return non_apple_aligned_alloc(sz, size_t(al));
}
void* operator new[](size_t sz, std::align_val_t al, const std::nothrow_t&) noexcept {
  return non_apple_aligned_alloc(sz, size_t(al));
}

void operator delete(void* p) noexcept { non_apple_free(p); }
void operator delete[](void* p) noexcept { non_apple_free(p); }
void operator delete(void* p, size_t) noexcept { non_apple_free(p); }
void operator delete[](void* p, size_t) noexcept { non_apple_free(p); }
void operator delete(void* p, std::align_val_t) noexcept { non_apple_free(p); }
void operator delete[](void* p, std::align_val_t) noexcept { non_apple_free(p); }
void operator delete(void* p, size_t, std::align_val_t) noexcept { non_apple_free(p); }
void operator delete[](void* p, size_t, std::align_val_t) noexcept { non_apple_free(p); }
#endif
