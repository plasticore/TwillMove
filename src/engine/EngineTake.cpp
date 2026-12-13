#include "engine/Engine.h"
#include <algorithm>
#include <cmath>

namespace twill {
void Engine::capture_session_take(bool playing, double now) {
  using T = SessionTake;
  auto& t = *take_;
  auto s = t.status.load(std::memory_order_acquire);
  if (s == T::Idle || s >= T::Ready) return;
  if (t.cancel_requested.load(std::memory_order_acquire)) { t.status.store(T::Idle); return; }
  if (!snap_ || snap_->revision != t.snapshot || snap_->session.generation != t.layout ||
      snap_->session.epoch != t.epoch || t.bar != snap_->bar_ticks) return t.interrupt(T::Changed);
  if (song_sequence_ || tempo_override_ > 0 || !snap_->session.fill_internal_clock ||
      live_macro_.solo || axis_track_ >= 0 || recall_ticket_ || tape_.state() != TapeDeck::State::Closed)
    return t.interrupt(T::Unsupported);
  if (!playing) {
    if (s != T::Arm) t.interrupt(T::Interrupted);
    return;  // when armed while stopped, first accepted launch owns tick zero
  }
  if (!session_mode_.load() || !std::isfinite(now) || now < 0) return t.interrupt(T::Mixed);
  constexpr double eps = 1.e-8;
  const double next = (std::floor((now + eps) / t.bar) + 1) * t.bar;
  if (s == T::Arm) {
    t.start = first_block_ && std::abs(now - (next - t.bar)) < eps ? next - t.bar : next;
    t.status.store(s = T::Waiting);
  }
  if (now + eps < t.start) return;
  const bool initial = s == T::Waiting;
  if (initial) {
    for (size_t i = 0; i < snap_->tracks.size(); ++i) {
      const auto& track = snap_->tracks[i];
      if (track.session_column < 0 && track.audible && !track.placements.empty()) {
        t.mixed_track = int(i);
        return t.interrupt(T::Mixed);
      }
    }
    // Only the explicit stopped-transport option may claim an empty backing
    // track. Do this before the first Arrangement scheduling pass, never during
    // an existing performance. A later real launch/STOP replaces the lease.
    if (t.session_only && first_block_) {
      for (int col = 0; col < SessionGrid::kColumns; ++col) {
        const int i = snap_->session.columns[col].render_index;
        if (i < 0 || session_runs_[col].scene >= 0 || !snap_->tracks[i].audible ||
            snap_->tracks[i].placements.empty()) continue;
        session_runs_[col].scene = SessionGrid::kScenes;
        session_runs_[col].temporary_stop = true;
      }
      publish_session();
    }
    last_fill_.fill(false);
    t.status.store(s = T::Recording);
  }
  if (s == T::Recording && t.finish_requested.load(std::memory_order_acquire)) {
    t.finish = next;
    t.status.store(s = T::Ending);
  }
  if (s == T::Ending && now + eps >= t.finish) {
    t.length = Tick(std::llround(t.finish - t.start));
    t.close_action(t.length);
    t.status.store(T::Ready, std::memory_order_release);
    return;
  }
  if (now - t.start >= double(t.bar) * 1024) return t.interrupt(T::Full);
  if (!t.capture_action(Tick(std::llround(now - t.start)), live_macro_.filter,
                        live_macro_.muted_groups, live_macro_.releasing)) return t.interrupt(T::Full);
  const int bars = int((now - t.start + eps) / t.bar) + 1;
  if (t.bars.load(std::memory_order_relaxed) != bars) t.bars.store(bars, std::memory_order_relaxed);
  // Observe the post-scheduler owner, never a pending cue. Ordinary launches are
  // exact integer grid edges. A Fill punch between ticks first owns the next tick;
  // its underlying source continues running and returns with its current offset.
  const size_t block_first = t.count;
  for (int col = 0; col < SessionGrid::kColumns; ++col) {
    const auto& c = snap_->session.columns[col];
    if (c.render_index < 0) continue;
    const auto& track = snap_->tracks[c.render_index];
    const auto& base = session_runs_[col];
    const bool fill = fill_run(col) != 0;
    const uint64_t run = fill ? fill_run(col) : base.run;
    if (base.scene < 0 && !track.placements.empty() && track.audible) {
      t.mixed_track = c.render_index;
      return t.interrupt(T::Mixed);
    }
    if (run == t.active[col]) continue;
    if (t.count == t.events.size()) return t.interrupt(T::Full);
    const int row = fill ? fill_.key.row : (run ? base.scene : -1);
    const auto* slot = !run ? nullptr : (fill ? &c.fills[row] : &c.slots[row]);
    if (slot && (!slot->clip || slot->clip->length <= 0 || !track.audible ||
        (track.instrument != InstrumentType::Macro && track.instrument != InstrumentType::Sampler) ||
        (track.instrument == InstrumentType::Sampler && track.sampler.mode != SamplerMode::Kit &&
         track.sampler.mode != SamplerMode::Multi && !track.sample) || base.earlier_notes)) return t.interrupt(T::Unsupported);
    const double origin = fill ? fill_.origin : base.origin;
    const bool fill_edge = fill || (t.active[col] && t.active[col] != base.run &&
        last_fill_[col]);
    const double at = initial ? t.start : fill_edge ? std::ceil(now - eps) :
        run ? std::round(origin) : std::floor((now + eps) / t.bar) * t.bar;
    if (!fill && run && std::abs(origin - std::round(origin)) > eps) return t.interrupt(T::Unsupported);
    const auto offset = slot ? Tick(std::llround(std::fmod(std::max(0., at - origin), slot->clip->length)))
                             % slot->clip->length : 0;
    // A subblock can return a Fill one tick later than a simultaneous
    // quantized launch. Sort just this bounded fan-out, never the whole take.
    const Tick tick = Tick(at - t.start);
    size_t at_index = t.count++;
    while (at_index > block_first && t.events[at_index - 1].tick > tick) {
      t.events[at_index] = t.events[at_index - 1];
      --at_index;
    }
    t.events[at_index] = {tick, offset, c.track, run, slot ? slot->id : 0, row, fill};
    t.active[col] = run;
    last_fill_[col] = fill;
  }
}
}  // namespace twill
