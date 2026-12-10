#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <tuple>
#include <vector>

#include "app/App.h"
#include "audio/SpscQueue.h"
#include "gfx/Canvas.h"
#include "model/ProjectFile.h"
#include "platform/null/NullPlatform.h"

namespace {
enum class Role { UI, Callback, Teardown };

struct HeapCounts {
  unsigned allocations = 0;
  unsigned frees = 0;
};

// This probe sees ordinary replaceable C++ new/delete in this executable. It does not
// observe direct malloc, aligned allocations, or resource-only destruction.
thread_local HeapCounts* heap_counts = nullptr;
thread_local Role heap_role = Role::UI;
struct Lifetime {
  uintptr_t address = 0;
  unsigned generation = 0;
  unsigned frees = 0;
  Role freed_by = Role::UI;
};
thread_local std::array<Lifetime, 24>* lifetimes = nullptr;
}  // namespace

void* operator new(std::size_t bytes) {
  if (void* ptr = std::malloc(bytes ? bytes : 1)) {
    if (heap_counts) ++heap_counts->allocations;
    return ptr;
  }
  throw std::bad_alloc();
}

void operator delete(void* ptr) noexcept {
  if (!ptr) return;
  if (heap_counts) ++heap_counts->frees;
  if (lifetimes) {
    const auto address = reinterpret_cast<uintptr_t>(ptr);
    for (auto& entry : *lifetimes)
      if (entry.address == address && entry.frees == 0) {
        ++entry.frees;
        entry.freed_by = heap_role;
        break;
      }
  }
  std::free(ptr);
}
void* operator new[](std::size_t bytes) { return ::operator new(bytes); }
void operator delete[](void* ptr) noexcept { ::operator delete(ptr); }
void operator delete(void* ptr, std::size_t) noexcept { ::operator delete(ptr); }
void operator delete[](void* ptr, std::size_t) noexcept { ::operator delete(ptr); }

namespace {
using namespace twill;
constexpr int kRate = Engine::kSampleRate;
constexpr Tick kBar = 4 * kTicksPerQuarter;
constexpr int kBarFrames = kRate * 2;  // 4/4 at 120 BPM

bool arrangement_ok = true;

void result(const char* scope, const char* name, bool pass) {
  std::printf("RESULT %s %s %s\n", scope, name, pass ? "PASS" : "FAIL");
  if (std::strcmp(scope, "G3") == 0) arrangement_ok &= pass;
}

Project synth_song() {
  Project song;
  song.loop = false;
  song.tempo = 120;
  for (int track = 0; track < 2; ++track) {
    song.tracks.emplace_back();
    song.tracks.back().macro.engine = 8;
    Clip& clip = song.add_clip(track, 2 * kBar);
    for (int bar = 0; bar < 2; ++bar) {
      Note note;
      note.start = bar * kBar;
      note.pitch = uint8_t(48 + track * 12 + bar * 2);
      note.length = kTicksPerQuarter;
      note.velocity = 100;
      clip.notes.push_back(note);
    }
    song.tracks.back().arrangement.push_back(Placement{0, clip.id, 0, 2 * kBar});
  }
  return song;
}

Project midi_song() {
  auto song = synth_song();
  for (auto& track : song.tracks) {
    track.instrument = InstrumentType::MidiOut;
    track.midi_channel = 2;
    track.arrangement.clear();
  }
  return song;
}

struct OfflineApp {
  struct Platform : NullPlatform {
    explicit Platform(int count) : helpers(count) {}
    int audio_helper_threads() const override { return helpers; }
    int helpers;
  } platform;
  App app{platform};
  Canvas canvas;

  explicit OfflineApp(const Project& song, int helpers = 0) : platform(helpers) {
    canvas.resize(1024, 768);
    platform.write_file(App::kAutosaveName, save_project(song));
    if (!app.start() || !platform.audio_cb) std::abort();
  }
  ~OfflineApp() { app.stop(); }

  void frame(uint32_t held = 0) {
    platform.advance_ms(16);
    InputState input;
    platform.set_held(held);
    platform.poll_input(input);
    if (!app.frame(input, canvas)) std::abort();
    canvas.take_dirty();
  }

  void render(float* output, int frames) {
    platform.audio_cb(platform.audio_user, output, frames);
  }
};

using NoteEvent = std::tuple<int, int, uint64_t>;
struct NoteTrace : Engine::Observer {
  std::array<NoteEvent, 8> events{};
  std::array<unsigned, 8> callback{};
  size_t count = 0;
  unsigned step = 0;
  bool overflow = false;

  void note_on(int track, uint8_t pitch, uint64_t sample, const MacroParams&) override {
    if (count == events.size()) {
      overflow = true;
      return;
    }
    events[count] = {track, pitch, sample};
    callback[count++] = step;
  }
};

uint64_t pcm_hash(const std::vector<float>& pcm) {
  uint64_t hash = 14695981039346656037ull;
  for (float value : pcm) {
    uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    for (int shift = 0; shift < 32; shift += 8) {
      hash ^= (bits >> shift) & 255u;
      hash *= 1099511628211ull;
    }
  }
  return hash;
}

void arrangement() {
  constexpr std::array<NoteEvent, 4> expected{{
      {0, 48, 0}, {1, 60, 0}, {0, 50, kBarFrames}, {1, 62, kBarFrames},
  }};
  for (const auto& [track, pitch, sample] : expected)
    std::printf("G3 expected track=%d pitch=%d sample=%llu\n", track, pitch,
                static_cast<unsigned long long>(sample));

  std::vector<float> reference;
  bool notes_ok = true, pcm_ok = true, workers_ok = true;
  for (int helpers : {0, 1, 3}) {
    for (int frames : {256, 700}) {
      NoteTrace trace;
      OfflineApp fixture(synth_song(), helpers);
      Engine& engine = fixture.app.engine();
      engine.set_observer(&trace);
      fixture.frame();
      engine.play();
      constexpr int total_frames = 105000;
      std::vector<float> pcm(2 * total_frames);
      std::vector<double> timing;
      timing.reserve((total_frames + frames - 1) / frames);
      int over_budget = 0, peak_voices = 0;

      for (int offset = 0; offset < total_frames; offset += frames) {
        const int count = std::min(frames, total_frames - offset);
        trace.step = unsigned(engine.callbacks() + 1);
        const auto start = std::chrono::steady_clock::now();
        fixture.render(pcm.data() + 2 * offset, count);
        const double us = std::chrono::duration<double, std::micro>(
            std::chrono::steady_clock::now() - start).count();
        timing.push_back(us);
        over_budget += us > count * 1e6 / kRate;
        peak_voices = std::max(peak_voices, engine.active_voices());
      }
      engine.set_observer(nullptr);

      const bool trace_ok = !trace.overflow && trace.count == expected.size() &&
          std::equal(expected.begin(), expected.end(), trace.events.begin());
      notes_ok &= trace_ok;
      std::printf("G3 actual helpers=%d frames=%d events=%zu overflow=%d first_diff=", engine.workers(),
                  frames, trace.count, trace.overflow);
      size_t first = 0;
      while (first < std::min(expected.size(), trace.count) && expected[first] == trace.events[first])
        ++first;
      if (trace_ok) std::puts("none");
      else std::printf("%zu\n", first);
      for (size_t i = 0; i < trace.count; ++i) {
        const auto [track, pitch, sample] = trace.events[i];
        std::printf("G3 actual step=%zu role=callback callback=%u generation=%llu track=%d pitch=%d sample=%llu\n",
                    i + 1, trace.callback[i], static_cast<unsigned long long>(engine.playing_revision()),
                    track, pitch, static_cast<unsigned long long>(sample));
      }
      const bool valid_pcm = std::all_of(pcm.begin(), pcm.end(), [](float x) { return std::isfinite(x); }) &&
          std::any_of(pcm.begin(), pcm.end(), [](float x) { return x != 0; });
      if (reference.empty()) reference = pcm;
      const auto mismatch = std::mismatch(reference.begin(), reference.end(), pcm.begin());
      const bool same = mismatch.first == reference.end();
      pcm_ok &= valid_pcm && same;
      workers_ok &= engine.workers() == helpers && peak_voices >= 2;
      std::printf("RT-07 actual requested=%d helpers=%d frames=%d peak_voices=%d pcm=%016llx exact=%d",
                  helpers, engine.workers(), frames, peak_voices,
                  static_cast<unsigned long long>(pcm_hash(pcm)), same);
      if (!same) std::printf(" first_diff=%td expected=%a actual=%a", mismatch.first - reference.begin(),
                            *mismatch.first, *mismatch.second);
      std::puts("");
      std::sort(timing.begin(), timing.end());
      const auto percentile = [&](size_t p) { return timing[(timing.size() * p + 99) / 100 - 1]; };
      std::printf("PERF RT-07 helpers=%d frames=%d callbacks=%zu p95_us=%.2f p99_us=%.2f max_us=%.2f "
                  "over_budget=%d threshold_us=%.2f sample_rate=%d upstream_late=%u\n",
                  helpers, frames, timing.size(), percentile(95), percentile(99), timing.back(),
                  over_budget, frames * 1e6 / kRate, kRate, engine.late_blocks());
    }
  }
  result("G3", "arrangement_note_on_and_pcm", notes_ok && pcm_ok);
  result("RT-07", "worker_counts_and_pcm", notes_ok && pcm_ok && workers_ok);
}

void ownership_model() {
  // These are reported source-order operations on integers. The checker stops at the
  // first disallowed read and never frees a real object.
  enum class Op { LastRead, Publish, Collect };
  for (bool delayed : {false, true}) {
    for (bool override_active : {false, true}) {
      for (bool early_collect : {false, true}) {
        if (delayed && early_collect) continue;
        bool published = false, collected = false, valid = true;
        unsigned step = 0;
        const auto apply = [&](Op op) {
          const bool allowed = op == Op::LastRead ? !published :
              (op == Op::Publish ? !published : published && !collected);
          const char* action = op == Op::LastRead ? "last_read" : op == Op::Publish ? "publish" : "collect";
          std::printf("RT-01 model delayed=%d override=%d early_collect=%d step=%u generation=1 "
                      "role=%s op=%s allowed=%d\n", delayed, override_active, early_collect,
                      ++step, op == Op::Collect ? "ui" : "callback", action, allowed);
          if (!allowed) return false;
          if (op == Op::Publish) published = true;
          if (op == Op::Collect) collected = true;
          return true;
        };
        if (!delayed) valid = apply(Op::Publish);
        if (early_collect && valid) valid = apply(Op::Collect);
        if (!override_active && valid) valid = apply(Op::LastRead);
        if (delayed && valid) valid = apply(Op::Publish);
        if (!early_collect && valid) valid = apply(Op::Collect);
        const char* name = delayed ? (override_active ? "delayed_override_model" : "delayed_model") :
            (early_collect ? (override_active ? "direct_override_early_model" : "direct_early_model") :
             (override_active ? "direct_override_model" : "direct_model"));
        result("RT-01", name, valid);
      }
    }
  }
}

template <size_t Capacity>
bool queue_boundary() {
  SpscQueue<unsigned, Capacity> queue;
  unsigned value = 0;
  bool valid = !queue.pop(value);
  for (unsigned id = 1; id <= Capacity; ++id) valid &= queue.push(id);
  valid &= !queue.push(unsigned(Capacity + 1));
  valid &= queue.pop(value) && value == 1;
  valid &= queue.push(unsigned(Capacity + 1));  // wraps to the first slot
  for (unsigned id = 2; id <= Capacity + 1; ++id) valid &= queue.pop(value) && value == id;
  valid &= !queue.pop(value);
  std::printf("RT-02 actual SpscQueue capacity=%zu expected=empty,fill,reject,wrap,FIFO,empty match=%d\n",
              Capacity, valid);
  return valid;
}

void retirement_capacity_model() {
  // Deliberately seeded full outgoing queue. This integer-only fixture makes no
  // claim about reaching that initial state through submit()/collect_garbage().
  std::array<unsigned, 16> outgoing{};
  std::array<unsigned, 8> pending{};
  unsigned active = 17;
  for (unsigned i = 0; i < outgoing.size(); ++i) outgoing[i] = i + 1;
  for (unsigned i = 0; i < pending.size(); ++i) {
    pending[i] = active;
    active = 18 + i;
    std::printf("RT-02 model step=%u role=callback pending=%u active=%u\n",
                i + 1, pending[i], active);
  }
  constexpr unsigned incoming = 26;
  const bool retirement_room = std::find(outgoing.begin(), outgoing.end(), 0u) != outgoing.end() ||
      std::find(pending.begin(), pending.end(), 0u) != pending.end();
  std::printf("RT-02 model step=9 role=callback outgoing=16 pending=8 active=%u "
              "incoming=%u source_action=%s expected=defer_without_delete\n",
              active, incoming, retirement_room ? "adopt" : "delete_incoming");
  result("RT-02", "full_retirement_branch_model", retirement_room);

  std::array<bool, 27> freed{};
  bool unique = true;
  const auto reclaim = [&](unsigned generation, const char* role) {
    unique &= !freed[generation];
    freed[generation] = true;
    std::printf("RT-02 model role=%s op=reclaim generation=%u\n", role, generation);
  };
  reclaim(incoming, "callback");
  for (unsigned generation : outgoing) reclaim(generation, "ui");
  for (unsigned generation : pending) reclaim(generation, "ui");
  reclaim(active, "teardown");
  result("RT-02", "full_retirement_model_accounted_once",
         unique && std::all_of(freed.begin() + 1, freed.end(), [](bool value) { return value; }));
}

const char* role_name(Role role) {
  switch (role) {
    case Role::UI: return "ui";
    case Role::Callback: return "callback";
    case Role::Teardown: return "teardown";
  }
  std::abort();
}

void snapshot_burst() {
  bool queues_ok = queue_boundary<16>();
  queues_ok &= queue_boundary<64>();
  queues_ok &= queue_boundary<1024>();
  result("RT-02", "spsc_boundary", queues_ok);

  std::array<Lifetime, 24> book{};
  HeapCounts warmup, callback, ui, teardown;
  std::array<float, 2 * 256> scratch{};
  auto engine = std::make_unique<Engine>(8);
  lifetimes = &book;
  const Project song = synth_song();

  const auto submit = [&](unsigned id) {
    auto snapshot = build_snapshot(song, 8, id);
    book[id - 1] = {reinterpret_cast<uintptr_t>(snapshot.get()), id, 0, Role::UI};
    heap_counts = &ui;
    engine->submit(std::move(snapshot));
    heap_counts = nullptr;
    std::printf("RT-02 actual generation=%u role=ui op=submit immediate_free=%u\n", id, book[id - 1].frees);
  };
  const auto render = [&](HeapCounts& counts, unsigned expected) {
    heap_role = Role::Callback;
    heap_counts = &counts;
    engine->render(scratch.data(), 256);
    heap_counts = nullptr;
    heap_role = Role::UI;
    const auto applied = engine->playing_revision();
    std::printf("RT-02 actual role=callback callback=%llu op=adopt expected=%u actual=%llu\n",
                static_cast<unsigned long long>(engine->callbacks()), expected,
                static_cast<unsigned long long>(applied));
    return applied == expected;
  };
  submit(1);
  bool applied = render(warmup, 1);
  engine->play();
  for (unsigned id = 2; id <= 18; ++id) submit(id);
  const bool rejected = book[17].frees == 1 && book[17].freed_by == Role::UI;
  struct PauseSubmit : Engine::Observer {
    std::mutex lock;
    std::condition_variable signal;
    bool paused = false;
    bool resume = false;
    void note_on(int, uint8_t, uint64_t, const MacroParams&) override {}
    void snapshot_event(SnapshotEvent event, uint64_t generation) override {
      if (event != SnapshotEvent::BeforeEnqueue || generation != 19) return;
      std::unique_lock<std::mutex> hold(lock);
      paused = true;
      signal.notify_one();
      signal.wait(hold, [this] { return resume; });
    }
  } pause;

  // The UI has collected and is about to enqueue 19, but the callback first
  // fills outgoing_ while adopting 2..17. Both steps use the public API.
  auto next = build_snapshot(song, 8, 19);
  book[18] = {reinterpret_cast<uintptr_t>(next.get()), 19, 0, Role::UI};
  engine->set_observer(&pause);
  bool accepted = false;
  std::thread submitter([&] { accepted = engine->submit(std::move(next)); });
  {
    std::unique_lock<std::mutex> hold(pause.lock);
    applied &= pause.signal.wait_for(hold, std::chrono::seconds(2), [&] { return pause.paused; });
  }
  applied &= render(callback, 17);
  {
    std::lock_guard<std::mutex> hold(pause.lock);
    pause.resume = true;
  }
  pause.signal.notify_one();
  submitter.join();

  bool held_until_collect = accepted;
  for (unsigned i = 0; i < 16; ++i) held_until_collect &= book[i].frees == 0;
  HeapCounts full_retirement;
  const bool deferred = render(full_retirement, 17);
  heap_counts = &ui;
  engine->collect_garbage();
  heap_counts = nullptr;
  bool collected = true;
  for (unsigned i = 0; i < 16; ++i)
    collected &= book[i].frees == 1 && book[i].freed_by == Role::UI;
  applied &= render(callback, 19);
  engine->set_observer(nullptr);

  heap_role = Role::Teardown;
  heap_counts = &teardown;
  engine.reset();
  heap_counts = nullptr;
  heap_role = Role::UI;
  lifetimes = nullptr;
  bool freed = true;
  for (unsigned i = 0; i < 19; ++i) {
    const auto& item = book[i];
    freed &= item.frees == 1;
    std::printf("RT-02 actual generation=%u op=free count=%u role=%s\n",
                item.generation, item.frees, role_name(item.freed_by));
  }
  for (const auto& [role, counts] : {std::pair{"warmup_callback", warmup}, {"callback", callback},
                                     {"callback_full_retirement", full_retirement}, {"ui_submit_collect", ui}, {"teardown", teardown}}) {
    std::printf("RT-03 actual role=%s ordinary_new=%u ordinary_delete=%u\n",
                role, counts.allocations, counts.frees);
  }
  result("RT-02", "public_burst_and_recovery", applied && deferred && rejected && held_until_collect && collected && freed);
  result("RT-03", "ordinary_new_delete_in_safe_callback", callback.allocations == 0 && callback.frees == 0);
  result("RT-03", "ordinary_new_delete_at_full_retirement",
         deferred && full_retirement.allocations == 0 && full_retirement.frees == 0);
}

std::vector<Engine::MidiEvent> take_notes(Engine& engine) {
  std::vector<Engine::MidiEvent> notes;
  Engine::MidiEvent event;
  while (engine.pop_midi_out(event))
    if (event.kind != Engine::MidiEvent::Anchor && (event.m.is_note_on() || event.m.is_note_off()))
      notes.push_back(event);
  return notes;
}

void adoption() {
  OfflineApp fixture(midi_song());
  Engine& engine = fixture.app.engine();
  std::array<float, 2 * 256> scratch{};
  fixture.render(scratch.data(), 256);
  const auto initial = engine.playing_revision();
  for (unsigned i = 1; i <= 17; ++i) {
    Track edit = fixture.app.project().tracks[0];
    edit.midi_channel = int((2 + i) % 16);
    fixture.app.history().change_track(0, edit);
    fixture.frame();  // UI gets its normal frame, callback stays paused until the burst ends
    std::printf("RT-04 actual step=%u role=ui history=%llu expected_attempt_seq=%llu "
                "target_ch=%d still_applied=%llu\n", i,
                static_cast<unsigned long long>(fixture.app.history().revision()),
                static_cast<unsigned long long>(initial + i), edit.midi_channel,
                static_cast<unsigned long long>(engine.playing_revision()));
  }
  fixture.render(scratch.data(), 256);
  const auto reached = engine.playing_revision();
  fixture.frame();
  engine.live_note(0, 60, 100);
  fixture.render(scratch.data(), 256);
  auto notes = take_notes(engine);
  const int channel = notes.size() == 1 ? notes.front().m.channel() : -1;
  const int desired = fixture.app.project().tracks[0].midi_channel;
  std::printf("RT-04 actual role=callback callback=%llu expected_final=%llu after_drain=%llu "
              "after_idle_ui=%llu expected_ch=%d actual_ch=%d notes=%zu\n",
              static_cast<unsigned long long>(engine.callbacks()),
              static_cast<unsigned long long>(initial + 17), static_cast<unsigned long long>(reached),
              static_cast<unsigned long long>(engine.playing_revision()), desired, channel, notes.size());
  result("RT-04", "final_edit_resubmitted_after_drain",
         engine.playing_revision() == initial + 17 && channel == desired);

  Track edit = fixture.app.project().tracks[0];
  edit.midi_channel = 4;
  const auto before = engine.playing_revision();
  fixture.app.history().change_track(0, edit);
  fixture.frame();
  const auto before_callback = engine.playing_revision();
  engine.live_note(0, 61, 100);
  fixture.render(scratch.data(), 256);
  notes = take_notes(engine);
  std::printf("RT-04 actual role=callback callback=%llu ordinary_edit before=%llu waiting=%llu adopted=%llu ch=%d\n",
              static_cast<unsigned long long>(engine.callbacks()), static_cast<unsigned long long>(before),
              static_cast<unsigned long long>(before_callback), static_cast<unsigned long long>(engine.playing_revision()),
              notes.size() == 1 ? notes.front().m.channel() : -1);
  result("RT-04", "ordinary_edit_adopted_after_callback",
         before_callback == before && engine.playing_revision() == initial + 18 &&
         notes.size() == 1 && notes.front().m.channel() == 4);
  const auto history = fixture.app.history().revision();
  const auto before_transport = engine.playing_revision();
  fixture.app.play_from(0);
  fixture.render(scratch.data(), 256);
  std::printf("RT-04 actual role=callback callback=%llu transport_only expected=%llu adopted=%llu "
              "history_unchanged=%d playing=%d\n", static_cast<unsigned long long>(engine.callbacks()),
              static_cast<unsigned long long>(before_transport + 1),
              static_cast<unsigned long long>(engine.playing_revision()),
              fixture.app.history().revision() == history, engine.playing());
  result("RT-04", "transport_only_adopted", fixture.app.history().revision() == history &&
         engine.playing_revision() == before_transport + 1 && engine.playing());

  constexpr char preset[] = "<region> sample=test.wav key=60";
  std::array<float, 128> tone{};
  for (size_t i = 0; i < tone.size(); ++i) tone[i] = (i % 16 < 8 ? 0.125f : -0.125f);
  fixture.platform.write_file("m0/test.wav", encode_wav16(tone.data(), int(tone.size() / 2)));
  fixture.platform.write_file("m0/test.sfz", std::vector<uint8_t>(preset, preset + sizeof(preset) - 1));
  const auto before_load = engine.playing_revision();
  fixture.app.load_multisample("m0/test.sfz");
  fixture.app.finish_loading();
  const auto* loaded = fixture.app.load_multisample("m0/test.sfz");
  fixture.frame();
  fixture.render(scratch.data(), 256);
  std::printf("RT-04 actual role=callback callback=%llu load_only loaded=%d expected=%llu adopted=%llu "
              "history_unchanged=%d\n", static_cast<unsigned long long>(engine.callbacks()), loaded != nullptr,
              static_cast<unsigned long long>(before_load + 1),
              static_cast<unsigned long long>(engine.playing_revision()), fixture.app.history().revision() == history);
  result("RT-04", "sample_load_only_adopted", loaded && fixture.app.history().revision() == history &&
         engine.playing_revision() == before_load + 1);
}

void command_burst(const char* name, unsigned fill, bool stop, bool off) {
  Engine engine(8);
  auto song = midi_song();
  const auto clip_id = song.clips[0].id;
  song.tracks[0].arrangement.push_back(Placement{0, clip_id, 0, 2 * kBar});
  engine.submit(build_snapshot(song, 8, 1));
  std::array<float, 2 * 256> scratch{};
  const auto render = [&] { engine.render(scratch.data(), 256); };
  engine.play();
  engine.live_note(0, 65, 100);
  engine.live_note(0, 67, 100);  // unrelated live note
  render();
  const auto starts = take_notes(engine);
  const bool setup = starts.size() == 3 && std::all_of(starts.begin(), starts.end(),
      [](const Engine::MidiEvent& event) { return event.m.is_note_on(); });

  for (unsigned i = 0; i < fill; ++i) engine.set_tempo_override(0);
  if (stop) engine.stop();
  if (off) engine.live_note(0, 65, 0);
  bool playing_after = false, early_stop_off = false, early_live_off = false, unrelated_off = false;

  // Recovery without resending: the consumer has two normal opportunities to process.
  for (unsigned step = 1; step <= 2; ++step) {
    render();
    auto messages = take_notes(engine);
    if (step == 1) playing_after = engine.playing();
    std::printf("RT-05 actual case=%s step=%u role=callback callback=%llu prefill=%u stop_requested=%d "
                "live_off_requested=%d playing=%d note_messages=%zu expected_timed_off=%d expected_live_off=%d\n",
                name, step, static_cast<unsigned long long>(engine.callbacks()), fill, stop, off,
                engine.playing(), messages.size(), stop && step == 1, off && step == 1);
    for (const auto& event : messages) {
      std::printf("RT-05 actual case=%s step=%u role=virtual_receiver kind=%u status=%02x pitch=%u sample=%llu\n",
                  name, step, unsigned(event.kind), unsigned(event.m.status), unsigned(event.m.data1),
                  static_cast<unsigned long long>(event.sample));
      if (!event.m.is_note_off()) continue;
      early_stop_off |= step == 1 && event.m.data1 == 48;
      early_live_off |= step == 1 && event.m.data1 == 65;
      unrelated_off |= event.m.data1 == 67;
    }
  }
  result("RT-05", name, setup && playing_after == !stop &&
         early_stop_off == stop && early_live_off == off && !unrelated_off);
}

void output_burst() {
  Engine engine(8);
  engine.submit(build_snapshot(midi_song(), 8, 1));
  std::array<float, 2 * 256> scratch{};
  engine.live_note(0, 65, 100);
  engine.render(scratch.data(), 256);
  const auto starts = take_notes(engine);
  for (unsigned i = 0; i < 1024; ++i) engine.render(scratch.data(), 256);
  engine.live_note(0, 65, 0);
  engine.render(scratch.data(), 256);
  unsigned anchors = 0, offs = 0;
  Engine::MidiEvent event;
  while (engine.pop_midi_out(event)) {
    anchors += event.kind == Engine::MidiEvent::Anchor;
    offs += event.m.is_note_off();
  }
  const auto first = engine.callbacks();
  engine.render(scratch.data(), 256);
  const auto recovered = take_notes(engine);
  std::printf("RT-05 actual case=receiver_full role=virtual_receiver callback=%llu anchors=%u "
              "starts=%zu offs_at_drain=%u offs_after_recovery=%zu expected_total_off=1\n",
              static_cast<unsigned long long>(first), anchors, starts.size(), offs, recovered.size());
  result("RT-05", "receiver_drain_recovers_off",
         anchors == 1024 && starts.size() == 1 && starts[0].m.is_note_on() &&
         offs + size_t(std::count_if(recovered.begin(), recovered.end(), [](const auto& entry) {
           return entry.m.is_note_off() && entry.m.data1 == 65;
         })) == 1);
}

void input_pairing(bool different_channel, bool change_destination) {
  const char* name = change_destination ? "two_sources_changed_destination" :
      different_channel ? "two_sources_different_input_channels" : "two_sources_same_input_channel";
  auto song = midi_song();
  song.tracks[1].midi_channel = 5;
  OfflineApp fixture(song);
  auto& port = fixture.platform.fake_midi;
  using Message = std::tuple<int, int, int>;  // status, pitch, excluded source
  std::vector<Message> actual;

  const auto deliver = [&](unsigned step, MidiMessage input) {
    port.in.push_back(input);
    const size_t before = port.sent.size();
    fixture.frame();
    std::printf("RT-06 actual case=%s step=%u role=ui input=%02x pitch=%u velocity=%u source=%d "
                "output_count=%zu\n", name, step, unsigned(input.status), unsigned(input.data1),
                unsigned(input.data2), input.source, port.sent.size() - before);
    for (size_t i = before; i < port.sent.size(); ++i) {
      const auto& m = port.sent[i];
      actual.emplace_back(m.status, m.data1, port.sent_except[i]);
      std::printf("RT-06 actual case=%s step=%u role=virtual_receiver output=%02x pitch=%u except=%d\n",
                  name, step, unsigned(m.status), unsigned(m.data1), port.sent_except[i]);
    }
    return port.sent.size() - before;
  };

  std::array<size_t, 4> counts{};
  const uint8_t ch_b = different_channel ? 0x91 : 0x90;
  counts[0] = deliver(1, MidiMessage{0x90, 64, 100, 10});
  if (change_destination) {
    fixture.app.set_track(1);
    fixture.frame();
  }
  counts[1] = deliver(2, MidiMessage{ch_b, 64, 100, 20});
  counts[2] = deliver(3, MidiMessage{0x80, 64, 0, 10});
  counts[3] = deliver(4, MidiMessage{ch_b, 64, 0, 20});

  // Contract for a shared destination key: first On, final Off. The final Off excludes
  // the source whose matching On established the wire route. Distinct output keys have
  // separate lifetimes and each Off keeps the corresponding original destination.
  const std::array<size_t, 4> expected_counts = change_destination ?
      std::array<size_t, 4>{1, 1, 1, 1} : std::array<size_t, 4>{1, 0, 0, 1};
  const std::vector<Message> expected = change_destination ?
      std::vector<Message>{{0x92, 64, 10}, {0x95, 64, 20}, {0x82, 64, 10}, {0x85, 64, 20}} :
      std::vector<Message>{{0x92, 64, 10}, {0x82, 64, 10}};
  for (size_t i = 0; i < expected_counts.size(); ++i) {
    std::printf("RT-06 expected case=%s step=%zu output_count=%zu\n", name, i + 1, expected_counts[i]);
  }
  for (const auto& [status, pitch, source] : expected)
    std::printf("RT-06 expected case=%s output=%02x pitch=%d except=%d\n", name, unsigned(status), pitch, source);
  const auto first = std::mismatch(counts.begin(), counts.end(), expected_counts.begin());
  if (first.first != counts.end())
    std::printf("RT-06 first_count_diff case=%s step=%td expected=%zu actual=%zu\n", name,
                first.first - counts.begin() + 1, *first.second, *first.first);
  const auto wire_diff = std::mismatch(actual.begin(), actual.end(), expected.begin(), expected.end());
  if (wire_diff.first != actual.end() || wire_diff.second != expected.end())
    std::printf("RT-06 first_wire_diff case=%s index=%td\n", name, wire_diff.first - actual.begin());
  result("RT-06", name, counts == expected_counts && actual == expected);
}
}  // namespace

int main() {
  arrangement();
  ownership_model();
  retirement_capacity_model();
  snapshot_burst();
  adoption();
  command_burst("stop_slot_available", 63, true, false);
  command_burst("stop_full", 64, true, false);
  command_burst("live_off_slot_available", 63, false, true);
  command_burst("live_off_full", 64, false, true);
  command_burst("stop_and_off_two_slots", 62, true, true);
  command_burst("stop_and_off_one_slot", 63, true, true);
  output_burst();
  input_pairing(false, false);
  input_pairing(true, false);
  input_pairing(true, true);
  // RT findings are observations. A G3 regression makes the driver itself fail.
  return arrangement_ok ? 0 : 1;
}
