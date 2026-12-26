// Material 3 Expressive (Android 16) colour tokens — Studio Indigo palette.
// Dark mode is the default for low-glare handheld play; light() provides the matching light scheme.
#pragma once
#include "gfx/Color.h"

namespace twill {

struct Theme {
  // Core M3 Expressive tonal hierarchy (Studio Indigo).
  Color surface_low = Color::rgb(0xF1F1FA);
  Color surface_high = Color::rgb(0xE7E8F3);
  Color surface_highest = Color::rgb(0xDCDEEC);
  Color outline_var = Color::rgb(0xC6CADB);
  Color primary = Color::rgb(0x3D5AFE);
  Color on_primary = Color::rgb(0xFFFFFF);
  Color primary_container = Color::rgb(0xDCE3FF);
  Color on_primary_container = Color::rgb(0x0D1E73);
  Color secondary = Color::rgb(0x545D7E);
  Color secondary_container = Color::rgb(0xDCE2FF);
  Color on_secondary_container = Color::rgb(0x141C36);
  Color tertiary = Color::rgb(0x7A4C76);
  Color tertiary_container = Color::rgb(0xFFD8F7);
  Color on_tertiary_container = Color::rgb(0x2F0E2E);
  Color error = Color::rgb(0xBA1A1A);
  Color error_container = Color::rgb(0xFFDAD6);
  Color success = Color::rgb(0x1B8754);

  // Legacy-named surface aliases mapped to M3E tokens for full codebase compatibility.
  Color background = Color::rgb(0xFAF9FF);  // surface
  Color panel = Color::rgb(0xF1F1FA);       // surfaceContainerLow
  Color header = Color::rgb(0xE7E8F3);      // surfaceContainerHigh (floating nav bar)
  Color divider = Color::rgb(0xC6CADB);     // outlineVariant
  Color text = Color::rgb(0x191B24);        // onSurface
  Color text_secondary = Color::rgb(0x4B4F62);  // onSurfaceVariant

  Color row_white = Color::rgb(0xFAF9FF);
  Color row_black = Color::rgb(0xF1F1FA);
  Color key_white = Color::rgb(0xF7F7FC);
  Color key_white_shade = Color::rgb(0xE8EAF4);
  Color key_white_edge = Color::rgb(0xAEB3C8);
  Color key_black = Color::rgb(0x191B24);
  Color key_black_front = Color::rgb(0x2C3042);
  Color key_black_highlight = Color::rgb(0x454A63);
  Color key_black_edge = Color::rgb(0x0D0E14);
  Color key_shadow = Color::rgb(0x0D0E14).with_alpha(36);
  Color name_column = Color::rgb(0xF1F1FA);
  Color name_column_line = Color::rgb(0xC6CADB);
  Color grid_step = Color::rgb(0xE7E8F3);
  Color grid_beat = Color::rgb(0xD3D6E6);
  Color grid_bar = Color::rgb(0xA4AAC4);

  Color note = Color::rgb(0x3D5AFE);       // primary
  Color note_edge = Color::rgb(0x2641D9);
  Color cursor = Color::rgb(0x3D5AFE);     // primary focus accent
  Color warning = Color::rgb(0xC85A17);
  Color tape_live = Color::rgb(0xD9861A);
  Color playhead = Color::rgb(0x3D5AFE).with_alpha(26);
  Color playhead_line = Color::rgb(0x3D5AFE);

  Color chip = Color::rgb(0xE7E8F3);             // surfaceContainerHigh
  Color chip_active = Color::rgb(0x3D5AFE);      // primary pill
  Color chip_active_text = Color::rgb(0xFFFFFF); // onPrimary

  // Floating bottom keycap dock.
  Color hint_bar = Color::rgb(0xDCDEEC);
  Color hint_text = Color::rgb(0x191B24);
  Color keycap = Color::rgb(0x191B24);
  Color keycap_text = Color::rgb(0xFAF9FF);

  int shadow_strength = 48;
  Color selection_fill = Color::rgb(0x3D5AFE).with_alpha(36);
  Color clip_end_shade = Color::rgb(0x191B24).with_alpha(16);
  Color scale_root = Color::rgb(0xC6D2FF);
  Color scale_member = Color::rgb(0xF1F1FA);
  Color scale_outside = Color::rgb(0xE2E4EF);
  Color tint_base = Color::rgb(0xFAF9FF);

  bool dark = false;
  static Theme light() { return Theme(); }
  static Theme dark_theme() {
    // Kinetic Jacquard — Matte charcoal chassis, unbleached bone ink, signal accents.
    Theme t;
    t.dark = true;
    t.surface_low = Color::rgb(0x141613);
    t.surface_high = Color::rgb(0x1C1F1B);
    t.surface_highest = Color::rgb(0x252923);
    t.outline_var = Color::rgb(0x2E332C);
    t.primary = Color::rgb(0xC8FF2E);
    t.on_primary = Color::rgb(0x10110F);
    t.primary_container = Color::rgb(0x26330C);
    t.on_primary_container = Color::rgb(0xC8FF2E);
    t.secondary = Color::rgb(0x4DA6FF);
    t.secondary_container = Color::rgb(0x102840);
    t.on_secondary_container = Color::rgb(0xF2EFE6);
    t.tertiary = Color::rgb(0xFFAD1F);
    t.tertiary_container = Color::rgb(0x3D290A);
    t.on_tertiary_container = Color::rgb(0xFFAD1F);
    t.error = Color::rgb(0xFF3B1D);
    t.error_container = Color::rgb(0x42140D);
    t.success = Color::rgb(0xC8FF2E);

    t.background = Color::rgb(0x0D0E0C);
    t.panel = Color::rgb(0x141613);
    t.header = Color::rgb(0x0D0E0C);
    t.divider = Color::rgb(0x454C41);
    t.text = Color::rgb(0xF2EFE6);
    t.text_secondary = Color::rgb(0xC4C1B8);
    t.row_white = Color::rgb(0x141613);
    t.row_black = Color::rgb(0x171A16);
    t.key_white = Color::rgb(0xE8E5DC);
    t.key_white_shade = Color::rgb(0xC4C1B8);
    t.key_white_edge = Color::rgb(0x454C41);
    t.key_black = Color::rgb(0x0D0E0C);
    t.key_black_front = Color::rgb(0x1C1F1B);
    t.key_black_highlight = Color::rgb(0x2E332C);
    t.key_black_edge = Color::rgb(0x000000);
    t.key_shadow = Color::rgb(0x000000).with_alpha(110);
    t.name_column = Color::rgb(0x0D0E0C);
    t.name_column_line = Color::rgb(0x454C41);
    t.grid_step = Color::rgb(0x222620);
    t.grid_beat = Color::rgb(0x454C41);
    t.grid_bar = Color::rgb(0x6D7667);
    t.note = Color::rgb(0xFF542E);
    t.note_edge = Color::rgb(0xF2EFE6);
    t.cursor = Color::rgb(0xF2EFE6);
    t.warning = Color::rgb(0xFFAD1F);
    t.tape_live = Color::rgb(0xFFAD1F);
    t.playhead = Color::rgb(0xC8FF2E).with_alpha(28);
    t.playhead_line = Color::rgb(0xC8FF2E);
    t.chip = Color::rgb(0x1C1F1B);
    t.chip_active = Color::rgb(0xF2EFE6);
    t.chip_active_text = Color::rgb(0x10110F);
    t.hint_bar = Color::rgb(0x0D0E0C);
    t.hint_text = Color::rgb(0xC4C1B8);
    t.keycap = Color::rgb(0xF2EFE6);
    t.keycap_text = Color::rgb(0x10110F);
    t.shadow_strength = 132;
    t.selection_fill = Color::rgb(0xFFAD1F).with_alpha(52);
    t.clip_end_shade = Color::rgb(0x000000).with_alpha(86);
    t.scale_root = Color::rgb(0x26330C);
    t.scale_member = Color::rgb(0x181B16);
    t.scale_outside = Color::rgb(0x10120F);
    t.tint_base = Color::rgb(0x0D0E0C);
    return t;
  }

  // Kinetic Jacquard high-contrast 8-track palette.
  static constexpr uint32_t kTrackColours[8] = {0xFF542E, 0x4DA6FF, 0xC8FF2E, 0xFFAD1F,
                                                0xF2EFE6, 0xB68CFF, 0x3CE5C8, 0xFF6B9D};
  static constexpr uint32_t kTrackPale[8] = {0xFFD2C7, 0xCBE4FF, 0xE7FFA6, 0xFFE3AD,
                                             0xF2EFE6, 0xE4D5FF, 0xBDF7EC, 0xFFD0E0};
  static constexpr uint32_t kTrackDeep[8] = {0x3F1810, 0x11273D, 0x26330C, 0x3B2809,
                                             0x2B2C28, 0x291E3D, 0x10342E, 0x3A1826};
  static int wrap(int t) { return ((t % 8) + 8) % 8; }
  Color track(int t) const { return Color::rgb(kTrackColours[wrap(t)]); }
  Color track_fill(int t) const {
    return dark ? surface_low.mix(track(t), 62) : Color::rgb(kTrackPale[wrap(t)]);
  }
  Color track_ink(int t) const {
    return Color::rgb(dark ? kTrackPale[wrap(t)] : kTrackDeep[wrap(t)]);
  }
};

}  // namespace twill
