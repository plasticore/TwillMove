// One fixed, authored stereo insert per internal track, group bus and master.
#pragma once

#include <cstdint>
#include <array>

namespace twill {

enum class InsertFxType : uint8_t { Empty = 0, EQ = 1, Compressor = 2, BusComp = 3 };
constexpr float kInsertEqMaxDb = 12.f;
constexpr float kInsertCompMinThresholdDb = -48.f;
constexpr float kInsertCompMaxThresholdDb = 0.f;
constexpr float kInsertCompMinRatio = 1.f;
constexpr float kInsertCompMaxRatio = 10.f;

inline constexpr std::array<float, 6> kBusAttackMs{{0.1f, 0.3f, 1.f, 3.f, 10.f, 30.f}};
constexpr uint8_t kDefaultBusAttack = 4;  // 10 ms

struct InsertFxSettings {
  InsertFxType type = InsertFxType::Empty;
  bool bypass = false;      // independent of type; all authored settings survive bypass
  float low_db = 0, mid_db = 0, high_db = 0;
  float threshold_db = -18, ratio = 4;
  uint8_t bus_comp = 0, bus_attack = kDefaultBusAttack;  // percent, index into kBusAttackMs

  // A flat EQ or 1:1 compressor may additionally be a passthrough in the DSP.
  constexpr bool active() const noexcept { return type != InsertFxType::Empty && !bypass && (type != InsertFxType::BusComp || bus_comp != 0); }
  constexpr bool operator==(const InsertFxSettings& o) const noexcept {
    return type == o.type && bypass == o.bypass && low_db == o.low_db && mid_db == o.mid_db &&
           high_db == o.high_db && threshold_db == o.threshold_db && ratio == o.ratio &&
           bus_comp == o.bus_comp && bus_attack == o.bus_attack;
  }
  constexpr bool operator!=(const InsertFxSettings& o) const noexcept { return !(*this == o); }
};

constexpr bool has_insert_fx_settings(const InsertFxSettings& s) noexcept {
  return s != InsertFxSettings{};
}

// A dormant Bus Comp setting still belongs to its bus and requires a capable file reader.
constexpr bool uses_bus_comp(const InsertFxSettings& s) noexcept {
  return s.type == InsertFxType::BusComp || s.bus_comp != 0 || s.bus_attack != kDefaultBusAttack;
}

constexpr bool insert_fx_valid(const InsertFxSettings& s) noexcept {
  // Ordered comparisons reject NaN and infinity, even for currently dormant controls.
  return s.type <= InsertFxType::BusComp && s.bus_comp <= 100 && s.bus_attack < kBusAttackMs.size() &&
         s.low_db >= -kInsertEqMaxDb && s.low_db <= kInsertEqMaxDb &&
         s.mid_db >= -kInsertEqMaxDb && s.mid_db <= kInsertEqMaxDb &&
         s.high_db >= -kInsertEqMaxDb && s.high_db <= kInsertEqMaxDb &&
         s.threshold_db >= kInsertCompMinThresholdDb && s.threshold_db <= kInsertCompMaxThresholdDb &&
         s.ratio >= kInsertCompMinRatio && s.ratio <= kInsertCompMaxRatio;
}

struct Track;
struct Project;
bool track_supports_insert_fx(const Track& t);  // only the internal dry-audio track path
bool valid_insert_fx(const Project& p);
bool has_insert_fx_settings(const Project& p);  // also includes bypassed and dormant parameters
bool has_active_insert_fx(const Project& p);

}  // namespace twill
