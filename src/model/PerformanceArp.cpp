#include "model/PerformanceArp.h"

#include <algorithm>
#include <cstdlib>
#include <type_traits>

namespace twill {

static_assert(std::is_trivially_copyable<PerfArpSettings>::value &&
              std::is_trivially_copyable<PerfArpPool>::value &&
              std::is_trivially_copyable<PerfArpReceipt>::value,
              "audio-bound messages must remain values without lifetime or allocation costs");

const char* perf_arp_name(PerfArpMode mode) noexcept {
  switch (mode) {
    case PerfArpMode::Off: return "Off";
    case PerfArpMode::Up: return "Up";
    case PerfArpMode::Down: return "Down";
    case PerfArpMode::UpDown: return "Up-Down";
    case PerfArpMode::Random: return "Random";
    case PerfArpMode::Pattern: return "Pattern";
    default: return "?";
  }
}

const char* perf_arp_name(PerfArpRate rate) noexcept {
  switch (rate) {
    case PerfArpRate::Eighth: return "1/8";
    case PerfArpRate::Sixteenth: return "1/16";
    case PerfArpRate::ThirtySecond: return "1/32";
    default: return "?";
  }
}

const char* perf_arp_name(PerfArpPattern pattern) noexcept {
  switch (pattern) {
    case PerfArpPattern::Pulse: return "Pulse";
    case PerfArpPattern::Skip: return "Skip";
    default: return "?";
  }
}

const char* perf_arp_name(PerfArpChord chord) noexcept {
  switch (chord) {
    case PerfArpChord::Off: return "Off";
    case PerfArpChord::Major: return "Major";
    case PerfArpChord::Minor: return "Minor";
    case PerfArpChord::LeadMajor: return "Lead maj";
    case PerfArpChord::LeadMinor: return "Lead min";
    case PerfArpChord::Maj7Lead: return "Lead M7";
    case PerfArpChord::Min7Lead: return "Lead m7";
    default: return "?";
  }
}

Tick perf_arp_step_ticks(PerfArpRate rate) noexcept {
  static_assert(kTicksPerQuarter % 8 == 0, "straight thirty-second steps need whole ticks");
  switch (rate) {
    case PerfArpRate::Eighth: return kTicksPerQuarter / 2;
    case PerfArpRate::Sixteenth: return kTicksPerQuarter / 4;
    case PerfArpRate::ThirtySecond: return kTicksPerQuarter / 8;
    default: return 0;
  }
}

Tick perf_arp_gate_ticks(const PerfArpSettings& s) noexcept {
  if (!perf_arp_valid(s)) return 0;
  const Tick step = perf_arp_step_ticks(s.rate);
  // Rounded once in the same integer domain as the note to be committed. Clamp before
  // returning to keep even the shortest admitted grid audible if the PPQ ever changes.
  return Tick(std::clamp<int64_t>((int64_t(step) * s.gate_percent + 50) / 100, 1, step));
}

void PerfArpHeld::clear() noexcept {
  owners_.fill({});
  pitches_.fill({});
  size_ = 0;  // entries at or beyond size_ are never consulted
}

bool PerfArpHeld::set(unsigned owner, int pitch, int velocity) noexcept {
  if (owner >= kOwners) return false;
  if (velocity == 0) return release(owner);
  if (pitch < 0 || pitch > 127 || velocity < 1 || velocity > 127) return false;
  const auto old = owners_[owner];
  if (old.velocity && old.pitch == pitch && old.velocity == velocity) return true;
  if (old.velocity) release(owner);

  auto& state = pitches_[unsigned(pitch)];
  if (!state.owners) {
    // A new pitch means at most 127 other pitches are present. Insert in place; lookups
    // by ordinal are then constant-time on every audible and every silent grid occurrence.
    const auto end = ascending_.begin() + size_;
    const auto pos = std::lower_bound(ascending_.begin(), end, uint8_t(pitch));
    std::move_backward(pos, end, end + 1);
    *pos = uint8_t(pitch);
    ++size_;
  }
  owners_[owner] = {uint8_t(pitch), uint8_t(velocity)};
  ++state.owners;
  state.peak = std::max(state.peak, uint8_t(velocity));
  return true;
}

bool PerfArpHeld::release(unsigned owner) noexcept {
  if (owner >= kOwners || !owners_[owner].velocity) return false;
  const auto old = owners_[owner];
  owners_[owner] = {};
  auto& state = pitches_[old.pitch];
  if (--state.owners == 0) {
    const auto end = ascending_.begin() + size_;
    const auto pos = std::lower_bound(ascending_.begin(), end, old.pitch);
    std::move(pos + 1, end, pos);  // membership follows the same owner mapping
    --size_;
    state.peak = 0;
  } else if (old.velocity == state.peak) {
    // Only a release of a maximum can require a rescan, bounded by physical input slots.
    state.peak = 0;
    for (const auto& n : owners_)
      if (n.pitch == old.pitch) state.peak = std::max(state.peak, n.velocity);
  }
  return true;
}

PerfArpNote PerfArpHeld::at(int ordinal) const noexcept {
  if (ordinal < 0 || ordinal >= size_) return {};
  const uint8_t pitch = ascending_[unsigned(ordinal)];
  return {pitch, pitches_[pitch].peak};
}

PerfArpPool PerfArpHeld::chord_pool(PerfArpChord chord, int reference_pitch) const noexcept {
  PerfArpPool pool;
  if (chord >= PerfArpChord::kCount || !size_) return pool;
  if (chord == PerfArpChord::Off) {
    for (int i = 0; i < size_; ++i) pool.notes_[unsigned(i)] = at(i);
    pool.size_ = size_;
    return pool;
  }
  if (perf_arp_chord_voice_lead(chord)) {
    std::array<int, 4> intervals{{0, 4, 7, -1}};
    int interval_count = 3;
    switch (chord) {
      case PerfArpChord::LeadMajor: intervals = {{0, 4, 7, -1}}; interval_count = 3; break;
      case PerfArpChord::LeadMinor: intervals = {{0, 3, 7, -1}}; interval_count = 3; break;
      case PerfArpChord::Maj7Lead: intervals = {{0, 4, 7, 11}}; interval_count = 4; break;
      case PerfArpChord::Min7Lead: intervals = {{0, 3, 7, 10}}; interval_count = 4; break;
      default: break;
    }
    std::array<uint8_t, 128> peaks{};
    for (int i = 0; i < size_; ++i) {
      const auto n = at(i);
      for (int j = 0; j < interval_count; ++j) {
        int p = int(n.pitch) + intervals[unsigned(j)];
        if (reference_pitch >= 0) {
          while (p - 12 >= 0 && std::abs((p - 12) - reference_pitch) < std::abs(p - reference_pitch))
            p -= 12;
          while (p + 12 <= 127 && std::abs((p + 12) - reference_pitch) < std::abs(p - reference_pitch))
            p += 12;
        }
        if (p < 0 || p > 127) continue;
        peaks[unsigned(p)] = std::max(peaks[unsigned(p)], n.velocity);
      }
    }
    for (int p = 0; p < 128 && pool.size_ < 128; ++p) {
      if (peaks[unsigned(p)]) pool.notes_[unsigned(pool.size_++)] = {uint8_t(p), peaks[unsigned(p)]};
    }
    return pool;
  }
  // One pass in ascending MIDI order. For output p, inspect only its possible roots:
  // p, p - third, p - fifth. Negative roots are disallowed; generated notes above 127
  // are never visited (not clamped). Root ownership/velocity remains in the P5A tracker.
  const int third = chord == PerfArpChord::Major ? 4 : 3;
  const int low = ascending_[0];
  const int high = std::min(127, int(ascending_[unsigned(size_ - 1)]) + 7);
  for (int p = low; p <= high; ++p) {
    uint8_t velocity = pitches_[unsigned(p)].peak;
    if (p >= third) velocity = std::max(velocity, pitches_[unsigned(p - third)].peak);
    if (p >= 7) velocity = std::max(velocity, pitches_[unsigned(p - 7)].peak);
    if (velocity) pool.notes_[unsigned(pool.size_++)] = {uint8_t(p), velocity};
  }
  return pool;
}

void PerfArpCursor::reset(uint32_t seed) noexcept {
  seed_ = seed ? seed : kDefaultSeed;  // xorshift's all-zero state never advances
  active_ref_ = -1;
  next_centroid_ = -1;
  last_held_count_ = 0;
  last_first_pitch_ = -1;
  last_held_hash_ = 0;
  rewind();
}

void PerfArpCursor::rewind() noexcept {
  occurrence_ = 0;
  random_ = seed_;
}

PerfArpNote PerfArpCursor::next(const PerfArpSettings& s, const PerfArpHeld& held) noexcept {
  // Keep the P5A Off path O(1) per grid step. A selected interval set is a pure
  // projection; rebuilding it never modifies the acquired owner table or cursor phase.
  if (s.chord == PerfArpChord::Off) return next_pitches(s, held);
  if (perf_arp_chord_voice_lead(s.chord)) {
    const int count = held.size();
    if (!count) {
      active_ref_ = -1;
      last_held_count_ = 0;
      last_first_pitch_ = -1;
      last_held_hash_ = 0;
      rewind();
      return {};
    }
    uint32_t hash = 2166136261u;
    for (int i = 0; i < count; ++i) {
      hash ^= uint32_t(held.at(i).pitch);
      hash *= 16777619u;
    }
    const int8_t first = int8_t(held.at(0).pitch);
    if (count != last_held_count_ || first != last_first_pitch_ || hash != last_held_hash_) {
      last_held_count_ = count;
      last_first_pitch_ = first;
      last_held_hash_ = hash;
      active_ref_ = next_centroid_;
    }
    const PerfArpPool pool = held.chord_pool(s.chord, active_ref_);
    const int pool_size = pool.size();
    if (pool_size > 0) {
      int sum = 0;
      for (int i = 0; i < pool_size; ++i) sum += int(pool.at(i).pitch);
      next_centroid_ = (sum + pool_size / 2) / pool_size;
    }
    return next(s, pool);
  }
  return next(s, held.chord_pool(s.chord));
}

PerfArpNote PerfArpCursor::next(const PerfArpSettings& s, const PerfArpPool& pool) noexcept {
  return next_pitches(s, pool);
}

template<typename Pitches>
PerfArpNote PerfArpCursor::next_pitches(const PerfArpSettings& s, const Pitches& held) noexcept {
  const unsigned n = unsigned(held.size());
  if (!n) {
    rewind();
    return {};
  }
  if (!perf_arp_valid(s) || s.mode == PerfArpMode::Off) return {};
  const uint64_t step = occurrence_++;  // rests advance, and changing the chord does not seek
  switch (s.mode) {
    case PerfArpMode::Up: return held.at(int(step % n));
    case PerfArpMode::Down: return held.at(int(n - 1 - step % n));
    case PerfArpMode::UpDown: {
      if (n == 1) return held.at(0);
      const unsigned period = 2 * (n - 1);
      const unsigned pos = unsigned(step % period);
      return held.at(int(pos < n ? pos : period - pos));
    }
    case PerfArpMode::Random: {
      // Marsaglia xorshift32, one draw per enabled random occurrence, no unbounded
      // rejection loop. Multiply-high maps the draw to [0,n), independent of stdlib RNG.
      random_ ^= random_ << 13;
      random_ ^= random_ >> 17;
      random_ ^= random_ << 5;
      return held.at(int((uint64_t(random_) * n) >> 32));
    }
    case PerfArpMode::Pattern: {
      // Indices refer to the sorted chord; -1 and missing degrees are rests, never wraps.
      static constexpr std::array<int8_t, 4> pulse{{0, 1, 2, -1}};
      static constexpr std::array<int8_t, 8> skip{{0, 2, 1, -1, 0, 3, 2, -1}};
      return held.at(s.pattern == PerfArpPattern::Pulse ? pulse[step % pulse.size()]
                                                       : skip[step % skip.size()]);
    }
    default: return {};
  }
}

}  // namespace twill
