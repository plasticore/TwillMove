#include "app/App.h"
#include "app/CaptureFile.h"
#include "engine/Effects.h"
#include "engine/Engine.h"
#include "engine/Sample.h"
#include "model/ProjectFile.h"
#include "platform/PortableStore.h"
#include "platform/null/NullPlatform.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <new>
#include <thread>
#include <fcntl.h>
#include <unistd.h>
#include <vector>

namespace {
using namespace twill;
int failures = 0;
thread_local int* audio_heap_calls = nullptr;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); ++failures; } } while (0)
}  // namespace

void* operator new(size_t size) {
  if (auto* p = std::malloc(size ? size : 1)) {
    if (audio_heap_calls) ++*audio_heap_calls;
    return p;
  }
  throw std::bad_alloc();
}
void operator delete(void* p) noexcept {
  if (p && audio_heap_calls) ++*audio_heap_calls;
  std::free(p);
}
void* operator new[](size_t size) { return ::operator new(size); }
void operator delete[](void* p) noexcept { ::operator delete(p); }
void operator delete(void* p, size_t) noexcept { ::operator delete(p); }
void operator delete[](void* p, size_t) noexcept { ::operator delete(p); }

namespace {
using State = MusicCaptureState;
constexpr Tick Q = kTicksPerQuarter;
constexpr uint64_t kProject = 23;
constexpr uint8_t kMarker = 63;

Note note(Tick tick, uint8_t pitch, Tick gate = Q / 4) {
  Note n;
  n.start = tick;
  n.pitch = pitch;
  n.length = gate;
  return n;
}

struct LoopTrace : Engine::Observer {
  std::array<uint64_t, 16> on{};
  size_t count = 0;
  void note_on(int track, uint8_t pitch, uint64_t sample, const MacroParams&) override {
    if (track == 0 && pitch == kMarker && count < on.size()) on[count++] = sample;
  }
};

struct Rig {
  SampleData preview;
  Project p;
  SessionGrid grid;
  LoopTrace trace;
  Engine e{8};
  uint64_t revision = 0, clock = 0, take = 0, first_read = 0;
  bool keep_audio = false, drain = true;
  int block;
  std::vector<float> output, captured;

  explicit Rig(bool limiter = true, int size = 113, Tick length = 2 * Q + 13, float tempo = 137,
               bool colour = true, int workers = 0) : block(size) {
    p.name = "Circle";
    p.loop = true;
    p.loop_end = Q / 2;  // Arrangement wraps repeatedly inside this Session loop
    p.tempo = tempo;
    p.set_time_signature(7, 8);
    p.mix.limiter = limiter;
    p.mix.master = .73f;
    if (colour) {
      p.mix.eq_low = .27f;
      p.mix.eq_high = -.33f;
      p.mix.comp_threshold = .25f;
      p.master_insert.type = InsertFxType::EQ;
      p.master_insert.high_db = 4;
    }
    auto& track = p.tracks.emplace_back();
    track.voices = 3;
    track.level = .92f;
    track.pan = .2f;
    if (colour) {
      track.mix_group = 1;
      track.send_delay = .6f;
      track.send_reverb = .55f;
      p.mix_groups[0].pan = -.2f;
    }
    const auto clip = p.add_clip(0, length).id;
    p.find_clip(clip)->notes = {note(0, kMarker), note(length - Q / 5, 66, Q / 2)};
    p.tracks.emplace_back().voices = 2;
    const auto arrangement = p.add_clip(1, p.loop_end).id;
    p.find_clip(arrangement)->notes = {note(0, 49, Q / 11)};
    p.tracks[1].arrangement.push_back({0, arrangement, 0, p.loop_end});
    p.tracks[1].pan = -.31f;
    const auto replacement = p.add_clip(0, length).id;
    p.find_clip(replacement)->notes = {note(0, 70)};
    grid.install(p);
    grid.refresh(p, 8);
    CHECK(grid.bind(p, 0, 0, clip));
    CHECK(grid.bind(p, 1, 0, replacement));
    e.start_workers(workers);
    e.set_observer(&trace);
    submit();
    render(37);
    launch(0);
    render(211);
    if (!e.session_capture(0).run || trace.count != 1)
      std::fprintf(stderr, "fixture workers=%d block=%d limiter=%d playing=%d run=%llu markers=%zu reply=%d\n",
          workers, block, limiter, e.playing(), (unsigned long long)e.session_capture(0).run,
          trace.count, int(Engine::reply_result(e.session_reply())));
    CHECK(e.session_capture(0).run && trace.count == 1);
    preview.frames = 96;
    preview.channels = 2;
    preview.pcm.assign(2 * preview.frames, 3500);
  }
  void submit(uint64_t generation = kProject) {
    auto s = build_snapshot(p, 8, ++revision);
    s->mix_project_generation = generation;
    project_session(*s, p, grid);
    CHECK(e.submit(std::move(s)));
  }
  void launch(int row) {
    CHECK(e.request_session({Engine::SessionAction::LaunchSlot, grid.epoch, revision, grid.generation,
                             grid.columns[0].track, grid.scenes[size_t(row)], true}) != 0);
  }
  void render(int frames) {
    std::array<float, 2048> data{};
    while (frames > 0) {
      const int n = std::min(frames, block);
      int calls = 0;
      audio_heap_calls = &calls;
      e.render(data.data(), n);
      audio_heap_calls = nullptr;
      CHECK(calls == 0);
      if (keep_audio) output.insert(output.end(), data.begin(), data.begin() + 2 * n);
      if (take && drain) read();
      clock += n;
      frames -= n;
    }
  }
  void read() {
    std::array<float, 2048> data{};
    uint64_t begin = 0;
    while (const auto n = e.read_music_capture(take, data.data(), data.size() / 2, begin)) {
      if (captured.empty()) first_read = begin;
      CHECK(begin == first_read + captured.size() / 2);
      captured.insert(captured.end(), data.begin(), data.begin() + 2 * n);
    }
  }
  void arm() { take = e.start_session_loop_capture(kProject, e.session_capture(0)); CHECK(take); }
  MusicCaptureInfo info() const { return e.music_capture_info(take); }
  int cycle_frames() const { return int(double(e.session_capture(0).length) * 60 * 48000 / (p.tempo * Q)); }
};

void exact_pcm(bool limiter, int block, int workers) {
  Rig r(limiter, block, 2 * Q + 13, 137, true, workers), witness(limiter, block);
  r.keep_audio = witness.keep_audio = true;
  const auto witness_origin = r.clock;
  r.arm();
  const int cycle = r.cycle_frames();
  r.render(cycle + cycle / 3);
  witness.render(cycle + cycle / 3);
  CHECK(r.info().state == State::Recording);
  CHECK(!r.captured.empty() && r.trace.count == 2);
  // An ordinary mixer change and genuine physical input heard mid-cycle must appear exactly.
  r.p.mix_groups[0].level = witness.p.mix_groups[0].level = .43f;
  r.p.mix.eq_mid = witness.p.mix.eq_mid = .37f;
  r.submit(); witness.submit();
  CHECK(r.e.live_input(0, 0, 72, 112));
  CHECK(witness.e.live_input(0, 0, 72, 112));
  r.render(cycle / 4); witness.render(cycle / 4);
  CHECK(r.e.live_input(0, 0, 72, 0));
  CHECK(witness.e.live_input(0, 0, 72, 0));
  r.render(cycle); witness.render(cycle);
  const auto s = r.info();
  // The reference boundaries are marked by the independently witnessed actual loop attacks.
  CHECK(r.trace.count >= 3);
  CHECK(s.state == State::Complete && s.first_frame == r.trace.on[1] + Effects::kLimiterDelay &&
        s.end_frame == r.trace.on[2] + Effects::kLimiterDelay);
  CHECK(s.first_frame == r.first_read && s.end_frame - s.first_frame == r.captured.size() / 2);
  CHECK(r.output == witness.output);
  if (s.successful() && s.first_frame >= witness_origin &&
      (s.end_frame - witness_origin) * 2 <= witness.output.size()) {
    CHECK(!std::memcmp(r.captured.data(), witness.output.data() + (s.first_frame - witness_origin) * 2,
                       r.captured.size() * sizeof(float)));
    CHECK(std::any_of(r.captured.begin(), r.captured.end(), [](float f) { return std::abs(f) > .01f; }));
    std::printf("PASS PCM limiter=%d helpers=%d block=%d start=%llu end=%llu frames=%zu\n",
                limiter, workers, block, (unsigned long long)s.first_frame, (unsigned long long)s.end_frame,
                r.captured.size() / 2);
  }
  CHECK(r.e.release_music_capture(r.take));
}

void exact_limit_and_edge_admission() {
  // Deliberately hit the 30-second limit exactly. Unlike manual recording, a limit
  // is not a successful prefix when the full scheduler turn does not fit.
  Rig r(false, 667, 60 * Q, 120, false);
  const uint64_t first_edge = r.trace.on[0] + MusicCapture::kMaxFrames;
  r.render(int(first_edge - r.clock));  // arm at the start of the scheduler wrap block
  CHECK(r.trace.count == 1);
  r.arm();
  r.render(int(MusicCapture::kMaxFrames + Effects::kLimiterDelay + 1));
  const auto info = r.info();
  CHECK(r.trace.count == 3);
  CHECK(info.state == State::Complete && info.first_frame == first_edge + Effects::kLimiterDelay &&
        info.end_frame - info.first_frame == MusicCapture::kMaxFrames &&
        r.captured.size() == 2 * MusicCapture::kMaxFrames);
  CHECK(r.e.release_music_capture(r.take));
}

void failures_are_not_short_wavs() {
  {
    Rig r; r.arm(); r.render(33);
    CHECK(r.info().state == State::Pending && r.captured.empty());
    while (r.e.preview(nullptr)) {}  // overflow normal queue without a non-musical source
    CHECK(r.e.cancel_music_capture(r.take));
    r.render(35);
    CHECK(r.info().state == State::Cancelled && !r.info().successful());
    CHECK(r.e.release_music_capture(r.take, true));
  }
  {
    Rig r; r.arm(); r.render(r.cycle_frames() + 1000);
    CHECK(r.info().state == State::Recording && !r.captured.empty());
    r.e.stop(); r.render(17);
    CHECK(r.info().state == State::LoopChanged && !r.info().successful());
  }
  {
    Rig r; r.arm(); r.launch(1); r.render(53);
    CHECK(r.info().state == State::LoopChanged);
  }
  {
    Rig r; auto wrong = r.e.session_capture(0); ++wrong.note_revision;
    r.take = r.e.start_session_loop_capture(kProject, wrong);
    r.render(25);
    CHECK(r.take && r.info().state == State::LoopChanged);
  }
  {
    Rig r; r.arm(); r.render(35);
    r.e.locate(r.e.position()); r.render(35);
    CHECK(r.info().state == State::Pending);  // Session ignores a Locate during its active run
  }
  {
    Rig r; r.arm(); r.render(35); r.submit(kProject + 1); r.render(17);
    CHECK(r.info().state == State::ProjectChanged);
  }
  {
    Rig r; r.arm(); r.e.set_output_boost_db(3); r.render(31);
    CHECK(r.info().state == State::OutputBoost);
  }
  {
    Rig r; r.arm(); r.render(37);
    CHECK(r.e.preview(&r.preview)); r.render(73);
    CHECK(r.info().state == State::AuditionBusy);
  }
  {
    Rig r(false, 113, 2 * Q + 13, 137, false);
    CHECK(r.e.preview(&r.preview)); r.render(r.preview.frames + 1);
    r.arm(); r.render(11);  // preview buffer ended, master still has delayed preview frames
    CHECK(r.info().state == State::AuditionBusy);
    CHECK(r.e.release_music_capture(r.take, true));
    r.take = 0;
    r.render(2 * Effects::kLimiterDelay + 13);
    r.arm(); r.render(30);
    CHECK(r.info().state == State::Pending);
  }
  {
    Rig r; r.arm(); r.render(35);
    r.e.audition(0, 72, .1f); r.render(37);
    CHECK(r.info().state == State::AuditionBusy);
  }
  {
    Rig r(true, 113, 35 * Q, 60); r.arm(); r.render(21);
    CHECK(r.info().state == State::LoopTooLong && r.captured.empty());
  }
  {
    Rig r; r.drain = false; r.arm();
    r.render(r.cycle_frames() + int(MusicCapture::kRingFrames) + 1200);
    CHECK(r.info().state == State::Overflow && !r.info().successful());
  }
}

struct Temp {
  std::string path;
  int fd = -1;
  Temp() {
    char pattern[] = "/tmp/twill-loop-export.XXXXXX";
    if (char* name = mkdtemp(pattern)) { path = name; fd = open(name, O_RDONLY | O_DIRECTORY); }
  }
  ~Temp() {
    if (fd >= 0) close(fd);
    if (!path.empty()) std::filesystem::remove_all(path);
  }
};

void safe_wav_destination() {
  Temp root;
  CHECK(root.fd >= 0);
  if (root.fd < 0) return;
  const float pcm[] = {-.231f, .925f, .6f, -.4f, .23f, -.123f};
  std::string why, first, second;
  CaptureFile take, repeat;
  auto complete = [&](CaptureFile& file, std::string& name) {
    CHECK(file.begin(root.fd, why, nullptr, CaptureDestination::LoopRender));
    CHECK(file.append(932, pcm, 3, why));
    CHECK(file.seal(932, 935, why));
    CHECK(file.publish("Circle Loop", name, why) == CapturePublish::Saved);
  };
  complete(take, first);
  complete(repeat, second);
  CHECK(first == "renders/Circle Loop.wav" && second == "renders/Circle Loop 2.wav");
  std::ifstream f(root.path + "/" + first, std::ios::binary);
  std::vector<unsigned char> bytes((std::istreambuf_iterator<char>(f)), {});
  CHECK(bytes.size() == kCaptureFloatHeaderBytes + sizeof(pcm));
  if (bytes.size() >= kCaptureFloatHeaderBytes + sizeof(pcm)) {
    CHECK(bytes[20] == 3 && bytes[22] == 2 && bytes[34] == 32);
    CHECK(!std::memcmp(bytes.data() + kCaptureFloatHeaderBytes, pcm, sizeof(pcm)));
  }
  CHECK(!std::filesystem::exists(root.path + "/samples"));
  Temp hostile;
  CHECK(hostile.fd >= 0);
  if (hostile.fd >= 0) {
    CHECK(symlink(root.path.c_str(), (hostile.path + "/renders").c_str()) == 0);
    CaptureFile rejected;
    CHECK(!rejected.begin(hostile.fd, why, nullptr, CaptureDestination::LoopRender));
  }
}
struct RenderHost : NullPlatform {
  int root = -1;
  int portable_root_fd() const override { return root; }
};

Project automated_mix(SessionFileLayout& grid, bool master, bool silent, bool late, int tracks = 1) {
  Project p;
  p.name = "Levels";
  p.tempo = 160;
  p.tracks.resize(tracks);
  if (master) p.mix.master = 0;
  grid.present = true;
  grid.song = {{0, 1, "A"}};
  for (int i = 0; i < tracks; ++i) {
    auto& t = p.tracks[i];
    t.name = "T" + std::to_string(i + 1);
    if (!master) t.level = 0;
    auto& c = p.add_clip(i, 8 * Q);
    auto n = note(0, 60 + i, Q);
    n.id = c.next_note_id++;
    c.notes.push_back(n);
    n.id = c.next_note_id++;
    n.start = 4 * Q;
    c.notes.push_back(n);
    Lane gain;
    gain.param = master ? kParamMasterLevel : kParamLevel;
    if (late) { gain.set_point(0, 0); gain.set_point(4 * Q - 1, 0); }
    gain.set_point(late ? 4 * Q : 0, silent ? 0.f : .8f);
    c.lanes.push_back(gain);
    t.arrangement.push_back({0, c.id, 0, c.length});
    grid.tracks[i][0] = {c.id, false};
  }
  return p;
}

void automated_exports(bool master, bool silent, bool late) {
  Temp root;
  CHECK(root.fd >= 0);
  if (root.fd < 0) return;
  RenderHost h;
  h.root = root.fd;
  SessionFileLayout grid;
  auto p = automated_mix(grid, master, silent, late);
  h.files[App::kAutosaveName] = save_project(p, &grid);
  App a(h, true);
  CHECK(a.start());
  CHECK(a.project().name == "Levels");
  CHECK(a.render_song_to_wav() == !silent);
  const auto base = root.path + "/renders/";
  CHECK(std::filesystem::exists(base + "Levels.wav") == !silent);
  if (silent) CHECK(a.message_text().find("Silent") != std::string::npos);
  Canvas canvas;
  canvas.resize(1024, 768);
  auto frame = [&](uint32_t held = 0) {
    InputState i;
    i.held = held;
    h.advance_ms(16);
    CHECK(a.frame(i, canvas));
    std::array<float, 1024> pcm{};
    h.audio_cb(h.audio_user, pcm.data(), 512);
  };
  auto tap = [&](uint32_t key) { frame(key); frame(); frame(); };
  auto choose = [&](const std::string& label) {
    for (size_t i = 0; i < a.inspector_fields().size(); ++i)
      if (a.inspector_fields()[i].label == label) { a.select_inspector_row(int(i)); tap(kA); return; }
    std::fprintf(stderr, "Missing %s in %s\n", label.c_str(), a.inspector_title().c_str());
    CHECK(false);
  };
  frame();
  if (a.notice_open()) tap(kB);
  tap(kR2); tap(kX); choose("Song"); tap(kX); choose("Render Song WAV"); choose("Render to WAV");
  for (int i = 0; i < 5000; ++i) {
    const auto& text = a.notice_text();
    if (text.find('%') == std::string::npos && text.find("...") == std::string::npos) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    frame();
  }
  CHECK(std::filesystem::exists(base + "Song Levels.wav") == !silent);
  if (silent) CHECK(a.notice_text().find("Silent") != std::string::npos);
  if (std::filesystem::is_directory(base))
    for (const auto& f : std::filesystem::directory_iterator(base)) CHECK(f.path().extension() == ".wav");
  a.stop();
}

void protected_sets() {
  Temp root;
  CHECK(root.fd >= 0);
  if (root.fd < 0) return;
  RenderHost h;
  h.root = root.fd;
  SessionFileLayout grid;
  auto p = automated_mix(grid, false, false, false, 2);
  h.files[App::kAutosaveName] = save_project(p, &grid);
  App a(h, true);
  CHECK(a.start());
  const auto dir = root.path + "/renders/";
  auto read = [&](const std::string& name) {
    std::ifstream in(dir + name, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
  };
  CHECK(a.render_song_to_wav());
  const auto first = read("Levels.wav");
  CHECK(!first.empty());
  bool complete = false;
  CHECK(a.render_stems(&complete) == 2 && complete);
  const auto old = read("Levels stems/02 T2.wav");
  CHECK(!old.empty());
  a.project().tracks[1].mute = true;
  CHECK(a.render_song_to_wav());
  CHECK(read("Levels.wav") == first && !read("Levels 2.wav").empty() && read("Levels 2.wav") != first);
  CHECK(a.render_stems(&complete) == 1 && complete);
  CHECK(read("Levels stems/02 T2.wav") == old);
  CHECK(!read("Levels stems 2/01 T1.wav").empty());
  CHECK(!std::filesystem::exists(dir + "Levels stems 2/02 T2.wav"));
  const auto manifest = read("Levels stems 2/manifest.txt");
  CHECK(manifest.find("01 T1.wav") != std::string::npos && manifest.find("02 T2.wav") == std::string::npos);
  a.project().tracks[0].mix_group = 1;
  a.project().mix_groups[0].mute = true;
  CHECK(!a.render_song_to_wav() && !std::filesystem::exists(dir + "Levels 3.wav"));
  CHECK(a.render_stems(&complete) == 0 && !complete);
  {
    StemSet abandoned;
    std::string why;
    CHECK(abandoned.begin(h, "Levels stems", why));
    const float pcm[] = {1.f, 1.f, 0.f, .5f};
    const auto wav = encode_wav_float(pcm, 2);
    CHECK(abandoned.write("01 Test.wav", wav, why));
    CHECK(!abandoned.write("01 Test.wav", wav, why));  // partial set must stay invisible
  }
  CHECK(!std::filesystem::exists(dir + "Levels stems 3"));
  for (const auto& f : std::filesystem::directory_iterator(dir)) CHECK(f.path().filename().string().front() != '.');
  CHECK(read("Levels stems/02 T2.wav") == old && read("Levels.wav") == first);
  a.stop();
}

void real_session_outputs() {
  Temp root;
  CHECK(root.fd >= 0);
  if (root.fd < 0) return;
  struct Host : NullPlatform {
    int root = -1;
    int portable_root_fd() const override { return root; }
  } host;
  host.root = root.fd;
  LoopTrace trace;  // Engine retirement callbacks can run inside ~App().
  App app(host, true);
  Canvas canvas;
  canvas.resize(1024, 768);
  Project p;
  p.name = "Live Circle";
  p.tempo = 151;
  p.set_time_signature(7, 8);
  p.tracks.resize(2);
  p.tracks[0].voices = 2;
  p.tracks[0].send_reverb = .45f;
  p.tracks[1].instrument = InstrumentType::Sampler;
  p.tracks[1].sampler.sample = "samples/Beat.wav";
  p.tracks[1].sampler.mode = SamplerMode::Grain;
  p.tracks[1].sampler.grain_position = .78f;
  const auto id = p.add_clip(0, Q).id;
  auto* clip = p.find_clip(id);
  auto n = note(0, kMarker);
  n.id = clip->next_note_id++;
  clip->notes.push_back(n);
  SessionFileLayout grid;
  grid.present = true;
  grid.tracks[0][0] = {id, false};
  host.files[App::kAutosaveName] = save_project(p, &grid);
  const std::string sample = "samples/Beat.wav";
  const float beat[] = {.1f, -.8f, .7f, -.02f, -.3f, .4f};
  const auto sample_bytes = encode_wav16(beat, 3);
  host.files[sample] = sample_bytes;
  std::filesystem::create_directory(root.path + "/samples");
  {
    std::ofstream f(root.path + "/" + sample, std::ios::binary);
    f.write(reinterpret_cast<const char*>(sample_bytes.data()), std::streamsize(sample_bytes.size()));
  }
  CHECK(app.start());
  app.engine().set_observer(&trace);
  std::vector<float> heard;
  const auto frame = [&](uint32_t held = 0) {
    InputState input;
    input.held = held;
    host.advance_ms(16);
    CHECK(app.frame(input, canvas));
    std::array<float, 450> out{};
    host.audio_cb(host.audio_user, out.data(), 225);
    heard.insert(heard.end(), out.begin(), out.end());
  };
  const auto tap = [&](uint32_t button) { frame(button); frame(); };
  const auto press = [&](const char* label) {
    for (size_t i = 0; i < app.inspector_fields().size(); ++i) {
      if (app.inspector_fields()[i].label != label) continue;
      app.select_inspector_row(int(i));
      tap(kA);
      return;
    }
    std::fprintf(stderr, "Missing Session inspector action: %s (panel %s)\n", label, app.inspector_title().c_str());
    CHECK(false);
  };
  const auto wait_portable = [&] {
    for (int i = 0; i < 1000 && app.portable_busy(); ++i) {
      frame();
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(!app.portable_busy());
  };
  const auto menu = [&] { tap(kX); press("Export"); CHECK(app.inspector_title() == "Export Session"); };
  frame();
  // The older Save Portable Copy intentionally associates its new container; the new entry must not.
  CHECK(app.save_portable_copy("Existing"));
  wait_portable();
  PortableBundle existing;
  std::string why;
  CHECK(app.portable_project_name() == "Existing" &&
        portable_open(root.fd, "Existing", false, existing, why));
  auto track = app.project().tracks[0];
  track.level = .62f;
  app.history().change_track(0, track);
  const auto old_bytes = save_project(app.project());
  const auto old_revision = app.history().revision();
  CHECK(app.has_unsaved_changes());

  tap(kR2);
  CHECK(app.view() == App::View::Session);
  menu();
  press("Save next loop WAV");  // stopped: no recording, no written file
  CHECK(!app.capture_saving() && !app.music_capture_claimed());
  tap(kB);
  tap(kL);
  CHECK(app.engine().playing() && app.engine().session_capture(0).run && trace.count == 1);
  const uint64_t run = app.engine().session_capture(0).run;

  menu();
  press("Save next loop WAV");
  CHECK(app.music_capture_claimed());
  const auto wav_path = root.path + "/renders/Live Circle Loop.wav";
  for (int i = 0; i < 800 && app.music_capture_claimed(); ++i) {
    frame();
    if (i % 8 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  CHECK(!app.music_capture_claimed() && std::filesystem::exists(wav_path));
  CHECK(trace.count >= 3 && app.engine().session_capture(0).run == run);
  const uint64_t first = trace.on[1] + Engine::kOutputDelay, end = trace.on[2] + Engine::kOutputDelay;
  std::ifstream f(wav_path, std::ios::binary);
  std::vector<unsigned char> wav((std::istreambuf_iterator<char>(f)), {});
  CHECK(end > first && wav.size() == kCaptureFloatHeaderBytes + (end - first) * 2 * sizeof(float));
  if (end > first && end * 2 <= heard.size() && wav.size() == kCaptureFloatHeaderBytes + (end-first)*8)
    CHECK(!std::memcmp(wav.data() + kCaptureFloatHeaderBytes, heard.data() + 2 * first, size_t(end - first) * 8));

  const auto no_second = root.path + "/renders/Live Circle Loop 2.wav";
  press("Save next loop WAV");
  press("Cancel loop WAV");
  for (int i = 0; i < 300 && app.music_capture_claimed(); ++i) {
    frame();
    if (i % 8 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  CHECK(!app.music_capture_claimed() && !std::filesystem::exists(no_second));
  press("Save editable project");
  tap(kA);  // submit the "Live Circle Copy" name with the D-pad editor while Session is playing
  wait_portable();
  PortableBundle copy, still_existing;
  CHECK(portable_open(root.fd, "Live Circle Copy", false, copy, why));
  CHECK(portable_open(root.fd, "Existing", false, still_existing, why));
  CHECK(still_existing.manifest.generation == existing.manifest.generation);
  CHECK(copy.blobs.size() == 1 && copy.blobs.front().bytes == sample_bytes);
  CHECK(app.portable_project_name() == "Existing" && app.has_unsaved_changes() &&
        app.history().revision() == old_revision && save_project(app.project()) == old_bytes &&
        app.engine().playing() && app.engine().session_capture(0).run == run);
  // Actually reopen the new immutable bundle, including its asset resolver and Session layout.
  CHECK(app.open_portable_project("Live Circle Copy"));
  wait_portable();
  CHECK(app.portable_project_name() == "Live Circle Copy" && !app.has_unsaved_changes() &&
        app.project().tracks[0].level == .62f &&
        app.project().tracks[1].sampler.sample.rfind("assets/", 0) == 0 &&
        app.project().tracks[1].sampler.mode == SamplerMode::Grain &&
        app.project().tracks[1].sampler.grain_position == .78f &&
        app.project().find_clip(id));
  app.stop();
  std::printf("PASS Session X > Export, exact WAV, cancel, detached portable with asset reopen\n");
}
}  // namespace

int main() {
  exact_pcm(true, 113, 0);
  exact_pcm(false, 197, 0);
  exact_limit_and_edge_admission();
  failures_are_not_short_wavs();
  safe_wav_destination();
  automated_exports(false, false, false);
  automated_exports(true, false, false);
  automated_exports(false, false, true);
  automated_exports(true, true, false);
  protected_sets();
  real_session_outputs();
  if (failures) std::fprintf(stderr, "%d failures\n", failures);
  else std::puts("Loop export Engine/PCM/storage checks passed");
  return failures ? 1 : 0;
}
