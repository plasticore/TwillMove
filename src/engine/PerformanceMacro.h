// Audio-thread-owned, temporary performance controls. No project or transport state.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

#include "engine/Snapshot.h"

namespace twill {

enum class PerformanceFilter : uint8_t { Off, HighPass, LowPass };

struct PerformanceMacroRequest {
  uint64_t project = 0, stop = 0, solo = 0;
  uint8_t muted_groups = 0;
  PerformanceFilter filter = PerformanceFilter::Off;
  bool releasing = false;
  uint64_t fill_token = 0, fill_epoch = 0, fill_layout = 0;
  int fill_row = -1;

  bool enabled() const { return solo || muted_groups || filter != PerformanceFilter::Off; }
};

template<int Frames, int SampleRate>
class PerformanceMacroDsp {
 public:
  struct Gates {
    std::array<std::array<float, Frames>, kMaxTracks> tracks;
    std::array<std::array<float, Frames>, kMixGroupCount> groups;
    uint16_t track_mask = 0;
    uint8_t group_mask = 0;
    const float* track(int i) const { return track_mask & (1u << i) ? tracks[i].data() : nullptr; }
  };

  PerformanceMacroDsp() : high_(850.f, true), low_(420.f, false) {}

  void set(PerformanceMacroRequest request, const Snapshot* snapshot) {
    if (!request.enabled() || !snapshot || request.project != snapshot->mix_project_generation) request = {};
    request_ = request;
    const auto filter = request.filter;
    filter_mix_.set({float(filter == PerformanceFilter::HighPass), float(filter == PerformanceFilter::LowPass)},
                    !request.enabled() || request.releasing ? kRelease : kAttack);
    if (snapshot && (gated_ || request_.solo || request_.muted_groups)) bind(*snapshot);
  }

  void adopt(const Snapshot* old, const Snapshot& next) {
    if (!same_mix_project(old, next)) {
      // The old project's effects must never touch the new project's first sample.
      request_ = {};
      gated_ = false;
      tracks_ = {};
      groups_ = {};
      ids_ = {};
      filter_mix_ = {};
      high_.clear();
      low_.clear();
    } else if (gated_ || request_.solo || request_.muted_groups) {
      bind(next);
    }
  }

  bool active() const { return request_.enabled() || gated_ || !filter_mix_.is({0.f, 0.f}); }

  void mix_gates(Gates& out, int n) {
    if (!gated_) return;
    bool more = false;
    for (int i = 0; i < kMaxTracks; ++i) {
      auto& gain = tracks_[i];
      if (gain.is({1.f})) continue;
      out.track_mask |= uint16_t(1u << i);
      for (int f = 0; f < n; ++f) out.tracks[i][f] = gain.value(0, f);
      gain.advance(n);
      more |= !gain.is({1.f});
    }
    for (int i = 0; i < kMixGroupCount; ++i) {
      auto& gain = groups_[i];
      if (gain.is({1.f})) continue;
      out.group_mask |= uint8_t(1u << i);
      for (int f = 0; f < n; ++f) out.groups[i][f] = gain.value(0, f);
      gain.advance(n);
      more |= !gain.is({1.f});
    }
    gated_ = more;
  }

  void process_filter(float* data, int n) {
    if (filter_mix_.is({0.f, 0.f})) return;  // no arithmetic or filter state at all on the old path
    for (int i = 0; i < n; ++i) {
      const float hp = filter_mix_.value(0, i), lp = filter_mix_.value(1, i);
      for (int channel = 0; channel < 2; ++channel) {
        auto& x = data[2 * i + channel];
        const float dry = x;
        if (hp > 0.f) x += hp * (high_.run(dry, channel) - dry);
        if (lp > 0.f) x += lp * (low_.run(dry, channel) - dry);
      }
    }
    filter_mix_.advance(n);
    if (filter_mix_.quiet(0)) high_.clear();
    if (filter_mix_.quiet(1)) low_.clear();
  }

 private:
  static constexpr int kAttack = SampleRate * 120 / 1000;
  static constexpr int kRelease = SampleRate * 60 / 1000;
  static constexpr int kMuteRamp = SampleRate * 5 / 1000;

  // Use an integer sample ordinal; split callbacks and interrupted gestures cannot drift.
  template<size_t N> struct Ramp {
    std::array<float, N> from{}, to{};
    int at = 1, duration = 1;
    float value(size_t k, int sample) const {
      const int t = at + sample;
      return t >= duration ? to[k] : from[k] + (to[k] - from[k]) * (float(t) / float(duration));
    }
    bool is(std::array<float, N> target) const { return at == duration && to == target; }
    bool quiet(size_t k) const { return (at == duration || from[k] == 0.f) && to[k] == 0.f; }
    void set(std::array<float, N> target, int frames) {
      if (to == target) return;
      for (size_t k = 0; k < N; ++k) from[k] = value(k, 0);
      to = target;
      duration = frames;
      at = from == to ? duration : 0;
    }
    void advance(int n) { at = std::min(at + n, duration); }
  };
  struct Gain : Ramp<1> {
    Gain() { this->from[0] = this->to[0] = 1.f; }
  };

  // Fixed 2-pole Butterworth filters. Coefficients are calculated only at Engine construction.
  struct Filter {
    float b0, b1, b2, a1, a2;
    float z1[2]{}, z2[2]{};

    Filter(float hz, bool high) {
      constexpr double pi = 3.14159265358979323846, sqrt2 = 1.41421356237309504880;
      const double w = std::tan(pi * hz / SampleRate), norm = 1.0 / (1.0 + sqrt2 * w + w * w);
      b0 = b2 = float((high ? 1.0 : w * w) * norm);
      b1 = (high ? -2.f : 2.f) * b0;
      a1 = float(2.0 * (w * w - 1.0) * norm);
      a2 = float((1.0 - sqrt2 * w + w * w) * norm);
    }
    float run(float x, int c) {
      const float y = b0 * x + z1[c], a = b1 * x - a1 * y + z2[c], b = b2 * x - a2 * y;
      z1[c] = std::fabs(a) < 1.e-23f ? 0.f : a;
      z2[c] = std::fabs(b) < 1.e-23f ? 0.f : b;
      return y;
    }
    void clear() { z1[0] = z1[1] = z2[0] = z2[1] = 0.f; }
  };

  void bind(const Snapshot& snap) {
    const auto old_ids = ids_;
    const auto old_tracks = tracks_;
    ids_ = {};
    const int count = std::min(kMaxTracks, int(snap.tracks.size()));
    int solo = -1;
    for (int t = 0, hits = 0; t < count; ++t) {
      const auto id = snap.tracks[t].track_id;
      ids_[t] = id;
      if (id && id == request_.solo) solo = ++hits == 1 ? t : -1;
    }
    gated_ = false;
    for (int t = 0; t < kMaxTracks; ++t) {
      const auto id = ids_[t];
      const auto found = id ? std::find(old_ids.begin(), old_ids.end(), id) : old_ids.end();
      tracks_[t] = found == old_ids.end() ? Gain{} : old_tracks[size_t(found - old_ids.begin())];
      tracks_[t].set({t < count && solo >= 0 && t != solo ? 0.f : 1.f}, kMuteRamp);
      gated_ |= !tracks_[t].is({1.f});
    }
    for (int g = 0; g < kMixGroupCount; ++g) {
      // Only the temporary mute is suspended by temporary solo. The saved gain stays in GroupMixer.
      groups_[g].set({solo < 0 && (request_.muted_groups & (1u << g)) ? 0.f : 1.f}, kMuteRamp);
      gated_ |= !groups_[g].is({1.f});
    }
  }

  PerformanceMacroRequest request_{};
  bool gated_ = false;
  std::array<uint64_t, kMaxTracks> ids_{};
  std::array<Gain, kMaxTracks> tracks_{};
  std::array<Gain, kMixGroupCount> groups_{};
  Ramp<2> filter_mix_;
  Filter high_, low_;
};

}  // namespace twill
