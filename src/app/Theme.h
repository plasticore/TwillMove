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
    Theme t;
    t.dark = true;
    t.surface_low = Color::rgb(0x1A1B22);
    t.surface_high = Color::rgb(0x252731);
    t.surface_highest = Color::rgb(0x303340);
    t.outline_var = Color::rgb(0x3A3E4F);
    t.primary = Color::rgb(0x9AB0FF);
    t.on_primary = Color::rgb(0x0F246B);
    t.primary_container = Color::rgb(0x23397A);
    t.on_primary_container = Color::rgb(0xDCE3FF);
    t.secondary = Color::rgb(0xBDC4E2);
    t.secondary_container = Color::rgb(0x39425B);
    t.on_secondary_container = Color::rgb(0xDCE2FF);
    t.tertiary = Color::rgb(0xE5B4DE);
    t.tertiary_container = Color::rgb(0x5C3658);
    t.on_tertiary_container = Color::rgb(0xFFD8F7);
    t.error = Color::rgb(0xFF7B72);
    t.error_container = Color::rgb(0x5E201E);
    t.success = Color::rgb(0x56D39A);

    t.background = Color::rgb(0x121318);
    t.panel = Color::rgb(0x1A1B22);
    t.header = Color::rgb(0x252731);
    t.divider = Color::rgb(0x3A3E4F);
    t.text = Color::rgb(0xE5E5EE);
    t.text_secondary = Color::rgb(0xAAAEBF);
    t.row_white = Color::rgb(0x121318);
    t.row_black = Color::rgb(0x171820);
    t.key_white = Color::rgb(0xD2D4E0);
    t.key_white_shade = Color::rgb(0xBEC2D2);
    t.key_white_edge = Color::rgb(0x5C6075);
    t.key_black = Color::rgb(0x0E0F14);
    t.key_black_front = Color::rgb(0x222430);
    t.key_black_highlight = Color::rgb(0x3B3F52);
    t.key_black_edge = Color::rgb(0x000000);
    t.key_shadow = Color::rgb(0x000000).with_alpha(96);
    t.name_column = Color::rgb(0x1A1B22);
    t.name_column_line = Color::rgb(0x3A3E4F);
    t.grid_step = Color::rgb(0x21232D);
    t.grid_beat = Color::rgb(0x2E3140);
    t.grid_bar = Color::rgb(0x4C5169);
    t.note = Color::rgb(0x9AB0FF);
    t.note_edge = Color::rgb(0x7490F0);
    t.cursor = Color::rgb(0x9AB0FF);
    t.warning = Color::rgb(0xFFB366);
    t.tape_live = Color::rgb(0xF0A63C);
    t.playhead = Color::rgb(0x9AB0FF).with_alpha(28);
    t.playhead_line = Color::rgb(0x9AB0FF);
    t.chip = Color::rgb(0x252731);
    t.chip_active = Color::rgb(0x9AB0FF);
    t.chip_active_text = Color::rgb(0x0F246B);
    t.hint_bar = Color::rgb(0x252731);
    t.hint_text = Color::rgb(0xE5E5EE);
    t.keycap = Color::rgb(0xE5E5EE);
    t.keycap_text = Color::rgb(0x121318);
    t.shadow_strength = 120;
    t.selection_fill = Color::rgb(0x9AB0FF).with_alpha(56);
    t.clip_end_shade = Color::rgb(0x000000).with_alpha(78);
    t.scale_root = Color::rgb(0x263A6E);
    t.scale_member = Color::rgb(0x1C1E28);
    t.scale_outside = Color::rgb(0x101116);
    t.tint_base = Color::rgb(0x121318);
    return t;
  }

  // Expressive track hues aligned with the 8-track Twill Move palette.
  static constexpr uint32_t kTrackColours[8] = {0x7B9EFF, 0xFF9B6B, 0x6ED6A5, 0xC299FF,
                                                0xFF7B72, 0x5CC9BE, 0xF294BC, 0xF2CA52};
  static constexpr uint32_t kTrackPale[8] = {0xC7D4FF, 0xFFD5BE, 0xC2F0DA, 0xE2D1FF,
                                             0xFFCBC7, 0xBBECE7, 0xFAD3E3, 0xFAEBBA};
  static constexpr uint32_t kTrackDeep[8] = {0x2342A8, 0x9C4416, 0x176443, 0x5A319F,
                                             0x9E2620, 0x14655E, 0x942F5C, 0x7A5908};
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
