#include "app/Paper.h"

#include <algorithm>
#include <cctype>

namespace twill {

std::string caps(const std::string& s) {
  std::string out = s;
  for (char& ch : out) ch = char(std::toupper(static_cast<unsigned char>(ch)));
  return out;
}

void draw_brackets(Canvas& c, const Rect& r, Color col, float u) {
  // Material 3 Expressive rounded focus ring.
  const int off = std::max(1, int(2 * u));
  const int th = std::max(2, int(2 * u));
  const Rect ring{r.x - off, r.y - off, r.w + 2 * off, r.h + 2 * off};
  const float rad = std::min(12.0f * u, std::min(ring.w, ring.h) * 0.35f);
  c.stroke_rounded(ring, rad, th, col);
}

void draw_shadow(Canvas& c, int edge, int y, int h, int width, bool leftwards, int strength) {
  for (int k = 0; k < width; ++k) {
    const float f = 1.0f - float(k) / width;
    const int a = int(strength * f * f);
    if (a <= 0) continue;
    const int x = leftwards ? edge - 1 - k : edge + k;
    c.fill(Rect{x, y, 1, h}, Color::rgb(0).with_alpha(uint8_t(a)));
  }
}

void draw_marker(Canvas& c, int x, int tip_y, int half, Color col) {
  for (int i = 0; i <= half; ++i) c.fill(Rect{x - i, tip_y - i, 2 * i + 1, 1}, col);
}

int keycap_width(const Font& f, const char* key, float u) {
  return std::max(int(18 * u), int(f.measure(key) + 10 * u));
}

int draw_keycap(Canvas& c, const Font& f, int x, int y, int h, const char* key, Color box, Color text,
                bool outline, float u) {
  const int w = keycap_width(f, key, u);
  const float rad = std::min(float(h) * 0.36f, 6.0f * u);
  if (outline) c.stroke_rounded(Rect{x, y, w, h}, rad, std::max(1, int(u)), box);
  else c.fill_rounded(Rect{x, y, w, h}, rad, box);
  c.text(f, x + (w - f.measure(key)) / 2, f.baseline_in(y, h), key, text);
  return w;
}

void draw_m3_slider(Canvas& c, const Rect& r, float frac, Color fill, Color track, Color thumb,
                    float u, bool bipolar) {
  const float f = std::max(0.0f, std::min(1.0f, frac));
  const int tr_h = std::max(int(6 * u), std::min(r.h, int(7 * u)));
  const int tr_y = r.y + (r.h - tr_h) / 2;
  const Rect tr{r.x, tr_y, r.w, tr_h};
  c.fill_rounded(tr, tr_h * 0.5f, track);
  const int tx = r.x + int(std::round(f * r.w));
  if (bipolar) {
    const int cx = r.x + r.w / 2;
    const int x0 = std::min(cx, tx), w = std::max(0, std::abs(tx - cx));
    if (w > 1) c.fill_rounded(Rect{x0, tr_y, w, tr_h}, tr_h * 0.5f, fill);
  } else {
    const int w = tx - r.x;
    if (w > 1) c.fill_rounded(Rect{r.x, tr_y, w, tr_h}, tr_h * 0.5f, fill);
  }
  // M3 Expressive end stop dot.
  if (r.w > int(18 * u) && f < 0.94f) {
    c.fill_circle(float(r.right() - std::max(3, int(3.5f * u))), float(tr_y + tr_h * 0.5f),
                  std::max(1.2f, 1.4f * u), fill.with_alpha(170));
  }
  // Thick vertical pill handle thumb.
  const int th_w = std::max(3, int(3 * u));
  const int th_h = std::max(tr_h + int(4 * u), r.h);
  const int th_x = std::max(r.x, std::min(r.right() - th_w, tx - th_w / 2));
  const int th_y = r.y + (r.h - th_h) / 2;
  c.fill_rounded(Rect{th_x, th_y, th_w, th_h}, th_w * 0.5f, thumb);
}

void draw_m3_chip(Canvas& c, const Font& f, const Rect& r, const char* label, Color bg, Color fg,
                  float spacing) {
  c.fill_rounded(r, r.h * 0.5f, bg);
  const float w = f.measure(label, spacing);
  c.text(f, r.x + (r.w - w) * 0.5f, f.baseline_in(r.y, r.h), label, fg, spacing);
}

void draw_m3_meter(Canvas& c, const Rect& r, float level, Color base, Color warn, Color clip,
                   Color track, float u, bool vertical) {
  const float lv = std::max(0.0f, std::min(1.0f, level));
  constexpr int kSegs = 8;
  const int gap = std::max(1, int(1.5f * u));
  if (vertical) {
    const int seg_h = std::max(2, (r.h - (kSegs - 1) * gap) / kSegs);
    for (int i = 0; i < kSegs; ++i) {
      const float thresh = float(i + 1) / float(kSegs);
      const int y = r.bottom() - (i + 1) * seg_h - i * gap;
      const Color col = lv >= thresh ? (i >= 7 ? clip : i >= 5 ? warn : base) : track;
      c.fill_rounded(Rect{r.x, y, r.w, seg_h}, std::min(r.w, seg_h) * 0.45f, col);
    }
  } else {
    const int seg_w = std::max(2, (r.w - (kSegs - 1) * gap) / kSegs);
    for (int i = 0; i < kSegs; ++i) {
      const float thresh = float(i + 1) / float(kSegs);
      const int x = r.x + i * (seg_w + gap);
      const Color col = lv >= thresh ? (i >= 7 ? clip : i >= 5 ? warn : base) : track;
      c.fill_rounded(Rect{x, r.y, seg_w, r.h}, std::min(seg_w, r.h) * 0.45f, col);
    }
  }
}

std::string fit_text(const Font& f, const std::string& s, float width, float spacing) {
  if (f.measure(s.c_str(), spacing) <= width) return s;
  std::string t = s;
  while (!t.empty()) {
    t.pop_back();
    while (!t.empty() && (static_cast<unsigned char>(t.back()) & 0xC0) == 0x80) t.pop_back();  // whole characters
    while (!t.empty() && t.back() == ' ') t.pop_back();
    if (f.measure((t + "...").c_str(), spacing) <= width) return t + "...";
  }
  return f.measure("...", spacing) <= width ? "..." : "";
}

}  // namespace twill
