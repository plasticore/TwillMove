#include "app/InstrumentView.h"
#include "app/Paper.h"
#include <cmath>
#include <cstdio>
#include <algorithm>

namespace twill {
namespace {
using std::string;
const char* tabs[] = {"MATRIX", "AMP", "ENV 1", "ENV 2", "LFO 1", "LFO 2", "LFO 3", "MACRO"};
const char* sources[] = {"Add route", "Amp",       "Env 1",  "Env 2", "LFO 1", "LFO 2",   "LFO 3",
                         "Velocity",  "Key track", "Random", "Wheel", "Bend",  "Macro 1", "Macro 2"};
const char* waves[] = {"Sine", "Triangle", "Saw up", "Saw down", "Square", "Pulse", "Random", "Smooth rnd"};
const char* modes[] = {"ADSR", "AD", "Loop"};
const char* envLabels[] = {"Attack", "Decay", "Sustain", "Release", "Curve", "Mode", "Trigger", ""};
const char* lfoLabels[] = {"Shape", "Rate", "Phase", "Delay", "Fade in", "Trigger", "Polarity", "Smooth"};
const char* macroLabels[] = {"Macro 1", "Name 1", "Macro 2", "Name 2", "", "", "", ""};
string number(float x, const char* fmt = "%.2f") {
  char b[40];
  std::snprintf(b, sizeof(b), fmt, double(x));
  return b;
}
string seconds(float x) { return x < 1 ? number(x * 1000, "%.0f ms") : number(x) + " s"; }
string pct(float x) { return number(x * 100, "%+.0f%%"); }
string destination(int id) {
  switch (id) {
    case MXMix:
      return "Main / Aux";
    case MXSpray:
      return "Spray";
    case MXScatter:
      return "Pitch random";
    case MXSpread:
      return "Stereo spread";
    case MXRate:
      return "LFO 1 rate";
    case MXDepth:
      return "LFO 1 depth";
    case kParamSampleEnd:
      return "Sample end";
    case kParamLevel:
      return "Volume";
    case kParamPan:
      return "Pan";
    case kParamPitch:
      return "Pitch";
    default: {
      auto info = param_info(ParamId(id));
      return info ? info->name : "?";
    }
  }
}
std::vector<int> targets(const Track& t, int src) {
  std::vector<int> v = {10, 24, 100, 101, 41, 42, 43, 49};
  if (t.instrument == InstrumentType::Macro)
    v.insert(v.end(), {2, 3, 4, 5, 6, MXMix});
  else if (t.sampler.mode == SamplerMode::Grain)
    v.insert(v.end(), {31, 32, 33, MXSpray, MXScatter, MXSpread});
  else if (t.sampler.mode == SamplerMode::Single)
    v.insert(v.end(), {20, 21, 22, 23});
  if (src == MMacro1 || src == MMacro2) v.insert(v.end(), {MXRate, MXDepth});
  return v;
}
int matrix_rows(int page) { return page == 7 ? 4 : page < 4 ? 7 : 8; }
MatrixEnv envelope(const Track& t, int page) {
  if (page > 1) return t.matrix.env[page - 2];
  auto& z = t.tone;
  return {env_seconds(z.attack), env_seconds(z.decay), z.sustain, env_seconds(z.release), t.matrix.amp_curve, 0,
          t.matrix.amp_restart};
}
}  // namespace
bool InstrumentView::matrix_open() const {
  return matrix_track_ >= 0 && matrix_track_ == app_.track() &&
         matrix_track_ < int(app_.project().tracks.size()) &&
         has_sound_preset(app_.project().tracks[matrix_track_]);
}
void InstrumentView::open_matrix() {
  if (!has_sound_preset(app_.project().tracks[app_.track()])) return;
  matrix_back_pending_ = false;
  matrix_track_ = app_.track();
  app_.engine().matrix_focus(matrix_track_);
  matrix_page_ = matrix_col_ = matrix_field_ = matrix_row_ = matrix_char_ = 0;
  app_.invalidate_all();
}
void InstrumentView::matrix_key(uint32_t key, bool fine) {
  int& p = matrix_page_;
  int& f = matrix_field_;
  int& col = matrix_col_;
  const int i = matrix_track_;
  auto t = app_.project().tracks[i];
  auto& m = t.matrix;
  auto& r = m.routes[matrix_row_];
  int dir = key == kRight ? 1 : key == kLeft ? -1 : 0;
  auto adjust = [&](float& x, float lo, float hi, float step = .05f) {
    x = std::clamp(x + dir * step * (fine ? .1f : 1.f), lo, hi);
  };
  auto time = [&](float& x) { x = std::clamp(x * std::pow(2.f, dir * (fine ? .025f : .25f)), .001f, 10.f); };
  app_.invalidate(app_.content_rect());
  if (key == kB) {
    if (p || col)
      p = f = col = matrix_char_ = 0;
    else {
      matrix_track_ = -1;
      app_.engine().matrix_focus(-1);
      app_.invalidate_all();
    }
    return;
  }
  if (key == kY) {
    app_.audition(i, audition_note());
    return;
  }
  if (key == kL) {
    p = (p + (fine ? 7 : 1)) % 8;
    f = col = matrix_char_ = 0;
    app_.invalidate_all();
    return;
  }
  if (key == kUp || key == kDown) {
    auto& row = p ? f : matrix_row_;
    int count = matrix_rows(p);
    row = (row + count + (key == kUp ? -1 : 1)) % count;
    matrix_char_ = col = 0;
    return;
  }
  if (!p) {
    if (key == kA) {
      col = (col + 1) % 3;
      return;
    }
    if (key == kX) {
      if (!r.source) return;
      r.bypass = !r.bypass;
    } else if (col == 1 || !r.source) {
      r.source = (r.source + MCount + dir) % MCount;
      auto opts = targets(t, r.source);
      if (std::find(opts.begin(), opts.end(), r.dest) == opts.end()) r.dest = kParamCutoff;
      if (!r.source) r = MatrixRoute{};
      col = 1;
    } else if (col == 2) {
      auto opts = targets(t, r.source);
      int pos = int(std::find(opts.begin(), opts.end(), r.dest) - opts.begin());
      r.dest = opts[(pos + dir + int(opts.size())) % int(opts.size())];
    } else
      adjust(r.depth, -1, 1, r.dest == 10 ? .01f : .05f);
  } else if (p <= 3) {
    auto e = envelope(t, p);
    if (key == kX)
      e = MatrixEnv{};
    else if (key == kA)
      return;
    else
      switch (f) {
        case 0:
          time(e.attack);
          break;
        case 1:
          time(e.decay);
          break;
        case 2:
          adjust(e.sustain, 0, 1);
          break;
        case 3:
          time(e.release);
          break;
        case 4:
          adjust(e.curve, -1, 1, .1f);
          break;
        case 5:
          if (p == 1) {
            if (t.instrument == InstrumentType::Macro) t.tone.amp_mode ^= 1;
          } else
            e.mode = (e.mode + dir + 3) % 3;
          break;
        case 6:
          e.retrigger = !e.retrigger;
          break;
      }
    if (p == 1) {
      auto& z = t.tone;
      if (f != 5 || key == kX) z.amp_mode = 1;
      z.attack = env_value(e.attack);
      z.decay = env_value(e.decay);
      z.release = env_value(e.release);
      z.sustain = e.sustain;
      m.amp_curve = e.curve;
      m.amp_restart = e.retrigger;
    } else
      m.env[p - 2] = e;
  } else if (p <= 6) {
    auto& l = m.lfo[p - 4];
    if (key == kX)
      l = MatrixLfo{};
    else if (key == kA) {
      if (f == 1)
        l.sync = l.sync ? 0 : 6;
      else if (f == 7)
        col = 1 - col;
      else
        return;
    } else
      switch (f) {
        case 0:
          l.shape = (l.shape + dir + 8) % 8;
          break;
        case 1:
          if (l.sync)
            l.sync = 1 + (l.sync - 1 + dir + 15) % 15;
          else
            l.hz = std::clamp(l.hz * std::pow(2.f, dir * (fine ? .01f : .125f)), .05f, 20.f);
          break;
        case 2:
          adjust(l.phase, 0, 1);
          break;
        case 3:
          adjust(l.delay, 0, 10, .1f);
          break;
        case 4:
          adjust(l.fade, 0, 10, .1f);
          break;
        case 5:
          l.retrigger = !l.retrigger;
          break;
        case 6:
          l.unipolar = !l.unipolar;
          break;
        case 7:
          if (col)
            adjust(l.width, .01f, .99f);
          else
            adjust(l.smooth, 0, 1);
          break;
      }
  } else {
    int j = f / 2;
    if (f % 2 == 0) {
      if (key == kX)
        m.macro[j] = 0;
      else
        adjust(m.macro[j], -1, 1);
    } else {
      auto& name = m.names[j];
      const string chars = " ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-";
      if (key == kA) {
        matrix_char_ = (matrix_char_ + 1) % 14;
        return;
      }
      if (key == kX) {
        if (name.size() > 1) name.pop_back();
        matrix_char_ = int(name.size()) - 1;
      } else {
        if (int(name.size()) <= matrix_char_) name.resize(matrix_char_ + 1, ' ');
        int at = int(chars.find(name[matrix_char_]));
        int n = int(chars.size());
        name[matrix_char_] = chars[(at + dir * (fine ? 5 : 1) + n) % n];
      }
    }
  }
  if (!(t == app_.project().tracks[i])) app_.history().change_track(i, t);
}
void InstrumentView::draw_matrix(Canvas& c) {
  auto area = app_.content_rect();
  auto& th = app_.theme();
  auto& t = app_.project().tracks[matrix_track_];
  auto& m = t.matrix;
  int p = matrix_page_, f = matrix_field_, col = matrix_col_;
  int h = area.h / 13;
  auto X = [&](int x) { return area.x + x * area.w / 100; };
  auto Y = [&](int y) { return area.y + y * area.h / 13; };
  auto& font = Font::get(FontFace::CondensedSemiBold, h * .61f);
  auto& small = Font::get(FontFace::CondensedBold, h * .49f);
  auto label = [&](int x, int row, const string& s, Color ink, bool compact = false) {
    auto& ft = compact ? small : font;
    c.text(ft, X(x), ft.baseline_in(Y(row), h), s.c_str(), ink);
  };
  auto strip = [&](int row, Color bg) { c.fill({area.x, Y(row), area.w, Y(row + 1) - Y(row)}, bg); };
  auto accent = [&](int s) {
    return s <= MEnv2     ? th.tape_live
           : s <= MLfo3   ? th.note
           : s <= MRandom ? Color::rgb(0x409879)
                          : Color::rgb(0x986AC6);
  };
  auto live = [&](int s) { return app_.engine().matrix_meter(matrix_track_, s); };
  c.fill(area, th.panel);
  strip(0, th.header);
  for (int i = 0; i < 8; i++) {
    int x = area.x + area.w * i / 8;
    if (i == p) c.fill({x, Y(0), area.w / 8, h}, th.chip_active);
    c.text(small, x + (area.w / 8 - small.measure(tabs[i])) / 2, small.baseline_in(Y(0), h), tabs[i],
           i == p ? th.chip_active_text : th.text_secondary);
  }
  int src = m.routes[matrix_row_].source;
  if (!p) {
    label(2, 1, "#", th.text_secondary, true);
    label(9, 1, "SOURCE", th.text_secondary, true);
    label(32, 1, "DESTINATION", th.text_secondary, true);
    label(64, 1, "AMOUNT", th.text_secondary, true);
    label(87, 1, "LIVE", th.text_secondary, true);
    for (int j = 0; j < 8; j++) {
      auto& a = m.routes[j];
      bool sel = j == matrix_row_;
      int row = j + 2;
      auto ink = sel ? th.chip_active_text : a.bypass ? th.text_secondary : th.text;
      if (sel)
        strip(row, th.chip_active);
      else if (src && src == a.source)
        strip(row, th.chip);
      if (a.source)
        c.fill({X(7), Y(row) + h / 5, std::max(2, h / 10), h * 3 / 5}, a.bypass ? th.divider : accent(a.source));
      label(2, row, "0" + std::to_string(j + 1), ink, true);
      label(9, row, sources[a.source], ink);
      if (a.source) {
        label(32, row, destination(a.dest), ink);
        label(64, row,
              a.bypass       ? "BYPASS"
              : a.dest == 10 ? number(a.depth * 24, "%+.2f st")
              : a.dest == 24 ? number(a.depth * 100, "%+.1f ct")
                             : pct(a.depth),
              ink);
        int offset = int(std::clamp(live(a.source) * a.depth * 3, -1.f, 1.f) * (X(98) - X(91)));
        c.hline(X(84), X(98), Y(row) + h / 2, th.divider);
        c.vline(X(91), Y(row) + h / 4, Y(row) + 3 * h / 4, ink);
        if (!a.bypass)
          c.fill({X(91) + std::min(0, offset), Y(row) + h / 3, std::abs(offset), h / 3}, accent(a.source));
      }
      if (sel) {
        int x = col == 1 ? 9 : col == 2 ? 32 : 64;
        c.fill({X(x), Y(row + 1) - 3, X(x + 15) - X(x), 3}, th.tape_live);
      }
    }
  } else {
    src = p <= 6 ? p : MMacro1 + f / 2;
    label(3, 1, tabs[p], th.text, true);
    label(36, 1,
          p == 7   ? "A  next letter    X  erase"
          : p >= 4 ? "A  rate: sync / Hz    smooth / width"
                   : "R + arrows    fine adjustment",
          th.text_secondary, true);
    for (int j = 0; j < matrix_rows(p); j++) {
      string key, value;
      if (p <= 3) {
        auto e = envelope(t, p);
        key = envLabels[j];
        string values[] = {
            seconds(e.attack),
            seconds(e.decay),
            pct(e.sustain),
            seconds(e.release),
            pct(e.curve),
            p == 1 && t.instrument == InstrumentType::Macro && !t.tone.amp_mode ? "LPG" : modes[e.mode],
            e.retrigger ? "Restart" : "Legato"};
        value = values[j];
        if (e.mode && j == 2) value = "--";
        if (e.mode == 1 && j == 3) value = "--";
      } else if (p <= 6) {
        auto& l = m.lfo[p - 4];
        key = lfoLabels[j];
        string values[] = {waves[l.shape],
                           l.sync ? string(matrix_sync[l.sync]) : number(l.hz, "%.3f Hz"),
                           number(l.phase * 360, "%.0f deg"),
                           seconds(l.delay),
                           seconds(l.fade),
                           l.retrigger ? "Each note"
                           : l.sync    ? "Follow song"
                                       : "Free run",
                           l.unipolar ? "Unipolar" : "Bipolar",
                           pct(l.smooth)};
        value = values[j];
        if (j == 7 && col) {
          key = "Width";
          value = pct(l.width);
        }
      } else {
        key = macroLabels[j];
        value = j % 2 ? m.names[j / 2] : pct(m.macro[j / 2]);
        if (j == f && j % 2) {
          value.resize(14, ' ');
          value.insert(matrix_char_ + 1, "]");
          value.insert(matrix_char_, "[");
        }
      }
      if (j == f) c.fill({area.x, Y(j + 2), area.w * 55 / 100, h}, th.chip_active);
      auto ink = j == f ? th.chip_active_text : th.text;
      label(3, j + 2, key, ink);
      label(24, j + 2, value, ink);
    }
    int y = 2;
    for (auto& r : m.routes)
      if (r.source == src) {
        label(58, y, destination(r.dest), r.bypass ? th.text_secondary : th.text, true);
        label(85, y++, r.bypass ? "Off" : pct(r.depth), th.text, true);
      }
    if (y == 2) label(58, 2, "No routes", th.text_secondary);
  }
  strip(10, th.header);
  strip(11, th.header);
  strip(12, th.header);
  label(2, 10, src >= MMacro1 ? m.names[src - MMacro1] : sources[src], th.text);
  label(2, 11,
        !p       ? (col == 1   ? "Edit source"
                    : col == 2 ? "Edit target"
                               : "Depth  +/-")
        : p == 7 ? "Bipolar"
                 : "Live level",
        th.text_secondary, true);
  label(2, 12, !p ? "A  cycle field" : "B  matrix", th.text_secondary, true);
  int x0 = X(25), w = X(98) - x0, mid = Y(10) + h * 3 / 2;
  c.hline(x0, x0 + w, mid, th.divider);
  if (src >= MAmp && src <= MLfo3) {
    float prev = 0;
    int marker = 0;
    float lastDistance = 100;
    int envelopeX = 0;
    const float current = live(src);
    for (int x = 0; x < w; x++) {
      float u = float(x) / w, v = 0;
      if (src <= MEnv2) {
        auto e = envelope(t, src);
        float sus = e.mode ? 0 : e.sustain;
        float a = std::sqrt(e.attack), d = std::sqrt(e.decay), s = e.mode ? 0 : .45f,
              r = e.mode ? 0 : std::sqrt(e.release);
        float z = u * (a + d + s + r);
        v = matrix_curve(z < a           ? z / a
                         : z < a + d     ? 1 - (1 - sus) * (z - a) / d
                         : z < a + d + s ? sus
                                         : sus * (1 - (z - a - d - s) / std::max(.001f, r)),
                         e.curve);
      } else {
        auto& l = m.lfo[src - MLfo1];
        float phase = u * 2 + l.phase;
        v = matrix_wave(l, phase - std::floor(phase), phase < 1 ? -.6f : .7f, phase < 1 ? .7f : -.5f);
        if (l.unipolar) v = .5f + .5f * v;
      }
      float y = mid + (src <= MEnv2 ? 1 - 2 * v : -v) * h;
      if (src <= MEnv2 && std::abs(v - current) < lastDistance) {
        lastDistance = std::abs(v - current);
        envelopeX = x;
      }
      if (x) c.line(x0 + x - 1, prev, x0 + x, y, accent(src));

      prev = y;
    }
    int dot = 0;
    if (src > MEnv2) {
      float ph = live(MCount + src - MLfo1);
      dot = int(ph * w / 2);
      marker = mid - int(std::clamp(live(src), -1.f, 1.f) * h);
    } else {
      dot = envelopeX;
      float level = std::clamp(current, 0.f, 1.f);
      marker = mid + int((1 - 2 * level) * h);
    }
    c.fill({x0 + dot - 4, marker - 4, 8, 8}, th.cursor);
  } else if (src)
    label(26, 11, "Source level   " + pct(live(src)), th.text);
  else
    label(26, 11, "Left / Right   choose a source", th.text_secondary);
}
}  // namespace twill
