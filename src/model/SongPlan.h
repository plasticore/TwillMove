// Shared, tick-domain interpretation of a Session Song. Built on the UI thread;
// the bounded, pointer-free result can be copied into an immutable Snapshot.
#pragma once

#include <array>
#include <string>
#include "model/Session.h"

namespace twill {

struct SongPlanEntry {
  uint64_t scene = 0;     // stable live identity; row only caches its resolved projection
  int row = -1;
  Tick start = 0;         // relative to the beginning of the chain
  Tick duration = 0;      // repetitions extend this interval; they do not relaunch a Scene
};
struct SongPlan {
  uint64_t epoch = 0, generation = 0;
  Tick bar_ticks = 0, total_ticks = 0;
  int count = 0;
  std::array<SongPlanEntry, kMaxSongSections> entries{};
};

// Empty chain, a dangling/hidden binding, unplayable Clip or invalid/overflowing
// timing fails closed. A nonempty chain containing only rests is playable.
bool plan_song(const Project& project, const SessionGrid& grid, SongPlan& result, std::string& error);

}  // namespace twill
