#include "app/App.h"
#include "model/ProjectFile.h"
#include "model/PortableProject.h"
#include "platform/PortableStore.h"
#include "platform/null/NullPlatform.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <new>
#include <sys/file.h>
#include <thread>
#include <tuple>
#include <unistd.h>
#include <vector>

namespace {
struct HeapCalls { unsigned allocated = 0, freed = 0; };
thread_local HeapCalls* callback_heap = nullptr;
}

void* operator new(size_t bytes) {
  if (void* ptr = std::malloc(bytes ? bytes : 1)) {
    if (callback_heap) ++callback_heap->allocated;
    return ptr;
  }
  throw std::bad_alloc();
}
void operator delete(void* ptr) noexcept {
  if (ptr && callback_heap) ++callback_heap->freed;
  std::free(ptr);
}
void* operator new[](size_t bytes) { return ::operator new(bytes); }
void operator delete[](void* ptr) noexcept { ::operator delete(ptr); }
void operator delete(void* ptr, size_t) noexcept { ::operator delete(ptr); }
void operator delete[](void* ptr, size_t) noexcept { ::operator delete(ptr); }

namespace {
using namespace twill;
using Action = Engine::SessionAction;
using Quantization = Engine::SessionQuantization;
using Result = Engine::SessionResult;
using Event = Engine::SessionEvent;
constexpr Tick Q = kTicksPerQuarter;
int failures = 0;
#define CHECK(condition) do { if (!(condition)) { \
  std::printf("FAIL line %d: %s\n", __LINE__, #condition); ++failures; \
} } while (false)

Note note(Tick start, uint8_t pitch, Tick gate) {
  Note n;
  n.start = start;
  n.pitch = pitch;
  n.length = gate;
  return n;
}

Project project(bool midi = false) {
  Project p;
  p.tempo = 120;
  p.loop = true;
  p.loop_end = 8 * Q;
  for (int i = 0; i < 2; ++i) {
    auto& t = p.tracks.emplace_back();
    t.name = "Same name";
    t.voices = 4;
    t.macro.timbre = 0.1f;
    if (midi) t.instrument = InstrumentType::MidiOut;
    t.midi_channel = 2 + i;
    t.midi_cc[0] = 74;
    t.midi_cc[1] = 1;
    auto& clip = p.add_clip(i, 2 * Q);
    t.arrangement.push_back({0, clip.id, 0, 2 * Q});
    clip.notes = {note(0, uint8_t(60 + i * 7), Q / 2), note(Q, uint8_t(62 + i * 7), Q / 2)};
    if (i == 0 && !midi) {
      clip.lanes = {{kParamTimbre, {{0, 0.4f}}}, {kParamLevel, {{Q / 2, 0.2f}, {3 * Q / 2, 0.8f}}},
                    {kParamMasterLevel, {{0, 0.6f}}}};
      clip.notes[0].set_lock(kParamTimbre, 0.9f);
    }
    if (i == 0 && midi) {
      clip.lanes = {{kParamMidiCcA, {{0, 20}, {Q, 100}}}, {kParamMidiCcB, {{0, 42}}}};
      clip.notes[0].set_lock(kParamMidiCcA, 10);
    }
  }
  auto& other = p.add_clip(0, 2 * Q);
  other.notes = {note(0, 75, 3 * Q), note(Q, 77, Q)};
  p.tracks[0].arrangement.push_back({4 * Q, other.id, 0, 2 * Q});
  return p;
}

struct Trace : Engine::Observer {
  struct On { int track; int pitch; uint64_t sample; };
  std::array<On, 256> on{};
  std::vector<Event> storage = std::vector<Event>(150000);
  size_t count = 0, count_on = 0;
  bool overflow = false;
  void note_on(int track, uint8_t pitch, uint64_t sample, const MacroParams&) override {
    if (count_on < on.size()) on[count_on++] = {track, pitch, sample};
    else overflow = true;
  }
  void session_event(const Event& event) override {
    if (count < storage.size()) storage[count++] = event;
    else overflow = true;
  }
  auto begin() const { return storage.begin(); }
  auto end() const { return storage.begin() + count; }
};

struct Rig {
  Project p;
  SessionGrid model;
  Trace trace;
  Engine engine{16};
  uint64_t version = 0, samples = 0;
  int frames = 256;
  Rig(bool midi = false, int block = 256, int helpers = 0, float tempo = 120, int beats = 4, int unit = 4)
      : p(project(midi)), frames(block) {
    p.tempo = tempo;
    p.set_time_signature(beats, unit);
    model.install(p);
    model.refresh(p, 8);
    CHECK(model.bind(p, 0, 0, p.clips[0].id));
    CHECK(model.bind(p, 0, 1, p.clips[1].id));
    CHECK(model.bind(p, 1, 0, p.clips[2].id));
    engine.start_workers(helpers);
    engine.set_observer(&trace);
    publish();
  }
  void publish() {
    auto snap = build_snapshot(p, 8, ++version);
    project_session(*snap, p, model);
    CHECK(engine.submit(std::move(snap)));
    render(12);
  }
  void render(int n) {
    std::array<float, 2 * 700> output{};
    while (n > 0) {
      const int chunk = std::min(n, frames);
      HeapCalls heap;
      callback_heap = &heap;
      engine.render(output.data(), chunk);
      callback_heap = nullptr;
      CHECK(heap.allocated == 0 && heap.freed == 0);
      samples += chunk;
      n -= chunk;
    }
  }
  uint64_t send(Action action, int scene = 1, int col = 0,
                Quantization quantization = Quantization::OneBar, bool immediate = false) {
    const auto seq = engine.request_session({action, model.epoch, version, model.generation,
                                             model.columns[col].track, model.scenes[scene - 1],
                                             immediate, false, quantization});
    CHECK(seq != 0);
    return seq;
  }
  Result result() const { return Engine::reply_result(engine.session_reply()); }
  void enter() {
    send(Action::Enter);
    render(12);
    CHECK(engine.session_mode() && result() == Result::Applied);
  }
  void stop() {
    engine.stop();
    render(12);
    CHECK(!engine.playing() && engine.session_state(0).active == -1);
  }
};

bool projection(const Trace& trace, Event::Kind kind, int id, uint32_t clip, double local, float value) {
  return std::any_of(trace.begin(), trace.end(), [&](const auto& e) {
    return e.kind == kind && e.id == id && e.clip == clip && std::abs(e.local - local) < 1e-5 &&
        std::abs(e.value - value) < 1e-5f;
  });
}

void quantization(int block, float tempo, int beats, int unit) {
  Rig r(false, block, 0, tempo, beats, unit);
  r.enter();
  r.send(Action::LaunchSlot, 2, 1);
  r.render(12);
  CHECK(r.result() == Result::Empty && !r.engine.playing());
  const uint64_t start = r.samples;
  r.send(Action::LaunchScene);
  r.render(12);
  CHECK(r.engine.playing() && r.engine.session_state(0).active == 0 && r.engine.session_state(1).active == 0);
  const int ticks = r.p.bar_ticks();
  CHECK(ticks == (beats == 7 ? 3360 : 3840));
  const double ideal = start + double(ticks) * 60 * Engine::kSampleRate / (tempo * Q);
  const uint64_t due = uint64_t(std::ceil(ideal / Engine::kSubBlock - 1e-10)) * Engine::kSubBlock;
  const auto queued = r.send(Action::LaunchScene, 2);
  r.render(int(due - r.samples));
  CHECK(r.engine.session_state(0).active == 0 && r.engine.session_state(0).queued == 1);
  r.engine.locate(0);
  r.render(12);
  const auto match = std::find_if(r.trace.begin(), r.trace.end(), [&](const auto& e) {
    return e.kind == Event::Switch && e.sequence == queued;
  });
  CHECK(match != r.trace.end());
  if (match != r.trace.end()) {
    CHECK(match->clip == r.p.clips[2].id && match->sample == due);
    CHECK(match->sample >= ideal - 1e-8 && match->sample - ideal < 12);
    std::printf("S2 meter=%d/%d frames=%d ideal=%.6f actual=%llu local=%.5f\n",
                beats, unit, block, ideal, static_cast<unsigned long long>(match->sample), match->local);
  }
  CHECK(r.engine.session_state(0).active == 1 && r.engine.session_state(1).active == 0);
  CHECK(std::none_of(r.trace.begin(), r.trace.end(), [&](const auto& e) {
    return e.kind == Event::On && e.clip == r.p.clips[2].id && e.sample < due;
  }));
  r.send(Action::Exit);
  r.render(12);
  CHECK(r.result() == Result::Busy && r.engine.session_mode());
  r.stop();
  r.send(Action::Exit);
  r.render(12);
  CHECK(!r.engine.session_mode());
  CHECK(!r.trace.overflow);
}

void repeated_boundary_after_deadline() {
  Rig r(true, 700, 0, 123, 7, 8);
  r.enter();
  const uint64_t start = r.samples;
  r.send(Action::LaunchSlot);
  r.render(12);
  const double bar_samples = double(r.p.bar_ticks()) * 60 * Engine::kSampleRate / (r.p.tempo * Q);
  // First let bar one run. Every following request arrives just after its
  // preceding boundary has executed and must use the next ideal bar.
  const auto aligned = [](double sample) { return uint64_t(std::ceil(sample / 12 - 1e-10)) * 12; };
  r.render(int(aligned(start + bar_samples) + 12 - r.samples));
  for (unsigned bar = 2; bar <= 6; ++bar) {
    const auto seq = r.send(Action::LaunchSlot);
    const double ideal = start + bar * bar_samples;
    r.render(int(aligned(ideal) + 12 - r.samples));
    const auto event = std::find_if(r.trace.begin(), r.trace.end(), [&](const Event& e) {
      return e.kind == Event::Switch && e.sequence == seq;
    });
    CHECK(event != r.trace.end());
    if (event != r.trace.end()) {
      CHECK(event->sample == aligned(ideal));
      std::printf("S2 late request bar=%u ideal=%.6f actual=%llu\n", bar, ideal,
                  static_cast<unsigned long long>(event->sample));
    }
  }
  CHECK(!r.trace.overflow);
}

void launch_quantization_choices() {
  // 7/8 at a fractional tempo, cutoff on the first scheduler block at or beyond the exact
  // musical grid. The 4-bar cue crosses an Arrangement loop wrap without resetting its phase.
  for (auto value : {Quantization::OneBar, Quantization::TwoBars, Quantization::FourBars}) {
    for (bool scene : {false, true}) {
      Rig r(true, 317, 0, 123, 7, 8);
      CHECK(r.model.set_stop(r.p, 1, 1));
      r.publish();
      r.enter();
      const uint64_t start = r.samples;
      r.send(Action::LaunchScene, 1, 0, value);
      r.render(12);
      CHECK(r.engine.session_state(0).active == 0 && r.engine.session_state(1).active == 0);
      const auto sequence = r.send(scene ? Action::LaunchScene : Action::LaunchSlot, 2, 0, value);
      const double bar_frames = double(r.p.bar_ticks()) * 60 * Engine::kSampleRate / (r.p.tempo * Q);
      const double ideal = start + int(value) * bar_frames;
      const uint64_t due = uint64_t(std::ceil(ideal / 12 - 1e-10)) * 12;
      r.render(int(due - r.samples));
      CHECK(r.engine.playing() && r.engine.session_state(0).active == 0);
      CHECK(r.engine.session_state(0).queued == 1 && r.engine.session_state(1).active == 0);
      CHECK(std::none_of(r.trace.begin(), r.trace.end(), [&](const Event& e) {
        return e.kind == Event::Switch && e.sequence == sequence;
      }));
      r.render(12);
      const auto event = std::find_if(r.trace.begin(), r.trace.end(), [&](const Event& e) {
        return e.kind == Event::Switch && e.sequence == sequence;
      });
      CHECK(event != r.trace.end());
      if (event != r.trace.end()) CHECK(event->sample == due && event->clip == r.p.clips[2].id);
      CHECK(r.engine.session_state(0).active == 1);
      CHECK(r.engine.session_state(1).muted == scene);
      CHECK(!r.trace.overflow);
    }
  }

  Rig before(true, 317);
  const Tick half_bar = before.p.bar_ticks() / 2;
  before.engine.locate(half_bar);
  before.render(12);
  const uint64_t origin = before.samples;
  before.send(Action::LaunchSlot, 2, 0, Quantization::TwoBars);
  const uint64_t edge = origin + 144000;  // (2 bars - 1/2 bar) at 120 BPM in 4/4
  before.render(int(edge - before.samples));
  CHECK(before.engine.playing() && before.engine.session_state(0).queued == 1);
  CHECK(before.engine.session_state(0).active < 0);
  before.render(12);
  CHECK(before.engine.session_state(0).active == 1);
  before.send(Action::LaunchSlot, 1, 0, Quantization::FourBars, true);
  before.render(12);
  CHECK(before.engine.session_state(0).active == 0);  // explicit immediate override

  before.send(Action::StopTrack, 1, 0, Quantization::FourBars);
  before.render(int(edge + 96000 - before.samples));
  CHECK(before.engine.session_state(0).active == 0 && !before.engine.session_state(0).muted);
  before.render(12);
  CHECK(before.engine.playing() && before.engine.session_state(0).muted);
  before.send(Action::ReturnTrack, 1, 0, Quantization::FourBars);
  before.render(int(edge + 192000 - before.samples));
  CHECK(before.engine.session_state(0).muted);
  before.render(12);
  CHECK(before.engine.playing() && !before.engine.session_state(0).muted && !before.engine.session_mode());
  CHECK(!before.trace.overflow);

  Rig song(true, 317);
  song.model.song = {{song.model.scenes[0], 1, {}}, {song.model.scenes[1], 1, {}}};
  ++song.model.generation;
  song.publish();
  song.enter();
  song.send(Action::StartSong, 1, 0, Quantization::FourBars);
  song.render(96000);
  CHECK(song.engine.song_state().active && song.engine.song_state().entry == 0);
  song.render(12);
  CHECK(song.engine.song_state().active && song.engine.song_state().entry == 1);
  song.render(96000);
  CHECK(!song.engine.song_state().active && !song.engine.playing());
  CHECK(!song.trace.overflow);  // explicit one-bar Song sections did not inherit manual four-bar quantization
}

void atomic_scenes() {
  for (bool scene_last : {false, true}) {
    Rig r;
    CHECK(r.model.set_stop(r.p, 1, 1));
    r.publish();
    r.enter();
    if (scene_last) {
      r.send(Action::LaunchSlot, 1, 1);
      r.send(Action::LaunchScene, 2);
    } else {
      r.send(Action::LaunchScene, 2);
      r.send(Action::LaunchSlot, 1, 1);
    }
    r.render(12);
    CHECK(r.engine.session_state(0).active == 1);
    CHECK(r.engine.session_state(1).active == (scene_last ? -1 : 0));
  }
  Rig r;
  r.model.columns[0].clips[1] = 999999;  // deliberate hanging binding
  ++r.model.generation;
  r.publish();
  r.enter();
  r.send(Action::LaunchScene, 2);
  r.render(12);
  CHECK(!r.engine.playing() && r.result() == Result::Invalid);
  CHECK(r.model.bind(r.p, 1, 0, 0));
  r.publish();
  r.send(Action::LaunchScene, 2);
  r.render(12);
  CHECK(!r.engine.playing() && r.result() == Result::Empty);
  r.send(Action::LaunchScene, 1);
  r.render(12);
  r.send(Action::LaunchScene, 2);
  r.render(96000);
  CHECK(r.result() == Result::Empty && r.engine.playing());
  CHECK(r.engine.session_state(0).active == 0 && r.engine.session_state(1).active == 0);
  r.stop();
}

void identity() {
  Rig r;
  const uint64_t left = r.model.columns[0].track, right = r.model.columns[1].track;
  const auto source = r.p.clips[0].id;
  auto saved = save_project(r.p);
  EditHistory history(r.p);
  auto placements = r.p.tracks[0].arrangement;
  placements.push_back({10 * Q, source, 0, 2 * Q});
  history.set_arrangement(0, placements);
  CHECK(r.model.bind(r.p, 1, 0, source));
  placements.erase(placements.begin());
  history.set_arrangement(0, placements);
  CHECK(r.model.columns[0].clips[0] == source && r.model.columns[0].clips[1] == source);
  const Engine::SessionRequest stale{Action::LaunchSlot, r.model.epoch, r.version, r.model.generation, left, 1};
  history.move_track(0, 1);
  r.model.refresh(r.p, 8);
  CHECK(r.model.columns[0].track == right && r.model.columns[1].track == left);
  CHECK(r.model.columns[1].clips[0] == source);
  CHECK(history.undo());
  r.model.refresh(r.p, 8);
  CHECK(r.model.columns[0].track == left);
  CHECK(history.redo());
  r.model.refresh(r.p, 8);
  CHECK(r.model.columns[1].track == left);
  r.publish();
  r.enter();
  CHECK(r.engine.request_session(stale));
  r.render(12);
  CHECK(r.result() == Result::Stale);
  r.send(Action::LaunchSlot, 1, 1);
  r.render(12);
  // After moving the track, its Session slot still launches the same clip. The other
  // track keeps its Arrangement placement. Neither note may move or fire twice.
  CHECK(r.trace.count_on == 2);
  const auto heard = [&](int track, int pitch) {
    return std::count_if(r.trace.on.begin(), r.trace.on.begin() + r.trace.count_on,
                         [&](const auto& n) { return n.track == track && n.pitch == pitch; });
  };
  CHECK(heard(1, 60) == 1 && heard(0, 67) == 1);
  CHECK(std::count_if(r.trace.begin(), r.trace.end(), [&](const Event& e) {
    return e.kind == Event::On && e.track == left && e.clip == source && e.id == 60;
  }) == 1);
  CHECK(r.engine.session_state(1).active == 0);
  CHECK(r.engine.session_state(0).active == -1 && !r.engine.session_state(0).muted);
  r.stop();

  const uint64_t old_scene = r.model.scenes[1];
  r.model.replace_scene(1);
  CHECK(r.model.scenes[1] != old_scene && r.model.columns[1].clips[1] == 0);
  const uint32_t created = history.add_clip(1, Q, 24 * Q);
  CHECK(created != 0 && r.model.bind(r.p, 1, 1, created));
  CHECK(history.undo_removes_session_clip(r.model));
  CHECK(r.model.bind(r.p, 1, 1, 0));
  CHECK(!history.undo_removes_session_clip(r.model) && history.undo());
  CHECK(!r.p.find_clip(created));
  const Track restore = r.p.tracks[1];
  r.p.tracks.erase(r.p.tracks.begin() + 1);
  r.p.tracks.emplace_back();
  r.model.refresh(r.p, 8);
  CHECK(r.model.columns[1].track != left && r.model.columns[1].clips[0] == 0);
  r.p.tracks[1] = restore;
  r.model.refresh(r.p, 8);
  CHECK(r.model.columns[1].track == left && r.model.columns[1].clips[0] == source);

  history.clear_track(1);
  r.model.refresh(r.p, 8);
  CHECK(r.model.columns[1].track == left && r.model.columns[1].clips[0] == 0);
  CHECK(history.undo());
  r.model.refresh(r.p, 8);
  CHECK(r.model.columns[1].track == left && r.model.columns[1].clips[0] == 0);
  r.p.tracks.erase(r.p.tracks.begin() + 1);
  r.p.tracks.emplace_back();
  r.model.refresh(r.p, 8);
  CHECK(r.model.columns[1].track != left && r.model.columns[1].clips[0] == 0);
  std::string error;
  CHECK(load_project(saved.data(), saved.size(), r.p, error));
  r.model.install(r.p);
  r.model.refresh(r.p, 8);
  CHECK(r.model.epoch != stale.epoch && r.model.columns[0].clips[0] == 0);
  r.publish();
  r.enter();
  CHECK(r.engine.request_session(stale));
  r.render(12);
  CHECK(r.result() == Result::Stale);
}

void layer_equivalence() {
  Rig r;
  r.enter();
  const uint64_t start = r.samples;
  r.send(Action::LaunchScene);
  r.render(97000);
  CHECK(r.trace.count_on >= 8);
  const uint32_t a = r.p.clips[0].id;
  CHECK(projection(r.trace, Event::Lane, kParamLevel, a, 0, 0.2f));
  CHECK(projection(r.trace, Event::Lane, kParamLevel, a, Q, 0.5f));
  CHECK(projection(r.trace, Event::Lane, kParamLevel, a, 3 * Q / 2, 0.8f));
  CHECK(projection(r.trace, Event::Parameter, kParamTimbre, a, 0, 0.9f));
  CHECK(projection(r.trace, Event::Parameter, kParamTimbre, a, Q, 0.4f));
  CHECK(projection(r.trace, Event::Parameter, kParamLevel, a, Q, 0.5f));
  CHECK(projection(r.trace, Event::Parameter, kParamMasterLevel, a, 0, 0.6f));
  CHECK(std::none_of(r.trace.begin(), r.trace.end(), [](const auto& e) { return e.kind == Event::On && e.id == 75; }));
  for (size_t i = 0; i < 4; ++i) {
    constexpr std::array<int, 4> pitches{60, 67, 62, 69};
    CHECK(r.trace.on[i].pitch == pitches[i] && r.trace.on[i].sample == start + (i < 2 ? 0 : 24000));
  }
  Trace arrangement;
  Engine original(16);
  original.set_observer(&arrangement);
  CHECK(original.submit(build_snapshot(r.p, 8, 1)));
  original.play();
  std::array<float, 2 * 256> scratch{};
  for (int done = 0; done < 48000; done += 256) original.render(scratch.data(), std::min(256, 48000 - done));
  CHECK(arrangement.count_on == 4);
  for (size_t i = 0; i < 4; ++i)
    CHECK(r.trace.on[i].pitch == arrangement.on[i].pitch &&
          r.trace.on[i].sample - start == arrangement.on[i].sample);
  CHECK(!r.trace.overflow);
  r.stop();
  // This fixture compares timbre/automation at an immediate new source's local zero,
  // not the manual quantizer (a stopped mid-bar cursor now queues the next edge).
  r.send(Action::LaunchSlot, 2, 0, Quantization::OneBar, true);
  r.render(12);
  CHECK(projection(r.trace, Event::Parameter, kParamTimbre, r.p.clips[2].id, 0, 0.1f));
  CHECK(projection(r.trace, Event::Parameter, kParamMasterLevel, r.p.clips[2].id, 0, 1.0f));
  r.stop();
  for (const auto& e : r.trace)
    if (e.kind == Event::On) {
      const auto count = std::count_if(r.trace.begin(), r.trace.end(), [&](const auto& match) {
        return match.kind == Event::Off && match.run == e.run && match.occurrence == e.occurrence &&
            match.track == e.track && match.id == e.id;
      });
      CHECK(e.occurrence && count == 1);
    }
  for (const auto& e : r.trace)
    if ((e.kind == Event::On || e.kind == Event::Off) && e.track == r.model.columns[0].track)
      std::printf("S8 note %s epoch=%llu version=%llu track=%llu clip=%u run=%llu occurrence=%llu sample=%llu pitch=%d\n",
          e.kind == Event::On ? "on" : "off", static_cast<unsigned long long>(e.epoch),
          static_cast<unsigned long long>(e.version), static_cast<unsigned long long>(e.track), e.clip,
          static_cast<unsigned long long>(e.run), static_cast<unsigned long long>(e.occurrence),
          static_cast<unsigned long long>(e.sample), e.id);
}

void midi_layers() {
  Rig r(true);
  r.enter();
  r.send(Action::LaunchSlot);
  r.render(256);
  std::vector<Engine::MidiEvent> events;
  const auto drain = [&] {
    Engine::MidiEvent event;
    while (r.engine.pop_midi_out(event))
      if (event.kind != Engine::MidiEvent::Anchor) events.push_back(event);
  };
  drain();
  // Same-wire order matters for the lock; the other track's Arrangement note may interleave.
  std::vector<MidiMessage> session;
  for (const auto& e : events) if (e.m.channel() == 2) session.push_back(e.m);
  CHECK(events.size() == 4);
  CHECK(std::count_if(events.begin(), events.end(), [](const auto& e) {
    return e.m.status == 0x93 && e.m.data1 == 67 && e.m.data2 == 100;
  }) == 1);
  CHECK(session.size() == 3);
  if (session.size() == 3) {
    CHECK(session[0].status == 0xB2 && session[0].data1 == 74 && session[0].data2 == 10);
    CHECK(session[1].status == 0x92 && session[1].data1 == 60 && session[1].data2 == 100);
    CHECK(session[2].status == 0xB2 && session[2].data1 == 1 && session[2].data2 == 42);
  }
  r.render(13000);
  drain();
  const auto off = std::find_if(events.begin(), events.end(), [](const auto& e) {
    return e.m.channel() == 2 && e.m.data1 == 60 && e.m.is_note_off();
  });
  CHECK(std::count_if(events.begin(), events.end(), [](const auto& e) {
    return e.m.channel() == 3 && e.m.data1 == 67 && e.m.is_note_off();
  }) == 1);
  CHECK(off != events.end());
  CHECK(off != events.end() && std::any_of(off, events.end(), [](const auto& e) {
    return e.m.status == 0xB2 && e.m.data1 == 74 && e.m.data2 >= 60;
  }));
  CHECK(std::count_if(events.begin(), events.end(), [](const auto& e) {
    return e.m.status == 0xB2 && e.m.data1 == 1;
  }) == 1);
  r.send(Action::StopTrack);
  r.render(85000);
  CHECK(r.engine.playing() && r.engine.session_state(0).active == -1);
  r.stop();

  Rig conflict(true);
  conflict.p.tracks[1].midi_channel = 2;
  conflict.p.clips[1].lanes = {{kParamMidiCcA, {{0, 4}}}};
  conflict.publish();
  conflict.enter();
  conflict.send(Action::LaunchScene);
  conflict.render(12);
  CHECK(conflict.result() == Result::Conflict && !conflict.engine.playing());
}

void aligned_mode_comparison() {
  for (bool midi : {false, true}) {
    Rig r(midi);
    if (midi) r.p.clips[0].lanes[0].points = {{0, 30}};
    else r.p.clips[0].lanes[1].points = {{0, 0.5f}};
    r.publish();
    r.enter();
    const uint64_t lead = r.samples;
    Engine old(16);
    CHECK(old.submit(build_snapshot(r.p, 8, 1)));
    std::array<float, 2 * Engine::kSubBlock> muted{};
    for (uint64_t sample = 0; sample < lead; sample += Engine::kSubBlock)
      old.render(muted.data(), Engine::kSubBlock);
    old.play();
    r.send(Action::LaunchScene);
    constexpr int frames = 48000;
    std::vector<float> arrangement(2 * frames), session(2 * frames);
    using Wire = std::tuple<uint64_t, int, int, int>;
    std::vector<Wire> old_wire, session_wire;
    const auto drain = [](Engine& from, std::vector<Wire>& into, uint64_t origin) {
      Engine::MidiEvent event;
      while (from.pop_midi_out(event))
        if (event.kind != Engine::MidiEvent::Anchor)
          into.emplace_back(event.sample - origin, event.m.status, event.m.data1, event.m.data2);
    };
    for (int offset = 0; offset < frames; offset += 256) {
      const int count = std::min(256, frames - offset);
      old.render(arrangement.data() + 2 * offset, count);
      r.engine.render(session.data() + 2 * offset, count);
      drain(old, old_wire, lead);
      drain(r.engine, session_wire, lead);
    }
    if (midi) {
      CHECK(!old_wire.empty() && old_wire == session_wire);
      std::printf("S8 aligned Arrangement/Session virtual events=%zu equal=%d\n",
                  old_wire.size(), old_wire == session_wire);
    } else {
      const auto diff = std::mismatch(arrangement.begin(), arrangement.end(), session.begin());
      CHECK(std::any_of(arrangement.begin(), arrangement.end(), [](float x) { return x != 0; }));
      if (diff.first != arrangement.end()) {
        double max_error = 0, energy = 0, error = 0;
        for (size_t i = 0; i < arrangement.size(); ++i) {
          const double d = double(session[i]) - arrangement[i];
          max_error = std::max(max_error, std::abs(d));
          energy += arrangement[i] * arrangement[i];
          error += d * d;
        }
        std::printf("S8 PCM difference first=%td max=%g relative_db=%g\n",
                    diff.first - arrangement.begin(), max_error, 10 * std::log10(error / energy));
      }
      CHECK(diff.first == arrangement.end());
      std::printf("S8 aligned Arrangement/Session PCM samples=%zu equal=%d\n",
                  arrangement.size(), diff.first == arrangement.end());
    }
  }
}

void independent_live_owner() {
  Rig r(true);
  r.enter();
  const auto notes = [&] {
    std::vector<MidiMessage> result;
    Engine::MidiEvent event;
    while (r.engine.pop_midi_out(event))
      if (event.kind != Engine::MidiEvent::Anchor && (event.m.is_note_on() || event.m.is_note_off()))
        result.push_back(event.m);
    return result;
  };
  r.engine.live_note(0, 60, 100);
  r.send(Action::LaunchSlot);
  r.render(12);
  auto audible = notes();
  // Live + Session share the same physical ch2/C4; Arrangement's ch3/G4 is independent.
  const auto ons = [&](int channel, int pitch) {
    return std::count_if(audible.begin(), audible.end(), [&](const auto& m) {
      return m.is_note_on() && m.channel() == channel && m.data1 == pitch && m.data2 == 100;
    });
  };
  CHECK(audible.size() == 2 && ons(2, 60) == 1 && ons(3, 67) == 1);
  r.send(Action::StopTrack);
  r.render(96000);
  audible = notes();
  CHECK(std::none_of(audible.begin(), audible.end(), [](const auto& m) {
    return m.channel() == 2 && m.data1 == 60 && m.is_note_off();
  }));
  CHECK(std::count_if(audible.begin(), audible.end(), [](const auto& m) {
    return m.channel() == 3 && m.data1 == 67 && m.is_note_off();
  }) == 1);
  CHECK(r.engine.playing() && r.engine.session_state(0).muted);
  r.engine.live_note(0, 60, 0);
  r.render(12);
  audible = notes();
  CHECK(audible.size() == 1 && audible[0].is_note_off() &&
        audible[0].channel() == 2 && audible[0].data1 == 60);
  r.stop();
}

void clip_bridge() {
  using View = App::View;
  NullPlatform platform;
  platform.write_file(App::kAutosaveName, save_project(project()));
  App app(platform, true);
  Canvas canvas;
  canvas.resize(1024, 768);
  CHECK(app.start());
  const auto frame = [&](uint32_t buttons) {
    platform.advance_ms(16);
    InputState input;
    input.held = buttons;
    CHECK(app.frame(input, canvas));
    std::array<float, 512> buffer{};
    platform.audio_cb(platform.audio_user, buffer.data(), 256);
  };
  const auto tap = [&](uint32_t buttons) { frame(buttons); frame(0); };
  const auto chord = [&] { frame(kR); frame(kR | kX); frame(kX); frame(0); };
  frame(0);

  // Session -> Session, then independently edit the source after copying.
  tap(kR2);
  CHECK(app.view() == View::Session);
  chord();
  CHECK(app.clip_clipboard_full());
  const ClipId original = app.project().tracks[0].arrangement[0].clip_id;
  const uint8_t velocity = app.project().find_clip(original)->notes.front().velocity;
  Clip changed = *app.project().find_clip(original);
  changed.notes.front().velocity = velocity - 1;
  CHECK(app.history().change_clip(changed));
  tap(kDown);
  tap(kDown);
  chord();
  CHECK(!app.clip_clipboard_full());
  tap(kA);
  CHECK(app.view() == View::PianoRoll);
  const Clip* roll_clip = app.open_clip();
  CHECK(roll_clip && roll_clip->id != original && roll_clip->notes.front().velocity == velocity);

  // Session (via SEQ) -> Arrangement, then Arrangement -> Arrangement.
  chord();
  tap(kR2);  // Sound
  tap(kR2);  // Mixer
  tap(kR2);  // wrap to Arrangement
  CHECK(app.view() == View::Arrangement);
  tap(kRight);
  tap(kRight);
  chord();
  CHECK(!app.clip_clipboard_full());
  CHECK(app.project().tracks[0].arrangement.size() == 3);
  if (app.project().tracks[0].arrangement.size() != 3) return;
  const Placement first_paste = app.project().tracks[0].arrangement.back();
  CHECK(first_paste.start == 8 * Q && first_paste.offset == 0 && first_paste.length == 2 * Q);
  chord();
  tap(kRight);
  chord();
  CHECK(!app.clip_clipboard_full());
  CHECK(app.project().tracks[0].arrangement.size() == 4);
  if (app.project().tracks[0].arrangement.size() != 4) return;
  const Placement second_paste = app.project().tracks[0].arrangement.back();
  CHECK(second_paste.clip_id != first_paste.clip_id && second_paste.start == 12 * Q);

  // Arrangement -> Session, cancel then overwrite, undo and redo without restoring the board.
  chord();
  tap(kR2);
  chord();
  CHECK(app.inspector_open() && app.clip_clipboard_full());
  tap(kA);
  CHECK(!app.inspector_open() && app.clip_clipboard_full());
  chord();
  tap(kDown);
  tap(kA);
  CHECK(!app.clip_clipboard_full());
  CHECK(app.project().find_clip(second_paste.clip_id));
  const size_t after_overwrite = app.project().clips.size();
  tap(kSelect | kB);
  CHECK(!app.clip_clipboard_full() && app.project().clips.size() + 1 == after_overwrite);
  tap(kSelect | kA);
  CHECK(!app.clip_clipboard_full() && app.project().clips.size() == after_overwrite);
  // Copy the distinct clip in row 1, then replace that clipboard with row 2 via the conflict menu.
  tap(kUp);
  chord();
  tap(kDown);
  const auto before_copy = save_project(app.project());
  const auto before_copy_revision = app.history().revision();
  chord();
  CHECK(app.inspector_open() && app.clip_clipboard_full());
  tap(kUp);  // from the default Cancel row to Copy selected clip
  CHECK(app.inspector_fields()[size_t(app.inspector_selection())].label == "Copy selected clip");
  tap(kA);
  CHECK(!app.inspector_open() && app.clip_clipboard_full());
  CHECK(save_project(app.project()) == before_copy && app.history().revision() == before_copy_revision);
  tap(kDown);
  chord();
  CHECK(!app.clip_clipboard_full());
  tap(kA);
  CHECK(app.view() == View::PianoRoll);
  const Clip* copied = app.open_clip();
  CHECK(copied && !copied->notes.empty() && copied->notes.front().pitch == 60);
  app.stop();
}

void arrangement_clip_transaction() {
  auto p = project();
  auto& placements = p.tracks[0].arrangement;
  placements[0].offset = Q / 4;
  const Placement original = placements[0];
  placements[1].clip_id = original.clip_id;
  const Placement shared = placements[1];
  const Clip content = *p.find_clip(original.clip_id);
  EditHistory history(p);
  const auto revision = history.revision();
  CHECK(!history.write_arrangement_clip(0, {Q, 0, 0, Q}, std::nullopt, content));
  CHECK(history.revision() == revision && !history.can_undo() && placements[0] == original);

  const auto fresh = history.write_arrangement_clip(0, original, original, content);
  CHECK(fresh && fresh != original.clip_id);
  CHECK(placements[0] == (Placement{original.start, fresh, original.offset, original.length}));
  CHECK(placements[1] == shared && p.find_clip(original.clip_id));
  CHECK(history.undo());
  CHECK(placements[0] == original && placements[1] == shared && !p.find_clip(fresh));
  CHECK(history.redo());
  CHECK(placements[0].clip_id == fresh && p.find_clip(fresh));
}

void overdub_content() {
  auto p = project(true);
  const Clip original = p.clips.front();
  Clip incoming;
  incoming.length = original.length;
  incoming.notes.push_back(note(Q / 8 + 1, 67, Q / 3));
  incoming.notes[0].velocity = 71;
  incoming.notes[0].set_lock(kParamMidiCcA, 55);
  incoming.lanes.push_back(original.lanes[0]);
  Clip merged;
  CHECK(!merge_clip_content(original, incoming, p.tracks[0], merged));
  CHECK(merged.notes.size() == original.notes.size() + 1);
  if (merged.notes.size() == original.notes.size() + 1) {
    Note expected = incoming.notes[0];
    expected.id = merged.notes[1].id;
    CHECK(merged.notes[1] == expected);
  }
  CHECK(merged.lanes == original.lanes);
  incoming.lanes[0].points[0].value += 1;
  CHECK(merge_clip_content(original, incoming, p.tracks[0], merged));
  incoming.length += Q;
  CHECK(merge_clip_content(original, incoming, p.tracks[0], merged));
}

void ui_launch_quantization() {
  NullPlatform platform;
  const auto project_bytes = save_project(project());
  platform.write_file(App::kAutosaveName, project_bytes);
  {
    App app(platform, true);
    Canvas canvas;
    canvas.resize(1024, 768);
    CHECK(app.start());
    int samples = 0;
    const auto audio = [&](int frames) {
      std::array<float, 512> scratch{};
      while (frames > 0) {
        const int chunk = std::min(frames, 256);
        platform.audio_cb(platform.audio_user, scratch.data(), chunk);
        samples += chunk;
        frames -= chunk;
      }
    };
    const auto frame = [&](uint32_t buttons) {
      InputState input;
      input.held = buttons;
      platform.advance_ms(16);
      CHECK(app.frame(input, canvas));
      audio(256);
    };
    const auto tap = [&](uint32_t buttons) { frame(buttons); frame(0); };
    const auto select_quantization = [&]() -> const InspectorField* {
      tap(kX);
      for (int i = 0; app.inspector_open() && i < int(app.inspector_fields().size()); ++i) {
        const auto& field = app.inspector_fields()[size_t(app.inspector_selection())];
        if (field.label == "Launch & defaults") {
          tap(kA);
          CHECK(app.inspector_title() == "Launch & defaults");
          return &app.inspector_fields().front();
        }
        tap(kDown);
      }
      CHECK(false);  // the real Session menu must contain the preference while stopped and playing
      return nullptr;
    };
    frame(0);
    tap(kR2);
    CHECK(app.view() == App::View::Session);
    if (const auto* field = select_quantization()) CHECK(field->value() == "1 bar");
    tap(kRight);
    tap(kRight);
    if (app.inspector_open()) CHECK(app.inspector_fields()[size_t(app.inspector_selection())].value() == "4 bars");
    tap(kB);
    CHECK(app.inspector_fields()[size_t(app.inspector_selection())].label == "Launch & defaults");
    tap(kB);

    frame(kL);
    const int start = ((samples + 11) / 12) * 12;
    frame(0);
    CHECK(app.engine().playing() && app.engine().session_state(0).active == 0);
    tap(kDown);
    tap(kL);
    CHECK(app.engine().session_state(0).queued == 1);

    if (const auto* field = select_quantization()) CHECK(field->value() == "4 bars");
    tap(kLeft);  // next cues use two bars, the already armed cue must stay on its 4-bar sample
    if (app.inspector_open()) CHECK(app.inspector_fields()[size_t(app.inspector_selection())].value() == "2 bars");
    tap(kB);
    CHECK(app.inspector_open());
    tap(kB);

    const int bar = 96000;  // default 4/4, 120 BPM
    CHECK(samples < start + 2 * bar);
    audio(start + 2 * bar + 12 - samples);
    CHECK(app.engine().session_state(0).active == 0 && app.engine().session_state(0).queued == 1);
    audio(start + 4 * bar - samples);
    CHECK(app.engine().session_state(0).active == 0);
    audio(12);
    CHECK(app.engine().session_state(0).active == 1);
    CHECK(app.engine().session_state(1).active < 0);  // running Arrangement ownership kept

    tap(kUp);
    tap(kStart);  // ordinary Scene uses the same new 2-bar grid as the Clip
    CHECK(app.engine().session_state(0).queued == 0 && app.engine().session_state(1).queued == 0);
    audio(start + 5 * bar + 12 - samples);
    CHECK(app.engine().session_state(0).active == 1 && app.engine().session_state(1).active < 0);
    audio(start + 6 * bar - samples);
    CHECK(app.engine().session_state(0).active == 1);
    audio(12);
    CHECK(app.engine().session_state(0).active == 0 && app.engine().session_state(1).active == 0);
    tap(kR | kStart);
    CHECK(!app.engine().playing());
    CHECK(save_project(app.project()) == project_bytes);
    app.stop();
  }
  App reopened(platform, true);
  CHECK(reopened.start());
  CHECK(reopened.setting("session.launch_bars") == "2" && !reopened.engine().playing());
  reopened.stop();
}

// The production handheld opts in. Exercise both the App gate and the same voice
// workload with and without helpers, including partial 12-sample grids.
void session_voice_parallelism() {
  struct Host : NullPlatform {
    int audio_helper_threads() const override { return 3; }
    bool session_voice_workers() const override { return true; }
  } host;
  {
    host.write_file(App::kAutosaveName, save_project(project()));
    App app(host, true);
    Canvas canvas;
    canvas.resize(1024, 768);
    CHECK(app.start());
    CHECK(app.engine().workers() == 3);
    auto step = [&](uint32_t held) {
      host.set_held(held);
      host.advance_ms(16);
      InputState in;
      host.poll_input(in);
      app.frame(in, canvas);
      std::array<float, 512> scratch{};
      host.audio_cb(host.audio_user, scratch.data(), 256);
    };
    step(0);
    step(kR2);
    step(0);
    CHECK(app.view() == App::View::Session);
    step(kStart);
    step(0);
    for (int i = 0; i < 8; ++i) step(0);
    CHECK(app.engine().session_mode());
    CHECK(app.engine().playing());
    CHECK(app.engine().session_state(0).active == 0);
    CHECK(app.engine().reply_sequence(app.engine().session_reply()) > 0);
    CHECK(Engine::reply_result(app.engine().session_reply()) != Engine::SessionResult::Unavailable);
    step(kR | kStart);
    step(0);
    CHECK(!app.engine().playing());
    app.stop();
  }

  Project p;
  for (int model : {0, 8, 12, 13}) {
    auto& t = p.tracks.emplace_back();
    t.voices = 4;
    t.macro.engine = model;
    t.tone.amp_mode = 1;
    t.tone.release = .8f;
    t.tone.filter = FilterType::LowPass;
    t.tone.drive = .3f;
  }
  auto serial = std::make_unique<Engine>(32, 16);
  auto parallel = std::make_unique<Engine>(32, 16);
  parallel->start_workers(3);
  for (auto* e : {serial.get(), parallel.get()}) CHECK(e->submit(build_snapshot(p, 8, 1)));
  for (int k = 0; k < 64; ++k) {
    if (k % 8 == 1) {
      for (int i = 0; i < 4; ++i) for (int j : {0, 7}) {
        const int note = 48 + i * 3 + j + k / 8;
        for (auto* e : {serial.get(), parallel.get()}) {
          if (k > 1) e->live_note(i, note - 1, 0);
          e->live_note(i, note, 90);
        }
      }
    }
    const int frames = k % 3 == 0 ? 257 : 2048;
    float a[4096], b[4096];
    serial->render(a, frames);
    parallel->render(b, frames);
    CHECK(std::memcmp(a, b, sizeof(float) * 2 * frames) == 0);
    CHECK(serial->active_voices() == parallel->active_voices());
    // The second chord overlaps eight tails. Later steals also render short
    // fades from the reserve pool, which are included in active_voices().
    if (k == 10) CHECK(parallel->active_voices() == 16);
  }
}

void ui_and_pressure() {
  struct Host : NullPlatform {
    int audio_helper_threads() const override { return 3; }  // prototype overrides to zero
  } platform;
  const auto bytes = save_project(project());
  platform.write_file(App::kAutosaveName, bytes);
  App app(platform, true);
  Canvas canvas;
  canvas.resize(1024, 768);
  CHECK(app.start());
  CHECK(app.view() == App::View::Arrangement);
  CHECK(app.engine().workers() == 0);
  int samples = 0;
  const auto audio = [&](int frames) {
    std::array<float, 512> scratch{};
    while (frames > 0) {
      const int chunk = std::min(frames, 256);
      platform.audio_cb(platform.audio_user, scratch.data(), chunk);
      samples += chunk;
      frames -= chunk;
    }
  };
  const auto frame = [&](uint32_t buttons) {
    platform.set_held(buttons);
    platform.advance_ms(16);
    InputState input;
    platform.poll_input(input);
    CHECK(app.frame(input, canvas));
    audio(256);
  };
  const auto tap = [&](uint32_t button) { frame(button); frame(0); };
  frame(0);
  tap(kR2);
  CHECK(app.view() == App::View::Session);
  tap(kDown); tap(kUp);
  CHECK(!app.engine().playing() && !app.engine().session_mode());

  // L1 must still be available for L1+Y while held. A plain tap launches on release.
  const int block = Engine::kSubBlock;
  frame(kL);
  frame(kL);
  CHECK(!app.engine().playing() && !app.engine().session_mode());
  CHECK(app.engine().session_state(0).active == -1 && app.engine().session_state(0).queued == -1);
  const int first_grid = (samples + block - 1) / block * block;
  const int bar_frames = int(std::lround(double(app.project().bar_ticks()) * 60 * Engine::kSampleRate /
                                         (app.project().tempo * Q)));
  frame(0);
  CHECK(app.engine().session_mode() && app.engine().session_state(0).active == 0);
  tap(kDown);
  tap(kL);
  CHECK(app.engine().session_state(0).queued == 1);
  tap(kL);
  CHECK(app.engine().session_state(0).active == 0 && app.engine().session_state(0).queued == -1);
  tap(kR | kR2);
  CHECK(app.view() == App::View::Session && app.engine().session_state(0).active == 1);
  tap(kR | kL);
  const auto stop_pending = [&] {
    const auto s = app.engine().session_state(0);
    return app.engine().playing() && !s.muted && s.active == 1 && s.queued == SessionGrid::kScenes;
  };
  CHECK(stop_pending());
  CHECK(samples < first_grid + bar_frames);
  audio(first_grid + bar_frames - samples);  // up to (not through) the grid where STOP is due
  CHECK(stop_pending());
  audio(block);
  const auto owners = app.engine().session_states();
  CHECK(app.engine().playing() && owners[0].muted && owners[0].active == -1 && owners[0].queued == -1);
  CHECK(!owners[1].muted && owners[1].active == -1 && owners[1].queued == -1);  // still Arrangement

  tap(kL2);
  CHECK(app.view() == App::View::Arrangement && app.engine().playing());
  tap(kR2);
  tap(kUp);
  tap(kStart);
  CHECK(app.engine().session_state(0).queued == 0 && app.engine().session_state(1).queued == 0);
  tap(kR | kStart);
  CHECK(!app.engine().playing() && app.engine().session_state(0).queued == -1);
  CHECK(save_project(app.project()) == bytes);
  CHECK(app.engine().session_mode());
  tap(kX);
  CHECK(app.inspector_open());
  tap(kUp);  // the last row, Return to Arrangement
  tap(kA);
  CHECK(app.view() == App::View::Arrangement && !app.engine().session_mode() && !app.engine().playing());
  tap(kStart);
  CHECK(app.engine().playing() && !app.engine().session_mode());
  tap(kStart);
  CHECK(!app.engine().playing());
  app.stop();
  CHECK(platform.files[App::kAutosaveName] == bytes);
  App reopened(platform, true);
  CHECK(reopened.start());
  CHECK(!reopened.engine().playing() && !reopened.engine().session_mode());
  reopened.stop();

  // Session control runs solely on the audio thread after voice worker jobs join,
  // so parallel voice rendering must support Session entry, launch, playback and stop.
  Rig parallel_session(false, 256, 3);
  parallel_session.send(Action::Enter);
  parallel_session.render(12);
  CHECK(parallel_session.result() == Result::Applied && parallel_session.engine.session_mode());
  parallel_session.send(Action::LaunchScene);
  parallel_session.render(48);
  CHECK(parallel_session.engine.playing() && parallel_session.engine.session_state(0).active == 0);
  parallel_session.engine.stop();
  parallel_session.render(12);
  CHECK(!parallel_session.engine.playing());

  Rig pressure;
  pressure.enter();
  pressure.send(Action::LaunchScene);
  pressure.render(12);
  for (int i = 0; i < 64; ++i) pressure.engine.set_tempo_override(0);
  CHECK(!pressure.engine.request_session({Action::LaunchScene, pressure.model.epoch,
                                         pressure.version, pressure.model.generation, 0, 2}));
  pressure.stop();
}

void ui_performance_brick_keys() {
  NullPlatform platform;
  auto p = project(true);
  p.key = 0;
  p.scale = ScaleType::Major;
  for (auto& clip : p.clips) {
    clip.notes.clear();  // the wire trace below must contain only live pads
    clip.lanes.clear();
  }
  platform.write_file(App::kAutosaveName, save_project(p));
  App app(platform, true);
  Canvas canvas;
  canvas.resize(1024, 768);
  CHECK(app.start());
  const auto audio = [&](int frames) {
    std::array<float, 512> out{};
    while (frames > 0) {
      const int n = std::min(frames, 256);
      platform.audio_cb(platform.audio_user, out.data(), n);
      frames -= n;
    }
  };
  const auto frame = [&](uint32_t keys, bool disconnected = false) {
    InputState input;
    input.held = keys;
    input.input_discontinuity = disconnected;
    platform.advance_ms(16);
    CHECK(app.frame(input, canvas));
    audio(256);
  };
  const auto tap = [&](uint32_t keys) { frame(keys); frame(0); frame(0); };
  const auto chord = [&](Button key) { frame(kL); frame(kL | key); frame(key); frame(0); };
  const auto desired_note = [&](int channel, int pitch) {
    std::vector<MidiMessage> notes;
    for (const auto& m : platform.fake_midi.sent)
      if (m.is_note_on() || m.is_note_off()) notes.push_back(m);
    CHECK(notes.size() == 2);
    if (notes.size() == 2) {
      CHECK(notes[0].is_note_on() && notes[1].is_note_off());
      CHECK(notes[0].channel() == channel && notes[1].channel() == channel);
      CHECK(notes[0].data1 == pitch && notes[1].data1 == pitch);
    }
    platform.fake_midi.sent.clear();
  };
  frame(0);
  tap(kDown);    // the second Arrangement track, not Session's last browsed column
  CHECK(app.track() == 1);
  const auto untouched = save_project(app.project());
  chord(kY);
  CHECK(app.view() == App::View::Arrangement && !app.engine().playing());
  CHECK(save_project(app.project()) == untouched && platform.fake_midi.sent.empty());
  const std::array<Button, 8> keys{kDown, kB, kLeft, kRight, kY, kA, kUp, kX};
  const std::array<int, 8> pitch{60, 62, 64, 65, 67, 69, 71, 72};
  for (size_t i = 0; i < keys.size(); ++i) { tap(keys[i]); desired_note(3, pitch[i]); }

  // Change octave while a pad is sounding. It stays paired with its original Note Off;
  // the octave chord itself cannot emit another note, and plain ↑/↓ remain pads.
  frame(kDown); frame(kDown | kR); frame(kDown | kR | kUp); frame(0); frame(0);
  desired_note(3, 60);
  tap(kDown); desired_note(3, 72);
  tap(kR | kDown);
  CHECK(platform.fake_midi.sent.empty());
  frame(kL); frame(kL | kX); frame(kL); frame(0); frame(0);
  desired_note(3, 72);
  frame(kL); frame(kL, true); frame(0);  // no launch at the end of a disconnected press
  tap(kR2);
  chord(kA);  // arm, not pad 6 or launch
  chord(kB);  // Control, not pad 2 or launch
  CHECK(!app.engine().playing() && platform.fake_midi.sent.empty());
  tap(kLeft); tap(kA); tap(kR2);  // choose and confirm another track, no pad and no launch
  CHECK(!app.engine().playing() && platform.fake_midi.sent.empty());
  tap(kB);  // Control's bare B returns to pads; it cannot sound
  frame(kDown); frame(kDown | kL | kY); frame(0); frame(0);
  desired_note(2, 60);  // physical release after exit must not send a second Off
  CHECK(app.view() == App::View::Arrangement && app.track() == 1);
  CHECK(save_project(app.project()) == untouched && !app.engine().playing());

  tap(kStart);  // start Arrangement normally
  CHECK(app.engine().playing() && !app.engine().session_mode());
  chord(kY);  // neither stop nor hand off the selected track just by opening
  CHECK(app.engine().playing() && !app.engine().session_mode());
  frame(kL);
  CHECK(app.engine().session_state(1).queued == -1);
  frame(0);
  CHECK(app.engine().session_state(1).active == -1 && app.engine().session_state(1).queued == 0);
  tap(kL);  // second tap cancels the same pending cue before it takes over
  CHECK(app.engine().session_state(1).queued == -1);
  chord(kB);  // launch works in Control too; R2 still does not queue a cue
  tap(kR2);
  CHECK(app.engine().session_state(1).queued == -1);
  tap(kL);
  CHECK(app.engine().session_state(1).queued == 0);
  audio(96000);
  const auto stamp = app.engine().session_capture(1);
  CHECK(stamp.clip == p.tracks[1].arrangement.front().clip_id);
  CHECK(app.engine().session_state(0).active == -1 && !app.engine().session_state(0).muted);
  chord(kB); chord(kA);
  tap(kY);  // record degree 5 into the *sounding* Session clip
  const auto* recorded = app.project().find_clip(stamp.clip);
  CHECK(recorded && recorded->notes.size() == 1 && recorded->notes.front().pitch == 67);
  tap(kR | kStart);
  CHECK(!app.engine().playing());
  chord(kY);
  CHECK(app.view() == App::View::Arrangement && app.track() == 1);

  tap(kR2);  // Session maintains its original entrance as well
  CHECK(app.view() == App::View::Session);
  chord(kY); tap(kR2);
  CHECK(!app.engine().playing());
  chord(kY);
  CHECK(app.view() == App::View::Session && !app.inspector_open());
  app.show(App::View::PianoRoll); frame(0); chord(kY);
  CHECK(app.inspector_title() == "Project scale");  // unchanged Roll shortcut
  app.stop();
}

struct SessionScreen {
  NullPlatform platform;
  App app{platform, true};
  Canvas canvas;
  SessionScreen(const Project& p, const SessionFileLayout& layout, int w = 1024, int h = 768, float scale = 2)
      : platform(w, h, scale) {
    CHECK(platform.write_file(App::kAutosaveName, save_project(p, &layout)));
    canvas.resize(w, h);
    CHECK(app.start());
  }
  bool stick_present = false;
  void frame(uint32_t keys = 0, float x = 0.f, float y = 0.f) {
    platform.advance_ms(16);
    InputState input;
    input.held = keys;
    if (stick_present) {
      input.stick_source = 1;
      input.stick_axis_mask = (1u << kStickLX) | (1u << kStickLY);
      input.stick_axes[kStickLX] = x;
      input.stick_axes[kStickLY] = y;
    }
    CHECK(app.frame(input, canvas));
    std::array<float, 512> out{};
    platform.audio_cb(platform.audio_user, out.data(), 256);
  }
  void tap(uint32_t keys) { frame(keys); frame(); }
  int menu_row(const char* text) {
    const auto& fields = app.inspector_fields();
    auto at = std::find_if(fields.begin(), fields.end(), [text](const auto& field) { return field.label == text; });
    CHECK(at != fields.end());
    if (at == fields.end()) return -1;
    app.select_inspector_row(int(at - fields.begin()));
    return int(at - fields.begin());
  }
  std::string menu_value(const char* text) {
    const int row = menu_row(text);
    return row >= 0 ? app.inspector_fields()[size_t(row)].value() : "";
  }
  Rect cell(int row, int col) const {
    const auto r = app.content_rect();
    const int margin = int(app.u(8)), labels = int(app.u(35)), top = int(app.u(65));
    const int w = r.w - 2 * margin - labels, h = r.h - top - margin;
    return {r.x + margin + labels + w * col / 8 + 1, r.y + top + h * row / 8 + 1,
            w * (col+1) / 8 - w * col / 8 - 2, h * (row+1) / 8 - h * row / 8 - 2};
  }
  uint32_t at(int x, int y) const { return canvas.pixels()[y * canvas.stride() + x]; }
  void focused(int row, int col) const {
    const auto r = cell(row, col).inset(std::max(1, int(app.u(1.5f))));
    const int x = r.x + r.w / 2, outer = std::max(2, int(app.u(2)));
    for (int i = 0; i < outer; ++i) CHECK(at(x, r.y + i) == app.theme().text.argb);
    CHECK(at(x, r.bottom() - 1) == app.theme().text.argb);
  }
  void clip_label(int row, int col, int colour, const char*) const {
    const auto& th = app.theme();
    const auto r = cell(row, col).inset(std::max(1, int(app.u(1.5f))));
    const Rect box = r.inset(std::max(2, int(app.u(2))) + std::max(1, int(app.u(1))));
    const uint32_t target_ink = th.track_ink(colour).argb;
    int ink_pixels = 0;
    for (int y = box.y; y < box.bottom(); ++y)
      for (int x = box.x; x < box.right(); ++x)
        if (at(x, y) == target_ink) ++ink_pixels;
    CHECK(ink_pixels > 0);
  }
};

void ui_copy_section_with_trailing_rest() {
  Project p;
  p.tempo = 120;
  p.tracks.resize(1);
  const Tick bar = p.bar_ticks();
  auto& c = p.add_clip(0, bar);
  c.notes = {note(0, 60, Q)};
  c.notes.front().id = c.next_note_id++;
  p.tracks[0].arrangement = {{0, c.id, 0, bar}, {2*bar, c.id, 0, bar}};
  SessionFileLayout layout;
  layout.present = true;
  SessionScreen ui(p, layout);
  ui.frame();
  auto& app = ui.app;
  auto& song = app.project();
  const auto initial = save_project(song);
  auto copy = [&](bool extend, const char* target) {
    ui.tap(kL | kX);
    if (extend && ui.menu_row("Last bar") >= 0) ui.tap(kRight);
    if (ui.menu_row("Copy to end") >= 0) ui.tap(kA);
    CHECK(ui.menu_value("To") == target);
    if (ui.menu_row("Confirm") >= 0) ui.tap(kA);
    CHECK(!app.inspector_open());
  };
  copy(true, "4-5");
  CHECK(song.song_end() == 5*bar);
  const auto first = save_project(song);
  copy(false, "6-7");
  CHECK(song.song_end() == 7*bar);
  const auto second = save_project(song);
  Project loaded;
  std::string error;
  CHECK(load_project(second.data(), second.size(), loaded, error));
  CHECK(loaded.song_end() == 7*bar);
  if (loaded.tracks.size() == 1) {
    const auto& parts = loaded.tracks[0].arrangement;
    CHECK(parts.size() == 6);
    if (parts.size() == 6) for (auto i : {3, 5}) {
      const auto* rest = loaded.find_clip(parts[i].clip_id);
      CHECK(parts[i].start == (i+1)*bar && parts[i].length == bar);
      CHECK(rest && rest->notes.empty() && rest->lanes.empty());
    }
    CHECK(app.render_offline(loaded, true).size() == 2u * 17 * Engine::kSampleRate);
  }
  CHECK(app.history().undo() && save_project(song) == first);
  CHECK(app.history().undo() && save_project(song) == initial);
  CHECK(app.history().redo() && app.history().redo() && save_project(song) == second);
  app.stop();
}

// Exercise the same PLAY buttons as the handheld; the Null driver renders only to scratch.
void ui_recall() {
  auto p = project();
  p.key = 0;
  p.scale = ScaleType::Major;
  SessionFileLayout empty;
  empty.present = true;
  const auto pump = [](App& app, int frames) {
    std::array<float, 512> scratch{};
    while (frames > 0) {
      const int count = std::min(251, frames);
      HeapCalls calls;
      callback_heap = &calls;
      app.engine().render(scratch.data(), count);
      callback_heap = nullptr;
      CHECK(!calls.allocated && !calls.freed);
      frames -= count;
    }
  };
  // ARM is not a launch. The latest unrecorded phrase must supersede any
  // earlier free notes, both stopped and with another track playing.
  for (bool backing : {false, true}) {
    auto board = empty;
    board.tracks[0][0] = {p.clips[0].id, false};
    SessionScreen ui(p, board);
    auto& a = ui.app;
    ui.frame(); ui.tap(kR2);
    if (backing) ui.tap(kL);
    ui.tap(kRight); ui.tap(kL | kY);
    ui.tap(kDown); ui.tap(kB); ui.tap(kDown);  // stale 60,62,60
    ui.tap(kL | kA);
    const auto rev = a.history().revision();
    const auto on = a.engine().recall_clock().tick;
    ui.frame(kL2 | kX); pump(a, 2500);
    const auto gate = a.engine().recall_clock().tick - on;
    ui.frame(); ui.tap(kY); ui.tap(kL2); ui.tap(kA);
    CHECK(a.history().revision() == rev && !a.engine().session_capture(1).run);
    CHECK(a.engine().playing() == backing);
    ui.tap(kL | kStart); CHECK(!a.save_exit_blocker());  // disarm first
    ui.tap(kL | kA); ui.tap(kL | kStart); CHECK(a.save_exit_blocker());
    ui.tap(kA);
    const auto& c = a.project().clips.back();
    CHECK(c.track == 1 && c.notes.size() == 3 && a.history().revision() == rev + 1);
    if (c.notes.size() == 3) {
      CHECK(c.notes[0].pitch == 72 && c.notes[0].velocity == 127 && c.notes[0].length == gate);
      CHECK(c.notes[1].pitch == 67 && c.notes[1].velocity == 100);
      CHECK(c.notes[2].pitch == 69 && c.notes[2].velocity == 56);
    }
    CHECK(a.engine().playing() == backing && !a.engine().session_capture(1).run);
    a.stop();
  }
  {
    auto board = empty;
    board.tracks[0][0] = {p.clips[0].id, false};
    board.tracks[1][0] = {p.clips[1].id, false};
    SessionScreen ui(p, board);
    auto& a = ui.app;
    ui.frame(); ui.tap(kR2); ui.tap(kL); ui.tap(kRight); ui.tap(kL | kY);
    ui.tap(kL | kA); ui.tap(kL);
    CHECK(a.engine().session_state(1).queued == 0 && !a.engine().session_capture(1).run);
    const auto on = a.engine().recall_clock().tick;
    ui.frame(kLeft); pump(a, 96000);  // held over the quantized launch
    const auto gate = a.engine().recall_clock().tick - on;
    CHECK(a.engine().session_capture(1).run);
    ui.frame(); ui.frame(kY); ui.frame(kY | kL | kA); ui.frame();  // disarm while held
    const auto* dst = a.project().find_clip(p.clips[1].id);
    CHECK(dst && dst->notes.size() == p.clips[1].notes.size() + 1);
    ui.tap(kL | kStart); ui.tap(kA);
    const auto& picked = a.project().clips.back();
    CHECK(picked.track == 1 && picked.id != p.clips[1].id && picked.notes.size() == 1);
    if (picked.notes.size() == 1)
      CHECK(picked.notes.front().pitch == 64 && picked.notes.front().length == gate);
    a.stop();
  }
  {
    // Cancelling the queued launch must not cancel its pickup. Changing the
    // Control cursor must not offer that pickup to another track either.
    auto board = empty;
    board.tracks[0][0] = {p.clips[0].id, false};
    board.tracks[1][0] = {p.clips[1].id, false};
    SessionScreen ui(p, board);
    auto& a = ui.app;
    ui.frame(); ui.tap(kR2); ui.tap(kL); ui.tap(kRight); ui.tap(kL | kY);
    ui.tap(kL | kA); ui.tap(kL); ui.tap(kB); ui.tap(kL);
    CHECK(a.engine().session_state(1).queued == -1 && !a.engine().session_capture(1).run);
    ui.tap(kL | kB); ui.tap(kLeft); ui.tap(kA); ui.tap(kB);
    ui.tap(kL | kA); ui.tap(kL | kStart);
    CHECK(!a.save_exit_blocker());
    ui.tap(kL | kB); ui.tap(kRight); ui.tap(kA); ui.tap(kB);
    ui.tap(kL | kStart); ui.tap(kA);
    const auto& pickup = a.project().clips.back();
    CHECK(pickup.track == 1 && pickup.notes.size() == 1 && pickup.notes.front().pitch == 62);
    a.stop();
  }
  {
    SessionScreen ui(p, empty);
    auto& a = ui.app;
    ui.frame(); ui.tap(kR2); ui.tap(kL | kY); ui.tap(kL | kA);
    // External live events and a refused pad On cannot become a phantom PLAY take.
    int count = 0;
    while (count < 4096 && a.engine().live_input(0, 0, 77, 100)) ++count;
    CHECK(count > 0 && count < 4096);
    ui.tap(kY);
    a.engine().live_input(0, 0, 77, 0);
    ui.tap(kL | kA); ui.tap(kL | kStart);
    CHECK(!a.save_exit_blocker() && a.project().clips.size() == p.clips.size());
    a.stop();
  }
  {
    auto board = empty;
    board.tracks[0][0] = {p.clips[0].id, false};
    SessionScreen ui(p, board);
    auto& a = ui.app;
    ui.frame(); ui.tap(kStart);
    CHECK(a.engine().playing());  // Arrangement still plays/stops
    ui.tap(kStart);
    CHECK(!a.engine().playing());
    ui.tap(kL | kY); ui.tap(kDown); ui.tap(kStart);
    CHECK(!a.save_exit_blocker() && !a.engine().playing());
    ui.frame(kL); ui.frame(kL | kStart); ui.frame(kStart); ui.frame();
    CHECK(a.save_exit_blocker() && !a.engine().playing());
    ui.tap(kB); ui.tap(kL | kY);
    CHECK(!a.save_exit_blocker() && !a.engine().playing());
    ui.tap(kStart);
    CHECK(a.engine().playing());  // back in Arrangement
    a.stop();
  }
  {
    auto board = empty;
    board.tracks[0][0] = {p.clips[0].id, false};
    SessionScreen ui(p, board);
    auto& a = ui.app;
    ui.frame(); ui.tap(kR2); ui.tap(kStart);
    CHECK(a.engine().session_capture(0).run);  // Session still launches scene
    ui.tap(kL | kY); ui.tap(kDown); ui.tap(kL | kStart);
    CHECK(a.save_exit_blocker());
    ui.tap(kR | kStart);
    CHECK(!a.save_exit_blocker() && !a.engine().playing());
    a.stop();
  }
  {
    SessionScreen ui(p, empty);
    auto& a = ui.app;
    Trace trace;
    a.engine().set_observer(&trace);
    ui.frame(); ui.tap(kR2); ui.tap(kL | kY);
    const auto baseline = save_project(a.project());
    const auto revision = a.history().revision();
    ui.frame(kL); ui.frame(kL | kStart); ui.frame(kL); ui.frame();  // no history, no L1 launch
    CHECK(!a.save_exit_blocker() && !a.engine().playing());
    const uint64_t at = a.engine().frames();
    ui.tap(kDown);
    pump(a, 3157);
    ui.frame(kDown);  // same pitch twice, suspend with a key still held
    pump(a, 1311);
    ui.frame(kDown | kL | kStart); ui.frame();
    CHECK(a.save_exit_blocker() && !a.engine().playing());
    CHECK(trace.count_on >= 3 && trace.on[2].pitch == 60);
    const auto attacks = trace.count_on;
    ui.tap(kStart);  // plain Start must not rewind the preview
    CHECK(trace.count_on == attacks);
    ui.frame(kL); ui.frame(kL | kStart); ui.frame(kStart); ui.frame();
    CHECK(trace.count_on == attacks + 1);
    ui.platform.quits_on_select_start = true;
    ui.frame(kSelect); ui.frame(kSelect | kStart); ui.frame();
    CHECK(a.save_exit_blocker() && a.history().revision() == revision);
    ui.tap(kSelect | kStart);
    CHECK(a.save_exit_blocker() && a.history().revision() == revision);
    ui.tap(kDown); ui.tap(kDown); ui.tap(kX); ui.tap(kLeft);
    CHECK(a.history().revision() == revision && save_project(a.project()) == baseline);
    ui.tap(kB);
    CHECK(!a.save_exit_blocker() && !a.engine().playing());
    pump(a, 8 * 96000 + 251);  // browsing time cannot erase the phrase
    ui.frame(kStart);
    CHECK(!a.save_exit_blocker() && !a.engine().playing());
    ui.frame(kL | kStart); ui.frame(kL); ui.frame();
    CHECK(a.save_exit_blocker() && !a.engine().playing());
    ui.tap(kA);
    CHECK(!a.save_exit_blocker() && a.history().revision() == revision + 1);
    CHECK(a.project().clips.size() == p.clips.size() + 1);
    const Clip clip = a.project().clips.back();
    CHECK(clip.session_only && clip.track == 0 && clip.length == 16 * Q);
    CHECK(clip.notes.size() == 2 && clip.notes[0].pitch == 60 && clip.notes[1].pitch == 60);
    if (clip.notes.size() == 2) {
      // Timestamp is the most recently completed 48 kHz callback, rounded to a project tick.
      auto stamp = [at](int frames) { return int(std::llround((at + frames) * (120.0 * Q / (60 * Engine::kSampleRate)))); };
      constexpr int second = 2 * 256 + 3157;
      CHECK(clip.notes[0].start == 0 && clip.notes[1].start == stamp(second) - stamp(0));
      CHECK(clip.notes[0].length == stamp(256) - stamp(0));
      CHECK(clip.notes[1].length == stamp(second + 256 + 1311) - stamp(second));
      CHECK(clip.notes[0].id != clip.notes[1].id);
    }
    ui.tap(kL | kY); ui.tap(kSelect | kB);
    CHECK(save_project(a.project()) == baseline);
    ui.tap(kSelect | kA);
    CHECK(a.project().find_clip(clip.id) && *a.project().find_clip(clip.id) == clip);
    ui.tap(kA);
    CHECK(a.session_roll() && a.open_clip() && a.open_clip()->id == clip.id);
    ui.tap(kL2);
    a.engine().set_observer(nullptr);
    a.stop();
    App reopened(ui.platform, true);
    CHECK(reopened.start());
    CHECK(reopened.project().find_clip(clip.id) && *reopened.project().find_clip(clip.id) == clip);
    const auto tick = [&](uint32_t key) {
      InputState state; state.held = key;
      ui.platform.advance_ms(16);
      CHECK(reopened.frame(state, ui.canvas));
      pump(reopened, 256);
    };
    tick(0); tick(kR2); tick(0); tick(kL); tick(0);
    CHECK(reopened.engine().session_capture(0).clip == clip.id);
    reopened.stop();
  }
  {
    auto board = empty;
    board.tracks[0][0] = {p.clips[0].id, false};
    board.tracks[1][0] = {p.clips[1].id, false};
    board.tracks[1][1] = {0, true};
    board.tracks[1][2] = {p.clips[1].id, false};
    SessionScreen ui(p, board);
    auto& a = ui.app;
    Trace trace;
    a.engine().set_observer(&trace);
    ui.frame(); ui.tap(kR2); ui.tap(kStart);  // two owners, one spanning the Arrangement wrap
    ui.tap(kRight); ui.tap(kL | kY);
    const auto before = a.engine().session_capture(1);
    const auto other = a.engine().session_capture(0);
    const Clip original = *a.project().find_clip(p.clips[1].id);
    CHECK(before.run && other.run);
    ui.frame(kB); pump(a, 52000); ui.frame(); ui.tap(kX);
    ui.tap(kStart);  // PLAY bypasses global Start, as before Keep Last
    CHECK(!a.save_exit_blocker() && a.engine().session_capture(1).run == before.run);
    ui.frame(kL); ui.frame(kL | kStart); ui.frame(kL); ui.frame();
    CHECK(a.save_exit_blocker() && a.engine().session_capture(1).run == before.run);
    trace.count_on = 0;
    pump(a, 96000 * 2);
    int old = 0, played = 0, backing = 0;
    for (size_t i = 0; i < trace.count_on; ++i) {
      const auto& on = trace.on[i];
      if (on.sample < 96000) continue;
      if (on.track == 0) ++backing;
      else if (on.pitch == 67 || on.pitch == 69) ++old;
      else if (on.pitch == 62) ++played;
    }
    CHECK(!old && played == 1 && backing > 1);
    CHECK(a.engine().session_capture(0).run == other.run && a.engine().session_capture(1).run == before.run);
    ui.tap(kB);
    CHECK(a.engine().playing() && a.engine().session_capture(1).run == before.run);
    ui.tap(kL | kStart); ui.tap(kX); ui.tap(kUp); ui.tap(kA);
    CHECK(a.project().clips.size() == p.clips.size() + 1);
    const auto added = a.project().clips.back();
    CHECK(added.id != original.id && added.length == 32 * Q && added.track == 1 && added.notes.size() == 2);
    CHECK(added.notes.front().length > 2 * Q);
    for (const auto& n : added.notes) CHECK(n.start % (Q / 4) == 0);
    CHECK(*a.project().find_clip(original.id) == original);
    CHECK(a.engine().session_capture(0).run == other.run && a.engine().session_capture(1).run == before.run);
    ui.tap(kR | kStart); ui.tap(kL | kY); ui.focused(3, 1);
    a.engine().set_observer(nullptr);
    a.stop();
  }
  {
    auto board = empty;
    board.tracks[0][0] = {p.clips[0].id, false};
    SessionScreen ui(p, board);
    auto& a = ui.app;
    ui.frame(); ui.tap(kR2); ui.tap(kL); ui.tap(kRight); ui.tap(kL | kY);
    const auto other = a.engine().session_capture(0);
    CHECK(other.run && !a.engine().session_capture(1).run);
    ui.tap(kDown); ui.tap(kL | kStart); ui.tap(kDown); ui.tap(kDown); ui.tap(kA);
    CHECK(a.project().clips.back().track == 1 && a.project().clips.back().length == 4*Q);
    CHECK(a.engine().session_capture(0).run == other.run && !a.engine().session_capture(1).run);
    a.stop();
  }
  {
    auto board = empty;
    for (auto& slot : board.tracks[0]) slot = {0, true};
    SessionScreen ui(p, board);
    auto& a = ui.app;
    ui.frame(); ui.tap(kR2); ui.tap(kL | kY);
    ui.tap(kDown); ui.tap(kL | kStart); ui.tap(kA);
    CHECK(a.save_exit_blocker() && a.project().clips.size() == p.clips.size());
    ui.tap(kB);
    ui.tap(kL | kB); ui.tap(kRight); ui.tap(kA); ui.tap(kB);
    ui.tap(kL | kStart);
    CHECK(!a.save_exit_blocker());  // no cross-track history
    ui.tap(kX); ui.tap(kL | kStart); ui.tap(kA);
    CHECK(a.project().clips.back().track == 1 && a.project().clips.back().notes.size() == 1 &&
          a.project().clips.back().notes.front().pitch == 72);
    a.stop();
  }
  {
    // The masked clip still draws probability and attack seeds. Replaying a different
    // number of notes must not change which backing beats fire, even after cancellation.
    auto backing = [&](bool listen) {
      auto score = p;
      auto board = empty;
      for (int i = 0; i < 2; ++i) {
        auto& clip = score.clips[i];
        board.tracks[i][0] = {clip.id, false};
        clip.notes.clear();
        for (int step = 0; step < 8; ++step) {
          auto n = note(step * Q / 4, 46 + i, Q / 8);
          n.id = step + 1;
          n.probability = 52;
          clip.notes.push_back(n);
        }
        clip.next_note_id = 9;
      }
      SessionScreen ui(score, board);
      struct AttackTrace : Trace {
        void session_event(const Event&) override {}  // only onset timestamps matter here
      } trace;
      ui.app.engine().set_observer(&trace);
      ui.frame(); ui.tap(kR2); ui.tap(kStart); ui.tap(kRight); ui.tap(kL | kY);
      ui.tap(kDown); ui.tap(listen ? (kL | kStart) : 0);
      pump(ui.app, 212000);
      ui.tap(listen ? kB : 0);
      pump(ui.app, 140000);
      std::vector<uint64_t> beats;
      for (size_t i = 0; i < trace.count_on; ++i)
        if (trace.on[i].track == 0) beats.push_back(trace.on[i].sample);
      CHECK(!trace.overflow && !beats.empty());
      ui.app.engine().set_observer(nullptr);
      ui.app.stop();
      return beats;
    };
    CHECK(backing(false) == backing(true));
  }
  {
    auto kit = p;
    kit.tracks[0].instrument = InstrumentType::Sampler;
    kit.tracks[0].sampler.mode = SamplerMode::Kit;
    SessionScreen ui(kit, empty);
    ui.frame(); ui.tap(kR2); ui.tap(kL | kY);
    ui.tap(kDown); ui.tap(kR | kUp); ui.tap(kX);
    ui.tap(kL | kStart); ui.tap(kA);
    const auto& notes = ui.app.project().clips.back().notes;
    CHECK(notes.size() == 2 && notes.front().pitch == kKitFirstNote && notes.back().pitch == kKitFirstNote + 15);
    ui.app.stop();
  }
}

void ui_live_sound_and_settings() {
  auto p = project();
  SessionFileLayout layout;
  layout.tracks[0][0] = {p.clips[0].id, false};
  SessionScreen ui(p, layout);
  auto& app = ui.app;
  app.show(App::View::Session);
  ui.frame();
  ui.tap(kL);
  const auto run = app.engine().session_capture(0).run;
  CHECK(run && app.engine().playing());

  ui.tap(kMenu);
  CHECK(app.inspector_title() == App::kMainMenuTitle && app.inspector_open());
  const float tempo = app.project().tempo;
  if (ui.menu_row("Tempo") >= 0) ui.tap(kRight);
  CHECK(app.project().tempo == tempo + 1);
  CHECK(app.engine().session_capture(0).run == run && app.engine().playing());
  ui.tap(kB);
  app.show(App::View::Instrument);
  ui.frame();

  // The live Sound page's first row is its Macro engine. One step stays in the Macro family.
  const auto engine = app.project().tracks[0].macro.engine;
  ui.tap(kRight);
  CHECK(app.project().tracks[0].macro.engine != engine);
  CHECK(app.project().tracks[0].instrument == InstrumentType::Macro);
  CHECK(app.engine().session_capture(0).run == run && app.engine().playing());

  ui.tap(kX | kSelect);
  CHECK(app.inspector_open() && app.inspector_title() == app.project().tracks[0].name);
  const float harmonics = app.project().tracks[0].macro.harmonics;
  if (ui.menu_row("Harmonics") >= 0) ui.tap(kRight);
  CHECK(app.project().tracks[0].macro.harmonics > harmonics);
  CHECK(app.mix_snapshot_status() == std::string("Applied"));
  CHECK(app.engine().session_capture(0).run == run && app.engine().playing());
  ui.tap(kB);
  ui.tap(kX);
  CHECK(app.inspector_open());
  ui.tap(kB);

  app.show(App::View::Mixer);
  ui.frame();
  ui.tap(kX | kSelect);
  CHECK(app.inspector_open() && app.inspector_title() == App::kMainMenuTitle);
  ui.tap(kB);
  CHECK(!app.inspector_open() && app.engine().session_capture(0).run == run);
}

void ui_stick_navigation_and_performance() {
  auto p = project();
  SessionFileLayout layout;
  layout.tracks[0][0] = {p.clips[0].id, false};
  layout.tracks[1][0] = {p.clips[1].id, false};
  SessionScreen ui(p, layout);
  auto& app = ui.app;
  ui.stick_present = true;
  app.show(App::View::Session);
  ui.frame();
  ui.tap(kDown | kRight);
  ui.focused(1, 1);
  struct Move { float x, y; int row, column; };
  for (const auto& move : {Move{-0.70f, -0.70f, 0, 0}, Move{0.70f, 0.70f, 1, 1},
                           Move{0.70f, -0.70f, 0, 2}, Move{-0.70f, 0.70f, 1, 1}}) {
    ui.frame(0, move.x, move.y);
    ui.focused(move.row, move.column);
    ui.frame();
  }
  ui.frame(kLeft, 0.70f, 0.70f);
  ui.focused(2, 0);  // physical left wins, the stick still moves down
  ui.frame();
  ui.frame(0, 0.3f, 0.3f);
  ui.focused(2, 0);
  ui.frame(0, 0.f, 0.8f);
  ui.focused(3, 0);
  for (int i = 0; i < 17; ++i) ui.frame(0, 0.f, 0.40f);  // held through hysteresis, no early repeat
  ui.focused(3, 0);
  ui.frame(0, 0.f, 0.40f);
  ui.focused(4, 0);  // same repeat timing as the physical D-pad
  ui.frame();
  ui.tap(kUp);
  ui.tap(kUp);
  ui.tap(kL | kY);
  ui.frame(0, 0.8f, -0.8f);  // Play Mode gets analog data, no synth D-pad or pad events
  CHECK(!app.input().held(kRight | kUp) && !app.input().pressed(kRight | kUp));
  ui.tap(kL | kB);
  ui.frame(0, 0.8f, -0.8f);
  CHECK(!app.input().pressed(kRight | kUp));
  ui.frame(kL | kY, 0.8f, -0.8f);
  ui.frame(0, 0.8f, -0.8f);
  ui.focused(2, 0);  // leaving Performance while tilted cannot move Browse focus
  ui.frame();
  ui.frame(0, 0.8f, -0.8f);
  ui.focused(1, 1);
  ui.frame();
  ui.frame(kR2);
  ui.frame(kR2 | kY);
  ui.frame();
  CHECK(app.performance_macro_open());
  ui.frame(0, 0.8f, 0.8f);
  CHECK(!app.input().pressed(kRight | kDown));
  ui.stick_present = false;
  ui.frame();
  CHECK(!app.input().pressed(kRight | kUp));
}

void ui_session_focus_and_local_labels() {
  auto p = project();
  p.clips.clear();
  p.next_clip_id = 99;
  for (auto& track : p.tracks) track.arrangement.clear();
  p.tracks[0].colour = 4;
  p.tracks[1].colour = 6;
  const ClipId drums = p.add_clip(0, 2*Q).id;
  const ClipId bass = p.add_clip(0, 3*Q).id;
  p.clips.back().name = "Bass";
  const ClipId keys = p.add_clip(1, 2*Q).id;
  p.clips.back().name = "Keys";
  SessionFileLayout layout;
  layout.present = true;
  layout.tracks[0][0] = {drums, false};
  layout.tracks[0][2] = {0, true};  // STOP and the empty row above it do not consume numbers
  layout.tracks[0][3] = {drums, false};
  layout.tracks[0][4] = {bass, false};
  layout.tracks[1][0] = {bass, false};  // same ClipID but Clip 1 on this track
  layout.tracks[1][1] = {keys, false};
  for (bool dark : {false, true}) {
    SessionScreen ui(p, layout);
    auto& app = ui.app;
    app.set_dark_mode(dark);
    if (dark) {
      app.show(App::View::Session);  // direct selection before the first layout
      ui.frame();
    } else {
      ui.frame();
      ui.tap(kR2);  // normal handset entry
    }
    ui.focused(0, 0);
    ui.clip_label(0,0,4,"Clip 1");
    ui.clip_label(3,0,4,"Clip 1");
    ui.clip_label(4,0,4,"2  Bass");
    ui.clip_label(0,1,6,"1  Bass");
    ui.clip_label(1,1,6,"2  Keys");
    CHECK(!app.engine().playing());
    ui.tap(kDown); ui.focused(1,0);  // empty
    ui.tap(kDown); ui.focused(2,0);  // STOP
    ui.tap(kRight); ui.focused(2,1);
    app.show(App::View::Arrangement);
    app.show(App::View::Session); ui.frame();
    ui.focused(2,1);  // still valid even though its cell is empty
    ui.tap(kRight); ui.focused(2,2);  // retain a visible focus while deliberately browsing detached columns
    app.show(App::View::Arrangement);
    app.show(App::View::Session); ui.frame();
    ui.focused(2,0);  // invalid track falls back without resetting the valid scene
    ui.tap(kX);
    if (ui.menu_row("Reference existing clip") >= 0) ui.tap(kA);
    const auto& rows = app.inspector_fields();
    CHECK(app.inspector_title() == "Reference clip" && rows.size() == 3);
    if (rows.size() == 3) {
      CHECK(rows[0].label == "Clip 1" && rows[1].label == "2  Bass" && rows[2].label == "Library 1  Keys");
    }
    ui.tap(kB);
    ui.tap(kRight);
    app.show(App::View::Arrangement);
    app.history().move_track(1, 0);
    app.show(App::View::Session); ui.frame();
    ui.focused(2,0);  // stable track identity followed the reorder
    app.stop();
  }
  SessionScreen small(p, layout, 640, 480, 1.5f);
  small.frame();
  small.frame(kR | kR2);  // the tab page command cannot become a same-frame immediate launch
  small.focused(0,0);
  CHECK(!small.app.engine().playing());
  small.frame();
  small.tap(kL);
  CHECK(small.app.engine().playing() && small.app.engine().session_state(0).active == 0);
  small.focused(0,0);  // playing and queued continue to use the same focus outline
  small.tap(kDown); small.tap(kDown); small.tap(kL);
  CHECK(small.app.engine().session_state(0).queued == SessionGrid::kScenes);
  small.focused(2,0);  // the selected STOP cell does not inherit the active Clip's appearance
  small.app.stop();
}

void ui_create_session_clip_lengths() {
  auto p = project();
  p.set_time_signature(7, 8);
  SessionFileLayout layout;
  layout.present = true;
  const auto original = p.clips.front().id;
  layout.tracks[0][6] = {original, false};
  layout.tracks[0][7] = {0, true};
  SessionScreen ui(p, layout);
  auto& app = ui.app;
  ui.frame(); ui.tap(kR2 | kDown | kA);
  ui.focused(0,0);
  CHECK(app.project().clips.size() == p.clips.size());
  const std::array<int,5> bars{1,2,4,8,16};
  std::array<ClipId,5> created{};
  for (size_t i = 0; i < bars.size(); ++i) {
    ui.tap(kX);
    CHECK(ui.menu_row("Launch & defaults") >= 0);
    ui.tap(kA);
    CHECK(app.inspector_title() == "Launch & defaults" && app.inspector_tab_count() == 0);
    CHECK(ui.menu_row("New clip length") >= 0);
    if (i) ui.tap(kRight);
    CHECK(ui.menu_value("New clip length") == std::to_string(bars[i]) + (i ? " bars" : " bar"));
    if (i == 0 && ui.menu_row("Launch quantization") >= 0) ui.tap(kRight);
    ui.tap(kB);
    CHECK(app.inspector_fields()[size_t(app.inspector_selection())].label == "Launch & defaults");
    ui.tap(kB);
    ui.focused(int(i), 0);
    CHECK(app.setting("session.launch_bars") == "2");
    const auto n = app.project().clips.size();
    ui.tap(kA);  // exactly one new Clip, on the same cell, no X menu necessary
    CHECK(app.view() == App::View::Session && app.project().clips.size() == n+1);
    ui.focused(int(i),0);
    const auto& clip = app.project().clips.back();
    created[i] = clip.id;
    CHECK(clip.track == 0 && clip.length == p.bar_ticks() * bars[i] && clip.notes.empty());
    ui.tap(kA);
    CHECK(app.view() == App::View::PianoRoll && app.open_clip() && app.open_clip()->id == created[i]);
    app.show(App::View::Session); ui.frame();
    if (i+1 < bars.size()) ui.tap(kDown);
  }
  const auto n = app.project().clips.size();
  ui.tap(kSelect | kB);
  CHECK(app.project().clips.size() == n-1 && !app.project().find_clip(created.back()));
  ui.tap(kSelect | kA);
  CHECK(app.project().clips.size() == n && app.project().find_clip(created.back()));
  ui.tap(kRight); ui.tap(kX);
  CHECK(ui.menu_value("New clip") == "16 bars");
  ui.tap(kA);  // explicit X-menu New creates the same length and opens the editor
  CHECK(app.open_clip() && app.open_clip()->track == 1 && app.open_clip()->length == 16*p.bar_ticks());
  app.show(App::View::Session); ui.frame();
  ui.tap(kL);
  CHECK(app.engine().playing());
  ui.tap(kDown); ui.tap(kA);  // bound empty cell while playing must not edit
  const auto final_count = app.project().clips.size();
  CHECK(app.view() == App::View::Session && final_count == n+1);
  ui.tap(kR | kStart); ui.tap(kRight); ui.tap(kA);  // detached column
  CHECK(app.view() == App::View::Session && app.project().clips.size() == final_count);
  ui.tap(kLeft); ui.tap(kLeft); ui.tap(kDown); ui.tap(kDown); ui.tap(kA);  // STOP cell
  CHECK(app.view() == App::View::Session && app.project().clips.size() == final_count);
  CHECK(app.project().find_clip(original)->length == p.find_clip(original)->length);
  app.stop();

  SessionFileLayout saved;
  Project reopened_project;
  std::string error;
  const auto& bytes = ui.platform.files[App::kAutosaveName];
  CHECK(load_project(bytes.data(), bytes.size(), reopened_project, error, &saved));
  for (size_t i = 0; i < bars.size(); ++i) {
    CHECK(saved.tracks[0][i].clip == created[i]);
    const auto* clip = reopened_project.find_clip(created[i]);
    CHECK(clip && clip->length == bars[i]*p.bar_ticks());
  }
  CHECK(saved.tracks[0][7].stop && !saved.tracks[0][7].clip);
  App reopened(ui.platform, true);
  CHECK(reopened.start() && reopened.setting("session.new_clip_bars") == "16" &&
        reopened.setting("session.launch_bars") == "2");
  reopened.stop();
}

struct ExitUi {
  struct Host : NullPlatform {
    int root = -1, checkpoints = 0;
    bool refuse = false, stale_read = false, stale_pending = false;
    int portable_root_fd() const override { return root; }
    bool write_checkpoint(const char* path, const std::vector<uint8_t>& bytes) override {
      // Last-version backups and Drafts metadata are separate checkpoint writes.
      // Faults here target only the main restart publication and its readback.
      if (std::string(path) != App::kAutosaveName) return write_file(path, bytes);
      ++checkpoints;
      stale_pending = false;
      if (refuse || !write_file(path, bytes)) return false;
      stale_pending = stale_read;
      return true;
    }
    bool read_file(const char* path, std::vector<uint8_t>& bytes) override {
      const bool ok = NullPlatform::read_file(path, bytes);
      if (ok && stale_pending && std::string(path) == App::kAutosaveName && !bytes.empty()) {
        stale_pending = false;
        bytes.back() ^= 1;
      }
      return ok;
    }
  } host;
  App app{host, true};
  Canvas canvas;
  bool live = true;
  void start() {
    host.quits_on_select_start = true;
    canvas.resize(1024, 768);
    CHECK(app.start());
    frame();
  }
  bool frame(uint32_t held = 0) {
    InputState input;
    input.held = held;
    host.advance_ms(16);
    live = app.frame(input, canvas);
    std::array<float, 512> out{};
    host.audio_cb(host.audio_user, out.data(), 256);
    return live;
  }
  void tap(uint32_t key) { CHECK(frame(key)); CHECK(frame()); }
  void wait_for_portable() {
    for (int round = 0; live && app.portable_busy() && round < 1000; ++round) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      frame();
    }
    CHECK(!app.portable_busy());
  }
};

void ui_save_exit_checkpoint() {
  const auto clean = save_project(project());
  {
    ExitUi ui;
    ui.host.files[App::kAutosaveName] = clean;
    ui.host.files["projects/Untitled.twill"] = {3,1,4};
    ui.start();
    ui.app.edit_track_name(0);
    ui.tap(kX);  // pending "Drums" draft
    ui.host.refuse = true;
    CHECK(ui.frame(kSelect) && ui.frame(kSelect | kStart | kA | kX));
    CHECK(ui.frame(kSelect | kStart | kA | kX) && ui.host.checkpoints == 1);
    CHECK(ui.app.notice_open() && ui.host.files[App::kAutosaveName] == clean && !ui.app.engine().playing());
    CHECK(ui.app.project().tracks[0].name == "Drums");  // finalized, still present to retry
    CHECK(ui.frame()); ui.tap(kB);
    ui.host.refuse = false;
    ui.host.stale_read = true;
    CHECK(ui.frame(kSelect | kStart) && ui.app.notice_open() && ui.host.checkpoints == 2);
    CHECK(ui.frame()); ui.tap(kB);
    ui.host.stale_read = false;
    CHECK(!ui.frame(kSelect | kStart | kB) && ui.host.checkpoints == 3);
    ui.app.stop();
    CHECK(ui.host.files["projects/Untitled.twill"] == (std::vector<uint8_t>{3,1,4}));
    App reopened(ui.host, true);
    CHECK(reopened.start() && reopened.project().tracks[0].name == "Drums");
    reopened.stop();
  }
  {
    ExitUi ui;
    ui.start();  // no pre-existing .twill file or history revision
    ui.host.quits_on_select_start = false;
    CHECK(!ui.frame(kMenu | kStart));
    CHECK(ui.host.checkpoints == 1 && !ui.host.files[App::kAutosaveName].empty());
    ui.app.stop();
  }
  {
    ExitUi ui;
    const std::vector<uint8_t> damaged{9,8,7};
    ui.host.files[App::kAutosaveName] = damaged;
    ui.start();
    CHECK(ui.frame(kSelect | kStart) && ui.app.notice_open() && ui.host.checkpoints == 0);
    ui.app.stop();
    CHECK(ui.host.files[App::kAutosaveName] == damaged);
  }
}

void ui_save_exit_portable_checkpoint() {
  const char* tmp = std::getenv("TMPDIR");
  std::string path = std::string(tmp && *tmp ? tmp : "/tmp") + "/twill-save-exit-test-XXXXXX";
  const bool made = ::mkdtemp(path.data()) != nullptr;
  CHECK(made);
  if (!made) return;
  const int fd = ::open(path.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  CHECK(fd >= 0);
  if (fd >= 0) {
    ExitUi ui;
    ui.host.root = fd;
    auto p = project();
    for (auto& clip : p.clips)
      for (auto& note : clip.notes) note.id = clip.next_note_id++;
    const auto autosave = save_project(p);
    ui.host.files[App::kAutosaveName] = autosave;
    ui.start();
    CHECK(ui.app.save_portable_copy("Exit Gate"));
    CHECK(ui.frame(kSelect | kStart));  // a separate in-flight save is not an exit request
    ui.wait_for_portable();
    CHECK(ui.live && ui.app.portable_project_name() == "Exit Gate");
    CHECK(ui.frame());
    PortableBundle before, after;
    std::string error;
    CHECK(portable_open(fd, "Exit Gate", false, before, error));
    auto set_level = [&](float level) {
      auto track = ui.app.project().tracks[0];
      track.level = level;
      ui.app.history().change_track(0, track);
    };
    set_level(.45f);
    const int container = ::openat(fd, "portable/Exit Gate.twillmove", O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    CHECK(container >= 0 && ::flock(container, LOCK_EX | LOCK_NB) == 0);
    CHECK(ui.frame(kSelect | kStart));
    ui.wait_for_portable();
    CHECK(ui.live && ui.app.notice_open() && ui.host.checkpoints == 0);
    CHECK(portable_open(fd, "Exit Gate", false, after, error) &&
          after.manifest.generation == before.manifest.generation);
    if (container >= 0) ::close(container);
    CHECK(ui.frame()); ui.tap(kB);
    CHECK(ui.frame(kSelect | kStart) && ui.app.portable_busy());
    set_level(.7f);  // a later model edit cannot be falsely treated as part of that capture
    ui.wait_for_portable();
    CHECK(ui.live && ui.app.notice_open());
    CHECK(ui.frame()); ui.tap(kB);
    CHECK(ui.frame(kSelect | kStart) && ui.app.portable_busy());
    ui.wait_for_portable();
    CHECK(!ui.live && portable_open(fd, "Exit Gate", false, after, error));
    CHECK(after.manifest.generation != before.manifest.generation);
    Project saved;
    SessionFileLayout layout;
    CHECK(!after.song.empty() && load_project(after.song.data(), after.song.size(), saved, error, &layout));
    CHECK(!saved.tracks.empty() && saved.tracks[0].level == .7f);
    CHECK(ui.host.files[App::kAutosaveName] == autosave && ui.host.checkpoints == 0);
    ui.app.stop();
    ::close(fd);
  }
  std::error_code cleanup;
  std::filesystem::remove_all(path, cleanup);
  CHECK(!cleanup);
}

void staged_session_notes() {
  using SnapEvent = Engine::Observer::SnapshotEvent;
  struct LifetimeTrace : Trace {
    std::array<std::array<bool, 4>, 32> lifetime{};
    void snapshot_event(SnapEvent event, uint64_t revision) override {
      if (revision < lifetime.size()) lifetime[revision][int(event)] = true;
    }
    bool seen(SnapEvent event, uint64_t revision) const { return lifetime[revision][int(event)]; }
  } timeline;
  Rig r(true, 257);
  r.engine.set_observer(&timeline);
  const auto key = r.model.slot_key(0, 0);
  const ClipId clip = r.p.clips[0].id;
  r.p.clips[0].notes = {note(0, 40, Q*3), note(Q, 41, Q/4)};
  r.p.clips[0].lanes.clear();
  r.publish();
  r.send(Action::LaunchScene); r.render(12);
  const auto start = r.engine.session_capture(0);
  const auto other = r.engine.session_capture(1);
  CHECK(start.run && other.run && start.clip == clip && !start.note_revision);
  const uint64_t old_version = r.version;
  const auto sw = std::find_if(timeline.begin(), timeline.end(), [&](const auto& e) {
    return e.kind == Event::Switch && e.run == start.run;
  });
  CHECK(sw != timeline.end());
  if (sw == timeline.end()) return;
  const uint64_t edge = sw->sample + 48000, old_off = sw->sample + 72000;
  auto stage = [&](int pitch, uint64_t serial) {
    r.p.clips[0].notes = {note(0, uint8_t(pitch), Q/3), note(Q, 71, Q/4)};
    auto snap = build_snapshot(r.p, 8, ++r.version);
    project_session(*snap, r.p, r.model);
    snap->session.columns[0].note_edit = {key, clip, start.run, serial};
    return r.engine.submit(std::move(snap));
  };
  r.render(217);
  CHECK(stage(69, 1)); r.render(7);
  CHECK(stage(70, 2)); r.render(5);
  CHECK(stage(72, 3)); r.render(11);
  // Enough burst traffic to occupy the bounded input path. The oldest Note
  // payload is still in use; failure leaves the last good candidate installed.
  for (int i = 0; i < 9; ++i) {
    auto snap = build_snapshot(r.p, 8, ++r.version);
    project_session(*snap, r.p, r.model);
    snap->session.columns[0].note_edit = {key, clip, start.run, 3};
    if (!r.engine.submit(std::move(snap))) { --r.version; break; }
  }
  r.render(int(edge - r.samples));
  CHECK(!(timeline.seen(SnapEvent::LastRead, old_version) || timeline.seen(SnapEvent::Published, old_version)));
  CHECK(r.engine.session_capture(0).run == start.run && !r.engine.session_capture(0).note_revision);
  auto seen = [&](Event::Kind kind, int pitch, uint64_t sample) {
    return std::count_if(timeline.begin(), timeline.end(), [&](const auto& e) {
      return e.kind == kind && e.id == pitch && e.sample == sample && e.run == start.run;
    });
  };
  CHECK(seen(Event::On, 41, edge - 24000) == 1);
  CHECK(seen(Event::On, 72, edge) == 0);
  r.render(12);
  const auto effective = r.engine.session_capture(0);
  CHECK(effective.note_revision == 3 && effective.run == start.run && effective.local == 0);
  CHECK(r.engine.session_capture(1).run == other.run);
  CHECK(seen(Event::On, 72, edge) == 1 && seen(Event::On, 40, edge) == 0);
  CHECK(seen(Event::On, 69, edge) == 0 && seen(Event::On, 70, edge) == 0);
  r.engine.collect_garbage();
  r.render(int(old_off + 6 - r.samples));
  r.engine.collect_garbage();
  CHECK(timeline.seen(SnapEvent::LastRead, old_version) && timeline.seen(SnapEvent::Collected, old_version));
  CHECK(seen(Event::Off, 40, old_off) == 1);  // sustained note paid its ORIGINAL Off across the cutover
  CHECK(!timeline.overflow);
  r.stop();
}

void ui_edit_session_during_playback() {
  auto p = project(true);
  for (auto& t : p.tracks) t.arrangement.clear();
  for (auto& clip : p.clips) {
    clip.lanes.clear();
    for (auto& n : clip.notes) n.id = clip.next_note_id++;
  }
  SessionFileLayout board;
  board.present = true;
  const auto a = p.clips[0].id, bass = p.clips[1].id;
  board.tracks[0][0] = {a, false};
  board.tracks[0][2] = {0, true};
  board.tracks[1][0] = {bass, false};
  board.tracks[1][1] = {a, false};  // a shared clip must not be mutable through this alias
  SessionScreen ui(p, board);
  auto& app = ui.app;
  ui.frame(); ui.tap(kR2); ui.tap(kL);
  const auto drum = app.engine().session_capture(0);
  CHECK(drum.run && drum.clip == a);
  ui.tap(kRight); ui.tap(kA);  // a different track, not started
  CHECK(app.session_roll() && app.open_clip() && app.open_clip()->id == bass);
  CHECK(app.engine().session_capture(0).run == drum.run && !app.editor_session_capture().run);
  const auto n = app.open_clip()->notes.size();
  ui.tap(kRight); ui.tap(kRight); ui.tap(kRight); ui.tap(kA); // past the held note at beat one
  CHECK(app.open_clip()->notes.size() == n+1);
  ui.tap(kSelect | kB);
  CHECK(app.open_clip()->notes.size() == n);
  ui.tap(kSelect | kA);
  CHECK(app.open_clip()->notes.size() == n+1);
  CHECK(!app.editor_session_capture().run);
  ui.tap(kStart);  // launch this editor's idle slot while the backing slot keeps playing
  CHECK(app.engine().session_state(1).queued == 0 && app.engine().session_capture(0).run == drum.run);
  ui.tap(kStart);  // cancel before the boundary
  CHECK(app.engine().session_state(1).queued == -1);
  ui.tap(kL2);
  CHECK(app.view() == App::View::Session && app.engine().playing());
  ui.focused(0,1);

  ui.tap(kDown); ui.tap(kA);
  CHECK(app.open_clip() && app.open_clip()->id == a && !app.editor_session_capture().run);
  const auto old_drum = *app.open_clip();
  CHECK(!app.add_editor_note(a, note(Q/3, 77, Q/4)));
  CHECK(*app.open_clip() == old_drum);  // even though the assigned track has no playing clip
  ui.tap(kL2); ui.tap(kUp); ui.tap(kLeft);
  ui.tap(kX);
  if (ui.menu_row("Duplicate to empty slot") >= 0) ui.tap(kA);
  CHECK(app.inspector_title() == "Duplicate to empty slot");
  CHECK(std::none_of(app.inspector_fields().begin(), app.inspector_fields().end(),
                     [](const auto& f) { return f.label == "Scene 3"; }));  // preserve STOP
  if (ui.menu_row("Scene 2") >= 0) ui.tap(kA);
  ui.focused(1,0);
  CHECK(app.project().clips.size() == p.clips.size()+1 && app.project().clips.back().id != a);
  const auto copy = app.project().clips.back().id;
  CHECK(app.engine().session_capture(0).run == drum.run);
  ui.tap(kA);
  CHECK(app.open_clip() && app.open_clip()->id == copy && !app.editor_session_capture().run);
  CHECK(app.add_editor_note(copy, note(Q/3, 74, Q/4)));
  ui.tap(kL2);
  CHECK(app.engine().session_capture(0).clip == a && app.engine().session_state(0).queued == -1);
  ui.tap(kL);
  CHECK(app.engine().session_state(0).queued == 1);
  ui.tap(kA);  // exact queued destination, still not actually playing
  CHECK(app.editor_session_status(app.editor_session_capture()) == "EDIT / QUEUED");
  CHECK(!app.add_editor_note(copy, note(Q/4, 76, Q/4)));
  ui.tap(kL2); ui.tap(kL);  // same cue cancels with the existing tap policy
  ui.tap(kUp); ui.tap(kA); ui.frame();
  CHECK(app.editor_session_capture().run == drum.run);
  CHECK(app.add_editor_note(a, note(Q/4, 42, Q/4)));
  CHECK(app.editor_session_status(app.editor_session_capture()) == "PLAYING / NEXT LOOP");
  CHECK(app.engine().session_capture(0).note_revision == 0);
  ui.frame();
  const auto audio = [&](int blocks) {
    std::array<float, 2*256> out{};
    while (blocks--) ui.platform.audio_cb(ui.platform.audio_user, out.data(), 256);
  };
  audio(190);
  ui.frame();
  CHECK(app.editor_session_capture().run == drum.run && app.editor_session_capture().note_revision > 0);
  ui.tap(kL2); ui.tap(kDown); ui.tap(kL);
  CHECK(app.engine().session_capture(0).run == drum.run && app.engine().session_state(0).queued == 1);
  audio(380);
  ui.frame(); ui.tap(kA);
  CHECK(app.editor_session_capture().run != drum.run && app.editor_session_capture().clip == copy);
  ui.tap(kR | kStart);
  CHECK(!app.engine().playing() && !app.editor_session_capture().run);
  app.stop();
}
void performance_macro_audio() {
  // Fixed internals PCM: synthesized pan isolates both groups without a dependency on a device.
  Project p = project();
  SessionGrid grid;
  grid.install(p); grid.refresh(p, 8);
  for (int i = 0; i < 2; ++i) {
    p.tracks[i].mix_track_id = uint64_t(100+i);
    p.tracks[i].mix_group = uint8_t(i+1);
    p.tracks[i].pan = i ? 1.f : -1.f;
    p.clips[i].notes = {note(0, uint8_t(55 + i * 8), 2*Q)};
    p.clips[i].lanes.clear();
  }
  p.master_insert.type = InsertFxType::BusComp;
  p.master_insert.bus_comp = 30;
  constexpr uint64_t generation = 42;
  Engine baseline(16), fx(16);
  auto start = [&](Engine& e) {
    auto s = build_snapshot(p, 8, 1);
    s->mix_project_generation = generation;
    project_session(*s, p, grid);
    CHECK(e.submit(std::move(s)));
    e.play();
  };
  auto audio = [&](Engine& e, int frames, int chunk = 257) {
    std::vector<float> output(size_t(frames * 2));
    for (int at = 0; at < frames;) {
      const int n = std::min(chunk, frames - at);
      HeapCalls heap;
      callback_heap = &heap;
      e.render(output.data() + 2 * at, n);
      callback_heap = nullptr;
      CHECK(!heap.allocated && !heap.freed);
      at += n;
    }
    return output;
  };
  auto power = [](const std::vector<float>& x, int c) {
    double sum = 0;
    for (size_t i = c; i < x.size(); i += 2) sum += double(x[i])*x[i];
    return sum;
  };
  start(baseline); start(fx);
  const auto natural = audio(baseline, 4096), idle = audio(fx, 4096);
  CHECK(natural == idle && !fx.performance_macro_busy());
  CHECK(power(idle, 0) > .001 && power(idle, 1) > .001);
  auto set = [&](uint64_t solo, uint8_t groups, PerformanceFilter filter) {
    fx.set_performance_macro({generation, fx.stop_generation(), solo, groups, filter, false});
  };
  set(0, 1, PerformanceFilter::Off);
  audio(fx, 512);
  const auto muted = audio(fx, 1000);
  std::printf("Macro group mute power L=%.9g R=%.9g\n", power(muted, 0), power(muted, 1));
  CHECK(power(muted, 0) < 1.e-10 && power(muted, 1) > .001);
  // A held SOLO bypasses only its overlay Group mute, leaving the other track's source alone.
  set(grid.slot_key(0, 0).track, 1, PerformanceFilter::Off);
  audio(fx, 512);
  const auto solo = audio(fx, 1000);
  CHECK(power(solo, 0) > .001 && power(solo, 1) == 0);
  set(0, 1, PerformanceFilter::Off);
  audio(fx, 512);
  const auto restored = audio(fx, 1000);
  std::printf("Macro post-solo power L=%.9g R=%.9g\n", power(restored, 0), power(restored, 1));
  CHECK(power(restored, 0) < 1.e-10 && power(restored, 1) > .001);
  set(0, 0, PerformanceFilter::HighPass);
  audio(fx, 125);
  CHECK(fx.performance_macro_busy());
  set(0, 0, PerformanceFilter::Off);
  audio(fx, 2879, 193);
  CHECK(fx.performance_macro_busy());
  audio(fx, 1);
  CHECK(!fx.performance_macro_busy());

  // Rebinding after replacement must not reinterpret an active request as a new project.
  set(0, 0, PerformanceFilter::LowPass); audio(fx, 512);
  const auto previous = fx.stop_generation();
  for (int i = 0; i < 512; ++i) fx.audition(0, 60, .002f); // saturate commands
  fx.stop();
  audio(fx, 2880);
  CHECK(fx.stop_generation() > previous && !fx.playing() && !fx.performance_macro_busy());
  fx.set_performance_macro({generation, previous, 0, 1, PerformanceFilter::LowPass, false});
  audio(fx, 256);
  CHECK(!fx.performance_macro_busy());
}


void performance_macro_filters_and_wav() {
  constexpr uint64_t generation = 42;
  auto gain = [&](PerformanceFilter filter, double frequency) {
    Snapshot s;
    s.mix_project_generation = generation;
    PerformanceMacroDsp<Engine::kSubBlock, Engine::kSampleRate> dsp;
    dsp.adopt(nullptr, s);
    dsp.set({generation, 0, 0, 0, filter, false}, &s);
    double wet = 0, dry = 0;
    for (int i = 0; i < 24000; i += Engine::kSubBlock) {
      float buffer[2*Engine::kSubBlock];
      for (int j = 0; j < Engine::kSubBlock; ++j)
        buffer[2*j] = buffer[2*j+1] = float(std::sin((i+j) * (6.283185307179586 * frequency / Engine::kSampleRate)));
      if (i >= 12000) for (float v : buffer) dry += double(v)*v;
      dsp.process_filter(buffer, Engine::kSubBlock);
      if (i >= 12000) for (float v : buffer) wet += double(v)*v;
    }
    return std::sqrt(wet/dry);
  };
  CHECK(gain(PerformanceFilter::HighPass, 100.) < .03);
  CHECK(gain(PerformanceFilter::HighPass, 2500.) > .97);
  CHECK(gain(PerformanceFilter::LowPass, 100.) > .97);
  CHECK(gain(PerformanceFilter::LowPass, 2500.) < .05);

  Rig r;
  auto s = build_snapshot(r.p, 8, ++r.version);
  s->mix_project_generation = generation;
  project_session(*s, r.p, r.model);
  CHECK(r.engine.submit(std::move(s)));
  r.render(12);
  r.send(Action::LaunchScene); r.render(12);
  auto set = [&](PerformanceFilter filter) {
    r.engine.set_performance_macro({generation, r.engine.stop_generation(), 0, 0, filter, false});
  };
  set(PerformanceFilter::HighPass); r.render(128);
  const auto stamp = r.engine.session_capture(0);
  CHECK(stamp.run && !r.engine.start_session_loop_capture(generation, stamp));
  set(PerformanceFilter::Off); r.render(2879);
  CHECK(!r.engine.start_session_loop_capture(generation, stamp));
  r.render(1);
  const auto take = r.engine.start_session_loop_capture(generation, stamp);
  CHECK(take);
  // Competing posted command loses to the already-accepted bounce, even before its first sample.
  set(PerformanceFilter::LowPass); r.render(12);
  CHECK(take && !r.engine.performance_macro_busy() && !r.engine.music_capture_info(take).terminal());
  CHECK(r.engine.cancel_music_capture(take)); r.render(12);
  CHECK(r.engine.release_music_capture(take, true));
  r.render(2880);
  CHECK(!r.engine.performance_macro_busy());  // rejected effect never springs back after export
}

void ui_performance_macro() {
  auto p = project(true);
  p.key = 0; p.scale = ScaleType::Major;
  for (auto& clip : p.clips) { clip.notes.clear(); clip.lanes.clear(); }
  SessionFileLayout board;
  board.present = true;
  board.tracks[0][0] = {p.clips[0].id, false};
  board.tracks[1][0] = {p.clips[1].id, false};
  SessionScreen ui(p, board, 640, 480, 1);
  auto& app = ui.app;
  auto& wire = ui.platform.fake_midi.sent;
  const auto baseline = save_project(app.project());
  ui.frame(); ui.tap(kR2);
  CHECK(app.view() == App::View::Session);
  ui.frame(kR2);
  CHECK(app.view() == App::View::Session && !app.performance_macro_open());
  ui.frame();
  CHECK(app.view() == App::View::PianoRoll);  // R2 release pages from Session to SEQ
  CHECK(app.tab_rect(App::View::Session).x < app.tab_rect(App::View::PianoRoll).x);
  CHECK(app.tab_rect(App::View::PianoRoll).x < app.tab_rect(App::View::Instrument).x);
  ui.tap(kR2);
  CHECK(app.view() == App::View::Instrument);
  ui.tap(kL2);
  CHECK(app.view() == App::View::PianoRoll);
  ui.tap(kL2);
  CHECK(app.view() == App::View::Session);
  ui.tap(kX);
  const std::string inspector = app.inspector_title();
  ui.frame(kR2); ui.frame(kR2 | kY); ui.frame();
  CHECK(!app.performance_macro_open() && app.inspector_title() == inspector);
  ui.tap(kB);
  ui.tap(kL | kY);  // the original Play Mode
  ui.frame(kY);
  ui.frame(kY | kR2);
  CHECK(!app.performance_macro_open());  // Y was a real immediate note before the modifier
  ui.frame(); ui.frame();
  CHECK(std::count_if(wire.begin(), wire.end(), [](const auto& m){ return m.is_note_on() && m.data1 == 67; }) == 1);
  CHECK(std::count_if(wire.begin(), wire.end(), [](const auto& m){ return m.is_note_off() && m.data1 == 67; }) == 1);
  wire.clear();
  ui.frame(kDown); ui.frame(kDown | kR2); ui.frame(kDown | kR2 | kY);
  CHECK(app.performance_macro_open());
  const auto rect = app.content_rect();
  const int m = std::max(6, int(app.u(10)));
  const Rect shell = rect.inset(m);
  CHECK(ui.at(shell.x + shell.w / 2, shell.y) == app.theme().outline_var.argb);
  ui.frame(kDown); ui.frame(); ui.frame();
  CHECK(std::count_if(wire.begin(), wire.end(), [](const auto& m){ return m.is_note_on() && m.data1 == 60; }) == 1);
  CHECK(std::count_if(wire.begin(), wire.end(), [](const auto& m){ return m.is_note_off() && m.data1 == 60; }) == 1);
  CHECK(std::none_of(wire.begin(), wire.end(), [](const auto& m){ return m.is_note_on() && m.data1 == 67; }));
  wire.clear();

  // Read the interiors of the rounded M3E face tiles.
  const int ox = shell.x + int(app.u(16)), oy = shell.y + int(app.u(10)), ow = shell.w - int(app.u(32));
  const int roof = oy + int(app.u(54)), row_step = std::max(3, (shell.bottom() - roof - int(app.u(16))) / 3);
  const int half = ow / 2, gap = std::max(4, int(app.u(6))), cw = std::max(1, (half - gap * 3) / 3);
  const int face_x = ox + half, face_y = roof;
  const auto tile_bg = [&](int col, int row) {
    return ui.at(face_x + col * (cw + gap) + cw / 2, face_y + row * row_step + row_step / 2);
  };
  const auto lit = app.theme().primary.argb;
  ui.frame(kY); CHECK(app.engine().performance_macro_busy());
  CHECK(tile_bg(0, 1) == lit);  // physical Y: left, high pass
  CHECK(tile_bg(1, 0) != lit && tile_bg(2, 1) != lit && tile_bg(1, 2) != lit);
  ui.frame(kY | kR2); CHECK(app.performance_macro_open()); // not a new Y down
  ui.frame(kR2); ui.frame(kY | kR2);
  CHECK(!app.performance_macro_open());
  ui.frame(kY); ui.frame(); ui.frame();
  CHECK(wire.empty());  // the old HPF button cannot turn into a pad after exit
  ui.tap(kR2 | kY | kA);
  CHECK(!app.performance_macro_open());
  ui.tap(kR2 | kY); CHECK(app.performance_macro_open());
  ui.frame(kA); CHECK(app.engine().performance_macro_busy());
  CHECK(tile_bg(2, 1) == lit);  // physical A: right, low pass
  CHECK(tile_bg(1, 0) != lit && tile_bg(0, 1) != lit && tile_bg(1, 2) != lit);
  for (int n = 0; n < 12; ++n) ui.frame();  // settle the filter tail before the next scenario
  ui.tap(kDown); CHECK(app.engine().performance_macro_busy());
  InputState drop;
  drop.held = kR2 | kY;
  drop.input_discontinuity = true;
  CHECK(app.frame(drop, ui.canvas));
  CHECK(!app.performance_macro_open());
  ui.frame(drop.held); ui.frame(); ui.frame();
  CHECK(!app.engine().performance_macro_busy() && save_project(app.project()) == baseline);
  ui.tap(kR2 | kY); CHECK(app.performance_macro_open());
  ui.tap(kStart);
  CHECK(app.engine().playing());  // bare Start launches the bound Scene without leaving the layer
  ui.tap(kR | kStart);
  CHECK(!app.engine().playing() && !app.performance_macro_open());
  app.stop();
}

void fill_model_and_portable() {
  auto p = project();
  for (auto& c : p.clips) for (auto& n : c.notes) n.id = c.next_note_id++;
  SessionGrid grid;
  grid.install(p); grid.refresh(p, 8); grid.seed(p);
  EditHistory edits(p, &grid);
  const auto old = save_project(p);
  const auto key = grid.fill_key(1, 0);
  const ClipId id = edits.create_session_clip(key, p.bar_ticks());
  CHECK(id && edits.add_note(id, note(Q, 79, Q / 2)));
  CHECK(!edits.set_session_slot(grid.slot_key(2, 0), {id, false}));
  CHECK(!edits.set_session_slot(grid.fill_key(2, 1), {id, false}));
  CHECK(edits.resize_fill_row(1, 2));
  CHECK(edits.add_note(id, note(p.bar_ticks() + Q, 84, Q)));
  const auto count = p.find_clip(id)->notes.size();
  CHECK(edits.resize_fill_row(1, 1) && p.find_clip(id)->notes.size() == count);
  CHECK(edits.undo() && grid.fill_bars[1] == 2 && p.find_clip(id)->length == 2 * p.bar_ticks());
  CHECK(edits.redo() && grid.fill_bars[1] == 1 && p.find_clip(id)->notes.size() == count);
  edits.move_track(0, 1);
  grid.refresh(p, 8);
  CHECK(grid.fill_key(1, 1).track == key.track && grid.slot(key)->clip == id && p.find_clip(id)->track == 1);
  CHECK(edits.undo()); grid.refresh(p, 8);
  CHECK(grid.fill_key(1, 0).track == key.track && p.find_clip(id)->track == 0);
  CHECK(edits.redo()); grid.refresh(p, 8);
  CHECK(grid.fill_key(1, 1).track == key.track && p.find_clip(id)->track == 1);
  edits.clear_track(1);
  CHECK(!p.find_clip(id) && !grid.slot(key)->clip);
  CHECK(edits.undo());
  CHECK(p.find_clip(id) && grid.slot(key)->clip == id);
  const auto saved = grid.file_layout(p);
  CHECK(saved.valid_fill(p) && saved.fill_tracks[1][1] == id);
  const auto bytes = save_project(p, &saved);
  CHECK(bytes.size() > 8 && bytes[4] == kProjectFormatFill);
  CHECK(!old.empty() && old[4] != kProjectFormatFill);
  Project loaded;
  SessionFileLayout layout;
  std::string error;
  CHECK(load_project(bytes.data(), bytes.size(), loaded, error, &layout));
  CHECK(layout.fill_tracks == saved.fill_tracks && save_project(loaded, &layout) == bytes);
  Project projected;
  CHECK(load_project(bytes.data(), bytes.size(), projected, error) && !projected.find_clip(id));
  auto swapped = saved;
  std::swap(swapped.fill_tracks[0], swapped.fill_tracks[1]);
  CHECK(!swapped.valid_fill(p) && save_project(p, &swapped).empty());
  auto malformed = bytes;
  const std::array<uint8_t, 4> tag{{'F','I','L','L'}};
  auto chunk = std::search(malformed.begin(), malformed.end(), tag.begin(), tag.end());
  CHECK(chunk != malformed.end());
  if (chunk == malformed.end() || chunk + 8 + 6 + 2*kFillRows*4 > malformed.end()) return;
  // The owner has a duplicate-safe, independently serialized second binding to compare.
  const auto lanes = chunk + 8 + 6;
  for (int i = 0; i < kFillRows*4; ++i) std::iter_swap(lanes + i, lanes + kFillRows*4 + i);
  CHECK(!load_project(malformed.data(), malformed.size(), loaded, error, &layout));
  auto old_header = bytes;
  old_header[4] = uint8_t(kProjectFormatRouting);
  CHECK(!load_project(old_header.data(), old_header.size(), loaded, error, &layout));
  p.set_time_signature(7, 8); // meter transition must preserve and show old authored notes
  const auto old_meter = save_project(p, &saved);
  CHECK(load_project(old_meter.data(), old_meter.size(), loaded, error, &layout));
  CHECK(loaded.find_clip(id) && loaded.find_clip(id)->length != loaded.bar_ticks());
  // Real App portable Save, then open from its committed bundle rather than a model in memory.
  std::string path = "/tmp/twill-fill-portable-XXXXXX";
  if (!::mkdtemp(path.data())) { CHECK(false); return; }
  const int fd = ::open(path.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  CHECK(fd >= 0);
  if (fd >= 0) {
    ExitUi ui;
    ui.host.root = fd;
    ui.host.files[App::kAutosaveName] = bytes;
    ui.start();
    CHECK(ui.app.save_portable_copy("Fill proof"));
    ui.wait_for_portable();
    PortableBundle bundle;
    CHECK(portable_open(fd, "Fill proof", false, bundle, error) &&
          bundle.song == bytes && ui.app.project().find_clip(id));
    ui.app.stop();
    ::close(fd);
  }
  std::error_code cleanup;
  std::filesystem::remove_all(path, cleanup);
  CHECK(!cleanup);
}

void fill_phase(bool session, bool early, int frames) {
  Rig r(false, frames, 0, 120, session ? 7 : 4, session ? 8 : 4);
  r.trace.storage.resize(300000);
  const Tick beat = r.p.beat_ticks(), bar = r.p.bar_ticks();
  const int bar_samples = bar * 25, beat_samples = beat * 25;
  const int row = session ? 1 : 0;
  CHECK(r.model.set_fill_bars(row, session ? 2 : 1));
  r.p.loop_end = bar;
  const auto arrangement = [&](int track, size_t index, std::initializer_list<Note> notes) {
    auto& cl = r.p.clips[index];
    cl.length = bar; cl.notes = notes; cl.lanes.clear();
    r.p.tracks[track].arrangement = {{0, cl.id, 0, bar}};
  };
  arrangement(0, 0, {note(0, 41, bar), note(3*beat, 43, beat/2)});
  arrangement(1, 1, {note(0, 51, beat), note(2*beat, 52, beat/2), note(3*beat, 53, beat/2)});
  const ClipId next = r.p.clips[2].id;
  r.p.clips[2].length = bar;
  r.p.clips[2].notes = {note(0, 60, beat/2), note(beat, 61, beat/2), note(2*beat, 62, beat/2)};
  r.p.clips[2].lanes.clear();
  auto& filler = r.p.add_clip(0, r.model.fill_length(r.p, row));
  const ClipId id = filler.id;
  filler.session_only = true;
  filler.notes = {note(0, 77, beat/8), note(2*beat, 78, bar), note(3*beat, 79, beat/2)};
  if (session) filler.notes.push_back(note(bar+beat, 80, beat/2));
  CHECK(r.model.set_slot(r.model.fill_key(row, 0), {id, false}));
  auto s = build_snapshot(r.p, 8, ++r.version);
  s->mix_project_generation = 42;
  project_session(*s, r.p, r.model);
  CHECK(r.engine.submit(std::move(s)));
  r.render(12);
  const auto start = r.samples;
  if (session) r.send(Action::LaunchScene);
  else r.engine.play();
  r.render(2*beat_samples);
  CHECK(r.engine.playing() && r.engine.session_mode() == session);
  const auto other = r.engine.session_capture(1);
  // Request a normal cue before punching. At its bar boundary the hidden track
  // changes its base source, without playing any of its new history over Fill.
  if (session) r.send(Action::LaunchSlot, 2);
  PerformanceMacroRequest hold{42, r.engine.stop_generation(), 0, 0, PerformanceFilter::Off, false,
                                1, r.model.epoch, r.model.generation, row};
  r.engine.set_performance_macro(hold);
  r.render(12);
  CHECK(r.engine.fill_status().mask == 1 && r.engine.fill_status().result == Engine::FillResult::Playing);
  const auto has = [&](int track, int pitch, uint64_t at) {
    return std::any_of(r.trace.on.begin(), r.trace.on.begin()+r.trace.count_on, [&](const auto& on) {
      return on.track == track && on.pitch == pitch && on.sample == at;
    });
  };
  CHECK(has(0, 78, start + 2*beat_samples) && !has(0, 77, start + 2*beat_samples));
  CHECK(has(1, 52, start + 2*beat_samples));
  auto advance = [&](uint64_t end) { if (end > r.samples) r.render(int(end - r.samples)); };
  if (early) {
    const auto release = start + (session ? bar_samples + beat_samples + 12 : 3*beat_samples);
    advance(release);
    if (session) {
      CHECK(r.engine.session_state(0).active == 1 && !r.engine.session_capture(0).run);
      CHECK(r.engine.fill_status().mask == 1 && !has(0, 60, start+bar_samples) && !has(0, 61, start+bar_samples+beat_samples));
    }
    r.engine.set_performance_macro({});
    r.render(12);
    CHECK(r.engine.fill_status().result == Engine::FillResult::Finished && !r.engine.fill_status().mask);
    if (session) {
      const auto resumed = r.engine.session_capture(0);
      CHECK(resumed.clip == next && resumed.local >= beat && resumed.run);
      CHECK(r.engine.session_capture(1).run == other.run);
      advance(start+bar_samples+2*beat_samples+12);
      CHECK(has(0, 62, start+bar_samples+2*beat_samples));
    } else {
      CHECK(has(0, 43, release) && !has(0, 79, release));
      CHECK(has(1, 53, release));
    }
  } else {
    const auto end = start + bar_samples * (session ? 2 : 1);
    advance(end+12);
    CHECK(r.engine.fill_status().result == Engine::FillResult::Finished && !r.engine.fill_status().mask);
    advance(end+beat_samples*3);
    CHECK(!has(0, 77, end) && !has(0, 78, end+2*beat_samples));  // key still down, no autorepeat
    if (session) CHECK(r.engine.session_capture(0).clip == next && r.engine.session_capture(1).run == other.run);
    else CHECK(has(0, 41, end));
  }
  CHECK(std::count_if(r.trace.begin(), r.trace.end(), [&](const auto& e) {
    return e.clip == id && e.kind == Event::Off && e.id == 78;
  }) == 1);
  CHECK(!r.trace.overflow);
}


void fill_voice_ownership(bool kit, bool reverse = false) {
  Project p;
  auto& track = p.tracks.emplace_back();
  track.voices = 1;
  SampleData sample;
  if (kit) {
    track.instrument = InstrumentType::Sampler;
    track.sampler.mode = SamplerMode::Kit;
    track.sampler.kit[0].pan = -1;
    track.sampler.kit[1].pan = 1;
    track.sampler.kit[0].choke = track.sampler.kit[1].choke = 1;
    sample.frames = 32000;
    sample.channels = 1;
    sample.pcm.resize(size_t(sample.frames));
    for (int i = 0; i < sample.frames; ++i)
      sample.pcm[size_t(i)] = int16_t(10000 * std::sin(i * .023));
  }
  SessionGrid grid;
  grid.install(p); grid.refresh(p, 8);
  auto& f = p.add_clip(0, p.bar_ticks());
  f.session_only = true;
  f.notes = {note(Q/8, kit ? kKitFirstNote+1 : 99, Q)};
  CHECK(grid.set_slot(grid.fill_key(0,0), {f.id, false}));
  auto s = build_snapshot(p, 8, 1);
  s->mix_project_generation = 42;
  project_session(*s, p, grid);
  if (kit) s->tracks[0].kit[0] = s->tracks[0].kit[1] = &sample;
  Engine engine(8);
  CHECK(engine.submit(std::move(s)));
  std::array<float, 2 * 256> out{};
  engine.render(out.data(), 12);
  if (!reverse) CHECK(engine.live_input(0, 0, kit ? kKitFirstNote : 53, 100));
  engine.play();
  engine.render(out.data(), 12);
  engine.set_performance_macro({42, engine.stop_generation(), 0, 0, PerformanceFilter::Off, false,
                                1, grid.epoch, grid.generation, 0});
  if (reverse) {
    // Fill hits first. An ordinary hit with the same choke group must not kill it either.
    for (int i = 0; i < 18; ++i) engine.render(out.data(), 256);
    CHECK(engine.live_input(0, 0, kKitFirstNote, 100));
  }
  for (int i = 0; i < 18; ++i) {
    HeapCalls count;
    callback_heap = &count;
    engine.render(out.data(), 256);
    callback_heap = nullptr;
    CHECK(!(count.allocated || count.freed));
  }
  CHECK(engine.fill_status().result == Engine::FillResult::Playing);
  double left = 0., right = 0.;
  for (int i = 0; i < 256; ++i) { left += std::abs(out[2*i]); right += std::abs(out[2*i+1]); }
  CHECK(left > .01);  // held external note is still playing; scoped kit choke did not kill it
  if (kit) CHECK(right > .01 && !engine.fill_missed_notes());
  else CHECK(engine.fill_missed_notes() == 1);  // mono held owner wins over the Fill hit
  const auto before = engine.stop_generation();
  for (int i = 0; i < 512; ++i) engine.live_input(63, 0, 0, 0);
  engine.stop();
  engine.render(out.data(), 256);
  CHECK(engine.stop_generation() > before && !engine.fill_status().mask && !engine.playing());
}


void fill_yields_to_ordinary(bool same_track) {
  Project p;
  p.tracks.resize(2);
  for (Track& track : p.tracks) track.voices = same_track ? 2 : 4;
  SessionGrid grid;
  grid.install(p); grid.refresh(p, 8);
  const int destination = same_track ? 0 : 1;
  auto& fill = p.add_clip(destination, p.bar_ticks());
  fill.session_only = true;
  fill.notes = {note(Q/8, 90, Q)};
  CHECK(grid.set_slot(grid.fill_key(0, destination), {fill.id, false}));
  auto s = build_snapshot(p, 8, 1);
  s->mix_project_generation = 42;
  project_session(*s, p, grid);
  Engine e(same_track ? 8 : 2);
  Trace trace; e.set_observer(&trace);
  CHECK(e.submit(std::move(s)));
  std::array<float, 2 * 256> out{};
  e.render(out.data(), 12);
  CHECK(e.live_input(0, 0, 49, 100));
  e.play(); e.render(out.data(), 12);
  e.set_performance_macro({42, e.stop_generation(), 0, 0, PerformanceFilter::Off, false,
                           3, grid.epoch, grid.generation, 0});
  for (int i = 0; i < 18; ++i) e.render(out.data(), 256);
  const auto voices_held = [&](Event::Kind kind) {
    return std::count_if(trace.begin(), trace.end(), [&](const auto& hit) {
      return hit.clip == fill.id && hit.kind == kind && hit.id == 90;
    });
  };
  CHECK(voices_held(Event::On) == 1 && voices_held(Event::Off) == 0);
  CHECK(e.live_input(1, destination, 60, 100));
  e.render(out.data(), 256);
  CHECK(voices_held(Event::Off) == 1);  // the newcomer evicts Fill, not the older live owner
  CHECK(e.fill_status().result == Engine::FillResult::Playing); // note pressure, not a source change
}

void ui_fill_author_and_trigger() {
  auto p = project();
  for (auto& c : p.clips)
    for (auto& n : c.notes) n.id = c.next_note_id++;
  SessionFileLayout board;
  board.present = true;
  board.tracks[0][0] = {p.clips[0].id, false};
  board.tracks[1][0] = {p.clips[1].id, false};
  SessionScreen ui(p, board);
  auto& app = ui.app;
  ui.frame(); ui.tap(kR2); ui.tap(kX);
  if (ui.menu_row("Edit Fill Scenes") >= 0) ui.tap(kA);
  ui.tap(kStart); ui.tap(kL);
  CHECK(!app.engine().playing() && app.view() == App::View::Session);
  ui.tap(kA);  // new blank Fill stays on the grid
  CHECK(app.view() == App::View::Session && !app.fill_roll() && app.project().clips.size() == p.clips.size() + 1);
  const auto id = app.project().clips.back().id;
  ui.tap(kA);
  CHECK(app.fill_roll() && app.open_clip()->id == id && id != p.clips[0].id);
  CHECK(app.editor_session_status(app.editor_session_capture()) == "FILL EDIT");
  const auto plain = app.add_editor_note(id, note(0, 87, Q));
  CHECK(plain);
  auto locked = note(Q, 88, Q); locked.set_lock(kParamTimbre, .5f);
  CHECK(!app.add_editor_note(id, locked));
  ui.tap(kStart);
  CHECK(app.fill_roll() && !app.engine().playing());
  ui.tap(kL2);
  ui.tap(kX);
  if (ui.menu_row("Arm Fill 1") >= 0) ui.tap(kA);
  ui.tap(kDown); // browsing another row cannot arm it
  ui.tap(kB);    // back to main grid
  ui.tap(kStart); CHECK(app.engine().playing());
  ui.tap(kR2 | kY); CHECK(app.performance_macro_open());
  ui.frame(kRight);
  CHECK(app.engine().fill_status().result == Engine::FillResult::Playing &&
        app.engine().fill_status().row == 0 && app.engine().fill_status().mask == 1);
  ui.frame(); CHECK(app.engine().fill_status().result == Engine::FillResult::Finished);
  ui.tap(kR | kStart); CHECK(!app.engine().playing() && !app.performance_macro_open());
  app.stop();
}

void grain_sampler() {
  SampleData sample;
  std::vector<float> input(2 * 24000);
  for (size_t i = 0; i < input.size() / 2; ++i) {
    input[2 * i] = float(std::sin(i * .043) * (.15 + .25 * i / 24000));
    input[2 * i + 1] = float(std::sin(i * .039) * (.25 - .15 * i / 24000));
  }
  sample.set_from_float(input, 2);
  Project p;
  p.mix.limiter = false;
  p.tracks.resize(1);
  Track& t = p.tracks[0];
  t.instrument = InstrumentType::Sampler;
  t.sampler.mode = SamplerMode::Grain;
  t.sampler.sample = "Samples/Example.wav";
  t.sampler.grain_position = .3f;
  t.sampler.grain_size = 1.f;
  t.sampler.grain_density = 1.f;
  t.voices = 3;
  auto& clip = p.add_clip(0, 4 * Q);
  t.arrangement.push_back({0, clip.id, 0, 4 * Q});
  for (int i = 0; i < 3; ++i) clip.notes.push_back(note(0, uint8_t(58 + i * 3), Q));
  clip.notes[0].set_lock(kParamGrainPosition, .8f);
  clip.lanes = {{kParamGrainPosition, {{0, .12f}, {Q / 2, .85f}}}};
  t.mods[0].type = ModType::Velocity;
  t.mods[0].dest = kParamGrainSize;
  t.mods[0].depth = -.5f;
  auto make_snapshot = [&](const Project& source, uint64_t rev) {
    return build_snapshot(source, 8, rev, [&](const std::string& name) -> const SampleData* {
      return name == t.sampler.sample ? &sample : nullptr;
    });
  };
  const auto file = save_project(p);
  CHECK(file.size() > 8 && file[4] == kProjectFormatGrain);
  Project loaded;
  std::string error;
  CHECK(load_project(file.data(), file.size(), loaded, error));
  CHECK(loaded.tracks.size() == 1);
  CHECK(loaded.tracks[0].sampler == t.sampler && save_project(loaded) == file);
  CHECK(portable_source_supported(file, error));
  const auto sound = save_sound(t, "Texture");
  Track decoded;
  CHECK(load_sound(sound.data(), sound.size(), decoded, error));
  CHECK(decoded.sampler == t.sampler);
  auto tampered = file;
  tampered[4] = kProjectFormatActions;
  CHECK(!load_project(tampered.data(), tampered.size(), loaded, error));
  // Mixed-format file requires every audio feature it declared (GRNE, ROUT and ACTN).
  Project combined = p;
  combined.tracks[0].mix_group = 1;
  combined.actions.push_back({kTicksPerQuarter, 2 * kTicksPerQuarter, PerformanceFilter::HighPass, 0, false});
  auto combined_bytes = save_project(combined);
  Project round;
  CHECK(portable_source_supported(combined_bytes, error));
  CHECK(load_project(combined_bytes.data(), combined_bytes.size(), round, error));
  CHECK(round.tracks[0].mix_group == 1 && round.actions.size() == 1);
  auto mixed_tampered = combined_bytes;
  const std::array<uint8_t, 4> actn = {'A','C','T','N'};
  auto marker = std::search(mixed_tampered.begin() + 8, mixed_tampered.end(), actn.begin(), actn.end());
  CHECK(marker != mixed_tampered.end());
  if (marker != mixed_tampered.end()) *marker = 'X';
  CHECK(!load_project(mixed_tampered.data(), mixed_tampered.size(), round, error));

  auto render = [&](Project source, int block, bool live_session, bool churn) {
    Engine e(16);
    const int frames = 30000;
    std::vector<float> out(2 * frames);
    SessionGrid grid;
    auto make = [&](uint64_t ver) {
      auto s = make_snapshot(source, ver);
      if (live_session) project_session(*s, source, grid);
      return s;
    };
    if (live_session) {
      grid.install(source); grid.refresh(source, 8);
      CHECK(grid.bind(source, 0, 0, source.clips[0].id));
    }
    CHECK(e.submit(make(1)));
    // Apply snapshots and Session entry while stopped. No grain state can be armed here.
    std::array<float, 24> priming{};
    if (live_session) {
      e.render(priming.data(), 12);
      CHECK(e.request_session({Action::Enter, grid.epoch, 1, grid.generation, 0, 0, false, false,
                               Quantization::OneBar}) != 0);
      e.render(priming.data(), 12);
      CHECK(e.request_session({Action::LaunchSlot, grid.epoch, 1, grid.generation,
                               grid.columns[0].track, grid.scenes[0], true, false,
                               Quantization::OneBar}) != 0);
    } else e.play();
    for (int off = 0; off < frames;) {
      if (churn && off == 12000) CHECK(e.submit(make(2)));
      const int n = std::min({block, frames - off, off < 12000 ? 12000 - off : frames});
      HeapCalls heap;
      callback_heap = &heap;
      e.render(out.data() + 2 * off, n);
      callback_heap = nullptr;
      CHECK(heap.allocated == 0 && heap.freed == 0);
      off += n;
    }
    e.stop();
    e.render(priming.data(), 12);
    CHECK(!e.playing());
    return out;
  };

  const auto a = render(p, 256, false, false);
  const auto reopened = render(loaded, 256, false, true);
  CHECK(a == reopened); // an unchanged snapshot or save/reopen cannot restart grains
  CHECK(std::any_of(a.begin(), a.end(), [](float x) {return std::abs(x) > .02f;}));
  CHECK(std::all_of(a.begin(), a.end(), [](float x) {return std::isfinite(x) && std::abs(x) <= 1.f;}));
  const auto wav = encode_wav16(a.data(), int(a.size() / 2), 48000);
  CHECK(wav.size() == 44 + 2 * a.size());
  CHECK(wav == encode_wav16(reopened.data(), int(reopened.size() / 2), 48000));
  const auto session = render(p, 257, true, true);
  CHECK(std::any_of(session.begin(), session.end(), [](float x) {return std::abs(x) > .02f;}));
  Project without = p;
  without.clips[0].notes[0].num_locks = 0;
  CHECK(render(without, 256, false, false) != a);
  without = p;
  without.clips[0].lanes.clear();
  CHECK(render(without, 256, false, false) != a);
  without = p;
  without.tracks[0].mods[0] = {};
  CHECK(render(without, 256, false, false) != a);
  // Dormant extensions still reject legacy readers even after moving out of Grain mode.
  without.tracks[0].sampler = {};
  without.tracks[0].sampler.sample = t.sampler.sample;
  const auto parked = save_project(without);
  CHECK(parked.size() > 8 && parked[4] == kProjectFormatGrain);
  CHECK(load_project(parked.data(), parked.size(), round, error));
  CHECK(round.tracks[0].sampler.mode == SamplerMode::Single &&
        round.clips[0].notes[0].lock(kParamGrainPosition) &&
        round.clips[0].lanes[0].param == kParamGrainPosition);
}

}

int main() {
  grain_sampler();
  quantization(256, 120, 4, 4);
  quantization(700, 120, 4, 4);
  quantization(256, 123, 7, 8);
  quantization(700, 123, 7, 8);
  repeated_boundary_after_deadline();
  launch_quantization_choices();
  atomic_scenes();
  identity();
  layer_equivalence();
  midi_layers();
  aligned_mode_comparison();
  independent_live_owner();
  clip_bridge();
  arrangement_clip_transaction();
  ui_copy_section_with_trailing_rest();
  overdub_content();
  ui_launch_quantization();
  session_voice_parallelism();
  ui_and_pressure();
  ui_performance_brick_keys();
  ui_recall();
  ui_session_focus_and_local_labels();
  ui_live_sound_and_settings();
  ui_stick_navigation_and_performance();
  ui_create_session_clip_lengths();
  ui_save_exit_checkpoint();
  ui_save_exit_portable_checkpoint();
  staged_session_notes();
  ui_edit_session_during_playback();
  performance_macro_audio();
  performance_macro_filters_and_wav();
  ui_performance_macro();
  fill_model_and_portable();
  fill_phase(false, true, 257);
  fill_phase(false, false, 12);
  fill_phase(true, true, 257);
  fill_phase(true, false, 12);
  fill_voice_ownership(false);
  fill_voice_ownership(true);
  fill_voice_ownership(true, true);
  fill_yields_to_ordinary(true);
  fill_yields_to_ordinary(false);
  ui_fill_author_and_trigger();
  std::printf("Session gates: %d failed checks\n", failures);
  return failures ? 1 : 0;
}
