// Bounded, feed-forward audio mix only. No note ownership, transport, preset or shared FX state.
#pragma once
#include <algorithm>
#include <array>
#include <cmath>

#include "engine/Snapshot.h"

namespace twill {

// UI builds filters/targets into an immutable Snapshot; the audio thread alone owns this scratch.
// No allocations, pointers into retired snapshots or state shared with voice helpers.
template<int Frames>
class GroupMixer {
 public:
  // The original dry mix and three shared FX *inputs*. A group accumulates four independent
  // stereo pairs: a kit's per-pad send amounts cannot be reconstructed from its summed dry bus.
  struct Buses { float *dry, *chorus, *delay, *reverb; };
  static constexpr int kFadeFrames = 240;  // 5 ms at 48 kHz, independent of callback splits

  bool active() const { return active_; }

  void adopt(const Snapshot* old, const Snapshot& next, const MixTrackMatches& matched) {
    if (!active_ && !next.mix_routing) return;  // legacy projection needs no routing work
    const bool was_active = active_;
    const bool same_project = same_mix_project(old, next);
    const auto previous = routes_;
    count_ = std::min<int>(kMaxTracks, int(next.tracks.size()));
    int leaving = 0;
    for (int i = 0; i < count_; ++i) {
      const auto& fresh = next.tracks[i];
      // An occupied index is not identity; a ramp travels with its source, never its successor.
      const int from = matched.old_for_new[i];
      const int path = !next.mix_routing ? 0 : fresh.mix_open ? int(fresh.mix_group) : -1;
      if (from >= 0) {
        if (was_active) routes_[i] = previous[from]; else routes_[i].set(0, true);
      }
      routes_[i].set(path, from < 0);
      leaving = std::max(leaving, kFadeFrames - routes_[i].send.at_frame);
    }
    for (int g = 0; g < kMixGroupCount; ++g) {
      if (same_project && !was_active)
        gains_[g].set({old->group_gains[g].left, old->group_gains[g].right}, true);
      const auto gain = next.group_gains[g];
      gains_[g].set({gain.left, gain.right}, !same_project);
    }
    // Keep mixing through the last samples of an exit fade, then the next block uses the
    // byte-for-byte old direct additions. An unrelated snapshot does not restart a running fade.
    exit_frames_ = next.mix_routing ? -1 : leaving;
    active_ = exit_frames_ != 0;
  }

  void begin() { touched_.fill(false); }

  // Stable direct-only plugins never enter a group. Their output gate participates in the
  // same Track/Group solo union; it has no effect on the plugin's events or timing.
  float direct_weight(int track, int frame) const { return routes_[track].send.value(0, frame); }

  template<class VoiceBlock>
  void add_voice(const VoiceBlock& voice, Buses direct, int n, const float* solo = nullptr) {
    add_routed<true, true>(voice, direct, n, solo);
  }

  template<class VoiceBlock>
  void add_voice_sends(const VoiceBlock& voice, Buses direct, int n, const float* solo = nullptr) {
    // The track insert consumes *only* dry. Preserve individual kit/voice sends and order.
    if (voice.sends) add_routed<false, true>(voice, direct, n, solo);
  }

  void add_track_dry(int track, const float* dry, Buses direct, int n, const float* solo = nullptr) {
    const auto& route = routes_[track];
    for (int path = 0; path <= kMixGroupCount; ++path) {
      if (!route_can_feed(route, path)) continue;
      float* dest = routed_buses(path, direct, n).dry;
      if (route.send.settled() && !solo) {
        for (int j = 0; j < 2 * n; ++j) dest[j] += dry[j];
      } else {
        for (int i = 0; i < n; ++i) {
          float weight = route.send.value(path, i);
          if (solo) weight *= solo[i];
          dest[2 * i] += dry[2 * i] * weight;
          dest[2 * i + 1] += dry[2 * i + 1] * weight;
        }
      }
    }
  }

  void mark_audition_for_route(int track, std::array<InsertProcessor, kMixGroupCount>& inserts) const {
    for (int g = 0; g < kMixGroupCount; ++g)
      if (route_can_feed(routes_[track], g + 1)) inserts[g].mark_audition();
  }

  void process_track_insert(int track, InsertProcessor& insert, float* dry, int n,
                            const InsertContext& ctx = {}) const {
    const auto& route = routes_[track];
    process_gated(insert, dry, n, ctx, [&](int frame) {
      for (int path = 0; path <= kMixGroupCount; ++path)
        if (route.send.value(path, frame) > 0.f && (!path || group_gate_open(path - 1, frame))) return true;
      return false;
    });
  }

  void finish(Buses out, int n, std::array<float, kMixGroupCount>& peaks,
              std::array<InsertProcessor, kMixGroupCount>& inserts,
              const std::array<const float*, kMixGroupCount>& performance_mute = {},
              const InsertContext& ctx = {}) {
    for (int g = 0; g < kMixGroupCount; ++g) {
      auto& insert = inserts[g];
      if (!touched_[g] && insert.active()) groups_[g].clear(n);
      const auto in = groups_[g].view();
      // Group dry insert comes before group balance/level. The three shared pre-insert
      // sends must not be returned to it or processed a second time.
      const bool inserted = insert.active() && process_gated(insert, in.dry, n, ctx, [&](int frame) {
        if (!group_gate_open(g, frame)) return false;
        for (int t = 0; t < count_; ++t)
          if (routes_[t].send.value(g + 1, frame) > 0.f) return true;
        return false;
      });
      if (touched_[g] || inserted) {
        for (int i = 0; i < n; ++i) {
          for (int c = 0; c < 2; ++c) {
            const int j = 2 * i + c;
            float gain = gains_[g].value(c, i);  // same coefficient for dry and every send
            if (performance_mute[g]) gain *= performance_mute[g][i];
            const float dry = in.dry[j] * gain;
            peaks[g] = std::max(peaks[g], std::fabs(dry));
            out.dry[j] += dry;
            out.chorus[j] += in.chorus[j] * gain;
            out.delay[j] += in.delay[j] * gain;
            out.reverb[j] += in.reverb[j] * gain;
          }
        }
      }
      gains_[g].advance(n);  // time passes even if the group is empty
    }
    for (int t = 0; t < count_; ++t) routes_[t].send.advance(n);
    if (exit_frames_ >= 0) {
      exit_frames_ = std::max(0, exit_frames_ - n);
      active_ = exit_frames_ != 0;
    }
  }

 private:
  // Use a bounded integer sample ordinal, not a repeatedly accumulated float step. Split blocks,
  // interrupted fader moves and the final exact 0/1 therefore have a single well-defined result.
  template<size_t N> struct Ramp {
    std::array<float, N> from{}, to{};
    int at_frame = kFadeFrames;
    bool settled() const { return at_frame == kFadeFrames; }
    float value(int k, int ahead) const {
      const int at = at_frame + ahead;
      return at >= kFadeFrames ? to[k] : from[k] + (to[k] - from[k]) * (float(at) / kFadeFrames);
    }
    void set(const std::array<float, N>& target, bool reset) {
      if (reset) { from = to = target; at_frame = kFadeFrames; return; }
      if (target == to) return;
      for (size_t k = 0; k < N; ++k) from[k] = value(int(k), 0);
      to = target;
      at_frame = from == to ? kFadeFrames : 0;
    }
    void advance(int n) { at_frame = std::min(at_frame + n, kFadeFrames); }
  };

  struct TrackPath {
    int target = -1;  // -1 completely gated; otherwise exactly one destination at rest
    Ramp<kMixGroupCount + 1> send;
    void set(int path, bool reset) {
      std::array<float, kMixGroupCount + 1> weight{};
      if (path >= 0) weight[size_t(path)] = 1.f;
      send.set(weight, reset);
      target = path;
    }
  };

  struct Scratch {
    std::array<float, 2 * Frames> dry, chorus, delay, reverb;
    Buses view() { return {dry.data(), chorus.data(), delay.data(), reverb.data()}; }
    void clear(int n) {
      std::fill_n(dry.data(), 2 * n, 0.f); std::fill_n(chorus.data(), 2 * n, 0.f);
      std::fill_n(delay.data(), 2 * n, 0.f); std::fill_n(reverb.data(), 2 * n, 0.f);
    }
  };

  // Inaudibility follows the *same sample* of the same C1 ramp as dry and wet. Reset DSP
  // histories only once a path is closed; a block split cannot alter the first muted sample.
  template<class Gate>
  static bool process_gated(InsertProcessor& insert, float* dry, int n, const InsertContext& ctx, Gate&& gate) {
    bool audible = false;
    for (int from = 0; from < n;) {
      const bool open = gate(from);
      int to = from + 1;
      while (to < n && gate(to) == open) ++to;
      if (open) {
        insert.process(dry + 2 * from, to - from, {ctx.beat_phase, from == 0 && ctx.kick_trigger});
        audible = true;
      } else {
        insert.clear();
        std::fill(dry + 2 * from, dry + 2 * to, 0.f);
      }
      from = to;
    }
    return audible;
  }

  bool group_gate_open(int g, int frame) const {
    return gains_[g].value(0, frame) > 0.f || gains_[g].value(1, frame) > 0.f;
  }

  static bool route_can_feed(const TrackPath& route, int path) {
    return route.send.settled() ? route.target == path :
        route.send.from[path] != 0.f || route.send.to[path] != 0.f;
  }

  Buses routed_buses(int path, Buses direct, int n) {
    if (!path) return direct;
    const int g = path - 1;
    if (!touched_[g]) { groups_[g].clear(n); touched_[g] = true; }
    return groups_[g].view();
  }

  template<bool Dry, bool Sends, class VoiceBlock>
  void add_routed(const VoiceBlock& v, Buses direct, int n, const float* solo) {
    const auto& route = routes_[v.tl];
    if (route.send.settled()) {
      if (route.target >= 0) add<false, Dry, Sends>(v, routed_buses(route.target, direct, n), n, route, route.target, solo);
      return;
    }
    for (int path = 0; path <= kMixGroupCount; ++path)
      if (route_can_feed(route, path)) add<true, Dry, Sends>(v, routed_buses(path, direct, n), n, route, path, solo);
  }

  template<bool Fading, bool Dry, bool Sends, class VoiceBlock>
  static void add(const VoiceBlock& v, Buses dest, int n, const TrackPath& route, int path, const float* solo) {
    for (int i = 0; i < n; ++i) {
      float l = v.l[i], r = v.r[i];
      if constexpr (Fading) { const float w = route.send.value(path, i); l *= w; r *= w; }
      if (solo) { l *= solo[i]; r *= solo[i]; }
      const int j = 2 * i;
      if constexpr (Dry) {
        dest.dry[j] += l; dest.dry[j + 1] += r;
      }
      if constexpr (Sends) {
        if (v.sends) {
          dest.chorus[j] += l * v.send_c; dest.chorus[j + 1] += r * v.send_c;
          dest.delay[j] += l * v.send_d; dest.delay[j + 1] += r * v.send_d;
          dest.reverb[j] += l * v.send_r; dest.reverb[j + 1] += r * v.send_r;
        }
      }
    }
  }

  int count_ = 0, exit_frames_ = 0;
  bool active_ = false;
  std::array<TrackPath, kMaxTracks> routes_{};
  std::array<Ramp<2>, kMixGroupCount> gains_{};
  std::array<Scratch, kMixGroupCount> groups_{};
  std::array<bool, kMixGroupCount> touched_{};
};

}  // namespace twill
