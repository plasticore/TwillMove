#include "platform/sdl2/Sdl2Platform.h"

#include "platform/sdl2/AlsaCapture.h"
#include "platform/sdl2/PowerSupply.h"
#include "platform/sdl2/SystemMidi.h"

#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <dirent.h>
#include <pthread.h>
#include <sched.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#ifdef __APPLE__
#include <pwd.h>
#endif

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#include <emscripten/html5.h>
#endif

namespace twill {

namespace {

constexpr uint64_t kCaptureStallUs = 2000000;

// The web build keeps its files in the browser's IndexedDB, mounted at /twill-move (web/pre.js). A
// write lands in memory; this copies it to IndexedDB (web/pre.js runs one copy at a time).
void persist() {
#ifdef __EMSCRIPTEN__
  EM_ASM({ if (Module['twillMovePersist']) Module['twillMovePersist'](); });
#endif
}

// Which way a portrait panel is mounted, as the kernel has it: the console rotation on the boot
// command line (fbcon=rotate:1 or 3), or the DRM panel's orientation. 0 when it doesn't say.
int kernel_rotation() {
  if (FILE* f = std::fopen("/proc/cmdline", "r")) {
    char line[2048] = {};
    const size_t n = std::fread(line, 1, sizeof line - 1, f);
    std::fclose(f);
    line[n] = 0;
    if (const char* r = std::strstr(line, "fbcon=rotate:")) {
      if (r[13] == '1') return 90;
      if (r[13] == '3') return 270;
    }
  }
  if (DIR* d = opendir("/sys/class/drm")) {
    int rot = 0;
    while (dirent* e = readdir(d)) {
      if (std::strncmp(e->d_name, "card", 4) != 0 || !std::strchr(e->d_name, '-')) continue;
      const std::string path = std::string("/sys/class/drm/") + e->d_name + "/panel_orientation";
      if (FILE* f = std::fopen(path.c_str(), "r")) {
        char v[32] = {};
        if (std::fgets(v, sizeof v, f)) {
          if (std::strncmp(v, "left_side_up", 12) == 0) rot = 270;
          if (std::strncmp(v, "right_side_up", 13) == 0) rot = 90;
        }
        std::fclose(f);
      }
      if (rot) break;
    }
    closedir(d);
    return rot;
  }
  return 0;
}


// Joysticks whose raw button numbers we know, matched by name. Anything else is looked up in the
// front end's own controller config (below), then SDL's game controller mapping.
struct KnownPad {
  const char* name;
  PadMap map;
};
PadMap pad(int a, int b, int x, int y, int l, int r, int l2, int r2, int select, int start, int menu) {
  PadMap m;
  m.a = a; m.b = b; m.x = x; m.y = y; m.l = l; m.r = r; m.l2 = l2; m.r2 = r2;
  m.select = select; m.start = start; m.menu = menu;
  return m;
}
const KnownPad kPadMaps[] = {
    {"TRIMUI Brick Pro Controller", pad(6, 5, 7, 8, 9, 10, 11, 12, 13, 14, 15)},
    {"TRIMUI Brick Controller", pad(5, 4, 6, 7, 8, 9, 10, 11, 12, 13, 14)},
};

constexpr std::array<SDL_GameControllerAxis, kNumStickAxes> kStickBindings{
    SDL_CONTROLLER_AXIS_LEFTX, SDL_CONTROLLER_AXIS_LEFTY,
    SDL_CONTROLLER_AXIS_RIGHTX, SDL_CONTROLLER_AXIS_RIGHTY};
// packaging/nextui/launch.sh: the built-in pad exposes sticks at a0/a1/a3/a4; a2/a5 are
// triggers. This is NOT a default for an arbitrary raw joystick (or a different Brick driver).
constexpr std::array<int, kNumStickAxes> kTrimuiRawAxes{0, 1, 3, 4};
bool nextui_stick_layout(SDL_Joystick* joystick) {
  // Player1 shares its USB VID/PID with an Xbox controller; a button map or a product name
  // alone is not proof of this raw axis order. Other SDL mappings are read by logical axis.
  const char* name = SDL_JoystickName(joystick);
  if (!name || (std::strcmp(name, "TRIMUI Player1") && std::strcmp(name, "TRIMUI Brick Pro Controller")))
    return false;
  char guid[33] = {};
  SDL_JoystickGetGUIDString(SDL_JoystickGetGUID(joystick), guid, sizeof guid);
  return std::strcmp(guid, "030003f05e0400008e02000014010000") == 0 ||
         std::strcmp(guid, "030000005e0400008e02000014010000") == 0;
}

uint8_t analog_stick_mask(SDL_Joystick* joystick, SDL_GameController* controller) {
  if (!joystick || !SDL_JoystickGetAttached(joystick)) return 0;
  const int count = SDL_JoystickNumAxes(joystick);
  const bool trimui = nextui_stick_layout(joystick);
  if (!controller && !trimui) return 0;
  const auto analog_binding = [controller, count](SDL_GameControllerAxis axis) {
    const auto bind = SDL_GameControllerGetBindForAxis(controller, axis);
    return bind.bindType == SDL_CONTROLLER_BINDTYPE_AXIS && bind.value.axis >= 0 &&
           bind.value.axis < count ? bind.value.axis : -1;
  };
  const int lt = controller ? analog_binding(SDL_CONTROLLER_AXIS_TRIGGERLEFT) : -1;
  const int rt = controller ? analog_binding(SDL_CONTROLLER_AXIS_TRIGGERRIGHT) : -1;
  std::array<int, kNumStickAxes> bindings;
  for (int i = 0; i < kNumStickAxes; ++i)
    bindings[i] = controller ? analog_binding(kStickBindings[i]) : kTrimuiRawAxes[i];
  uint8_t mask = 0;
  for (int i = 0; i < kNumStickAxes; ++i) {
    const int a = bindings[i];
    // No button/hat, missing raw axis, shared physical axis or trigger masquerading as a stick.
    if (a < 0 || a >= count || a == lt || a == rt || (trimui && (a == 2 || a == 5))) continue;
    if (std::count(bindings.begin(), bindings.end(), a) != 1) continue;
    mask |= uint8_t(1u << i);
  }
  return mask;
}

// The value of attribute `name` in the XML tag that starts at `tag`, or "" (no unescaping: the
// front end writes plain names and numbers).
std::string xml_attr(const std::string& s, size_t tag, const char* name) {
  const size_t end = s.find('>', tag);
  const std::string key = std::string(" ") + name + "=\"";
  const size_t at = s.find(key, tag);
  if (at == std::string::npos || at > end) return "";
  const size_t from = at + key.size();
  const size_t to = s.find('"', from);
  return to == std::string::npos ? "" : s.substr(from, to - from);
}

struct KeyBinding {
  SDL_Keycode key;
  uint32_t button;
};
// Desktop keyboard layout.
const KeyBinding kKeys[] = {
    {SDLK_UP, kUp},       {SDLK_DOWN, kDown},     {SDLK_LEFT, kLeft},  {SDLK_RIGHT, kRight},
    {SDLK_x, kA},         {SDLK_z, kB},           {SDLK_s, kX},        {SDLK_a, kY},
    {SDLK_q, kL},         {SDLK_w, kR},           {SDLK_1, kL2},       {SDLK_2, kR2},
    {SDLK_RETURN, kStart}, {SDLK_SPACE, kStart},  {SDLK_TAB, kSelect}, {SDLK_RSHIFT, kSelect},
    {SDLK_ESCAPE, kMenu},  {SDLK_r, kL3},          {SDLK_o, kR3},
    // The keypad's arrows. Safari reports the Mac's arrow keys as keypad keys (macOS flags them
    // that way), and SDL's web port passes that on.
    {SDLK_KP_8, kUp},     {SDLK_KP_2, kDown},     {SDLK_KP_4, kLeft},  {SDLK_KP_6, kRight},
};

bool env_flag(const char* name) {
  const char* v = std::getenv(name);
  return v && *v && std::strcmp(v, "0") != 0;
}

// Bytes of memory free for new work, as the kernel reckons it (MemAvailable); 0 if unknown.
size_t available_memory() {
  FILE* f = std::fopen("/proc/meminfo", "r");
  if (!f) return 0;
  char line[128];
  size_t kb = 0;
  while (std::fgets(line, sizeof line, f))
    if (std::sscanf(line, "MemAvailable: %zu kB", &kb) == 1) break;
  std::fclose(f);
  return kb * 1024;
}

}  // namespace

size_t Sdl2Platform::budget_for(size_t available) {
  const size_t reserve = size_t(160) << 20, low = size_t(64) << 20, high = size_t(1024) << 20;
  const size_t room = available > reserve ? (available - reserve) / 10 * 6 : 0;
  return std::max(low, std::min(high, room));
}

Sdl2Platform::Sdl2Platform() {
#ifdef TWILL_HANDHELD
  handheld_ = true;
#endif
  if (env_flag("TWILL_FULLSCREEN")) handheld_ = true;
  // Handhelds share 1 GB or so with the system: samples get a share of what's free at the start.
  // Without a reading, a cautious 256 MB.
  if (handheld_) {
    const size_t free = available_memory();
    sample_budget_ = free ? budget_for(free) : size_t(256) << 20;
  }
}

Sdl2Platform::~Sdl2Platform() {
  keep_awake(false);
  capture_close();
  audio_close();
  close_controller();
  if (texture_) SDL_DestroyTexture(texture_);
  if (renderer_) SDL_DestroyRenderer(renderer_);
  if (window_) SDL_DestroyWindow(window_);
  SDL_Quit();
}

bool Sdl2Platform::init_storage() {
#ifdef __EMSCRIPTEN__
  // Only the mounted and successfully restored IDBFS is a valid web data root.
  return EM_ASM_INT({ return Module['twillMoveStorageReady'] === true ? 1 : 0; }) &&
         storage_.select("/twill-move", false);
#else
  if (const char* own = std::getenv("TWILL_DATA_DIR"))
    return storage_.select(own);  // even an explicitly empty override fails closed
#ifdef TWILL_SNDSTATION
  const auto home = storage::absolute(std::getenv("HOME"));
  return !home.empty() && storage_.select(home + "/TwillMove");
#elif defined(TWILL_HANDHELD)
  return false;  // packaging must name the mounted card or the isolated Live Test Pak
#else
  // SDL_GetPrefPath can create folders before returning. Check the native preference parent and
  // pin both possible org/app components before calling it; a preexisting symlink is not a root.
  const auto home = storage::absolute(std::getenv("HOME"));
  std::string base, home_suffix;
#ifdef __APPLE__
  home_suffix = "Library/Application Support";
#else
  if (const char* xdg = std::getenv("XDG_DATA_HOME")) base = storage::absolute(xdg);
  else home_suffix = ".local/share";
#endif
  if (!home_suffix.empty() && !home.empty()) base = home + "/" + home_suffix;
  if (base.empty()) return false;
  const auto single = base + "/TwillMove", nested = single + "/TwillMove";
  // A legacy symlink might point to a presently missing preference ancestor. Rule that out
  // BEFORE even creating Library/Application Support or .local/share in a fresh HOME.
  if (!storage::dedicated(single) || !storage::dedicated(nested)) return false;
  auto base_fd = home_suffix.empty() ? storage::open_abs_dir(base)
                                     : storage::walk_dirs(storage::open_abs_dir(home), home_suffix, true);
  if (!base_fd) return false;
  auto org = storage::dir_child(base_fd.get(), "TwillMove", true);
  if (!org || !storage::dir_child(org.get(), "TwillMove", true)) return false;
#ifdef __APPLE__
  // Apple's native resolver can ignore an explicitly redirected HOME. Do not invoke its eager
  // creator in that case: a sandbox/temporary user home must never initialize the real account.
  const struct passwd* pw = ::getpwuid(::geteuid());
  if (!pw) return false;
  if (storage::absolute(pw->pw_dir) != home) return storage_.select(nested, false);
#endif
  char* pref = SDL_GetPrefPath("TwillMove", "TwillMove");
  const auto chosen = storage::absolute(pref);
  SDL_free(pref);
  return (chosen == single || chosen == nested) && storage_.select(chosen, false);
#endif
#endif
}

bool Sdl2Platform::init() {
  if (!init_storage()) {
    log("Twill Move: data directory unavailable, shared, linked or not writable. Set TWILL_DATA_DIR to a dedicated absolute path with an existing parent.");
    return false;
  }
  log("data folder %s", data_dir().c_str());
#ifndef TWILL_HANDHELD
  // Fingers come as fingers, not as a mouse as well (take_pointer).
  SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
  SDL_SetHint(SDL_HINT_MOUSE_TOUCH_EVENTS, "0");
  // A click on the window while another app is in front acts as well as bringing Twill forward
  // (otherwise the first click back from another app does nothing).
  SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, "1");
#endif
  log("starting SDL");
  if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_JOYSTICK | SDL_INIT_GAMECONTROLLER) != 0) {
    log("SDL_Init failed: %s", SDL_GetError());
    return false;
  }
  // The SDL running, which on a handheld is the system's own; the one built against, if different.
  SDL_version run;
  SDL_GetVersion(&run);
  char built[24] = "";
  if (run.major != SDL_MAJOR_VERSION || run.minor != SDL_MINOR_VERSION || run.patch != SDL_PATCHLEVEL)
    std::snprintf(built, sizeof built, " (built with %d.%d.%d)", SDL_MAJOR_VERSION, SDL_MINOR_VERSION, SDL_PATCHLEVEL);
  log("SDL %d.%d.%d%s, video driver %s, audio driver %s", run.major, run.minor, run.patch, built,
      SDL_GetCurrentVideoDriver(), SDL_GetCurrentAudioDriver());
  if (sample_budget_) log("samples may take %zu MB (%zu MB free at the start)", sample_budget_ >> 20, available_memory() >> 20);

  if (handheld_) {
    // Use the panel's own mode: the highest resolution the device offers.
    SDL_DisplayMode mode;
    SDL_GetDesktopDisplayMode(0, &mode);
    window_ = SDL_CreateWindow("Twill Move", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
                               mode.w, mode.h, SDL_WINDOW_FULLSCREEN | SDL_WINDOW_SHOWN);
    name_ = "SDL2 handheld";
  } else {
    window_ = SDL_CreateWindow("Twill Move", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, 1280,
                               800, SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI | SDL_WINDOW_SHOWN);
#ifdef __EMSCRIPTEN__
    name_ = "SDL2 web";
#else
    name_ = "SDL2 desktop";
#endif
  }
  if (!window_) {
    log("SDL_CreateWindow failed: %s", SDL_GetError());
    return false;
  }
  log("window open; starting the renderer");
  renderer_ = SDL_CreateRenderer(window_, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
  if (!renderer_) {
    log("accelerated renderer unavailable (%s); trying software", SDL_GetError());
    renderer_ = SDL_CreateRenderer(window_, -1, SDL_RENDERER_SOFTWARE);
  }
  if (!renderer_) {
    log("SDL_CreateRenderer failed: %s", SDL_GetError());
    return false;
  }
  SDL_RendererInfo ri;
  SDL_GetRendererInfo(renderer_, &ri);
  log("renderer %s%s", ri.name, (ri.flags & SDL_RENDERER_PRESENTVSYNC) ? " (vsync)" : "");
  SDL_ShowCursor(handheld_ ? SDL_DISABLE : SDL_ENABLE);
  update_size();
  follow_page_size();

  midi_ = make_midi();
  if (midi_) log("MIDI: %s", midi_->describe().c_str());
  open_input();
  return true;
}

std::unique_ptr<MidiPort> Sdl2Platform::make_midi() { return make_system_midi(); }

void Sdl2Platform::open_input() {
  for (int i = 0; i < SDL_NumJoysticks(); ++i) {
    open_controller(i);
    if (joystick_ || controller_) break;
  }
}

void Sdl2Platform::update_size() {
  int w = 0, h = 0;
  SDL_GetRendererOutputSize(renderer_, &w, &h);  // real pixels, including high-DPI
  // Some handhelds (the Anbernic RG28XX) have a portrait panel in a landscape case. The app draws
  // landscape and the picture is turned on its way out: the way the kernel says the panel is
  // mounted, else 270. TWILL_ROTATE=90 or 270 overrides that (0 turns it off).
  rotate_ = 0;
  if (handheld_ && h > w) {
    const int kernel = kernel_rotation();
    log("portrait panel; the kernel says it is turned %d (0: it doesn't say)", kernel);
    rotate_ = kernel ? kernel : 270;
    if (const char* r = std::getenv("TWILL_ROTATE")) rotate_ = std::atoi(r);
    if (rotate_ != 0 && rotate_ != 90 && rotate_ != 270) rotate_ = 270;
    if (rotate_) std::swap(w, h);
  }
  if (w == size_.w && h == size_.h && texture_) return;
  size_ = Size{w, h};
  if (texture_) SDL_DestroyTexture(texture_);
  texture_ = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, w, h);

  if (const char* s = std::getenv("TWILL_UI_SCALE")) {
    ui_scale_ = float(std::atof(s));
  } else if (handheld_) {
    // Handheld panels are small and dense: size the UI from the panel height (768 px -> 2x).
    // Panels of 480 lines and fewer are also physically small (the RG28XX's is 2.8"), so they get
    // a little more: 480 px -> 1.5x, and the views fit themselves into the shorter screen.
    ui_scale_ = std::round(h / (h <= 480 ? 320.0f : 384.0f) * 4) / 4;
  } else {
    int ww = 0, wh = 0;
    SDL_GetWindowSize(window_, &ww, &wh);
    ui_scale_ = ww > 0 ? float(w) / ww : 1.0f;  // 2 on a Retina display
  }
  if (ui_scale_ < 1) ui_scale_ = 1;
  log("display %dx%d pixels%s, UI scale %.2f", w, h, rotate_ == 90 ? " (turned 90)" : rotate_ == 270 ? " (turned 270)" : "", ui_scale_);
}

void Sdl2Platform::present(const uint32_t* pixels, int stride, const std::vector<Rect>& dirty) {
  if (presented_ < 2) log(presented_ == 0 ? "showing the first frame" : "first frame shown");
  ++presented_;
  for (const Rect& r : dirty) {
    SDL_Rect sr{r.x, r.y, r.w, r.h};
    SDL_UpdateTexture(texture_, &sr, pixels + size_t(r.y) * stride + r.x, stride * 4);
  }
  if (rotate_) {
    // The landscape picture, centred on the portrait output and turned about its centre.
    const SDL_Rect dst{(size_.h - size_.w) / 2, (size_.w - size_.h) / 2, size_.w, size_.h};
    SDL_RenderCopyEx(renderer_, texture_, nullptr, &dst, rotate_, nullptr, SDL_FLIP_NONE);
  } else {
    SDL_RenderCopy(renderer_, texture_, nullptr, nullptr);
  }
  SDL_RenderPresent(renderer_);
}

void Sdl2Platform::open_controller(int index) {
  has_pad_map_ = false;
  const char* jname = SDL_JoystickNameForIndex(index);
  for (const KnownPad& k : kPadMaps)
    if (jname && std::strcmp(jname, k.name) == 0) {
      pad_map_ = k.map;
      has_pad_map_ = true;
      log("controller \"%s\" (known button map)", jname);
      break;
    }
  if (!has_pad_map_ && handheld_ && jname && pad_map_from_frontend(jname))
    has_pad_map_ = true;
  // A known raw/button map still wins for BUTTONS. Open the semantic SDL handle when available
  // as well: otherwise choosing those buttons would silently discard a perfectly good stick map.
  if (SDL_IsGameController(index)) controller_ = SDL_GameControllerOpen(index);
  joystick_ = controller_ ? SDL_GameControllerGetJoystick(controller_) : SDL_JoystickOpen(index);
  if (!joystick_) {
    close_controller();
    return;
  }
  if (!has_pad_map_ && controller_)
    log("controller \"%s\" (SDL game controller mapping)", SDL_GameControllerName(controller_));
  else if (!has_pad_map_)
    log("joystick \"%s\" has no known button map; d-pad only", jname ? jname : "?");
  configure_sticks();
}

SDL_Joystick* Sdl2Platform::active_joystick() const {
  return joystick_;
}

void Sdl2Platform::close_controller() {
  close_stick_fallback();
  if (controller_) SDL_GameControllerClose(controller_);  // also owns its SDL_Joystick
  else if (joystick_) SDL_JoystickClose(joystick_);
  controller_ = nullptr;
  joystick_ = nullptr;
  has_pad_map_ = false;
  stick_mask_ = 0;
  stick_instance_ = -1;
}

void Sdl2Platform::close_stick_fallback() {
  if (stick_fallback_) SDL_GameControllerClose(stick_fallback_);
  stick_fallback_ = nullptr;
}

void Sdl2Platform::configure_sticks() {
  close_stick_fallback();
  stick_mask_ = analog_stick_mask(joystick_, controller_);
  // A non-removable button-only pad must not rule out an external stick. Keep ONE analog
  // source; never supplement missing axes of a partially mapped pad with another device.
  SDL_Joystick* source = joystick_;
  if (!stick_mask_ && joystick_) {
    const int count = SDL_NumJoysticks();
    for (int i = 0; i < count; ++i) {
      if (!SDL_IsGameController(i)) continue;
      SDL_GameController* candidate = SDL_GameControllerOpen(i);
      if (!candidate) continue;
      SDL_Joystick* j = SDL_GameControllerGetJoystick(candidate);
      const auto mask = candidate == controller_ ? 0 : analog_stick_mask(j, candidate);
      if (mask) {
        stick_fallback_ = candidate;
        source = j;
        stick_mask_ = uint8_t(mask);
        break;
      }
      SDL_GameControllerClose(candidate);
    }
  }
  stick_instance_ = stick_mask_ ? SDL_JoystickInstanceID(source) : -1;
}

void Sdl2Platform::read_sticks(InputState& out, bool axis_boundary) const {
  // The frame loop reuses out; absence/focus loss must never replay the previous frame.
  out.stick_axes = {};
  out.stick_axis_mask = 0;
  out.stick_source = 0;
  if (!stick_mask_ || stick_instance_ < 0 || axis_boundary || !input_focused_ ||
      out.input_discontinuity || quit_) return;
  out.stick_axis_mask = stick_mask_;
  out.stick_source = uint64_t(stick_instance_) + 1;  // SDL instance 0 is a real device
  SDL_GameController* mapped = stick_fallback_ ? stick_fallback_ : controller_;
  for (int i = 0; i < kNumStickAxes; ++i) {
    if (!(stick_mask_ & (1u << i))) continue;
    const Sint16 value = mapped ? SDL_GameControllerGetAxis(mapped, kStickBindings[i])
                                : SDL_JoystickGetAxis(joystick_, kTrimuiRawAxes[i]);
    out.stick_axes[i] = float(value) / (value < 0 ? 32768.f : 32767.f);
  }
}

// KNULLI (like Batocera) keeps every controller it has been set up with in EmulationStation's
// es_input.cfg: <inputConfig deviceName="..."> holding <input name="a" type="button" id="3"/>.
// Reading it means a new device works without a build that knows it.
bool Sdl2Platform::pad_map_from_frontend(const char* joystick_name) {
  std::vector<uint8_t> data;
  const char* paths[] = {"/userdata/system/configs/emulationstation/es_input.cfg",
                         "/usr/share/emulationstation/es_input.cfg"};
  for (const char* path : paths) {
    if (!read_file(path, data)) continue;
    const std::string s(data.begin(), data.end());
    for (size_t at = s.find("<inputConfig"); at != std::string::npos; at = s.find("<inputConfig", at + 1)) {
      if (xml_attr(s, at, "type") != "joystick" || xml_attr(s, at, "deviceName") != joystick_name)
        continue;
      const size_t end = s.find("</inputConfig>", at);
      PadMap m;
      struct {
        const char* name;
        int PadMap::*field;
      } const names[] = {
          {"a", &PadMap::a},           {"b", &PadMap::b},           {"x", &PadMap::x},
          {"y", &PadMap::y},           {"pageup", &PadMap::l},      {"pagedown", &PadMap::r},
          {"l2", &PadMap::l2},         {"r2", &PadMap::r2},         {"select", &PadMap::select},
          {"start", &PadMap::start},   {"hotkey", &PadMap::menu},   {"up", &PadMap::up},
          {"down", &PadMap::down},     {"left", &PadMap::left},     {"right", &PadMap::right},
      };
      int found = 0;
      for (size_t in = s.find("<input ", at); in != std::string::npos && in < end; in = s.find("<input ", in + 1)) {
        if (xml_attr(s, in, "type") != "button") continue;  // hats and axes: the d-pad reads the hat
        const std::string name = xml_attr(s, in, "name");
        for (const auto& n : names)
          if (name == n.name) {
            m.*n.field = std::atoi(xml_attr(s, in, "id").c_str());
            ++found;
          }
      }
      if (found == 0) continue;
      pad_map_ = m;
      log("controller \"%s\" (button map from %s: A %d B %d X %d Y %d L %d R %d L2 %d R2 %d "
          "Select %d Start %d Menu %d)", joystick_name, path, m.a, m.b, m.x, m.y, m.l, m.r, m.l2,
          m.r2, m.select, m.start, m.menu);
      return true;
    }
  }
  return false;
}

const char* Sdl2Platform::controller_name() const {
  if (controller_ && !has_pad_map_) return SDL_GameControllerName(controller_);
  if (joystick_) return SDL_JoystickName(joystick_);
  return "keyboard";
}

uint32_t Sdl2Platform::read_pad() const {
  uint32_t b = 0;
  if (controller_ && !has_pad_map_) {
    struct {
      SDL_GameControllerButton sdl;
      uint32_t button;
    } const map[] = {
        {SDL_CONTROLLER_BUTTON_DPAD_UP, kUp},       {SDL_CONTROLLER_BUTTON_DPAD_DOWN, kDown},
        {SDL_CONTROLLER_BUTTON_DPAD_LEFT, kLeft},   {SDL_CONTROLLER_BUTTON_DPAD_RIGHT, kRight},
        {SDL_CONTROLLER_BUTTON_A, kA},              {SDL_CONTROLLER_BUTTON_B, kB},
        {SDL_CONTROLLER_BUTTON_X, kX},              {SDL_CONTROLLER_BUTTON_Y, kY},
        {SDL_CONTROLLER_BUTTON_LEFTSHOULDER, kL},   {SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, kR},
        {SDL_CONTROLLER_BUTTON_START, kStart},      {SDL_CONTROLLER_BUTTON_BACK, kSelect},
        {SDL_CONTROLLER_BUTTON_GUIDE, kMenu},
        // Stick clicks are dedicated L3/R3 controls for zoom and value resets.
        {SDL_CONTROLLER_BUTTON_LEFTSTICK, kL3},     {SDL_CONTROLLER_BUTTON_RIGHTSTICK, kR3},
    };
    for (const auto& m : map)
      if (SDL_GameControllerGetButton(controller_, m.sdl)) b |= m.button;
    if (SDL_GameControllerGetAxis(controller_, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 16000) b |= kL2;
    if (SDL_GameControllerGetAxis(controller_, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 16000) b |= kR2;
    return b;
  }
  if (!joystick_) return 0;
  if (SDL_JoystickNumHats(joystick_) > 0) {
    Uint8 hat = SDL_JoystickGetHat(joystick_, 0);
    if (hat & SDL_HAT_UP) b |= kUp;
    if (hat & SDL_HAT_DOWN) b |= kDown;
    if (hat & SDL_HAT_LEFT) b |= kLeft;
    if (hat & SDL_HAT_RIGHT) b |= kRight;
  }
  if (has_pad_map_) {
    auto btn = [&](int index, uint32_t button) {
      if (index >= 0 && SDL_JoystickGetButton(joystick_, index)) b |= button;
    };
    const PadMap& m = pad_map_;
    btn(m.a, kA); btn(m.b, kB); btn(m.x, kX); btn(m.y, kY);
    btn(m.l, kL); btn(m.r, kR); btn(m.l2, kL2); btn(m.r2, kR2);
    btn(m.select, kSelect); btn(m.start, kStart); btn(m.menu, kMenu);
    btn(m.up, kUp); btn(m.down, kDown); btn(m.left, kLeft); btn(m.right, kRight);
  }
  return b;
}

void Sdl2Platform::poll_input(InputState& out) {
  out.input_discontinuity = false;  // out is reused by the frame loop
  bool rescan = false, new_pad = false;
  bool rescan_sticks = false, stick_remapped = false;
  const auto previous_sticks = stick_instance_;
  SDL_Event e;
  while (SDL_PollEvent(&e)) {
    // An audio removal carries an open SDL device ID, not its enumerated index. Don't confuse
    // unplugging another input (or an output) with the one currently being recorded.
    if (e.type == SDL_AUDIODEVICEREMOVED && e.adevice.iscapture && capture_dev_ && e.adevice.which == capture_dev_)
      capture_abort(CaptureFault::Disconnected);
    if (take_event(e)) {
      // A platform SDK (sndstation) may own all pad handles itself, so we cannot identify its
      // active handle here. Don't let its previous notes survive a device topology change.
      if (e.type == SDL_JOYDEVICEREMOVED || e.type == SDL_JOYDEVICEADDED)
        out.input_discontinuity = true;
      continue;
    }
    switch (e.type) {
      case SDL_QUIT: quit_ = true; break;
      case SDL_KEYDOWN:
      case SDL_KEYUP:
        // A repeat after returning to the window is not a fresh press. SDL releases its keys
        // on focus loss; clear our mirror there too, in case an up event never arrives.
        if (e.type == SDL_KEYDOWN && (!input_focused_ || e.key.repeat)) break;
        for (const KeyBinding& k : kKeys)
          if (k.key == e.key.keysym.sym) {
            if (e.type == SDL_KEYDOWN) keys_ |= k.button;
            else keys_ &= ~k.button;
          }
        break;
      case SDL_JOYBUTTONDOWN:
        // A record of raw button numbers, for mapping a new device from its log.
        if (handheld_ && raw_presses_logged_ < 64) {
          ++raw_presses_logged_;
          log("raw button %d", int(e.jbutton.button));
        }
        break;
      case SDL_JOYDEVICEADDED:
        if (!active_joystick()) {
          open_controller(e.jdevice.which);  // ADDED carries a device index
          if (active_joystick()) new_pad = true;
        } else if (!stick_mask_) rescan_sticks = true;
        break;
      case SDL_CONTROLLERDEVICEADDED:
        if (!stick_mask_) rescan_sticks = true;  // e.g. a mapping supplied after the raw device
        break;
      case SDL_CONTROLLERDEVICEREMAPPED:
        if (controller_ && SDL_JoystickInstanceID(joystick_) == e.cdevice.which) {
          rescan_sticks = true;
          out.input_discontinuity = true;
        } else if (!stick_mask_ || e.cdevice.which == stick_instance_) {
          rescan_sticks = true;
          stick_remapped |= e.cdevice.which == stick_instance_;
        }
        break;
      case SDL_CONTROLLERDEVICEREMOVED:
      case SDL_JOYDEVICEREMOVED: {
        // REMOVED carries an instance ID, not the (now shifted) index. Removing an unused
        // USB pad must not interrupt the performance on the selected pad.
        const auto id = e.type == SDL_JOYDEVICEREMOVED ? e.jdevice.which : e.cdevice.which;
        SDL_Joystick* active = active_joystick();
        if (active && SDL_JoystickInstanceID(active) == id) {
          close_controller();
          out.input_discontinuity = true;
          rescan = true;
        } else if (id == stick_instance_) rescan_sticks = true;
        break;
      }
      case SDL_WINDOWEVENT:
        if (e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) update_size();
        if (e.window.windowID == SDL_GetWindowID(window_) &&
            (e.window.event == SDL_WINDOWEVENT_FOCUS_LOST || e.window.event == SDL_WINDOWEVENT_FOCUS_GAINED)) {
          const bool focused = e.window.event == SDL_WINDOWEVENT_FOCUS_GAINED;
          if (focused != input_focused_) {
            out.input_discontinuity = true;
            input_focused_ = focused;
            if (!focused) keys_ = 0;
          }
        }
        break;
      case SDL_MOUSEBUTTONDOWN:
      case SDL_MOUSEBUTTONUP:
      case SDL_MOUSEMOTION:
      case SDL_MOUSEWHEEL:
      case SDL_FINGERDOWN:
      case SDL_FINGERUP:
      case SDL_FINGERMOTION:
        take_pointer(e);
        break;
    }
  }
  if (joystick_ && !SDL_JoystickGetAttached(joystick_)) {
    close_controller();
    out.input_discontinuity = true;
    rescan = true;
  }
  if (rescan && !active_joystick()) {
    open_input();  // an already-connected fallback has no new ADDED event
    new_pad = active_joystick() != nullptr;
  }
  if (rescan_sticks || (stick_fallback_ && !SDL_GameControllerGetAttached(stick_fallback_)))
    configure_sticks();
  if (new_pad) {
    SDL_JoystickUpdate();  // establish held-state baseline for the newly opened device
    out.input_discontinuity = true;
  }
  follow_page_size();
  out.held = read_buttons();
  if (!input_focused_) out.held = 0;
  // Replugging/remapping an axes-only pad cancels its modulation without lifting keys held on
  // the primary pad. Feed the app one absent frame even if a replacement was already waiting.
  read_sticks(out, previous_sticks != stick_instance_ || stick_remapped);
  out.quit_requested = quit_;
  quit_ = false;  // an App guard may decline this request; a later quit needs a new event
  out.pointer.swap(pointer_);
  pointer_.clear();
}

void Sdl2Platform::take_pointer(const SDL_Event& e) {
#ifdef TWILL_HANDHELD
  // Handheld builds run on the system's own SDL, which can be older than the calls below.
  (void)e;
}
#else
  if (handheld_ || rotate_) return;  // no mouse there, and a touch panel would need turning too
  int ww = 0, wh = 0;
  SDL_GetWindowSize(window_, &ww, &wh);
  if (ww <= 0 || wh <= 0) return;
  // Window points to display pixels (2 to 1 on a Retina display).
  const float sx = float(size_.w) / ww, sy = float(size_.h) / wh;
  PointerEvent p;
  p.shift = (SDL_GetModState() & KMOD_SHIFT) != 0;
  const uint32_t now = SDL_GetTicks();
  switch (e.type) {
    case SDL_FINGERDOWN:
    case SDL_FINGERUP:
    case SDL_FINGERMOTION: {
      // A touch screen's fingers only: a Mac's trackpad reports its fingers too, and moves the
      // mouse as well.
      if (SDL_GetTouchDeviceType(e.tfinger.touchId) != SDL_TOUCH_DEVICE_DIRECT) return;
      last_touch_ms_ = now;
      p.source = PointerEvent::Touch;
      p.type = e.type == SDL_FINGERDOWN ? PointerEvent::Down : e.type == SDL_FINGERUP ? PointerEvent::Up : PointerEvent::Move;
      p.id = int(e.tfinger.fingerId & 0x7fffffff) + 1;
      p.x = int(e.tfinger.x * size_.w);
      p.y = int(e.tfinger.y * size_.h);
      break;
    }
    case SDL_MOUSEWHEEL: {
      if (e.wheel.which == SDL_TOUCH_MOUSEID) return;
      p.type = PointerEvent::Wheel;
#if SDL_VERSION_ATLEAST(2, 0, 18)
      p.wheel_x = e.wheel.preciseX;
      p.wheel_y = e.wheel.preciseY;
#else
      p.wheel_x = float(e.wheel.x);
      p.wheel_y = float(e.wheel.y);
#endif
      if (e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED) {
        p.wheel_x = -p.wheel_x;
        p.wheel_y = -p.wheel_y;
      }
      int mx = 0, my = 0;
      SDL_GetMouseState(&mx, &my);
      p.x = int(mx * sx);
      p.y = int(my * sy);
      break;
    }
    default: {
      // A mouse made up from a finger (SDL's, or the browser's own just after a tap): the finger's
      // events have it already.
      const uint32_t which = e.type == SDL_MOUSEMOTION ? e.motion.which : e.button.which;
      if (which == SDL_TOUCH_MOUSEID || (last_touch_ms_ && now - last_touch_ms_ < 1000)) return;
      if (e.type == SDL_MOUSEMOTION) {
        p.type = PointerEvent::Move;
        p.x = int(e.motion.x * sx);
        p.y = int(e.motion.y * sy);
      } else {
        p.type = e.type == SDL_MOUSEBUTTONDOWN ? PointerEvent::Down : PointerEvent::Up;
        p.button = e.button.button == SDL_BUTTON_RIGHT ? 2 : e.button.button == SDL_BUTTON_MIDDLE ? 3 : 1;
        p.x = int(e.button.x * sx);
        p.y = int(e.button.y * sy);
      }
      break;
    }
  }
  static const bool trace = env_flag("TWILL_POINTER_LOG");
  if (trace)
    log("pointer: event %d source %d id %d button %d at %d,%d (window %dx%d points, display %dx%d), %u ms old",
        int(p.type), int(p.source), p.id, p.button, p.x, p.y, ww, wh, size_.w, size_.h, now - e.common.timestamp);
  pointer_.push_back(p);
}
#endif

// The web build: the page lays out the canvas (web/shell.html), and the app draws at the size the
// page gives it, in real pixels, rather than drawing at a fixed size for the browser to scale.
void Sdl2Platform::follow_page_size() {
#ifdef __EMSCRIPTEN__
  double cw = 0, ch = 0;
  if (emscripten_get_element_css_size("#canvas", &cw, &ch) != EMSCRIPTEN_RESULT_SUCCESS) return;
  const int w = int(cw), h = int(ch);
  int ww = 0, wh = 0;
  SDL_GetWindowSize(window_, &ww, &wh);
  if (w > 0 && h > 0 && (w != ww || h != wh)) {
    SDL_SetWindowSize(window_, w, h);
    update_size();
  }
#endif
}

bool Sdl2Platform::audio_open(int rate, int block, AudioCallback cb, void* user) {
  log("opening the sound");
  audio_cb_ = cb;
  audio_user_ = user;
  SDL_AudioSpec want{}, have{};
  want.freq = rate;
  want.format = AUDIO_F32SYS;
  want.channels = 2;
  // Handhelds get longer blocks than asked for: about 21 ms of output latency, but room for the
  // scheduling jitter of a small Linux system (256 frames underran on the TrimUI Brick Pro).
  if (handheld_) block = std::max(block, 512);
#ifdef __EMSCRIPTEN__
  // In a browser the audio is made on the same thread as the drawing, between frames, so it needs
  // enough in hand to ride out a frame or two: 2048 frames is about 43 ms.
  block = std::max(block, 2048);
  // The engine runs at 48 kHz; where the browser's audio runs at another rate, SDL converts.
  const int allow = SDL_AUDIO_ALLOW_SAMPLES_CHANGE;
#else
  // Not the frequency: the engine runs at 48 kHz, and where the device runs at another rate (stock
  // TrimUI firmware's ALSA mixer can be at 44.1 kHz) SDL converts, rather than the music playing
  // out of tune.
  const int allow = SDL_AUDIO_ALLOW_SAMPLES_CHANGE;
#endif
  want.samples = Uint16(block);
  want.callback = &Sdl2Platform::sdl_audio_callback;
  want.userdata = this;
  // A new device has a new audio thread: it asks for real-time again (see sdl_audio_callback), and
  // until it has, the helpers rendering voices aren't real-time either.
#ifdef __linux__
  audio_rt_tried_ = audio_rt_ = false;
  audio_late_run_ = audio_ok_run_ = 0;
#endif
  audio_real_time_.store(false, std::memory_order_relaxed);
  audio_dev_ = SDL_OpenAudioDevice(nullptr, 0, &want, &have, allow);
  if (!audio_dev_) {
    log("SDL_OpenAudioDevice failed: %s", SDL_GetError());
    return false;
  }
  audio_info_ = AudioInfo{have.freq, have.samples};
#ifndef TWILL_SESSION_TEST_PAK
  if (handheld_) {
    const std::string note = compressor_.disable();
    if (!note.empty()) log("%s", note.c_str());
  }
#endif
  SDL_PauseAudioDevice(audio_dev_, 0);
  return true;
}

void Sdl2Platform::audio_close() {
  if (audio_dev_) SDL_CloseAudioDevice(audio_dev_);
  audio_dev_ = 0;
  audio_real_time_.store(false, std::memory_order_relaxed);  // no audio thread: the helpers needn't be
  compressor_.restore();
}

// Recording. Not in the browser; on a handheld only when TWILL_CAPTURE=1 is set, by the launchers of
// systems that can record (all of Twill's launchers set it, for USB inputs; the Brick Pro's own mic can't be opened under
// its KNULLI beta: design §6, "Recording samples").
bool Sdl2Platform::capture_allowed() const {
#ifdef __EMSCRIPTEN__
  return false;
#else
  if (!handheld_) return true;
  const char* v = std::getenv("TWILL_CAPTURE");
  return v && *v && *v != '0';
#endif
}

bool Sdl2Platform::capture_available() { return capture_allowed() && SDL_GetNumAudioDevices(1) != 0; }  // -1: can't tell, so maybe

std::vector<std::string> Sdl2Platform::capture_devices() {
  std::vector<std::string> out;
  if (!capture_allowed()) return out;
  // Enumeration is not permission to open every input. A listed source may be unavailable;
  // report that on explicit selection, instead of probing mics or silently selecting another.
  const int n = SDL_GetNumAudioDevices(1);
  for (int i = 0; i < n; ++i)
    if (const char* name = SDL_GetAudioDeviceName(i, 1)) out.push_back(name);
  return out;
}

#ifdef __linux__
namespace {
bool set_real_time(bool on, int priority = 70);
}
#endif

void Sdl2Platform::sdl_capture_callback(void* user, Uint8* stream, int len) {
  auto* self = static_cast<Sdl2Platform*>(user);
  if (len == 0 || !self->capture_live_.load(std::memory_order_acquire) ||
      self->capture_fault_.load(std::memory_order_acquire) != CaptureFault::None) return;
  const size_t ch = size_t(self->capture_info_.channels);
  const size_t frame_bytes = ch * (self->capture_s16_ ? sizeof(int16_t) : sizeof(float));
  if (len < 0 || !stream || size_t(len) % frame_bytes) {
    self->capture_abort(CaptureFault::InvalidBlock, len > 0 ? size_t(len) / frame_bytes : 0);
    return;
  }
  if (self->capture_s16_) {  // to float, a block at a time through the space set aside
    const int16_t* s = reinterpret_cast<const int16_t*>(stream);
    const size_t count = size_t(len) / sizeof(int16_t);
    if (count > self->capture_conv_.size()) {
      self->capture_abort(CaptureFault::InvalidBlock, count / ch);
      return;
    }
    for (size_t i = 0; i < count; ++i) self->capture_conv_[i] = float(s[i]) * (1.0f / 32768.0f);
    self->take_capture(self->capture_conv_.data(), count);
    return;
  }
  self->take_capture(reinterpret_cast<const float*>(stream), size_t(len) / sizeof(float));
}

// The input's thread: interleaved float, `n` values, into the app's ring and the monitor's.
void Sdl2Platform::take_capture(const float* in, size_t n) {
  Sdl2Platform* self = this;
  if (!self->capture_live_.load(std::memory_order_acquire) || n == 0 ||
      self->capture_fault_.load(std::memory_order_acquire) != CaptureFault::None) return;
#ifdef __linux__
  // Handhelds: the input's thread at real-time priority as the output's is, so it isn't held off
  // while monitoring (a late input block is a gap in what's heard).
  if (self->handheld_ && !self->capture_rt_tried_) {
    self->capture_rt_tried_ = true;
    set_real_time(true);
  }
#endif
  constexpr size_t cap = kCaptureRingFrames, mask = cap - 1;
  const size_t w = self->capture_write_.load(std::memory_order_relaxed);
  const size_t r = self->capture_read_.load(std::memory_order_acquire);
  const size_t ch = size_t(self->capture_info_.channels), frames = n / ch;
  if (!in || n % ch) {
    self->capture_abort(CaptureFault::InvalidBlock, frames);
    return;
  }
  if (frames > cap - (w - r)) {
    // Reject the entire incoming block, never a partial block presented as gap-free audio.
    self->capture_abort(CaptureFault::Overflow, frames);
    return;
  }
  if (!std::all_of(in, in + n, [](float v) { return std::isfinite(v); })) {
    self->capture_abort(CaptureFault::InvalidBlock, frames);
    return;
  }
  // Don't mistake stale buffered frames for a healthy running device when the UI was held up,
  // or resume a take across a long unexplained halt even if no UI poll observed the halt.
  const uint64_t now = self->micros(), previous = self->capture_progress_us_.load(std::memory_order_relaxed);
  if (now >= previous && now - previous >= kCaptureStallUs) {
    self->capture_abort(CaptureFault::Stalled, frames);
    return;
  }
  const size_t at = w & mask, first = std::min(frames, cap - at);
  std::copy_n(in, first * ch, self->capture_ring_.data() + at * ch);
  std::copy_n(in + first * ch, (frames - first) * ch, self->capture_ring_.data());
  self->capture_progress_us_.store(now, std::memory_order_release);
  self->capture_write_.store(w + frames, std::memory_order_release);

  // Monitoring: the channel chosen (or the mono mix, or the first two in stereo), with the gain,
  // as frames of left and right.
  if (!self->monitor_on_.load(std::memory_order_relaxed)) return;
  const int burst = int(n / ch);
  if (burst > self->monitor_burst_.load(std::memory_order_relaxed)) self->monitor_burst_.store(burst, std::memory_order_relaxed);
  const size_t mcap = self->monitor_ring_.size() / 2;  // frames
  if (mcap < 2) return;
  const int chs = int(ch), want = self->monitor_channel_.load(std::memory_order_relaxed);
  const bool stereo = want == -2 && chs >= 2;
  const int use = want >= chs ? chs - 1 : want;
  const float g = self->monitor_gain_.load(std::memory_order_relaxed);
  size_t mw = self->monitor_write_.load(std::memory_order_relaxed);
  const size_t mr = self->monitor_read_.load(std::memory_order_acquire);
  const size_t fit = std::min(frames, mcap - 1 - (mw - mr));
  for (size_t f = 0; f < fit; ++f) {
    const float* fr = in + f * ch;
    float lv, rv;
    if (stereo) {
      lv = fr[0];
      rv = fr[1];
    } else if (use < 0) {
      lv = 0;
      for (size_t c = 0; c < ch; ++c) lv += fr[c];
      lv /= float(ch);
      rv = lv;
    } else {
      lv = rv = fr[use];
    }
    float* to = &self->monitor_ring_[((mw + f) % mcap) * 2];
    to[0] = lv * g;
    to[1] = rv * g;
  }
  self->monitor_write_.store(mw + fit, std::memory_order_release);
}

// The input and the output run on clocks of their own, a little apart: read a touch faster when
// the ring fills past the mark, a touch slower when it empties, so it keeps the same small delay.
void Sdl2Platform::mix_monitor(float* out, int frames) {
  const size_t w = monitor_write_.load(std::memory_order_acquire);
  if (!monitor_on_.load(std::memory_order_acquire) || capture_fault_.load(std::memory_order_acquire) != CaptureFault::None) {
    if (monitor_primed_ || monitor_read_.load(std::memory_order_relaxed) != w) monitor_read_.store(w, std::memory_order_release);
    monitor_primed_ = false;
    monitor_pos_ = 0;
    return;
  }
  const size_t cap = monitor_ring_.size() / 2;  // frames of two
  if (cap < 2) return;
  size_t r = monitor_read_.load(std::memory_order_relaxed);
  const size_t floor = monitor_begin_.load(std::memory_order_acquire);
  // Fast off/on or switching source may not have given the output a silent block in between.
  // Don't replay any monitor data from before the newly enabled source.
  if (r < floor) {
    r = std::min(floor, w);
    monitor_read_.store(r, std::memory_order_release);
    monitor_primed_ = false;
    monitor_pos_ = 0;
  }
  // The input comes at 48 kHz (SDL converts it); an output at another rate (a USB device at
  // 44.1 kHz, through sndstation's own stream) reads it that much faster or slower.
  const int out_rate = audio_info().sample_rate;  // virtual: sndstation keeps its own
  const double ratio = out_rate > 0 ? double(monitor_in_rate_.load(std::memory_order_relaxed)) / double(out_rate) : 1.0;
  // What to hold in hand: enough to ride out the largest burst the input brings at once, and two
  // output blocks, plus a little for the threads' timing (about 5 ms).
  const int burst = std::max(256, monitor_burst_.load(std::memory_order_relaxed));
  const double target = (double(burst) + 2.0 * frames * ratio + 256.0);
  double fill = double(w - r) - monitor_pos_;
  if (!monitor_primed_) {
    if (fill < target) return;  // until there's enough in hand
    monitor_primed_ = true;
    monitor_fill_ = fill;
  }
  if (fill > target * 4) {  // far behind (the app was held up): catch up
    monitor_skips_.fetch_add(1, std::memory_order_relaxed);
    r = w - size_t(target);
    monitor_pos_ = 0;
    fill = target;
  }
  monitor_fill_ += 0.05 * (fill - monitor_fill_);
  const double step = ratio * (1.0 + std::max(-0.005, std::min(0.005, 0.005 * (monitor_fill_ - target) / target)));
  double pos = monitor_pos_;
  for (int i = 0; i < frames; ++i) {
    const size_t at = size_t(pos);
    if (r + at + 1 >= w) {  // ran dry: wait to fill again
      monitor_dry_.fetch_add(1, std::memory_order_relaxed);
      monitor_primed_ = false;
      break;
    }
    const float* a = &monitor_ring_[((r + at) % cap) * 2];
    const float* b = &monitor_ring_[((r + at + 1) % cap) * 2];
    const float t = float(pos - double(at));
    out[2 * i] += a[0] + (b[0] - a[0]) * t;
    out[2 * i + 1] += a[1] + (b[1] - a[1]) * t;
    pos += step;
  }
  const size_t used = std::min(size_t(pos), w - r);
  monitor_pos_ = pos - double(used);
  monitor_read_.store(r + used, std::memory_order_release);
}

void Sdl2Platform::capture_monitor(bool on, int channel, float gain) {
  on = on && capture_live_.load(std::memory_order_acquire) &&
       capture_fault_.load(std::memory_order_acquire) == CaptureFault::None;
  monitor_channel_.store(channel, std::memory_order_relaxed);
  monitor_gain_.store(std::isfinite(gain) ? std::max(0.f, gain) : 0.f, std::memory_order_relaxed);
  if (on && !monitor_on_.load(std::memory_order_acquire))
    monitor_begin_.store(monitor_write_.load(std::memory_order_acquire), std::memory_order_release);
  monitor_on_.store(on, std::memory_order_release);
}

bool Sdl2Platform::capture_open(const std::string& device, CaptureInfo& info, std::string& error) {
  capture_close();
  if (!capture_allowed()) {
    error = "Recording isn't available here";
    return false;
  }
  const std::string name = device.empty() ? "System default" : device;
  if (!device.empty()) {
    const auto listed = capture_devices();
    const auto matches = std::count(listed.begin(), listed.end(), device);
    if (matches == 0) {
      error = "Can't find " + name;
      return false;
    }
    if (matches > 1) {
      error = "Several inputs have this name; choose an unambiguous source";
      return false;
    }
  }
  // Prefer direct ALSA on a handheld for a named physical device; the exact same card's plug
  // adapter or the explicitly named SDL device are the only fallbacks. Never substitute an
  // unnamed device or change the process-global AUDIODEV when opening a named input.
  if (handheld_ && !device.empty()) {
    const std::string hw = AlsaCapture::device_for(device);
    if (!hw.empty()) {
      if (!alsa_in_) alsa_in_ = std::make_unique<AlsaCapture>();
      for (const std::string& pcm : {hw, "plug" + hw}) {
        if (alsa_in_->open(pcm, 48000, error) && capture_begin(alsa_in_->rate(), alsa_in_->channels(), name) &&
            alsa_in_->start([](void* u, const float* d, size_t n) { static_cast<Sdl2Platform*>(u)->take_capture(d, n); },
                            [](void* u, CaptureFault fault) { static_cast<Sdl2Platform*>(u)->capture_abort(fault); },
                            this, error)) {
          info = capture_info_;
          log("capture: \"%s\" (%s, read directly), %s, %d Hz, %d channels, %d frames a period", name.c_str(), pcm.c_str(),
              alsa_in_->format(), alsa_in_->rate(), alsa_in_->channels(), alsa_in_->period());
          error.clear();
          return true;
        }
        log("capture: %s won't open directly: %s", pcm.c_str(), error.c_str());
        capture_end();
        alsa_in_->close();
      }
    }
  }
  SDL_AudioSpec want{}, have{};
  want.freq = 48000;
  // Handhelds take the input as 16-bit, as USB inputs give it, and convert it here: asked for
  // float, ALSA's plughw converts each block itself, and on the Brick Pro under sndstation that
  // overran and lost bits of a USB synth's sound (clicks in the take and the monitoring); arecord
  // showed the same in float and nothing in 16-bit, whatever the buffer size.
  capture_s16_ = handheld_;
  want.format = capture_s16_ ? AUDIO_S16SYS : AUDIO_F32SYS;
  want.channels = 2;
  want.samples = 512;
  want.callback = sdl_capture_callback;
  want.userdata = this;
  // SDL opens paused. Allocate for its actual app-facing format before unpausing; the backend
  // itself may resample the physical input to the obtained callback rate.
  capture_dev_ = SDL_OpenAudioDevice(device.empty() ? nullptr : device.c_str(), 1, &want, &have, SDL_AUDIO_ALLOW_CHANNELS_CHANGE);
  if (!capture_dev_) {
    error = "Can't open " + name + ": " + SDL_GetError();
    log("capture: %s", error.c_str());
    return false;
  }
  if (have.format != want.format || have.samples == 0 || have.samples > 8192 ||
      !capture_begin(have.freq, int(have.channels), name)) {
    error = "Unsupported frame format on " + name;
    capture_close();
    return false;
  }
  if (capture_s16_) capture_conv_.resize(size_t(have.samples) * size_t(have.channels));
  info = capture_info_;
  log("capture: \"%s\" (SDL), %d Hz, %d channels, %d frames a block", name.c_str(),
      have.freq, int(have.channels), int(have.samples));
  error.clear();
  SDL_PauseAudioDevice(capture_dev_, 0);
  return true;
}

bool Sdl2Platform::capture_begin(int rate, int channels, const std::string& name) {
  if (!valid_capture_format(rate, channels)) return false;
  capture_ring_.assign(kCaptureRingFrames * size_t(channels), 0.f);
  capture_write_ = 0;
  capture_read_ = 0;
  capture_refused_ = 0;
  capture_fault_ = CaptureFault::None;
  capture_progress_us_.store(micros(), std::memory_order_relaxed);
  capture_rt_tried_ = false;
  capture_info_ = CaptureInfo{rate, channels, name};
  monitor_in_rate_ = rate;
  // A second of left and right for monitoring, made once: the output thread may be reading it (it
  // only looks once monitoring is on, which is after this).
  monitor_on_ = false;
  monitor_burst_ = 0;
  if (monitor_ring_.empty()) monitor_ring_.assign(size_t(48000 + 1) * 2, 0.0f);
  capture_live_.store(true, std::memory_order_release);
  return true;
}

void Sdl2Platform::capture_end() {
  monitor_on_.store(false, std::memory_order_release);
  capture_live_.store(false, std::memory_order_release);
}

void Sdl2Platform::capture_abort(CaptureFault why, size_t refused_frames) noexcept {
  if (!capture_live_.load(std::memory_order_acquire)) return;
  if (refused_frames) capture_refused_.fetch_add(refused_frames, std::memory_order_relaxed);
  auto expected = CaptureFault::None;
  capture_fault_.compare_exchange_strong(expected, why, std::memory_order_release, std::memory_order_relaxed);
  monitor_on_.store(false, std::memory_order_release);
}

Platform::CaptureHealth Sdl2Platform::capture_health() {
  using F = CaptureFault;
  if (capture_live_.load(std::memory_order_acquire) && capture_fault_.load(std::memory_order_acquire) == F::None) {
    const uint64_t now = micros();
    const uint64_t progress = capture_progress_us_.load(std::memory_order_acquire);
    if (capture_dev_ && SDL_GetAudioDeviceStatus(capture_dev_) != SDL_AUDIO_PLAYING) {
      capture_abort(F::Disconnected);
    } else if (now >= progress && now - progress >= kCaptureStallUs &&
               capture_progress_us_.load(std::memory_order_acquire) == progress) {
      // SDL and some SDK drivers don't expose hardware overrun counts. At least detect a
      // producer that stopped completely, without padding fake audio or switching sources.
      capture_abort(F::Stalled);
    }
  }
  const auto fault = capture_fault_.load(std::memory_order_acquire);
  return CaptureHealth{fault, capture_write_.load(std::memory_order_acquire), capture_refused_.load(std::memory_order_relaxed)};
}

size_t Sdl2Platform::capture_read(std::vector<float>& out) {
  if (!capture_live_.load(std::memory_order_acquire) || capture_fault_.load(std::memory_order_acquire) != CaptureFault::None) return 0;
  const size_t r = capture_read_.load(std::memory_order_relaxed);
  const size_t w = capture_write_.load(std::memory_order_acquire);
  const size_t frames = w - r, ch = size_t(capture_info_.channels), at = r & (kCaptureRingFrames - 1);
  if (frames) {
    const size_t first = std::min(frames, kCaptureRingFrames - at), previous = out.size();
    out.resize(previous + frames * ch);
    std::copy_n(capture_ring_.data() + at * ch, first * ch, out.data() + previous);
    std::copy_n(capture_ring_.data(), (frames - first) * ch, out.data() + previous + first * ch);
  }
  capture_read_.store(w, std::memory_order_release);
  // Monitoring's troubles, now and then, for anyone hearing clicks.
  const uint64_t now = micros();
  if (now - monitor_logged_us_ > 5000000) {
    monitor_logged_us_ = now;
    const int got[3] = {monitor_burst_.load(), monitor_dry_.load(), monitor_skips_.load()};
    if (got[1] != monitor_logged_[1] || got[2] != monitor_logged_[2] || got[0] != monitor_logged_[0]) {
      log("monitor: input bursts up to %d frames; ran dry %d times, skipped ahead %d times", got[0], got[1], got[2]);
      for (int i = 0; i < 3; ++i) monitor_logged_[i] = got[i];
    }
  }
  return frames;
}

void Sdl2Platform::capture_close() {
  capture_end();  // silence monitoring immediately, before waiting for either producer
  if (alsa_in_ && alsa_in_->is_open()) {
    alsa_in_->close();
    if (alsa_in_->overruns() > 0) log("capture: the input overran %d times (take invalid)", alsa_in_->overruns());
  }
  if (capture_dev_) SDL_CloseAudioDevice(capture_dev_);
  capture_dev_ = 0;
}

#ifdef __linux__
namespace {
bool set_real_time(bool on, int priority) {
  sched_param sp{};
  sp.sched_priority = on ? priority : 0;
  return pthread_setschedparam(pthread_self(), on ? SCHED_FIFO : SCHED_OTHER, &sp) == 0;
}
}  // namespace
#endif

// Handhelds: a helper thread for each core but the audio thread's, up to three (the engine shares
// each grid block's voices between them). TWILL_THREADS sets how many (0: none). Not on desktops,
// which have time to spare, nor in the browser (no threads).
int Sdl2Platform::audio_helper_threads() const {
#if defined(__linux__) && !defined(__EMSCRIPTEN__)
  if (const char* v = std::getenv("TWILL_THREADS")) return std::max(0, std::min(7, std::atoi(v)));
  if (!handheld_) return 0;
  const long cores = sysconf(_SC_NPROCESSORS_ONLN);
  return int(std::max(0L, std::min(3L, cores - 1)));
#else
  return 0;
#endif
}

Platform::HelperPriority Sdl2Platform::audio_helper_priority() const {
#ifdef __linux__
  // Just below the audio thread (70), so it always gets its core back from a helper.
  return [](bool real_time) { set_real_time(real_time, 69); };
#else
  return nullptr;
#endif
}

void Sdl2Platform::sdl_audio_callback(void* user, Uint8* stream, int len) {
  Sdl2Platform* self = static_cast<Sdl2Platform*>(user);
#ifdef __linux__
  // Handhelds: real-time scheduling for the audio thread, so the launcher and the Wi-Fi driver
  // can't hold it off for milliseconds. These devices run apps as root, so it's granted. (SDL's
  // own request for it was ignored on KNULLI.) Below PipeWire's own threads, which run at 83.
  if (self->handheld_ && !self->audio_rt_tried_) {
    self->audio_rt_tried_ = true;
    self->audio_rt_ = set_real_time(true);
    self->audio_real_time_.store(self->audio_rt_, std::memory_order_relaxed);
  }
  const uint64_t start = self->micros();
#endif
  int frames = len / int(2 * sizeof(float));
  self->audio_cb_(self->audio_user_, reinterpret_cast<float*>(stream), frames);
  self->mix_monitor(reinterpret_cast<float*>(stream), frames);
#ifdef __linux__
  // Not while it can't keep up, though: a real-time thread with more work than a core can do would
  // leave nothing for the rest of the system (a handheld down to one slow core, asleep, may not see
  // its power button). After two seconds of late blocks it's scheduled as any thread is, until two
  // seconds of blocks have been in time.
  const int rate = self->audio_info_.sample_rate;
  if (self->handheld_ && rate > 0) {
    const bool late = (self->micros() - start) * uint64_t(rate) > uint64_t(frames) * 1000000;
    self->audio_late_run_ = late ? std::min(self->audio_late_run_ + frames, 3 * rate) : 0;
    self->audio_ok_run_ = late ? 0 : std::min(self->audio_ok_run_ + frames, 3 * rate);
    if (self->audio_rt_ && self->audio_late_run_ > 2 * rate) {
      set_real_time(false);
      self->audio_rt_ = false;
      self->audio_real_time_.store(false, std::memory_order_relaxed);
    } else if (!self->audio_rt_ && self->audio_ok_run_ > 2 * rate) {
      self->audio_rt_ = set_real_time(true);
      self->audio_real_time_.store(self->audio_rt_, std::memory_order_relaxed);
      self->audio_ok_run_ = 0;
    }
  }
#endif
}

bool Sdl2Platform::read_file(const char* name, std::vector<uint8_t>& out) {
  auto fd = storage_.read(name);
  struct stat st{};
  if (!fd || ::fstat(fd.get(), &st) != 0 || !S_ISREG(st.st_mode)) return false;
  FILE* f = ::fdopen(fd.get(), "rb");
  if (!f) return false;
  fd.release();  // fclose owns the descriptor
  out.clear();
  uint8_t buf[65536];
  size_t n;
  while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.insert(out.end(), buf, buf + n);
  bool ok = !std::ferror(f);
  std::fclose(f);
  return ok;
}

bool Sdl2Platform::write_file(const char* name, const std::vector<uint8_t>& data) {
#if defined(TWILL_HANDHELD) && defined(__linux__)
  // Flush file and parent directory onto the SD card now while audio is stopped: on the Brick Pro
  // deferred card writeback can be heard as static in headphones once playback resumes.
  const bool ok = storage_.replace(name, data, true);
#else
  const bool ok = storage_.replace(name, data);
#endif
  if (ok) persist();
  return ok;
}

bool Sdl2Platform::write_checkpoint(const char* name, const std::vector<uint8_t>& data) {
  return storage_.replace(name, data, true);
}

bool Sdl2Platform::update_checkpoint(const char* name, const std::vector<uint8_t>& data,
                                     const std::vector<uint8_t>& expected) {
  const bool ok = storage_.replace(name, data, true, false, &expected);
  if (ok) persist();
  return ok;
}

bool Sdl2Platform::create_checkpoint(const char* name, const std::vector<uint8_t>& data) {
  const bool ok = storage_.replace(name, data, true, true);
  if (ok) persist();
  return ok;
}

bool Sdl2Platform::list_dir(const char* path, std::vector<DirEntry>& out) {
  out.clear();
  const bool external = storage_.is_external_read(path);
  auto fd = external ? storage::Fd(::open(path, O_RDONLY | O_CLOEXEC | O_DIRECTORY))
                     : storage_.directory(path, false);
  if (!fd) return false;
  DIR* d = ::fdopendir(fd.get());
  if (!d) return false;
  fd.release();  // closedir owns the descriptor
  while (dirent* e = readdir(d)) {
    std::string name = e->d_name;
    if (name == "." || name == ".." || name[0] == '.') continue;  // also skips macOS "._" files
    struct stat st;
    if (::fstatat(dirfd(d), name.c_str(), &st, external ? 0 : AT_SYMLINK_NOFOLLOW) != 0 || S_ISLNK(st.st_mode)) continue;
    const bool is_dir = S_ISDIR(st.st_mode);
    out.push_back(DirEntry{name, is_dir});
  }
  closedir(d);
  std::sort(out.begin(), out.end(), [](const DirEntry& a, const DirEntry& b) {
    if (a.is_dir != b.is_dir) return a.is_dir;
    return strcasecmp(a.name.c_str(), b.name.c_str()) < 0;
  });
  return true;
}

bool Sdl2Platform::make_dir(const char* path) {
  if (!storage_.directory(path, true)) return false;
  persist();
  return true;
}

bool Sdl2Platform::remove_file(const char* name) {
  if (!storage_.remove(name)) return false;
  persist();
  return true;
}

uint64_t Sdl2Platform::micros() const {
  // Convert whole seconds before multiplying: the raw nanosecond counter would otherwise
  // overflow every few hours of an always-on handheld, invalidating capture stall timestamps.
  const uint64_t count = SDL_GetPerformanceCounter(), freq = SDL_GetPerformanceFrequency();
  return freq ? (count / freq) * 1000000ull + (count % freq) * 1000000ull / freq : 0;
}

void Sdl2Platform::log(const char* fmt, ...) {
  va_list args;
  va_start(args, fmt);
  std::vfprintf(stderr, fmt, args);
  va_end(args);
  std::fputc('\n', stderr);
  std::fflush(stderr);
#if defined(TWILL_HANDHELD) && defined(__linux__)
  // For the first half minute each line goes to the card at once (where the launcher sends the log
  // to a file): if Twill hangs at the start and the power is held down, the log still says how far
  // it got. Otherwise the system writes it out later, and a hang loses all of it.
  static const auto started = std::chrono::steady_clock::now();
  if (std::chrono::steady_clock::now() - started < std::chrono::seconds(30)) fsync(fileno(stderr));
#endif
}

// The only out-of-root writable OS object: KNULLI's private per-application inhibition marker.
// Its built-in daemon expects this exact location. Never adopt, overwrite or remove another
// process's marker, and never use an environment-supplied filename for an arbitrary write.
void Sdl2Platform::keep_awake(bool on) {
#if defined(__linux__) && defined(TWILL_HANDHELD)
  static constexpr char leaf[] = "twill-move.pause";
  if (!on) {
    if (!awake_marker_) return;
    struct stat own{}, current{};
    if (::fstat(awake_marker_.get(), &own) == 0 &&
        ::fstatat(awake_dir_.get(), leaf, &current, AT_SYMLINK_NOFOLLOW) == 0 &&
        S_ISREG(current.st_mode) && own.st_dev == current.st_dev && own.st_ino == current.st_ino)
      ::unlinkat(awake_dir_.get(), leaf, 0);
    awake_marker_ = storage::Fd{};
    awake_dir_ = storage::Fd{};
    return;
  }
  if (awake_marker_) return;
  const char* requested = SDL_getenv("TWILL_KEEP_AWAKE");
  if (!requested || (std::strcmp(requested, "/run/battery-saver/twill-move.pause") &&
                     std::strcmp(requested, "/var/run/battery-saver/twill-move.pause"))) return;
  auto parent = storage::open_abs_dir("/run/battery-saver");
  if (!parent) parent = storage::open_abs_dir("/var/run/battery-saver");  // only non-linked dirs
  if (!parent) return;
  storage::Fd file(::openat(parent.get(), leaf, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
  if (!file) return;
  awake_dir_ = std::move(parent);
  awake_marker_ = std::move(file);
  const std::string pid = std::to_string(::getpid()) + "\n";
  if (!storage::write_all(awake_marker_.get(), pid.data(), pid.size())) keep_awake(false);
#else
  (void)on;
#endif
}

// The battery: TWILL_BATTERY if set (to try the readout on a desktop); on Linux, the kernel's power
// supplies, which handhelds report even where SDL can't tell, with the percentage KNULLI calibrates
// where it does; otherwise SDL's own answer (a laptop on macOS or Windows).
PowerInfo Sdl2Platform::power_info() {
  bool forced = false;
  const PowerInfo hook = parse_battery_hook(SDL_getenv("TWILL_BATTERY"), forced);
  if (forced) return hook;
#if defined(__linux__) && !defined(__EMSCRIPTEN__)
  const PowerInfo sys = read_power_supply("/sys/class/power_supply", "/tmp/battery.percent");
  if (sys.present) return sys;
#endif
  int percent = -1;
  const SDL_PowerState state = SDL_GetPowerInfo(nullptr, &percent);
  PowerInfo info;
  if (state != SDL_POWERSTATE_ON_BATTERY && state != SDL_POWERSTATE_CHARGING && state != SDL_POWERSTATE_CHARGED)
    return info;
  info.present = percent >= 0 && percent <= 100;
  info.percent = info.present ? percent : -1;
  info.charging = state == SDL_POWERSTATE_CHARGING;
  return info;
}

// muOS's sleep on the Anbernic H700 handhelds turns off all the cores but one, slows that one to its
// lowest speed and pauses its own emulators; any other program goes on running. TWILL_SLEEP_FILE
// names a file that exists while it's asleep.
void Sdl2Platform::wait_while_asleep() {
  const char* file = SDL_getenv("TWILL_SLEEP_FILE");
  if (!file || !*file || access(file, F_OK) != 0) return;
  if (audio_dev_) SDL_PauseAudioDevice(audio_dev_, 1);
  log("asleep");
  while (access(file, F_OK) == 0) {
    SDL_Delay(100);
    SDL_PumpEvents();
    if (SDL_HasEvent(SDL_QUIT)) break;  // shutting down: the app saves on its way out
  }
  if (audio_dev_) SDL_PauseAudioDevice(audio_dev_, 0);
  log("awake");
}

bool Sdl2Platform::can_quit() const {
#ifdef __EMSCRIPTEN__
  return false;
#else
  return true;
#endif
}

// TWILL_SELECT_START_QUITS is set by a launcher that has no helper watching for the chord.
bool Sdl2Platform::select_start_quits() const { return env_flag("TWILL_SELECT_START_QUITS"); }

// PipeWire's socket, where its clients find it: in $XDG_RUNTIME_DIR, or the system-wide places
// handheld systems run it from.
bool Sdl2Platform::prefers_long_audio_buffer() const {
  if (!handheld_) return false;
  std::vector<std::string> dirs;
  if (const char* x = SDL_getenv("XDG_RUNTIME_DIR")) dirs.push_back(x);
  dirs.push_back("/run");
  dirs.push_back("/var/run");
  for (const std::string& d : dirs) {
    struct stat st;
    if (::stat((d + "/pipewire-0").c_str(), &st) == 0) return true;
  }
  return false;
}

}  // namespace twill
