// A bounded UI-side touch take. Elapsed ticks come from one actual Session run, not the
// Arrangement cursor. The result is ordinary Clip lanes; there is no second playback format.
#pragma once
#include <array>
#include <cstddef>
#include <limits>
#include <vector>
#include "model/Project.h"

namespace twill {

class PerformanceAutomation {
 public:
  static constexpr size_t kTakePoints = 2048;
  static constexpr size_t kLanePoints = 4096;  // never evict imported points to make room
  enum class Result { Ok, LaneLimit, PointLimit };

  bool empty() const { return strokes_.empty(); }
  bool active(int axis) const { return axis >= 0 && axis < kPerformanceAxisCount && active_[size_t(axis)] >= 0; }
  bool touching() const;
  bool has_room_for(const Clip& clip, ParamId param) const;
  bool begin(int axis, ParamId param, int64_t elapsed, float value);
  bool sample(int axis, int64_t elapsed, float value);
  void end(int axis) { if (active(axis)) active_[size_t(axis)] = -1; }
  // Call on a fresh copy of the current Clip. Install it only upon success, as one history edit.
  Result apply(Clip& copy) const;

 private:
  struct Knot { int64_t elapsed; float value; };
  struct SlopeWindow {
    double lo = -std::numeric_limits<double>::infinity();
    double hi = std::numeric_limits<double>::infinity();
    bool contains(double slope) const { return lo <= slope && slope <= hi; }
  };
  // Slopes allowed by ALL omitted samples between the last two knots, not by the tail alone.
  struct Stroke { ParamId param; std::vector<Knot> points; SlopeWindow omitted{}; };
  static void write_stroke(Lane& lane, const Stroke& stroke, Tick length);
  std::array<int, kPerformanceAxisCount> active_{{-1, -1, -1, -1}};
  std::vector<Stroke> strokes_;  // chronological per destination; latest pass wins
  size_t size_ = 0;
};

}  // namespace twill
