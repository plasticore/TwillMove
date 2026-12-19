// Audio-thread-owned, temporary performance controls. No project or transport state.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>

#include "engine/Snapshot.h"

namespace twill {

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
    const bool is_fx = filter >= PerformanceFilter::Stutter && filter <= PerformanceFilter::Wash;
    if (is_fx && !request.releasing) {
      if (filter != active_fx_ || fx_mix_.is({0.f})) {
        active_fx_ = filter;
        fx_init_ = true;
      }
      fx_mix_.set({1.f}, filter == PerformanceFilter::Wash ? kWashAttack : kFxAttack);
    } else {
      fx_mix_.set({0.f}, active_fx_ == PerformanceFilter::Wash ? kWashRelease : kFxRelease);
    }
    if (snapshot && (gated_ || request_.solo || request_.muted_groups)) bind(*snapshot);
  }

  void reset() {
    request_ = {};
    gated_ = false;
    tracks_ = {};
    groups_ = {};
    ids_ = {};
    filter_mix_ = {};
    high_.clear();
    low_.clear();
    ring_write_ = 0;
    std::fill_n(ring_.get(), kRingFrames * 2, 0.f);
    std::fill_n(wash_buf_.get(), kRingFrames * 2, 0.f);
    active_fx_ = PerformanceFilter::Off;
    fx_mix_ = {};
    fx_init_ = false;
    stutter_start_ = 0;
    stutter_len_ = 2048;
    stutter_pos_ = 0;
    tape_read_ = 0.f;
    tape_speed_ = 1.f;
    half_read_ = 0.f;
    half_len_ = 4096;
    half_phase_ = 0;
    wash_idx_ = 0;
    wash_lp_l_ = 0.f;
    wash_lp_r_ = 0.f;
  }

  void adopt(const Snapshot* old, const Snapshot& next) {
    if (!same_mix_project(old, next)) {
      // The old project's effects must never touch the new project's first sample.
      reset();
    } else if (gated_ || request_.solo || request_.muted_groups) {
      bind(next);
    }
  }

  bool active() const { return request_.enabled() || gated_ || !filter_mix_.is({0.f, 0.f}) || !fx_mix_.is({0.f}); }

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

  void process_filter(float* data, int n, double tempo = 120.0) {
    // Always maintain the rolling stereo capture buffer for zero-latency punch-in FX engagement.
    const int base_write = ring_write_;
    for (int i = 0; i < n; ++i) {
      const int idx = ((base_write + i) & kRingMask) * 2;
      ring_[idx] = data[2 * i];
      ring_[idx + 1] = data[2 * i + 1];
    }
    ring_write_ = (base_write + n) & kRingMask;

    if (!filter_mix_.is({0.f, 0.f})) {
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

    if (fx_mix_.is({0.f})) return;
    if (fx_init_) {
      fx_init_ = false;
      const double safe_tempo = std::max(20.0, tempo);
      const int sixteenth = std::clamp(int((60.0 / safe_tempo) * 0.25 * SampleRate), 1024, kRingFrames - 256);
      if (active_fx_ == PerformanceFilter::Stutter) {
        stutter_len_ = sixteenth;
        stutter_start_ = (base_write - stutter_len_) & kRingMask;
        stutter_pos_ = 0;
      } else if (active_fx_ == PerformanceFilter::TapeStop) {
        tape_speed_ = 1.0f;
        tape_read_ = float((base_write - 1) & kRingMask);
      } else if (active_fx_ == PerformanceFilter::HalfTime) {
        half_len_ = std::clamp(sixteenth * 2, 2048, kRingFrames / 2);
        half_read_ = float((base_write - 1) & kRingMask);
        half_phase_ = 0;
      } else if (active_fx_ == PerformanceFilter::Wash) {
        std::fill_n(wash_buf_.get(), kRingFrames * 2, 0.f);
        wash_idx_ = 0;
        wash_lp_l_ = 0.f;
        wash_lp_r_ = 0.f;
      }
    }

    auto read_ring_linear = [&](float pos, float& l, float& r) {
      const float fl = std::floor(pos);
      int i0 = int(fl) & kRingMask;
      int i1 = (i0 + 1) & kRingMask;
      const float frac = pos - fl;
      l = ring_[i0 * 2] + frac * (ring_[i1 * 2] - ring_[i0 * 2]);
      r = ring_[i0 * 2 + 1] + frac * (ring_[i1 * 2 + 1] - ring_[i0 * 2 + 1]);
    };
    auto fast_tanh = [](float x) {
      const float c = std::clamp(x, -3.f, 3.f);
      const float x2 = c * c;
      return c * (27.f + x2) / (27.f + 9.f * x2);
    };

    const float tape_decel = 1.0f / (0.35f * float(SampleRate));
    constexpr int kTap1 = int(0.135 * SampleRate);
    constexpr int kTap2 = int(0.211 * SampleRate);
    constexpr float kWashLp = 0.28f;  // ~2.5 kHz 1-pole damping at 48 kHz
    constexpr float kWashFb = 0.78f;
    constexpr float kPi = 3.14159265358979323846f;

    for (int i = 0; i < n; ++i) {
      const float mix = fx_mix_.value(0, i);
      const float dry_l = data[2 * i];
      const float dry_r = data[2 * i + 1];
      float wet_l = dry_l, wet_r = dry_r;

      if (active_fx_ == PerformanceFilter::Stutter) {
        const int idx = ((stutter_start_ + stutter_pos_) & kRingMask) * 2;
        wet_l = ring_[idx];
        wet_r = ring_[idx + 1];
        constexpr int kFade = 64;
        if (stutter_pos_ < kFade) {
          const int tail_idx = ((stutter_start_ + stutter_len_ - kFade + stutter_pos_) & kRingMask) * 2;
          const float g = float(stutter_pos_) / float(kFade);
          wet_l = ring_[tail_idx] * (1.f - g) + wet_l * g;
          wet_r = ring_[tail_idx + 1] * (1.f - g) + wet_r * g;
        }
        if (++stutter_pos_ >= stutter_len_) stutter_pos_ = 0;
      } else if (active_fx_ == PerformanceFilter::TapeStop) {
        tape_speed_ = std::max(0.0f, tape_speed_ - tape_decel);
        read_ring_linear(tape_read_, wet_l, wet_r);
        tape_read_ += tape_speed_;
        if (tape_read_ >= float(kRingFrames)) tape_read_ -= float(kRingFrames);
        const float fade = tape_speed_ < 0.05f ? (tape_speed_ / 0.05f) : 1.0f;
        wet_l *= fade;
        wet_r *= fade;
      } else if (active_fx_ == PerformanceFilter::HalfTime) {
        float l0 = 0.f, r0 = 0.f, l1 = 0.f, r1 = 0.f;
        const float p0 = half_read_;
        float p1 = half_read_ + float(half_len_ / 2);
        if (p1 >= float(kRingFrames)) p1 -= float(kRingFrames);
        read_ring_linear(p0, l0, r0);
        read_ring_linear(p1, l1, r1);
        const float w = 0.5f - 0.5f * std::cos(2.0f * kPi * float(half_phase_) / float(half_len_));
        wet_l = l0 * w + l1 * (1.0f - w);
        wet_r = r0 * w + r1 * (1.0f - w);
        half_read_ += 0.5f;
        if (half_read_ >= float(kRingFrames)) half_read_ -= float(kRingFrames);
        if (++half_phase_ >= half_len_) {
          half_phase_ = 0;
          half_read_ = float((base_write + i - 1) & kRingMask);
        }
      } else if (active_fx_ == PerformanceFilter::Wash) {
        const int r1 = (wash_idx_ - kTap1) & kRingMask;
        const int r2 = (wash_idx_ - kTap2) & kRingMask;
        const float dl = 0.6f * wash_buf_[r1 * 2] + 0.4f * wash_buf_[r2 * 2 + 1];
        const float dr = 0.6f * wash_buf_[r1 * 2 + 1] + 0.4f * wash_buf_[r2 * 2];
        wash_lp_l_ += kWashLp * (dl - wash_lp_l_);
        wash_lp_r_ += kWashLp * (dr - wash_lp_r_);
        const float in_l = dry_l + kWashFb * fast_tanh(wash_lp_r_);
        const float in_r = dry_r + kWashFb * fast_tanh(wash_lp_l_);
        wash_buf_[wash_idx_ * 2] = in_l;
        wash_buf_[wash_idx_ * 2 + 1] = in_r;
        wash_idx_ = (wash_idx_ + 1) & kRingMask;
        wet_l = wash_lp_l_;
        wet_r = wash_lp_r_;
      }

      data[2 * i] = dry_l + mix * (wet_l - dry_l);
      data[2 * i + 1] = dry_r + mix * (wet_r - dry_r);
    }

    fx_mix_.advance(n);
    if (fx_mix_.quiet(0)) {
      active_fx_ = PerformanceFilter::Off;
      fx_init_ = false;
    }
  }

 private:
  static constexpr int kAttack = SampleRate * 120 / 1000;
  static constexpr int kRelease = SampleRate * 60 / 1000;
  static constexpr int kMuteRamp = SampleRate * 5 / 1000;
  static constexpr int kFxAttack = SampleRate * 12 / 1000;
  static constexpr int kFxRelease = SampleRate * 25 / 1000;
  static constexpr int kWashAttack = SampleRate * 80 / 1000;
  static constexpr int kWashRelease = SampleRate * 180 / 1000;
  static constexpr int kRingFrames = 16384;
  static constexpr int kRingMask = kRingFrames - 1;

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
  std::unique_ptr<float[]> ring_{new float[kRingFrames * 2]{}};
  int ring_write_ = 0;
  std::unique_ptr<float[]> wash_buf_{new float[kRingFrames * 2]{}};
  int wash_idx_ = 0;
  float wash_lp_l_ = 0.f, wash_lp_r_ = 0.f;
  PerformanceFilter active_fx_ = PerformanceFilter::Off;
  Ramp<1> fx_mix_;
  bool fx_init_ = false;
  int stutter_start_ = 0;
  int stutter_len_ = 2048;
  int stutter_pos_ = 0;
  float tape_read_ = 0.f;
  float tape_speed_ = 1.f;
  float half_read_ = 0.f;
  int half_len_ = 4096;
  int half_phase_ = 0;
};

}  // namespace twill
