#include "app/App.h"
#include "model/ProjectFile.h"
#include "platform/null/NullPlatform.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <tuple>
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

  // Session (via Piano Roll) -> Arrangement, then Arrangement -> Arrangement.
  chord();
  tap(kR2);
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
        if (field.label == "Launch quantization") return &field;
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

  Rig blocked(false, 256, 1);
  blocked.send(Action::Enter);
  blocked.render(12);
  CHECK(blocked.result() == Result::Unavailable && !blocked.engine.session_mode());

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
}

int main() {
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
  overdub_content();
  ui_launch_quantization();
  ui_and_pressure();
  ui_performance_brick_keys();
  std::printf("Session gates: %d failed checks\n", failures);
  return failures ? 1 : 0;
}
