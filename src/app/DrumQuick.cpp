// Quick operations on the SEQ grid. No alternate note ordering or playback model.
#include "app/PianoRollView.h"

#include <algorithm>

namespace twill {
namespace {
constexpr uint32_t kDirs = kLeft | kRight | kUp | kDown;

// Local UI preference keyed by the ordered sample assignment, not a guessed drum name or track
// index. A different kit can have its own pins and moving a track does not change them.
std::string pins_key(const Track& t) {
  uint64_t hash = 14695981039346656037ull;
  for (const KitSlot& slot : t.sampler.kit) {
    for (unsigned char c : slot.sample) hash = (hash ^ c) * 1099511628211ull;
    hash *= 1099511628211ull;  // NUL separates valid file paths
  }
  return "steps.pins." + std::to_string(hash);
}

std::string pins(const App& app, const std::string& key) {
  std::string value = app.setting(key);
  if (value.size() == kKitSlots && value.find_first_not_of("01") == std::string::npos) return value;
  value.assign(kKitSlots, '0');
  value[0] = value[2] = value[6] = '1';  // slots 1, 3, 7: kick, snare, closed hat in the factory kit
  return value;
}
}  // namespace

void PianoRollView::step_pin_field(std::vector<InspectorField>& fields) {
  const Track& t = app_.project().tracks[size_t(app_.track())];
  if (!is_kit(t)) return;
  const std::string key = pins_key(t);
  // The existing Pitch inspector row can move the cursor without closing this panel.
  auto current_slot = [this] { return cursor_pitch_ - kKitFirstNote; };
  auto set_pin = [this, key, current_slot](int action) {
    const int slot = current_slot();
    if (slot < 0 || slot >= kKitSlots) return;
    auto mask = pins(app_, key);
    mask[slot] = (action == 0 ? mask[slot] != '1' : action > 0) ? '1' : '0';
    app_.set_setting(key, mask);
  };
  fields.push_back({"Pin this pad", [this, key, current_slot] {
    const int slot = current_slot();
    if (slot < 0 || slot >= kKitSlots) return std::string("-");
    return std::string(pins(app_, key)[slot] == '1' ? "On" : "Off") + "  /  Pad " + std::to_string(slot + 1);
  }, [set_pin](int dir, bool) { set_pin(dir); }, [set_pin] { set_pin(0); }});
}

void PianoRollView::drum_bar(const Layout& l, const Clip& clip, int dir) {
  const int64_t bar = app_.project().bar_ticks(), grid = snap(), len = clip.length;
  if (bar <= 0 || len <= 0) return;
  const int64_t current = cursor_ / bar;
  const int64_t target = std::clamp<int64_t>(current + dir, 0, (len - 1) / bar);
  if (target == current) return;
  const int64_t lo = target * bar, hi = std::min(lo + bar, len);
  const int64_t first = (lo + grid - 1) / grid, last = (hi - 1) / grid;
  // Preserve the beat within the destination bar. Odd meters and triplets do not always align
  // with the global grid. Skip a bar with no addressable cell; never change the loop or its notes.
  const int64_t index = first <= last
      ? std::clamp((lo + cursor_ % bar + grid / 2) / grid, first, last)
      : std::clamp<int64_t>(dir > 0 ? first : last, 0, (len - 1) / grid);
  if (cursor_ == index * grid) return;
  cursor_ = Tick(index * grid);
  scroll_ = Tick(std::min<int64_t>(cursor_, first * grid));
  step_focus_ = 0;
  keep_cursor_visible(l);
}

int PianoRollView::drum_velocity(const Clip& clip, const Note& n) const {
  return drum_.action == DrumAction::Velocity && clip.id == drum_.clip && n.id == drum_.note
      ? drum_.to : int(n.velocity);
}

void PianoRollView::cancel_drum_quick() {
  if (drum_.action != DrumAction::Idle) app_.invalidate(app_.content_rect());
  drum_ = {};
  drum_drain_ = 0;
}

bool PianoRollView::drum_motion_active() const {
  return drum_.action != DrumAction::Idle && drum_.action != DrumAction::Tap;
}

bool PianoRollView::drum_quick_input(const Layout& l, const Clip& clip, int dx, int dy) {
  const auto& in = app_.input();
  const Track& tr = app_.project().tracks[size_t(app_.track())];
  if (!is_kit(tr)) {
    cancel_drum_quick();
    return false;
  }
  const uint32_t held = in.held_mask();
  drum_drain_ &= held;
  const auto target = app_.mix_input_target(app_.track());
  if (drum_.action != DrumAction::Idle && (clip.id != drum_.clip ||
      target.project_generation != drum_.target.project_generation || target.track_id != drum_.target.track_id ||
      target.source_reset != drum_.target.source_reset))
    cancel_drum_quick();
  if (held & ~(kY | kDirs | kR)) {
    const bool chord = (drum_.action != DrumAction::Idle || in.held(kY)) && (held & (kA | kB | kX));
    cancel_drum_quick();
    return chord;  // Y plus another face button must never add/delete a trigger
  }
  if (in.pressed(kY)) drum_ = {DrumAction::Tap, clip.id, target};
  if (drum_.action == DrumAction::Idle) return drum_drain_ != 0;
  if (!in.held(kY)) {
    if (in.released(kY)) {
      if (drum_.action == DrumAction::Tap) cycle_step_hit(1);
      if (drum_.action == DrumAction::Velocity && drum_.note && drum_.to != drum_.from) {
        const Note* n = step_note(clip);
        if (n && n->id == drum_.note && n->velocity == drum_.from) {
          Note changed = *n;
          changed.velocity = uint8_t(drum_.to);
          change_editor_note(clip.id, changed);  // one undo; stage an audible edit at the next loop
        }
      }
    }
    drum_ = {};
    app_.invalidate(app_.content_rect());
    return true;
  }
  drum_drain_ |= held & kDirs;
  if (in.held(kR)) {
    if (drum_.action == DrumAction::Tap && !(held & kDirs)) {
      const auto mask = pins(app_, pins_key(tr));
      const int from = std::clamp(cursor_pitch_ - kKitFirstNote, 0, kKitSlots - 1);
      if (mask.find('1') == std::string::npos) app_.message("No pins: X > Pin this pad");
      else for (int by = 1; by <= kKitSlots; ++by) {
        const int pad = (from + by) % kKitSlots;
        if (mask[pad] != '1') continue;
        if (cursor_pitch_ != kKitFirstNote + pad) step_focus_ = 0;
        cursor_pitch_ = kKitFirstNote + pad;
        keep_cursor_visible(l);
        break;
      }
      app_.invalidate(app_.content_rect());
    }
    drum_.action = DrumAction::Pin;  // either press/release order; Y never cycles a flam as well
    return true;
  }
  if (in.pressed(kY)) {  // a direction may already be down when Y joins the chord
    if (!dx) dx = in.held(kRight) - in.held(kLeft);
    if (!dy) dy = in.held(kUp) - in.held(kDown);
  }
  if (drum_.action == DrumAction::Tap && (held & kDirs)) {
    if (dx && dy) drum_.action = DrumAction::Cancel;  // don't commit an ambiguous diagonal
    else if (dx) drum_.action = DrumAction::Bar;
    else if (dy) {
      drum_.action = DrumAction::Velocity;
      if (const Note* n = step_note(clip)) {
        drum_.note = n->id;
        drum_.from = drum_.to = n->velocity;
      } else app_.message("Empty step: no velocity to change");
    } else drum_.action = DrumAction::Cancel;
  }
  if (dx && drum_.action == DrumAction::Bar) drum_bar(l, clip, dx);
  if (dy && drum_.action == DrumAction::Velocity && drum_.note)
    drum_.to = std::clamp(drum_.to + dy * 8, 1, 127);
  if (dx || dy || in.pressed(kY)) app_.invalidate(app_.content_rect());
  return true;
}
}  // namespace twill
