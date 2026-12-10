#include "app/PerformanceAutomation.h"

#include <algorithm>
#include <cmath>

namespace twill {

bool PerformanceAutomation::touching() const {
  return std::any_of(active_.begin(), active_.end(), [](int i) { return i >= 0; });
}

bool PerformanceAutomation::has_room_for(const Clip& clip, ParamId param) const {
  if (performance_target(param) == PerformanceTarget::Off) return false;
  if (clip.lane(param)) return true;
  std::array<bool, kPerformanceTargetCount> reserved{};
  size_t lanes = clip.lanes.size();
  for (const auto& stroke : strokes_) {
    const auto key = size_t(performance_target(stroke.param));
    if (!reserved[key] && !clip.lane(stroke.param)) { reserved[key] = true; ++lanes; }
  }
  return reserved[size_t(performance_target(param))] || lanes < size_t(kMaxLanesPerClip);
}

bool PerformanceAutomation::begin(int axis, ParamId param, int64_t elapsed, float value) {
  if (size_ >= kTakePoints || elapsed < 0 || axis < 0 || axis >= kPerformanceAxisCount || active(axis) ||
      performance_target(param) == PerformanceTarget::Off) return false;
  active_[size_t(axis)] = int(strokes_.size());
  strokes_.push_back({param, {{elapsed, performance_value(value)}}});
  ++size_;
  return true;
}

bool PerformanceAutomation::sample(int axis, int64_t elapsed, float value) {
  if (!active(axis)) return true;
  auto& stroke = strokes_[size_t(active_[size_t(axis)])];
  auto& points = stroke.points;
  const Knot tail = points.back();
  if (elapsed < tail.elapsed) return true;
  value = performance_value(value);
  const auto append = [&] {
    if (size_ >= kTakePoints) return false;
    points.push_back({elapsed, value});
    stroke.omitted = {};
    ++size_;
    return true;
  };
  if (points.size() >= 2) {
    const Knot anchor = points[points.size() - 2];
    const double span = double(tail.elapsed - anchor.elapsed);
    const double slope = (double(value) - anchor.value) / double(elapsed - anchor.elapsed);
    if (elapsed == tail.elapsed && !stroke.omitted.contains(slope)) {
      // Multiple UI frames can report the same scheduler tick. Keep the latest value at that
      // tick without rotating the already compressed segment through an out-of-range endpoint.
      const float prev = float(anchor.value + (double(tail.value) - anchor.value) * (span - 1.0) / span);
      if (!append()) return false;
      points[points.size() - 2] = {tail.elapsed - 1, prev};
      return true;
    }
    if (elapsed > tail.elapsed) {
      constexpr double error = 1.0 / 512;
      const double delta = double(tail.value) - anchor.value;
      const SlopeWindow next{std::max(stroke.omitted.lo, (delta - error) / span),
                             std::min(stroke.omitted.hi, (delta + error) / span)};
      // A short interval can still contain a real peak. Extend only if the new line stays
      // within the error budget at every dropped sample; repeated local merges cannot drift.
      if (next.contains(slope)) {
        stroke.omitted = next;
        points.back() = {elapsed, value};
        return true;
      }
    }
  }
  if (elapsed == tail.elapsed) { points.back().value = value; return true; }
  return append();
}

void PerformanceAutomation::write_stroke(Lane& lane, const Stroke& stroke, Tick length) {
  const auto& p = stroke.points;
  const auto at = [&](int64_t t) {
    auto b = std::lower_bound(p.begin(), p.end(), t, [](const Knot& k, int64_t x) { return k.elapsed < x; });
    if (b == p.begin()) return b->value;
    if (b == p.end()) return p.back().value;
    if (b->elapsed == t) return b->value;
    const auto& a = *(b - 1);
    return a.value + float(double(t - a.elapsed) / double(b->elapsed - a.elapsed)) * (b->value - a.value);
  };
  const int64_t last = p.back().elapsed;
  // On multiple wraps only the final visit to each touched phase survives. This projects at
  // most two contiguous ranges, even after a minute-long hold on a one-tick clip.
  int64_t first = std::max(p.front().elapsed, last - int64_t(length) + 1);
  for (;;) {
    const Tick lo = Tick(first % length);
    const int64_t end = first + std::min<int64_t>(last - first, length - 1 - lo);
    const Tick hi = lo + Tick(end - first);
    // Lane::value_at interpolates BETWEEN points, and holds the ends. Sampling both neighbours
    // *before* editing preserves the old curve at every unwritten integer tick, even on a new lane.
    const float before = lo ? lane.value_at(lo - 1) : 0;
    const float after = hi < length - 1 ? lane.value_at(hi + 1) : 0;
    if (lo > 0) lane.set_point(lo - 1, before);
    if (hi < length - 1) lane.set_point(hi + 1, after);
    auto& out = lane.points;
    auto left = std::lower_bound(out.begin(), out.end(), lo,
                                 [](const LanePoint& pt, Tick t) { return pt.tick < t; });
    auto right = std::upper_bound(left, out.end(), hi,
                                  [](Tick t, const LanePoint& pt) { return t < pt.tick; });
    left = out.erase(left, right);
    std::vector<LanePoint> replacement{{lo, at(first)}};
    auto pt = std::upper_bound(p.begin(), p.end(), first, [](int64_t t, const Knot& k) { return t < k.elapsed; });
    for (; pt != p.end() && pt->elapsed < end; ++pt)
      replacement.push_back({lo + Tick(pt->elapsed - first), pt->value});
    if (end != first) replacement.push_back({hi, at(end)});
    out.insert(left, replacement.begin(), replacement.end());
    if (end == last) break;
    first = end + 1;
  }
}

PerformanceAutomation::Result PerformanceAutomation::apply(Clip& clip) const {
  const Tick length = clip.loopLengthTicks();
  if (length <= 0) return Result::Ok;
  std::array<size_t, kPerformanceTargetCount> prior{};
  for (const auto& lane : clip.lanes) prior[size_t(performance_target(lane.param))] = lane.points.size();
  for (const auto& stroke : strokes_) {
    Lane* lane = clip.lane(stroke.param);
    if (!lane) {
      if (std::all_of(stroke.points.begin(), stroke.points.end(), [](const Knot& k) { return k.value == 0; })) continue;
      if (clip.lanes.size() >= size_t(kMaxLanesPerClip)) return Result::LaneLimit;
      clip.lanes.push_back({stroke.param, {}});
      lane = &clip.lanes.back();
    }
    write_stroke(*lane, stroke, length);
  }
  for (const auto& lane : clip.lanes) {
    const auto target = performance_target(lane.param);
    if (target != PerformanceTarget::Off && lane.points.size() > std::max(kLanePoints, prior[size_t(target)]))
      return Result::PointLimit;
  }
  return Result::Ok;
}

}  // namespace twill
