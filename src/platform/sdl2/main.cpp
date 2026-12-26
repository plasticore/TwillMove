// Entry point for SDL2 builds.
#include <SDL.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

#include "app/App.h"
#include "app/ArrangementView.h"
#include "app/PianoRollView.h"
#include "app/Splash.h"
#include "gfx/Canvas.h"
#include "platform/sdl2/Sdl2Platform.h"
#ifdef TWILL_SNDSTATION
#include "platform/sndstation/SndstationPlatform.h"
#endif

namespace {
#ifdef TWILL_NATIVE_SESSION_OPTION
// Both native desktop and production Linux handhelds keep their
// normal SDL audio, real MIDI and capture backends; the separate Live Test Pak remains isolated.
class NativeSessionPlatform final : public twill::Sdl2Platform {
 public:
#if defined(__linux__) && defined(TWILL_HANDHELD) && !TWILL_PLUGINS
  bool session_voice_workers() const override { return true; }
#endif
  explicit NativeSessionPlatform(bool enabled) : enabled_(enabled) {}
  bool allows_serial_session() const override { return enabled_ || Sdl2Platform::allows_serial_session(); }
 private:
  bool enabled_;
};
#endif
#ifdef TWILL_SESSION_TEST_PAK
class SessionPakPlatform final : public twill::Sdl2Platform {
 public:
  bool allows_serial_session() const override { return true; }
  void keep_awake(bool) override {}
 protected:
  std::unique_ptr<twill::MidiPort> make_midi() override { return {}; }
};
#endif

// Writes the canvas as a binary PPM (for TWILL_SCREENSHOT test captures).
bool write_ppm(twill::Sdl2Platform& platform, const twill::Canvas& c, const char* path) {
  const std::string header = "P6 " + std::to_string(c.width()) + " " + std::to_string(c.height()) + " 255\n";
  std::vector<uint8_t> out(header.begin(), header.end());
  out.reserve(out.size() + size_t(c.width()) * size_t(c.height()) * 3);
  for (int y = 0; y < c.height(); ++y) {
    const uint32_t* row = c.pixels() + size_t(y) * c.stride();
    for (int x = 0; x < c.width(); ++x) {
      out.push_back(uint8_t(row[x] >> 16));
      out.push_back(uint8_t(row[x] >> 8));
      out.push_back(uint8_t(row[x]));
    }
  }
  return platform.write_file(path, out);  // diagnostics cannot bypass the data root
}

// The app's frame loop, one frame at a time: desktops and handhelds call it in a loop, a browser
// once per animation frame.
struct Loop {
  Loop(twill::Sdl2Platform& p, twill::App& a, twill::Canvas& c, const char* shot = nullptr)
      : platform(p), app(a), canvas(c), screenshot(shot) {}
  twill::Sdl2Platform& platform;
  twill::App& app;
  twill::Canvas& canvas;
  const char* screenshot;
  twill::InputState input;
  int frames = 0, frames_shown = 0, idle_frames = 0;
  bool shot_saved = false;

  // False once the app has quit.
  bool step() {
    static const bool trace = [] {
      const char* v = std::getenv("TWILL_POINTER_LOG");
      return v && *v && *v != '0';
    }();
    const uint64_t t0 = platform.micros();
    platform.poll_input(input);
    const bool clicked = !input.pointer.empty();
    const uint64_t t1 = platform.micros();
    twill::Size size = platform.display_size();
    if (size.w != canvas.width() || size.h != canvas.height()) canvas.resize(size.w, size.h);

    if (!app.frame(input, canvas)) return false;
    if (screenshot && ++frames == 60) {
      shot_saved = write_ppm(platform, canvas, screenshot);
      platform.log(shot_saved ? "saved %s" : "could not write %s", screenshot);
      return false;
    }
    const uint64_t t2 = platform.micros();
    std::vector<twill::Rect> dirty = canvas.take_dirty();
    // Nothing changed: keep the last frame on screen rather than presenting it again, except that
    // it is presented every frame for the first two seconds and then once a second. Some drivers
    // drop the first frames (the RG28XX's mali driver showed a blank screen until a button press
    // redrew it), and other things can draw over the screen; the frame is already on the GPU.
    if (!dirty.empty() || frames_shown < 120 || ++idle_frames >= 60) {
      platform.present(canvas.pixels(), canvas.stride(), dirty);
      idle_frames = 0;
    }
    // How long a frame with the pointer in it took: reading input, the app (drawing), presenting.
    if (trace && (clicked || platform.micros() - t0 > 20000)) {
      long px = 0;
      for (const twill::Rect& r : dirty) px += long(r.w) * r.h;
      platform.log("frame: input %.1f ms, app %.1f ms, present %.1f ms; %ld pixels redrawn%s",
                   (t1 - t0) / 1000.0, (t2 - t1) / 1000.0, (platform.micros() - t2) / 1000.0, px,
                   clicked ? " (pointer)" : "");
    }
    if (frames_shown < 120) ++frames_shown;
    return true;
  }
};

constexpr uint64_t kSplashMicros = 1500000;  // the splash stays up at least this long

#ifdef __EMSCRIPTEN__
// The browser runs the app one frame at a time and must get control back between frames, so the
// start-up is spread over frames too: the splash goes up, then the app starts, then runs.
struct Web {
  twill::Sdl2Platform platform;
  twill::Canvas canvas;
  std::unique_ptr<twill::App> app;
  std::unique_ptr<Loop> loop;
  uint64_t splash_start = 0;
  int splash_frames = 0;
};

void web_frame(void* user) {
  Web& w = *static_cast<Web*>(user);
  const bool splash = !w.app || w.platform.micros() - w.splash_start < kSplashMicros;
  if (splash) {
    w.platform.present(w.canvas.pixels(), w.canvas.stride(), {twill::Rect{0, 0, w.canvas.width(), w.canvas.height()}});
    // Start the app once the splash has been shown (starting loads the kit and the last song).
    if (!w.app && ++w.splash_frames >= 2) {
      w.app = std::make_unique<twill::App>(w.platform);
      w.app->start();
      w.loop = std::make_unique<Loop>(w.platform, *w.app, w.canvas);
    }
    return;
  }
  if (!w.loop->step()) {
    w.app->stop();
    emscripten_cancel_main_loop();
    EM_ASM({ if (Module.twillStopped) Module.twillStopped(); });
  }
}
#endif
}  // namespace

int main(int argc, char** argv) {
  bool session_enabled = false;
  for (int i = 1; i < argc; ++i) {
    session_enabled |= std::strcmp(argv[i], "--session") == 0;
    if (std::strcmp(argv[i], "--session-smoke") == 0 || std::strcmp(argv[i], "--ui-smoke") == 0) {
#ifndef TWILL_SESSION_TEST_PAK
      std::fputs("--session-smoke / --ui-smoke is only available in the isolated Session test Pak.\n", stderr);
      return 2;  // never turn a dry test command into an ordinary interactive/audio launch
#else
      if (argc != 2) {
        std::fputs("Use smoke flags by themselves in the isolated Session test Pak.\n", stderr);
        return 2;
      }
#endif
    }
  }
  if (session_enabled) {
#ifdef TWILL_NATIVE_SESSION_OPTION
    const char* dir = std::getenv("TWILL_DATA_DIR");
    if (!dir || dir[0] != '/') {
      std::fputs("--session requires TWILL_DATA_DIR set to an absolute, dedicated data directory.\n", stderr);
      return 2;  // init_storage validates isolation and writability before touching any backend
    }
#else
    std::fputs("--session is not available in this build.\n", stderr);
    return 2;
#endif
  }
#ifdef __EMSCRIPTEN__
  Web* web = new Web;  // lives as long as the page
  if (!web->platform.init()) return 1;
  const twill::Size size = web->platform.display_size();
  web->canvas.resize(size.w, size.h);
  twill::draw_splash(web->canvas);
  web->splash_start = web->platform.micros();
  emscripten_set_main_loop_arg(web_frame, web, 0, false);
  return 0;
#else
#if defined(TWILL_SNDSTATION)
  twill::SndstationPlatform platform;
#elif defined(TWILL_SESSION_TEST_PAK)
  SessionPakPlatform platform;
#elif defined(TWILL_NATIVE_SESSION_OPTION)
  NativeSessionPlatform platform(session_enabled);
#else
  twill::Sdl2Platform platform;
#endif
  if (!platform.init()) return 1;
  // Test hook: TWILL_SCREENSHOT names a PPM inside the selected data root, never an external output.
  const char* screenshot = std::getenv("TWILL_SCREENSHOT");

  // The splash, while the app starts (loading the factory kit and the last song), and for at least
  // a second and a half in all. Presented a few times: some drivers drop the first frames.
  twill::Canvas canvas;
  const uint64_t splash_start = platform.micros();
  if (!screenshot) {
    const twill::Size size = platform.display_size();
    canvas.resize(size.w, size.h);
    twill::draw_splash(canvas);
    for (int i = 0; i < 3; ++i) {
      platform.present(canvas.pixels(), canvas.stride(), canvas.take_dirty());
      SDL_Delay(16);
    }
  }
#ifdef TWILL_SESSION_TEST_PAK
  twill::App app(platform, true);
  const bool ready = app.start();
  if (argc == 2 && std::strcmp(argv[1], "--ui-smoke") == 0) {
    if (!ready) return 1;
    const auto sz = platform.display_size();
    canvas.resize(sz.w, sz.h);
    uint64_t total_frame_us = 0;
    int frame_count = 0;
    const auto step_ex = [&](uint32_t buttons, float lx = 0, float ly = 0, float rx = 0, float ry = 0, int delay_ms = 20) {
      twill::InputState input;
      input.held = buttons;
      input.stick_source = 1;
      input.stick_axis_mask = 0x0F;
      input.stick_axes = {{lx, ly, rx, ry}};
      const auto s = platform.display_size();
      if (canvas.width() != s.w || canvas.height() != s.h) canvas.resize(s.w, s.h);
      const uint64_t t0 = platform.micros();
      app.frame(input, canvas);
      const uint64_t t1 = platform.micros();
      total_frame_us += (t1 - t0);
      ++frame_count;
      platform.present(canvas.pixels(), canvas.stride(), canvas.take_dirty());
      if (delay_ms > 0) SDL_Delay(delay_ms);
    };
    // Warm up on ARRANGE
    for (int i = 0; i < 4; ++i) step_ex(0, 0, 0, 0, 0, 16);
    const bool arr_ok = app.view() == twill::App::View::Arrangement;
    // R1 + LS diagonal zoom in ARRANGE
    for (int i = 0; i < 12; ++i) step_ex(twill::kR, 0.9f, -0.7f, 0, 0, 16);
    const bool arr_zoom_ok = app.arrangement().bar_zoom() > 1.05f && app.arrangement().row_zoom() > 1.02f;
    write_ppm(platform, canvas, "smoke_arrange_zoom.ppm");
    // L3 zoom reset
    step_ex(twill::kL3, 0, 0, 0, 0, 20); step_ex(0, 0, 0, 0, 0, 20);
    const bool arr_reset_ok = std::abs(app.arrangement().bar_zoom() - 1.0f) < 0.01f;

    // R2 tap -> SESSION, hold R1 for amber SHIFT dock
    step_ex(twill::kR2); step_ex(0);
    const bool ses_ok = app.view() == twill::App::View::Session;
    step_ex(twill::kR, 0, 0, 0, 0, 25); step_ex(twill::kR, 0, 0, 0, 0, 25);
    write_ppm(platform, canvas, "smoke_session_shift.ppm");
    step_ex(0);

    // L2 long hold (>= 240ms) -> Quick-Jump strip
    for (int i = 0; i < 14; ++i) step_ex(twill::kL2, 0, 0, 0, 0, 22);
    write_ppm(platform, canvas, "smoke_quick_jump.ppm");
    // Select ROLL (right once from SESSION) and release L2
    step_ex(twill::kL2 | twill::kRight, 0, 0, 0, 0, 20);
    step_ex(twill::kL2, 0, 0, 0, 0, 20);
    step_ex(0, 0, 0, 0, 0, 25);
    const bool qj_roll_ok = app.view() == twill::App::View::PianoRoll;

    // ROLL: R1+LS zoom + RS note sculpt
    for (int i = 0; i < 10; ++i) step_ex(twill::kR, 0.85f, -0.5f, 0, 0, 16);
    const bool roll_zoom_ok = app.roll().step_zoom() > 1.05f;
    for (int i = 0; i < 8; ++i) step_ex(0, 0, 0, 0.8f, -0.7f, 16);
    write_ppm(platform, canvas, "smoke_roll_sculpt.ppm");
    step_ex(twill::kL3); step_ex(0);

    // SOUND: R2 tap -> SOUND, R1+LS waveform zoom
    step_ex(twill::kR2); step_ex(0);
    const bool snd_ok = app.view() == twill::App::View::Instrument;
    for (int i = 0; i < 8; ++i) step_ex(twill::kR, 0.9f, 0, 0, 0, 16);
    write_ppm(platform, canvas, "smoke_sound.ppm");
    step_ex(twill::kL3); step_ex(0);

    // MIX: R2 tap -> MIX, RS sculpt + R1+RS sends + Crosshair HUD
    step_ex(twill::kR2); step_ex(0);
    const bool mix_ok = app.view() == twill::App::View::Mixer;
    for (int i = 0; i < 8; ++i) step_ex(0, 0, 0, 0.7f, -0.6f, 16);
    for (int i = 0; i < 6; ++i) step_ex(twill::kR, 0, 0, 0.8f, -0.6f, 16);
    write_ppm(platform, canvas, "smoke_mix_hud.ppm");
    step_ex(twill::kR3); step_ex(0);

    // Jump to SESSION and open MACRO (R2 + Y)
    while (app.view() != twill::App::View::Session) { step_ex(twill::kR2); step_ex(0); }
    step_ex(twill::kR2); step_ex(twill::kR2 | twill::kY); step_ex(0);
    const bool mac_ok = app.performance_macro_open();
    write_ppm(platform, canvas, "smoke_macro.ppm");
    step_ex(twill::kR2); step_ex(twill::kR2 | twill::kY); step_ex(0);

    const double avg_ms = frame_count ? (double(total_frame_us) / frame_count / 1000.0) : 0.0;
    platform.log("ui smoke size=%dx%d scale=%.1f pad=%s avg_ms=%.2f frames=%d "
                 "arr=%d zoom=%d reset=%d ses=%d qj_roll=%d roll_zoom=%d snd=%d mix=%d mac=%d",
                 sz.w, sz.h, double(platform.ui_scale()), platform.controller_name(), avg_ms, frame_count,
                 arr_ok, arr_zoom_ok, arr_reset_ok, ses_ok, qj_roll_ok, roll_zoom_ok, snd_ok, mix_ok, mac_ok);
    app.stop();
    return (arr_ok && arr_zoom_ok && arr_reset_ok && ses_ok && qj_roll_ok && roll_zoom_ok && snd_ok && mix_ok && mac_ok) ? 0 : 1;
  }
  if (argc == 2 && std::strcmp(argv[1], "--session-smoke") == 0) {
    const auto step = [&](uint32_t buttons) {
      twill::InputState input;
      input.held = buttons;
      const auto size = platform.display_size();
      if (canvas.width() != size.w || canvas.height() != size.h) canvas.resize(size.w, size.h);
      app.frame(input, canvas);
      platform.present(canvas.pixels(), canvas.stride(), canvas.take_dirty());
      SDL_Delay(34);
    };
    if (!ready) return 1;
    step(0);
    step(twill::kR2);
    step(0);
    const bool tab = app.view() == twill::App::View::Session;
    step(twill::kStart);
    step(0);
    const bool launched = app.engine().session_state(0).active == 0;
    step(twill::kR | twill::kStart);
    step(0);
    const bool stopped = !app.engine().playing();
    step(twill::kL2);
    step(0);
    const bool returned = app.view() == twill::App::View::Arrangement;
    const bool serial = app.engine().workers() == 0;
    platform.log("session smoke tab=%d launch=%d stop=%d return=%d serial=%d callbacks=%llu",
                 tab, launched, stopped, returned, serial,
                 static_cast<unsigned long long>(app.engine().callbacks()));
    app.stop();
    return tab && launched && stopped && returned && serial ? 0 : 1;
  }
#elif defined(TWILL_NATIVE_SESSION_OPTION)
  twill::App app(platform, session_enabled);
  app.start();
  if (!screenshot) app.open_startup();
#else
  twill::App app(platform);
  app.start();
  if (!screenshot) app.open_startup();
#endif
  while (!screenshot && platform.micros() - splash_start < kSplashMicros) {
    platform.present(canvas.pixels(), canvas.stride(), {twill::Rect{0, 0, canvas.width(), canvas.height()}});
    SDL_Delay(16);
  }
  // Test hook: TWILL_VIEW=roll starts in the piano roll.
  if (const char* v = std::getenv("TWILL_VIEW"))
    if (std::string(v) == "roll") { app.close_startup(); app.show(twill::App::View::PianoRoll); }

  Loop loop(platform, app, canvas, screenshot);
  for (;;) {
    platform.wait_while_asleep();
    const uint64_t t0 = platform.micros();
    if (!loop.step()) break;
    // Vsync normally paces the loop; without it (or when idle), cap at about 60 frames a second.
    uint64_t spent = platform.micros() - t0;
    if (spent < 15000) SDL_Delay(Uint32((16667 - spent) / 1000));
  }
  app.stop();
  return screenshot && !loop.shot_saved ? 1 : 0;
#endif
}
