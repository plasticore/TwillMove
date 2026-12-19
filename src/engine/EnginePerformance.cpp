// Performance input is an overlay on the ordinary transport's lane projection, not another
// scheduler. The only cross-thread object here is the latest complete UI frame; no callbacks
// allocate, spin, take a lock, or keep pointers into retired Snapshots.
#include "engine/Engine.h"

#include <algorithm>
#include <cmath>

namespace twill {
namespace {
static_assert(std::atomic<uint64_t>::is_always_lock_free, "The expression mailbox must be lock-free");
constexpr int kBend = 0, kWheel = 1, kMacro1 = 2, kMacro2 = 3, kMacro3 = 4, kMacro4 = 5;
int axis_for(ParamId p) {
  switch (p) {
    case kParamPerformancePitchBend: return kBend;
    case kParamPerformanceModWheel: return kWheel;
    case kParamPerformanceMacro1: return kMacro1;
    case kParamPerformanceMacro2: return kMacro2;
    case kParamPerformanceMacro3: return kMacro3;
    case kParamPerformanceMacro4: return kMacro4;
    default: return -1;
  }
}
int track_for(const Snapshot& s, uint64_t epoch, uint64_t track) {
  if (!track || !epoch || epoch != s.session.epoch) return -1;
  for (const auto& c : s.session.columns)
    if (c.track == track && c.render_index >= 0 && c.render_index < int(s.tracks.size()) &&
        c.render_index < kMaxTracks && s.tracks[c.render_index].track_id == track &&
        s.tracks[c.render_index].audible)
      return c.render_index;
  return -1;
}
bool same_route(const SnapTrack& a, const SnapTrack& b) {
  return a.instrument == b.instrument && a.audible == b.audible &&
      (a.instrument != InstrumentType::MidiOut ||
      ((a.midi_channel & 15) == (b.midi_channel & 15) && a.midi_cc[0] == b.midi_cc[0] &&
       a.midi_cc[1] == b.midi_cc[1] && a.expression_channel_isolated == b.expression_channel_isolated));
}
int unsigned_cc(float value) { return int(std::lround(std::clamp(value, 0.f, 127.f))); }
}  // namespace

void Engine::set_performance_axes(SessionSlotKey target, const std::array<float, kPerformanceDestinationCount>& values) {
  uint64_t packed_lo = 0, packed_hi = 0;
  for (unsigned i = 0; i < values.size(); ++i) {
    const int q = int(std::lround(32767.f * performance_value(values[i])));
    const uint64_t w = uint64_t(uint16_t(q + 32767));
    if (i < 4) packed_lo |= w << (i * 16);
    else packed_hi |= w << ((i - 4) * 16);
  }
  const uint64_t seq = ++command_sequence_;  // the same UI producer/ordering domain as Stop
  axis_mailbox_.stamp.store((seq << 1) | 1);
  axis_mailbox_.epoch.store(target.epoch);
  axis_mailbox_.track.store(target.track);
  axis_mailbox_.packed_lo.store(packed_lo);
  axis_mailbox_.packed_hi.store(packed_hi);
  axis_mailbox_.stamp.store(seq << 1);
}

void Engine::read_performance_axes(bool final_snapshot) {
  const uint64_t a = axis_mailbox_.stamp.load();
  if ((a & 1) || (a >> 1) <= axis_seen_ || !snap_) return;
  const uint64_t epoch = axis_mailbox_.epoch.load(), track = axis_mailbox_.track.load();
  const uint64_t packed_lo = axis_mailbox_.packed_lo.load();
  const uint64_t packed_hi = axis_mailbox_.packed_hi.load();
  if (axis_mailbox_.stamp.load() != a) return;  // leave the complete next publication for later
  const int ti = track_for(*snap_, epoch, track);
  if (track && ti < 0 && !final_snapshot) return;  // the queued snapshot may establish that ID
  axis_seen_ = a >> 1;
  axis_track_ = -1;
  axis_live_ = {};
  if (ti < 0 || axis_seen_ <= applied_stop_ ||
      (axis_seen_ <= axis_retired_through_ && epoch == axis_retired_epoch_ && track == axis_retired_track_)) return;
  const auto& t = snap_->tracks[ti];
  if (t.instrument == InstrumentType::MidiOut && !t.expression_channel_isolated) return;
  for (unsigned i = 0; i < axis_live_.size(); ++i) {
    const uint64_t word = i < 4 ? (packed_lo >> (16 * i)) : (packed_hi >> (16 * (i - 4)));
    axis_live_[i] = (int(uint16_t(word)) - 32767) / 32767.f;
    if (axis_live_[i] != 0) axis_track_ = ti;
  }
}

void Engine::clear_performance_axes(bool all_tracks) {
  const uint64_t through = axis_mailbox_.stamp.load() >> 1;  // includes an in-flight UI publication
  if (all_tracks) axis_seen_ = std::max(axis_seen_, through);
  else if (axis_track_ >= 0) {
    // A queued UI frame may already be for a *different* target. A per-track handoff,
    // unlike a global Stop, cannot consume that publication or make the new track wait.
    axis_retired_through_ = through;
    axis_retired_epoch_ = snap_->session.epoch;
    axis_retired_track_ = snap_->tracks[axis_track_].track_id;
  }
  axis_track_ = -1;
  axis_live_ = {};
}

void Engine::release_track_expression(int track) {
  if (track < 0 || track >= kMaxTracks) return;
  if (axis_track_ == track) clear_performance_axes(false);
  performance_[track] = {};
  for (size_t i = 0; i < expression_count_; ++i) {
    const int key = expression_keys_[i];
    if (expression_wires_[key].track == track) retire_expression(key);
  }
}

void Engine::reconcile_performance_routes(const Snapshot& next, const MixTrackMatches* matched) {
  const auto& old = *snap_;
  const auto dest = [&](int i) {
    if (i < 0 || i >= kMaxTracks || i >= int(old.tracks.size()) || old.session.epoch != next.session.epoch) return -1;
    const auto& was = old.tracks[i];
    if (matched) {
      const int j = matched->new_for_old[i];
      return j >= 0 && same_route(was, next.tracks[j]) ? j : -1;
    }
    for (int j = 0; j < int(next.tracks.size()) && j < kMaxTracks; ++j)
      if ((was.track_id ? next.tracks[j].track_id == was.track_id : j == i) && same_route(was, next.tracks[j]))
        return j;
    return -1;
  };
  if (axis_track_ >= 0) {
    const int next_track = dest(axis_track_);
    if (next_track < 0 || next.tracks[next_track].session_column < 0) clear_performance_axes(false);
    else axis_track_ = next_track;
  }
  // Restore the previous physical route before new notes are allowed on its channel. If its
  // FIFO is full the wire stays in the bounded retirement list; a new writer on the same
  // wire supersedes the reset instead of receiving a late reset intended for somebody else.
  for (size_t i = 0; i < expression_count_; ++i) {
    const int key = expression_keys_[i];
    auto& w = expression_wires_[key];
    if (w.track < 0) continue;
    w.track = int16_t(dest(w.track));
    if (w.track < 0) retire_expression(key);
  }
  // Voices in the remainder of a split grid must not read the previous occupant's overlay.
  const auto old_frames = performance_;
  performance_ = {};
  for (int i = 0; have_performance_ && i < int(old.tracks.size()) && i < kMaxTracks; ++i) {
    const int j = dest(i);
    if (j >= 0) performance_[j] = old_frames[i];
  }
}

void Engine::request_expression(int track, int controller, int value, int base) {
  const auto& t = snap_->tracks[track];
  if (controller < 0 || (controller >= 120 && controller != kWireBend)) return;
  if (controller != kWireBend) {
    // A and B may intentionally alias CC1 or each other. A step lock owns the actual
    // physical controller until its gate ends, regardless of the name of the incoming lane.
    for (int j = 0; j < 2; ++j)
      if ((t.midi_cc[j] & 127) == controller && clock_ < cc_held_until_[track][j]) return;
  }
  const int key = (t.midi_channel & 15) * 129 + controller;
  auto& w = expression_wires_[key];
  if (w.wanted_grid == expression_grid_) return;  // CC1 > Macro1 > Macro2 on an alias
  if (!w.listed) {
    w.listed = true;
    expression_keys_[expression_count_++] = uint16_t(key);
  }
  w.wanted_grid = expression_grid_;
  w.track = int16_t(track);
  w.base = int16_t(base);
  w.value = int16_t(value);
}

bool Engine::send_expression(int key, int value) {
  const int channel = key / 129, cc = key % 129;
  const MidiMessage msg = cc == kWireBend
      ? MidiMessage{uint8_t(0xe0 | channel), uint8_t(value & 127), uint8_t((value >> 7) & 127)}
      : MidiMessage{uint8_t(0xb0 | channel), uint8_t(cc), uint8_t(value)};
  if (!midi_out(msg, clock_)) return false;
  // A performance write invalidates cached ordinary CC values on precisely this physical wire.
  if (cc != kWireBend)
    for (int ti = 0; ti < int(snap_->tracks.size()) && ti < kMaxTracks; ++ti) {
      const auto& t = snap_->tracks[ti];
      if (t.instrument == InstrumentType::MidiOut && (t.midi_channel & 15) == channel)
        for (int j = 0; j < 2; ++j)
          if ((t.midi_cc[j] & 127) == cc) cc_sent_[ti][j] = -1;
    }
  return true;
}

void Engine::retire_expression(int key) {
  auto& w = expression_wires_[key];
  w.wanted_grid = 0;
  if (!w.owned || w.last == w.base || send_expression(key, w.base)) {
    w.owned = false;
    w.last = -1;
  }
}

void Engine::flush_expression() {
  size_t keep = 0;
  for (size_t i = 0; i < expression_count_; ++i) {
    const int key = expression_keys_[i];
    auto& w = expression_wires_[key];
    if (w.wanted_grid == expression_grid_) {
      if ((!w.owned || w.last != w.value) && send_expression(key, w.value)) {
        w.last = w.value;
        w.owned = true;
      }
    } else {
      retire_expression(key);
      if (!w.owned) { w = {}; continue; }
    }
    expression_keys_[keep++] = uint16_t(key);
  }
  expression_count_ = keep;
}

void Engine::update_performance() {
  ++expression_grid_;
  if (!snap_->has_performance_lanes && axis_track_ < 0 && !have_performance_) return;
  have_performance_ = snap_->has_performance_lanes || axis_track_ >= 0;
  for (int ti = 0; ti < int(snap_->tracks.size()) && ti < kMaxTracks; ++ti) {
    auto& frame = performance_[ti];
    frame = {};
    const auto& t = snap_->tracks[ti];
    if (!t.audible || (t.instrument == InstrumentType::MidiOut && !t.expression_channel_isolated)) continue;
    float raw_cc[2] = {64.f, 64.f};
    for (int i = 0; i < lane_counts_[ti]; ++i) {
      const auto& l = lane_values_[ti][i];
      const int d = axis_for(l.id);
      if (d >= 0) frame.values[d] = performance_value(l.value);
      if (l.id == kParamMidiCcA || l.id == kParamMidiCcB) raw_cc[l.id - kParamMidiCcA] = l.value;
    }
    if (ti == axis_track_)
      for (size_t d = 0; d < frame.values.size(); ++d)
        if (axis_live_[d] != 0) frame.values[d] = axis_live_[d];
    const float bend = frame.values[kBend], wheel = std::max(0.f, frame.values[kWheel]);
    if (t.instrument != InstrumentType::MidiOut) {
      // One phase per track, not per voice. Applying to the playback pitch rather than an
      // onset parameter also bends already held sampler, synth and live-input voices.
      frame.pitch = bend * kPerformanceBendSemitones;
      if (wheel > 0) {
        constexpr int cycle = kSampleRate / 5;
        frame.pitch += 0.5f * wheel * std::sin(6.283185307f * float(clock_ % cycle) / float(cycle));
      }
      continue;
    }
    if (bend != 0) request_expression(ti, kWireBend, 8192 + int(std::lround(bend * (bend < 0 ? 8192 : 8191))), 8192);
    if (frame.values[kWheel] != 0) request_expression(ti, 1, unsigned_cc(127.f * wheel), 0);
    for (int j = 0; j < 2; ++j) {
      const float amount = frame.values[kMacro1 + j];
      if (amount == 0) continue;
      const float base = std::clamp(raw_cc[j], 0.f, 127.f);
      const int cc = t.midi_cc[j] & 127;
      request_expression(ti, cc, unsigned_cc(base + amount * (amount < 0 ? base : 127.f - base)),
                         cc == 1 ? 0 : 64);     // no stuck modulation wheel on a CC A/B alias
    }
  }
}
}  // namespace twill
