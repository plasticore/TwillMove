// The cheat sheet's screenshots (Docs/cheatsheet/, tools/make-cheatsheet.sh): the demo song on each
// screen, drawn without a display and written as PNG files.
//
//     twill_screens <folder>     writes arrange.png, roll.png, kit.png, synth.png and mix.png there
#include <zlib.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "app/App.h"
#include "model/ProjectFile.h"
#include "gfx/Canvas.h"
#include "platform/null/NullPlatform.h"

namespace {

using namespace twill;

constexpr int kW = 1024, kH = 768;

void put32(std::vector<uint8_t>& b, uint32_t v) {
  for (int s = 24; s >= 0; s -= 8) b.push_back(uint8_t(v >> s));
}

void chunk(std::vector<uint8_t>& png, const char* type, const std::vector<uint8_t>& data) {
  put32(png, uint32_t(data.size()));
  const size_t start = png.size();
  png.insert(png.end(), type, type + 4);
  png.insert(png.end(), data.begin(), data.end());
  put32(png, uint32_t(crc32(0, png.data() + start, uInt(png.size() - start))));
}

bool write_png(const std::string& path, const uint32_t* argb, int w, int h) {
  std::vector<uint8_t> raw;
  raw.reserve(size_t(h) * (1 + 3 * size_t(w)));
  for (int y = 0; y < h; ++y) {
    raw.push_back(0);  // no filter
    for (int x = 0; x < w; ++x) {
      const uint32_t p = argb[size_t(y) * size_t(w) + size_t(x)];
      raw.push_back(uint8_t(p >> 16));
      raw.push_back(uint8_t(p >> 8));
      raw.push_back(uint8_t(p));
    }
  }
  uLongf size = compressBound(uLong(raw.size()));
  std::vector<uint8_t> z(size);
  if (compress2(z.data(), &size, raw.data(), uLong(raw.size()), 9) != Z_OK) return false;
  z.resize(size);
  std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
  std::vector<uint8_t> ihdr;
  put32(ihdr, uint32_t(w));
  put32(ihdr, uint32_t(h));
  ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0});  // 8-bit RGB
  chunk(png, "IHDR", ihdr);
  chunk(png, "IDAT", z);
  chunk(png, "IEND", {});
  FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) return false;
  const bool ok = std::fwrite(png.data(), 1, png.size(), f) == png.size();
  return std::fclose(f) == 0 && ok;
}

struct Driver {
  NullPlatform platform{kW, kH, 2.0f};
  App app;
  const bool session;
  Canvas canvas;
  explicit Driver(bool preview = false) : app(platform, preview), session(preview) {
    canvas.resize(kW, kH);
    app.start();
    step(0);
  }
  void step(uint32_t held) {
    platform.set_held(held);
    platform.advance_ms(16);
    InputState in;
    platform.poll_input(in);
    app.frame(in, canvas);
    if (session) {
      float scratch[512]{};
      platform.audio_cb(platform.audio_user, scratch, 256);
    }
    canvas.take_dirty();
  }
  void tap(uint32_t button, uint32_t hold = 0) {
    step(hold);
    step(hold | button);
    step(hold);
  }
  bool shot(const std::string& path) {
    for (int i = 0; i < 4; ++i) step(0);
    const bool ok = write_png(path, canvas.pixels(), kW, kH);
    std::printf("%s %s\n", ok ? "wrote" : "could not write", path.c_str());
    return ok;
  }
};

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: twill_screens <folder>\n");
    return 2;
  }
  const std::string out = argv[1];
  if (argc == 3 && std::string(argv[2]) == "--session") {
    Driver session(true);
    session.tap(kL2);
    session.tap(kStart);
    session.tap(kDown);
    session.tap(kStart);
    const bool ok = session.shot(out + "/session.png") && session.app.engine().playing();
    session.app.stop();
    return ok ? 0 : 1;
  }
  if (argc == 3 && std::string(argv[2]) == "--v1") {
    Driver d(true);
    // 1. Session View: navigate from Arrangement with R2 (NOT L2!), launch Scene 1
    d.tap(kR2);
    for (int i = 0; i < 4; ++i) d.step(0);
    d.tap(kStart);
    for (int i = 0; i < 25; ++i) d.step(0);
    bool ok = d.shot(out + "/screenshot-session.png");

    // 2. Play View: while in View::Session, move to a melodic synth track (Track 1) and press L1 + Y
    d.tap(kRight);
    for (int i = 0; i < 4; ++i) d.step(0);
    d.tap(kY, kL);
    for (int i = 0; i < 6; ++i) d.step(0);
    ok = d.shot(out + "/screenshot-play.png") && ok;
    d.tap(kY, kL);  // close Play View back to Session

    // 3. PERF MACRO overlay from Session View (R2 + Y)
    for (int i = 0; i < 4; ++i) d.step(0);
    d.tap(kY, kR2);
    for (int i = 0; i < 4; ++i) d.step(0);
    ok = d.shot(out + "/screenshot-perf-macro.png") && ok;
    d.tap(kY, kR2);  // close PERF MACRO

    // 4. Sound View (View::Instrument) on OSC tab with Hyper saw (sound 30) on Track 1
    d.tap(kR2);
    d.tap(kR2);
    d.app.set_track(1);
    d.app.set_sound(1, 30);
    for (int i = 0; i < 6; ++i) d.step(0);
    ok = d.shot(out + "/screenshot-synth.png") && ok;

    d.app.stop();
    return ok ? 0 : 1;
  }
  if (argc >= 3 && std::string(argv[2]) == "--startup") {
    Driver d(true);
    // Seed 2 realistic saved projects so Home / Projects / Detail panes look rich.
    const auto saved = twill::save_project(d.app.project());
    d.platform.write_file("projects/Midnight Groove.twill", saved);
    d.platform.write_file("projects/LoFi Sketches.twill", saved);
    d.app.open_startup();
    for (int i = 0; i < 4; ++i) d.step(0);
    bool ok = d.shot(out + "/screenshot-startup-home.png");
    d.tap(kR);
    d.tap(kR);
    for (int i = 0; i < 4; ++i) d.step(0);
    ok = d.shot(out + "/screenshot-startup-new.png") && ok;
    d.app.stop();
    return ok ? 0 : 1;
  }
  Driver d;  // the demo song: drums (a kit) on track 1, bass on track 2
  // TWILL_TIME_SIG=7/8 (say): the same screens in that time signature, for checking bars.
  if (const char* ts = std::getenv("TWILL_TIME_SIG")) {
    int num = 4, den = 4;
    if (std::sscanf(ts, "%d/%d", &num, &den) == 2) d.app.history().set_time_signature(num, den);
    // And the main menu with Time signature selected (its hint bar).
    d.tap(kMenu);
    for (int i = 0; i < 40 && d.app.inspector_selection() >= 0 &&
                    d.app.inspector_fields()[size_t(d.app.inspector_selection())].label != "Time signature";
         ++i)
      d.tap(kDown);
    d.shot(out + "/menu.png");
    d.tap(kMenu);
  }
  bool ok = d.shot(out + "/arrange.png");
  d.tap(kRight, kSelect);
  ok = d.shot(out + "/roll.png") && ok;
  d.tap(kRight, kSelect);
  ok = d.shot(out + "/kit.png") && ok;
  d.tap(kDown, kSelect);
  ok = d.shot(out + "/synth.png") && ok;
  d.tap(kRight, kSelect);
  ok = d.shot(out + "/mix.png") && ok;
  return ok ? 0 : 1;
}
