// Entry point for SDL2 builds.
#include <SDL.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#if TARGET_OS_OSX && !defined(TWILL_SNDSTATION) && !defined(__EMSCRIPTEN__)
#define TWILL_MAC_SESSION_OPTION 1
#endif
#endif

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

#include "app/App.h"
#include "app/Splash.h"
#include "gfx/Canvas.h"
#include "platform/sdl2/Sdl2Platform.h"
#ifdef TWILL_SNDSTATION
#include "platform/sndstation/SndstationPlatform.h"
#endif

namespace {
#ifdef TWILL_MAC_SESSION_OPTION
// Session uses serial rendering. The opt-in keeps SDL audio and CoreMIDI; the legacy
// desktop mode and the isolated handheld Pak use their original platform policies.
class MacSessionPlatform final : public twill::Sdl2Platform {
 public:
  explicit MacSessionPlatform(bool enabled) : enabled_(enabled) {}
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
bool write_ppm(const twill::Canvas& c, const char* path) {
  FILE* f = std::fopen(path, "wb");
  if (!f) return false;
  std::fprintf(f, "P6 %d %d 255\n", c.width(), c.height());
  for (int i = 0; i < c.width() * c.height(); ++i) {
    uint32_t p = c.pixels()[i];
    unsigned char rgb[3] = {uint8_t(p >> 16), uint8_t(p >> 8), uint8_t(p)};
    std::fwrite(rgb, 1, 3, f);
  }
  return std::fclose(f) == 0;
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
      platform.log(write_ppm(canvas, screenshot) ? "saved %s" : "could not write %s", screenshot);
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
#ifndef TWILL_SESSION_TEST_PAK
  (void)argc;
  (void)argv;
#endif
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
#elif defined(TWILL_MAC_SESSION_OPTION)
  bool session_enabled = false;
  for (int i = 1; i < argc; ++i) session_enabled |= std::strcmp(argv[i], "--session") == 0;
  if (session_enabled) {
    const char* dir = std::getenv("TWILL_DATA_DIR");
    if (!dir || dir[0] != '/') {
      std::fputs("--session requires TWILL_DATA_DIR set to an absolute, dedicated data directory.\n", stderr);
      return 2;  // never fall back to the normal Twill autosave when opting into Session
    }
  }
  MacSessionPlatform platform(session_enabled);
#else
  twill::Sdl2Platform platform;
#endif
  if (!platform.init()) return 1;
  // Test hook: TWILL_SCREENSHOT=<file.ppm> saves a frame after about a second, then quits.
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
#elif defined(TWILL_MAC_SESSION_OPTION)
  twill::App app(platform, session_enabled);
  app.start();
#else
  twill::App app(platform);
  app.start();
#endif
  while (!screenshot && platform.micros() - splash_start < kSplashMicros) {
    platform.present(canvas.pixels(), canvas.stride(), {twill::Rect{0, 0, canvas.width(), canvas.height()}});
    SDL_Delay(16);
  }
  // Test hook: TWILL_VIEW=roll starts in the piano roll.
  if (const char* v = std::getenv("TWILL_VIEW"))
    if (std::string(v) == "roll") app.show(twill::App::View::PianoRoll);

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
  return 0;
#endif
}
