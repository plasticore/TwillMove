// R4: bounded single-take journal. UI writes request while Idle; audio is sole
// writer until terminal release. A read lease ends only on explicit UI discard.
#pragma once
#include "model/Session.h"
#include <array>
#include <atomic>

namespace twill {
struct SessionTake {
  enum State : unsigned { Idle, Arm, Waiting, Recording, Ending, Ready, Interrupted, Changed, Mixed, Unsupported, Full };
  struct Event {
    Tick tick = 0, offset = 0;
    uint64_t track = 0, run = 0;
    ClipId id = 0;
    int row = -1;  // -1 = STOP; a Fill addresses its independent row bank.
    bool fill = false;
  };
  static constexpr size_t kCapacity = 1024;  // 64 full eight-track relaunches, plus transitions
  std::array<Event, kCapacity> events{};
  size_t count = 0;
  // Post-mailbox state, independent of Session source changes. Only the final
  // interval may be open (end=0), and never after the Ready publication.
  std::array<PerformanceAction, kMaxActions> actions{};
  size_t action_count = 0;
  void close_action(Tick at) {
    if (!action_count || actions[action_count - 1].end) return;
    auto& a = actions[action_count - 1];
    if (at <= a.start) --action_count;  // latest state for a single musical tick
    else a.end = at;
  }
  bool capture_action(Tick at, PerformanceFilter filter, uint8_t groups, bool releasing) {
    if (action_count) {
      const auto& a = actions[action_count - 1];
      if (!a.end && a.filter == filter && a.muted_groups == groups) return true;
      close_action(at);
    }
    if (filter == PerformanceFilter::Off && !groups) return true;
    if (action_count == actions.size()) return false;
    actions[action_count++] = {at, 0, filter, groups, releasing};
    return true;
  }
  uint64_t epoch = 0, layout = 0, snapshot = 0, revision = 0;
  Tick bar = 0, length = 0;
  bool session_only = false;  // explicit arm option, no change to authored slots
  Tick recoverable = 0;       // only an explicit Stop can offer the completed prefix
  int mixed_track = -1;
  double start = 0, finish = 0;
  std::array<uint64_t, SessionGrid::kColumns> active{};
  std::atomic<State> status{Idle};
  std::atomic<bool> finish_requested{false}, cancel_requested{false};
  std::atomic<int> bars{0};
  bool arm(uint64_t project, uint64_t generation, uint64_t snap, uint64_t version, Tick measure, bool isolated = false) {
    if (status.load() != Idle || !project || !snap || measure <= 0) return false;
    epoch = project; layout = generation; snapshot = snap; revision = version; bar = measure;
    recoverable = 0; mixed_track = -1; session_only = isolated;
    count = action_count = 0; length = 0; active.fill(0); bars.store(0);
    finish_requested.store(false); cancel_requested.store(false);
    status.store(Arm, std::memory_order_release);
    return true;
  }
  void discard() {
    const auto s = status.load(std::memory_order_acquire);
    if (s == Idle) return;
    if (s >= Ready) status.store(Idle, std::memory_order_release);
    else cancel_requested.store(true, std::memory_order_release);
  }
  void interrupt(State reason) {
    const auto s = status.load(std::memory_order_acquire);
    if (s > Idle && s < Ready) status.store(cancel_requested.load() ? Idle : reason, std::memory_order_release);
  }
};
static_assert(std::atomic<SessionTake::State>::is_always_lock_free, "Take status must be lock free");
}  // namespace twill
