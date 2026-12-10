#include "app/Splash.h"

#include <algorithm>

#include "app/Theme.h"

namespace twill {

void draw_splash(Canvas& c) {
  // The fork uses the built-in UI lettering, not the upstream product's wordmark.
  const Theme dark = Theme::dark_theme();
  const Color texture = Color::rgb(0x202023);
  const int w = c.width(), h = c.height();
  const int cell = std::max(2, std::min(w, h) / 110);
  c.reset_clip();
  for (int y = 0; y < h; ++y)
    for (int x0 = 0; x0 < w; x0 += cell) {
      const bool rib = (((x0 / cell) - (y / cell)) % 4 + 4) % 4 < 2;
      c.fill(Rect{x0, y, std::min(cell, w - x0), 1}, rib ? texture : dark.background);
    }
  const Font& title = Font::get(FontFace::CondensedBold, float(std::min(w / 7, h / 4)));
  const float spacing = std::max(1.f, title.pixel_size() / 12.f);
  const int baseline = title.baseline_in(0, h);
  const float left = (w - title.measure("TWILL MOVE", spacing)) * .5f;
  c.text(title, left, baseline, "TWILL MOVE", dark.text, spacing);
  // Four sequencer steps underline the title, large enough at handheld resolutions.
  const int unit = std::max(2, title.cap_height() / 7);
  for (int i = 0; i < 4; ++i)
    c.fill(Rect{w / 2 - 7 * unit + 4 * i * unit, baseline + 2 * unit, 2 * unit, unit},
           i == 0 ? dark.track(1) : dark.text_secondary);
}

}  // namespace twill
