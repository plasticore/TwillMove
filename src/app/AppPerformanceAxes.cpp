// Performance stick handling belongs to the UI thread. The engine receives a single scoped
// live-value packet; only a completed gesture changes Project data or allocates a snapshot.
#include "app/App.h"
#include "app/FactoryCollections.h"

#include <algorithm>
#include <cmath>

namespace twill {
namespace {
constexpr std::array<const char*, 4> kAxisLabels{{"LX", "LY", "RX", "RY"}};
static_assert(kStickLX == 0 && kStickLY == 1 && kStickRX == 2 && kStickRY == 3 &&
              int(kNumStickAxes) == kPerformanceAxisCount, "Keep physical and saved axis order aligned");
constexpr float kRelease = .12f, kEngage = .17f;
constexpr double kSmoothingUs = 28000.0;

bool usable(const Track& track, PerformanceTarget t) {
  if (!performance_supported(track.instrument, t)) return false;
  if (track.instrument != InstrumentType::MidiOut) return true;
  // Channel-mode messages 120-127 (including All Notes Off) are not musical controllers.
  if (t == PerformanceTarget::Macro1) return (track.midi_cc[0] & 127) < 120;
  if (t == PerformanceTarget::Macro2) return (track.midi_cc[1] & 127) < 120;
  return true;
}

int destination(PerformanceTarget t) {
  // Engine mailbox is in semantic order, NOT project-file enum order or physical-stick order.
  switch (t) {
    case PerformanceTarget::PitchBend: return 0;
    case PerformanceTarget::ModWheel: return 1;
    case PerformanceTarget::Macro1: return 2;
    case PerformanceTarget::Macro2: return 3;
    case PerformanceTarget::Macro3: return 4;
    case PerformanceTarget::Macro4: return 5;
    default: return -1;
  }
}
}

std::string App::performance_axes_status() const {
  const auto& a = performance_.axes;
  if (!a.present) return "NO STICKS  /  R2 + L/R: MACRO 1  /  R2 + U/D: MACRO 2";
  if (a.shared_channel) return "STICKS OFF: MIDI OUT TRACKS SHARE THIS CHANNEL";
  if (a.inaudible) return "STICKS OFF: TRACK IS MUTED OR EXCLUDED BY SOLO";
  std::string line = "STICKS:";
  for (int axis = 0; axis < kPerformanceAxisCount; ++axis) {
    line += "  ";
    line += (a.present & (1 << axis)) ? kAxisLabels[size_t(axis)] : "--";
    if (a.touched & (1 << axis)) line += '*';
  }
  line += "   /   CONTROL: X FOR MAP";
  return line;
}

void App::open_performance_axis_menu() {
  std::vector<InspectorField> rows;
  auto preset_toggle = [this](int, bool) {
    const auto& m = project_.performance_axes;
    const bool is_4m = m.target(0) == PerformanceTarget::Macro1 &&
                       m.target(1) == PerformanceTarget::Macro2 &&
                       m.target(2) == PerformanceTarget::Macro3 &&
                       m.target(3) == PerformanceTarget::Macro4;
    const std::array<PerformanceTarget, kPerformanceAxisCount> next = is_4m
        ? std::array<PerformanceTarget, kPerformanceAxisCount>{
              PerformanceTarget::Macro1, PerformanceTarget::ModWheel,
              PerformanceTarget::Macro2, PerformanceTarget::PitchBend}
        : std::array<PerformanceTarget, kPerformanceAxisCount>{
              PerformanceTarget::Macro1, PerformanceTarget::Macro2,
              PerformanceTarget::Macro3, PerformanceTarget::Macro4};
    for (int axis = 0; axis < kPerformanceAxisCount; ++axis)
      history_.set_performance_axis(axis, next[size_t(axis)]);
  };
  rows.push_back({"Stick preset", [this] {
    const auto& m = project_.performance_axes;
    if (m.target(0) == PerformanceTarget::Macro1 &&
        m.target(1) == PerformanceTarget::Macro2 &&
        m.target(2) == PerformanceTarget::Macro3 &&
        m.target(3) == PerformanceTarget::Macro4)
      return std::string("4 Macros");
    if (m.target(0) == PerformanceTarget::Macro1 &&
        m.target(1) == PerformanceTarget::ModWheel &&
        m.target(2) == PerformanceTarget::Macro2 &&
        m.target(3) == PerformanceTarget::PitchBend)
      return std::string("Expr + 2M");
    return std::string("Custom");
  }, preset_toggle, [preset_toggle] { preset_toggle(1, false); }});
  for (int axis = 0; axis < kPerformanceAxisCount; ++axis) {
    auto adjust = [this, axis](int step, bool) {
      const int old = int(project_.performance_axes.target(axis));
      const int next = (old + (step < 0 ? -1 : 1) + kPerformanceTargetCount) % kPerformanceTargetCount;
      history_.set_performance_axis(axis, PerformanceTarget(next));  // a duplicate swaps axes
    };
    rows.push_back({kAxisLabels[size_t(axis)], [this, axis] {
      const auto target = project_.performance_axes.target(axis);
      const int track = performance_track();
      std::string name = track >= 0 && target != PerformanceTarget::Off
          ? param_name(project_.tracks[size_t(track)], performance_param(target)) : performance_target_name(target);
      if (!(performance_.axes.present & (1 << axis))) name += " [absent]";
      else if (target != PerformanceTarget::Off && (performance_.axes.shared_channel || performance_.axes.inaudible ||
               (track >= 0 && !usable(project_.tracks[size_t(track)], target)))) name += " [n/a]";
      return name;
    }, adjust, [adjust] { adjust(1, false); }});
  }
  open_inspector("Stick map", std::move(rows), "Touch / return to release");
}

bool App::finish_performance_automation(bool commit, const Engine::SessionCaptureStamp& end) {
  auto& a = performance_.axes;
  if (a.take.empty()) return true;
  bool saved = false;
  const auto start = a.recording;
  // No resampling against a new slot: use its predecessor's last confirmed tick, already in
  // the take. On a normal stop/disarm an exact final stamp can extend the held value to release.
  if (commit && same_performance_run(start, end))
    for (int i = 0; i < kPerformanceAxisCount; ++i)
      if (a.take.active(i)) a.take.sample(i, end.elapsed, a.filtered[size_t(i)]);
  // Read the freshest clip, including notes/other lanes edited during this gesture. Stable old
  // Clip ID (not the current cell, cursor or queued target) is the only write destination.
  const Clip* source = commit && start.run && session_grid_.epoch == start.epoch &&
      performance_.focus.track == start.track && performance_track() >= 0 ? project_.find_clip(start.clip) : nullptr;
  if (source && source->loopLengthTicks() == start.length) {
    Clip updated = *source;
    switch (a.take.apply(updated)) {
      case PerformanceAutomation::Result::Ok: saved = history_.change_clip(updated); break;
      case PerformanceAutomation::Result::LaneLimit: message("Clip lane limit: take not saved", 3); break;
      case PerformanceAutomation::Result::PointLimit: message("Lane point limit: take not saved", 3); break;
    }
  }
  a.take = {};
  a.recording = {};
  return saved;
}

void App::release_performance_axes(bool commit, const Engine::SessionCaptureStamp& end) {
  auto& a = performance_.axes;
  finish_performance_automation(commit, end);
  if (a.sent != decltype(a.sent){}) engine_->set_performance_axes({}, {});
  a.sent = {}; a.filtered = {};
  a.key_axes = 0;
  a.centered = a.touched = 0;  // a reconnected/held stick must come home before its next gesture
  a.observed = {};
  a.last_us = 0;
}

void App::update_performance_axes(const InputState& state, uint64_t now, int track,
                                  const Engine::SessionCaptureStamp& stamp, bool can_play) {
  auto& a = performance_.axes;
  uint8_t present = state.stick_source ? uint8_t(state.stick_axis_mask & 15) : 0;
  for (int i = 0; i < kPerformanceAxisCount; ++i)
    if (!std::isfinite(state.stick_axes[size_t(i)])) present &= uint8_t(~(1 << i));
  if (a.source != state.stick_source || a.present != present) {
    release_performance_axes(true, stamp);
    a.source = state.stick_source;
    a.present = present;
    invalidate_all();  // including the map's per-axis presence labels
  }
  const Track& t = project_.tracks[size_t(track)];
  const bool midi = t.instrument == InstrumentType::MidiOut;
  const int count = std::min(int(project_.tracks.size()), p_.max_tracks());
  int channel_users = 0;
  bool any_solo = false;
  for (int i = 0; i < count; ++i) {
    const Track& other = project_.tracks[size_t(i)];
    any_solo |= other.solo;
    if (midi && other.instrument == InstrumentType::MidiOut && (other.midi_channel & 15) == (t.midi_channel & 15))
      ++channel_users;
  }
  const bool shared = midi && channel_users > 1, inaudible = t.mute || (any_solo && !t.solo);
  const std::array<int, 4> route{{int(t.instrument), midi ? t.midi_channel & 15 : -1,
                                 midi ? t.midi_cc[0] & 127 : -1, midi ? t.midi_cc[1] & 127 : -1}};
  if (a.route != route || a.shared_channel != shared || a.inaudible != inaudible || a.mapping != project_.performance_axes) {
    release_performance_axes(true, a.observed);  // do not retarget a held gesture on an external edit
    a.mapping = project_.performance_axes;
    a.route = route;
    a.shared_channel = shared;
    a.inaudible = inaudible;
    invalidate_all();
  }
  // No fake controller or remapping: borrow the assigned Macro lanes only while the
  // two-button gesture owns them. Feed a final zero to close/restore each gesture.
  const uint32_t buttons = input_.raw();
  const bool key_layer = !midi && (buttons & kR2) && !(buttons & (kL | kR | kMenu | kSelect));
  const int horizontal = key_layer ? int(bool(buttons & kRight)) - int(bool(buttons & kLeft)) : 0;
  const int vertical = key_layer ? int(bool(buttons & kUp)) - int(bool(buttons & kDown)) : 0;
  if ((!present && !horizontal && !vertical && !a.key_axes) || !can_play || shared || inaudible) {
    if (a.centered || a.touched || a.recording.run) release_performance_axes(true, stamp);
    return;
  }
  if ((a.observed.run || stamp.run) && !same_performance_run(a.observed, stamp)) {
    release_performance_axes(true, stamp);  // never carry a held touch into the next actual Clip
    invalidate(content_);
  }
  a.observed = stamp;
  const uint64_t dt = a.last_us && now >= a.last_us ? std::min<uint64_t>(100000, now - a.last_us) : 16667;
  a.last_us = now;
  const float alpha = float(-std::expm1(-double(dt) / kSmoothingUs));
  const uint8_t prior_touched = a.touched;
  std::array<float, kPerformanceDestinationCount> packet{};
  const auto* clip = performance_.armed && stamp.run && stamp.epoch == performance_.focus.epoch &&
      stamp.track == performance_.focus.track && stamp.elapsed >= 0 && stamp.local >= 0 &&
      stamp.local < stamp.length ? project_.find_clip(stamp.clip) : nullptr;
  const auto slot = clip ? session_grid_.slot({stamp.epoch, stamp.scene, stamp.track}) : std::nullopt;
  if (!slot || slot->stop || !clip || slot->clip != stamp.clip || clip->loopLengthTicks() != stamp.length) clip = nullptr;
  const int preset = play_voice_index(t);
  const auto* voice = preset < 0 ? nullptr : &factory_voice(preset / kFactoryRoleCount, preset % kFactoryRoleCount);
  bool limit_hit = false;
  for (int axis = 0; axis < kPerformanceAxisCount; ++axis) {
    const uint8_t bit = uint8_t(1 << axis);
    const auto target = project_.performance_axes.target(axis);
    const int direction = target == PerformanceTarget::Macro1 ? horizontal :
                          target == PerformanceTarget::Macro2 ? vertical : 0;
    const bool from_keys = direction || (a.key_axes & bit);
    if (!(present & bit) && !from_keys) continue;
    const int dest = destination(target);
    if (dest < 0 || !usable(t, target)) continue;
    const auto param = performance_param(target);
    float input = performance_value(state.stick_axes[size_t(axis)]);
    if (axis == kStickLY || axis == kStickRY) input = -input;  // up raises the musical value
    if (from_keys) {
      input = float(direction);
      if (direction) { a.key_axes |= bit; a.centered |= bit; }
      else a.key_axes &= uint8_t(~bit);
    }
    const float magnitude = std::abs(input);
    const bool held = (a.touched & bit) != 0;
    if (magnitude <= kRelease) {
      a.centered |= bit;
      a.touched &= uint8_t(~bit);
      if (a.take.active(axis)) {
        if (clip && same_performance_run(a.recording, stamp)) {
          // Spring centre releases to the lane already underneath this gesture, not necessarily zero.
          const Lane* previous = clip->lane(param);
          if (!a.take.sample(axis, stamp.elapsed, previous ? previous->value_at(stamp.local) : 0.f))
            limit_hit = true;
        }
        a.take.end(axis);
      }
      a.filtered[size_t(axis)] = 0;
      continue;
    }
    if (!(a.centered & bit) || (!held && magnitude < kEngage)) continue;
    a.touched |= bit;
    float goal = std::copysign((magnitude - kRelease) / (1.f - kRelease), input);
    const bool matrix_macro = dest >= 2 && (t.matrix.mask() & (1u << (MMacro1 + dest - 2))) != 0;
    const bool legacy_macro = dest == 2 || dest == 3;
    if (voice && legacy_macro && !matrix_macro) {
      // The existing Engine consumes bipolar fractions of remaining headroom. Keep
      // the recorded lane identical to the live gesture, even after project reload.
      const float base = project_.track_param(track, performance_macro_param(t.instrument, target));
      const float headroom = goal < 0 ? base : 1.f - base;
      const float travel = dest == 2 ? voice->range1 : voice->range2;
      goal *= std::abs(goal) * std::min(1.f, travel / std::max(.001f, headroom));
    }
    float& value = a.filtered[size_t(axis)];
    value += alpha * (goal - value);
    if (std::abs(value - goal) < 1.f / 8192) value = goal;
    packet[size_t(dest)] = value;
    if (!clip || limit_hit) continue;
    if (!held) {
      // If a stick was already held when armed/launched, its old gesture is live-only. A fresh
      // touch after the run exists starts recording, against that run's actual identity and phase.
      if (!a.take.has_room_for(*clip, param)) { message("All clip lanes used: this axis is live only", 3); continue; }
      if (!a.take.begin(axis, param, stamp.elapsed, value)) limit_hit = true;
      else if (!a.recording.run) a.recording = stamp;
    } else if (a.take.active(axis) && same_performance_run(a.recording, stamp) &&
               !a.take.sample(axis, stamp.elapsed, value)) limit_hit = true;
  }
  if (packet != a.sent) {
    engine_->set_performance_axes({performance_.focus.epoch, 0, performance_.focus.track}, packet);
    a.sent = packet;
    last_midi_in_us_ = now;
  }
  if (prior_touched != a.touched) invalidate(content_);
  if (limit_hit) {
    if (finish_performance_automation(true, {})) message("Take buffer full: saved to last point; release sticks", 4);
  } else if (!a.take.touching()) {
    finish_performance_automation(true, {});  // all overlapping touches form ONE Undo, not one per frame
  }
}

bool App::commit_performance_macros() {
  if (!performance_open()) return false;
  const int track = performance_track();
  if (track < 0 || track >= int(project_.tracks.size())) return false;
  Track next = project_.tracks[size_t(track)];
  if (next.instrument != InstrumentType::Macro && next.instrument != InstrumentType::Sampler) {
    message("Macros apply to synth or sampler tracks", 2);
    return false;
  }
  const unsigned mask = next.matrix.mask();
  bool changed = false;
  for (int j = 0; j < kMatrixMacros; ++j) {
    if (!(mask & (1u << (MMacro1 + j)))) continue;
    const float delta = performance_.axes.sent[size_t(2 + j)];
    if (std::abs(delta) <= 1e-4f) continue;
    next.matrix.macro[size_t(j)] = std::clamp(next.matrix.macro[size_t(j)] + delta, -1.f, 1.f);
    changed = true;
  }
  if (!changed) {
    message("Move a Macro stick before locking", 2);
    return false;
  }
  history_.change_track(track, next);
  const int col = session_grid_.column_for_track(performance_.focus.track);
  release_performance_axes(false, engine_->session_capture(col));
  message("Locked live macros", 2);
  invalidate(content_);
  return true;
}

}  // namespace twill
