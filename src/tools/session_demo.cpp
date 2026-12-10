// A display and keyboard for the serial, in-memory Session prototype.
// The callback output stays in a scratch buffer; SDL audio and MIDI are never initialized.
#include <SDL.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>

#include "app/App.h"
#include "model/ProjectFile.h"
#include "platform/null/NullPlatform.h"

namespace {
using namespace twill;

uint32_t buttons() {
  const Uint8* held = SDL_GetKeyboardState(nullptr);
  const std::pair<SDL_Scancode, uint32_t> keys[] = {
      {SDL_SCANCODE_UP, kUp}, {SDL_SCANCODE_DOWN, kDown},
      {SDL_SCANCODE_LEFT, kLeft}, {SDL_SCANCODE_RIGHT, kRight},
      {SDL_SCANCODE_A, kA}, {SDL_SCANCODE_B, kB}, {SDL_SCANCODE_X, kX},
      {SDL_SCANCODE_Y, kY}, {SDL_SCANCODE_L, kL}, {SDL_SCANCODE_R, kR},
      {SDL_SCANCODE_1, kL2}, {SDL_SCANCODE_2, kR2},
      {SDL_SCANCODE_RETURN, kStart}, {SDL_SCANCODE_TAB, kSelect},
  };
  uint32_t result = 0;
  for (const auto& [key, app_button] : keys)
    if (held[key]) result |= app_button;
  return result;
}
}

int main(int argc, char** argv) {
  constexpr int width = 1024, height = 768;
  if (argc > 2) {
    std::fprintf(stderr, "Usage: twill_session_demo [project.twill]\n");
    return 2;
  }
  const bool smoke = argc == 2 && std::strcmp(argv[1], "--smoke") == 0;
  NullPlatform platform(width, height, 2);
  if (argc == 2 && !smoke) {
    std::ifstream input(argv[1], std::ios::binary | std::ios::ate);
    const std::streamoff bytes = input ? std::streamoff(input.tellg()) : -1;
    if (bytes <= 0 || bytes > 64 * 1024 * 1024) return 2;
    std::vector<uint8_t> data(static_cast<size_t>(bytes));
    if (!input.seekg(0).read(reinterpret_cast<char*>(data.data()), bytes)) return 2;
    Project project;
    std::string error;
    if (!load_project(data.data(), data.size(), project, error) || project.tracks.empty()) {
      std::fprintf(stderr, "Unable to read project: %s\n", error.c_str());
      return 2;
    }
    platform.write_file(App::kAutosaveName, data);
  }
  if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) {
    std::fprintf(stderr, "SDL display: %s\n", SDL_GetError());
    return 1;
  }
  struct Quit { ~Quit() { SDL_Quit(); } } quit;
  std::unique_ptr<SDL_Window, decltype(&SDL_DestroyWindow)> window(
      SDL_CreateWindow("Twill Move | Offline · 1/2 pages · L/R shoulders · Enter Start", SDL_WINDOWPOS_CENTERED,
                       SDL_WINDOWPOS_CENTERED, width, height, 0), SDL_DestroyWindow);
  std::unique_ptr<SDL_Renderer, decltype(&SDL_DestroyRenderer)> renderer(
      window ? SDL_CreateRenderer(window.get(), -1, 0) : nullptr, SDL_DestroyRenderer);
  std::unique_ptr<SDL_Texture, decltype(&SDL_DestroyTexture)> texture(
      renderer ? SDL_CreateTexture(renderer.get(), SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING,
                                   width, height) : nullptr, SDL_DestroyTexture);
  if (!texture) {
    std::fprintf(stderr, "SDL display: %s\n", SDL_GetError());
    return 1;
  }

  App app(platform, true);
  if (!app.start() || !platform.audio_cb) return 1;
  app.show(App::View::Session);
  Canvas canvas;
  canvas.resize(width, height);
  std::array<float, 2 * 256> sink{};
  uint64_t last = SDL_GetTicks64();
  int64_t sample_credit = 0;
  bool open = true, first = true;
  int displayed = 0;
  while (open) {
    for (SDL_Event event; SDL_PollEvent(&event);) {
      if (event.type == SDL_QUIT || (event.type == SDL_KEYDOWN && event.key.keysym.sym == SDLK_ESCAPE))
        open = false;
      if (event.type == SDL_MOUSEBUTTONDOWN || event.type == SDL_MOUSEBUTTONUP) {
        PointerEvent pointer;
        pointer.type = event.type == SDL_MOUSEBUTTONDOWN ? PointerEvent::Down : PointerEvent::Up;
        pointer.x = event.button.x;
        pointer.y = event.button.y;
        pointer.button = event.button.button;
        platform.pointer.push_back(pointer);
      }
    }
    if (!open) break;
    const uint64_t now = SDL_GetTicks64();
    const int ms = int(std::min<uint64_t>(now - last, 50));
    last = now;
    platform.advance_ms(ms);
    platform.set_held(buttons());
    InputState input;
    platform.poll_input(input);
    if (!app.frame(input, canvas)) break;
    if (!canvas.take_dirty().empty() || first) {
      SDL_UpdateTexture(texture.get(), nullptr, canvas.pixels(), canvas.stride() * int(sizeof(uint32_t)));
      SDL_RenderCopy(renderer.get(), texture.get(), nullptr, nullptr);
      SDL_RenderPresent(renderer.get());
      first = false;
      ++displayed;
    }
    sample_credit += int64_t(ms) * Engine::kSampleRate / 1000;
    while (sample_credit >= 256) {
      platform.audio_cb(platform.audio_user, sink.data(), 256);
      sample_credit -= 256;
    }
    if (smoke && platform.micros() >= 1080000) break;
    SDL_Delay(8);
  }
  app.stop();
  if (smoke) {
    const auto subsystems = SDL_WasInit(SDL_INIT_AUDIO | SDL_INIT_JOYSTICK | SDL_INIT_GAMECONTROLLER);
    std::printf("displayed=%d callback=%llu audio/controller SDL subsystems=%u\n", displayed,
                static_cast<unsigned long long>(app.engine().callbacks()), unsigned(subsystems));
    return displayed > 0 && app.engine().callbacks() > 0 && subsystems == 0 ? 0 : 1;
  }
  return 0;
}
