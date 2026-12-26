// Headless tests (design §10): scheduler timing, the snapshot hand-off between threads, project
// files, undo, and golden renders. No display or sound device needed, so they also run on a
// handheld over SSH.
//
//   twill_tests [--golden-dir DIR] [--update-golden] [name-filter]
#include <atomic>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <memory>
#include <cstdio>
#include <cstring>
#include <cctype>
#include <limits>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "app/App.h"
#include "app/Paper.h"
#include "app/ArrangementView.h"
#include "app/InstrumentView.h"
#include "app/Recorder.h"
#include "platform/sdl2/AlsaCapture.h"
#include "platform/sdl2/PowerSupply.h"
#include "engine/Resampler.h"
#include "engine/Sample.h"
#include "app/MixerView.h"
#include "app/PianoRollView.h"
#include "app/FactorySounds.h"
#include "app/FactoryCollections.h"
#include "app/ClockFollower.h"
#include "app/SongNames.h"
#include "app/MidiSender.h"
#include "engine/Effects.h"
#include "engine/Engine.h"
#include "engine/PlaitsVoice.h"
#include "engine/VoiceDsp.h"
#include "model/Multisample.h"
#include "engine/Sample.h"
#include "model/Edit.h"
#include "model/ProjectFile.h"
#include "platform/null/NullPlatform.h"
#include "platform/PortableStore.h"

#include <filesystem>
#include <fstream>

namespace {

int g_failures = 0;
std::string g_golden_dir =
#ifdef TWILL_GOLDEN_DIR
    TWILL_GOLDEN_DIR;
#else
    "tests/golden";
#endif
bool g_update_golden = false;

#define CHECK(cond)                                                              \
  do {                                                                           \
    if (!(cond)) {                                                               \
      std::printf("    FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
      ++g_failures;                                                              \
    }                                                                            \
  } while (0)

#define CHECK_MSG(cond, ...)                                                     \
  do {                                                                           \
    if (!(cond)) {                                                               \
      std::printf("    FAILED %s:%d: %s: ", __FILE__, __LINE__, #cond);          \
      std::printf(__VA_ARGS__);                                                  \
      std::printf("\n");                                                         \
      ++g_failures;                                                              \
    }                                                                            \
  } while (0)

using twill::Tick;
constexpr Tick Q = twill::kTicksPerQuarter;
constexpr int kRate = twill::Engine::kSampleRate;

// A project with `tracks` macro tracks, each with one clip of `clip_len` placed from 0 for
// `placed_len`.
twill::Project make_project(int tracks = 1, Tick clip_len = 16 * Q, Tick placed_len = 16 * Q) {
  twill::Project p;
  p.loop = false;
  for (int i = 0; i < tracks; ++i) {
    twill::Track t;
    t.name = "Track " + std::to_string(i + 1);
    p.tracks.push_back(t);
    twill::Clip& c = p.add_clip(i, clip_len);
    p.tracks[i].arrangement.push_back(twill::Placement{0, c.id, 0, placed_len});
  }
  return p;
}

twill::Note note_at(Tick start, uint8_t pitch = 60, Tick length = Q / 2) {
  twill::Note n;
  n.start = start;
  n.pitch = pitch;
  n.length = length;
  return n;
}

struct Recorder : twill::Engine::Observer {
  struct On {
    int track;
    uint8_t pitch;
    uint64_t sample;
    twill::MacroParams params;
  };
  std::vector<On> ons;
  void note_on(int track, uint8_t pitch, uint64_t sample, const twill::MacroParams& p) override {
    ons.push_back(On{track, pitch, sample, p});
  }
};

// Renders `seconds` of a project from the start, in callbacks of `block` frames (256 is the
// Brick Pro's).
std::vector<float> render(const twill::Project& p, float seconds, Recorder* rec = nullptr,
                          int block = 256) {
  twill::Engine e(16);
  e.set_observer(rec);
  e.submit(twill::build_snapshot(p, 16, 1));
  e.play();
  std::vector<float> out(size_t(seconds * kRate) * 2);
  for (size_t pos = 0; pos < out.size() / 2; pos += size_t(block)) {
    int n = int(std::min<size_t>(size_t(block), out.size() / 2 - pos));
    e.render(&out[pos * 2], n);
  }
  return out;
}

// The scheduler starts a note at the start of the 12-sample sub-block that contains its exact
// time, so the reported sample is at most 12 samples early.
bool near_exact(uint64_t sample, double exact) {
  return double(sample) <= exact + 1e-6 && double(sample) > exact - twill::Engine::kSubBlock;
}

// --- Tests --------------------------------------------------------------------------------

void test_timing_at_120() {
  twill::Project p = make_project();
  twill::Clip& c = p.clips[0];
  c.notes = {note_at(0), note_at(Q), note_at(2 * Q + Q / 2)};
  Recorder rec;
  render(p, 2.0f, &rec);
  CHECK(rec.ons.size() == 3);
  if (rec.ons.size() == 3) {
    CHECK(rec.ons[0].sample == 0);
    CHECK(rec.ons[1].sample == 24000);  // one beat at 120 BPM
    CHECK(rec.ons[2].sample == 60000);  // two and a half beats
  }
}

void test_timing_at_odd_tempo() {
  twill::Project p = make_project();
  p.tempo = 137.5f;
  p.clips[0].notes = {note_at(3 * Q), note_at(5 * Q + 7)};
  Recorder rec;
  render(p, 3.0f, &rec);
  CHECK(rec.ons.size() == 2);
  if (rec.ons.size() == 2) {
    double spb = 60.0 / 137.5 * kRate;  // samples per beat
    CHECK_MSG(near_exact(rec.ons[0].sample, 3 * spb), "got %llu, want ~%.1f",
              (unsigned long long)rec.ons[0].sample, 3 * spb);
    CHECK_MSG(near_exact(rec.ons[1].sample, (5 + 7.0 / Q) * spb), "got %llu, want ~%.1f",
              (unsigned long long)rec.ons[1].sample, (5 + 7.0 / Q) * spb);
  }
}

void test_loop_region() {
  twill::Project p = make_project();
  p.loop = true;
  p.loop_start = 0;
  p.loop_end = 4 * Q;  // one bar
  p.clips[0].notes = {note_at(0), note_at(3 * Q)};
  Recorder rec;
  render(p, 4.5f, &rec);  // two and a quarter bars
  std::vector<uint64_t> want = {0, 72000, 96000, 168000, 192000};
  CHECK(rec.ons.size() == want.size());
  for (size_t i = 0; i < std::min(want.size(), rec.ons.size()); ++i)
    CHECK_MSG(near_exact(rec.ons[i].sample, double(want[i])), "note %zu at %llu, want %llu", i,
              (unsigned long long)rec.ons[i].sample, (unsigned long long)want[i]);
}

// A track's timing plays its notes early or late, in ms (at 120 BPM, 50 ms is 2400 samples). Early,
// a note at the start point can't sound before Play, so it plays at once.
void test_track_timing() {
  for (int ms : {-50, 50}) {
    twill::Project p = make_project();
    p.tracks[0].timing_ms = ms;
    p.clips[0].notes = {note_at(0), note_at(Q), note_at(2 * Q)};
    Recorder rec;
    render(p, 1.5f, &rec);
    const double d = ms * 48.0;
    std::vector<double> want = {std::max(0.0, d), 24000 + d, 48000 + d};
    CHECK_MSG(rec.ons.size() == want.size(), "%d ms: %zu notes", ms, rec.ons.size());
    for (size_t i = 0; i < std::min(want.size(), rec.ons.size()); ++i)
      CHECK_MSG(near_exact(rec.ons[i].sample, want[i]), "%d ms: note %zu at %llu, want %.0f", ms, i,
                (unsigned long long)rec.ons[i].sample, want[i]);
  }
}

// In a loop, an early track's first note comes ahead of the wrap, and a late track's last note
// after it. On the first pass a late track plays nothing from before the start.
void test_track_timing_in_loop() {
  {
    twill::Project p = make_project();
    p.loop = true;
    p.loop_start = 0;
    p.loop_end = 4 * Q;
    p.tracks[0].timing_ms = -50;
    p.clips[0].notes = {note_at(0), note_at(3 * Q)};
    Recorder rec;
    render(p, 4.5f, &rec);
    std::vector<double> want = {0, 69600, 93600, 165600, 189600};
    CHECK_MSG(rec.ons.size() == want.size(), "early: %zu notes", rec.ons.size());
    for (size_t i = 0; i < std::min(want.size(), rec.ons.size()); ++i)
      CHECK_MSG(near_exact(rec.ons[i].sample, want[i]), "early: note %zu at %llu, want %.0f", i,
                (unsigned long long)rec.ons[i].sample, want[i]);
  }
  {
    twill::Project p = make_project();
    p.loop = true;
    p.loop_start = 0;
    p.loop_end = 4 * Q;
    p.tracks[0].timing_ms = 50;
    p.clips[0].notes = {note_at(0, 60), note_at(4 * Q - Q / 16, 62, Q / 32)};  // 1500 samples before the end
    Recorder rec;
    render(p, 2.1f, &rec);
    std::vector<double> want = {2400, 96900, 98400};
    CHECK_MSG(rec.ons.size() == want.size(), "late: %zu notes", rec.ons.size());
    for (size_t i = 0; i < std::min(want.size(), rec.ons.size()); ++i)
      CHECK_MSG(near_exact(rec.ons[i].sample, want[i]), "late: note %zu at %llu, want %.0f", i,
                (unsigned long long)rec.ons[i].sample, want[i]);
    if (rec.ons.size() == 3) CHECK(rec.ons[1].pitch == 62);
  }
}

// Swing moves every second 16th later: at 66%, the off-beat of each pair of 16ths (one 16th is
// 6000 samples at 120 BPM) plays at 66% of the pair, 7920 samples in. On-beat steps stay put.
void test_swing() {
  twill::Project p = make_project();
  p.swing = 66;
  p.clips[0].notes = {note_at(0), note_at(Q / 4), note_at(Q / 2), note_at(3 * Q / 4)};
  Recorder rec;
  render(p, 0.6f, &rec);
  std::vector<double> want = {0, 7920, 12000, 19920};
  CHECK_MSG(rec.ons.size() == want.size(), "%zu notes", rec.ons.size());
  for (size_t i = 0; i < std::min(want.size(), rec.ons.size()); ++i)
    CHECK_MSG(near_exact(rec.ons[i].sample, want[i]), "note %zu at %llu, want %.0f", i,
              (unsigned long long)rec.ons[i].sample, want[i]);
  // On 8ths, the second 8th moves instead; the 16th inside the first 8th moves with the stretch.
  p.swing_grid = twill::SwingGrid::Eighths;
  rec.ons.clear();
  render(p, 0.6f, &rec);
  want = {0, 7920, 15840, 19920};
  CHECK_MSG(rec.ons.size() == want.size(), "8ths: %zu notes", rec.ons.size());
  for (size_t i = 0; i < std::min(want.size(), rec.ons.size()); ++i)
    CHECK_MSG(near_exact(rec.ons[i].sample, want[i]), "8ths: note %zu at %llu, want %.0f", i,
              (unsigned long long)rec.ons[i].sample, want[i]);
  // A track can play straight under a swung song, or swing on its own.
  p.swing_grid = twill::SwingGrid::Sixteenths;
  p.tracks[0].swing = twill::kSwingStraight;
  rec.ons.clear();
  render(p, 0.6f, &rec);
  CHECK(rec.ons.size() == 4 && near_exact(rec.ons[1].sample, 6000));
  p.swing = twill::kSwingStraight;
  p.tracks[0].swing = 75;
  rec.ons.clear();
  render(p, 0.6f, &rec);
  CHECK(rec.ons.size() == 4 && near_exact(rec.ons[1].sample, 9000));
}

// The warp and its inverse; a note's length is its swung end less its swung start.
void test_swing_ticks() {
  const twill::Tick u = Q / 4;
  for (int s : {50, 58, 66, 75})
    for (double t : {-1000.0, 0.0, 100.0, 239.0, 240.0, 300.0, 479.0, 480.0, 1234.5, 99999.0}) {
      const double w = twill::swing_tick(t, s, u);
      CHECK_MSG(std::fabs(twill::unswing_tick(w, s, u) - t) < 1e-6, "%d%% at %.1f", s, t);
    }
  CHECK(twill::swing_tick(2 * u, 66, u) == 2 * u);  // pairs start where they did
  CHECK(std::fabs(twill::swing_tick(u, 66, u) - 2 * u * 0.66) < 1e-9);
  // A 16th on the beat stretches to 66% of the pair; the off-beat 16th shrinks to 34%.
  CHECK(std::fabs(twill::swing_tick(u, 66, u) - twill::swing_tick(0, 66, u) - 316.8) < 1e-9);
  CHECK(std::fabs(twill::swing_tick(2 * u, 66, u) - twill::swing_tick(u, 66, u) - 163.2) < 1e-9);
}

// Time signatures: a bar is the top number of beats of the bottom note; anything else is kept to
// what Twill plays; the file keeps it; undo takes it back.
void test_time_signature() {
  twill::Project p = make_project();
  CHECK(p.bar_ticks() == 4 * Q && p.beat_ticks() == Q);
  p.set_time_signature(7, 8);
  CHECK(p.time_sig_num == 7 && p.time_sig_den == 8);
  CHECK(p.beat_ticks() == Q / 2 && p.bar_ticks() == 7 * Q / 2);
  CHECK(p.bar_at(7 * Q / 2) == 1 && p.bar_at(7 * Q / 2 - 1) == 0 && p.bar_start(2) == 7 * Q);
  CHECK(p.round_up_to_bar(1) == 7 * Q / 2 && p.round_up_to_bar(0) == 0);
  p.set_time_signature(0, 4);
  CHECK(p.time_sig_num == 1);
  p.set_time_signature(40, 16);
  CHECK(p.time_sig_num == twill::kTimeSigNumMax && p.time_sig_den == 16);
  p.set_time_signature(5, 5);
  CHECK(p.time_sig_den == 4);
  p.set_time_signature(5, 7);
  CHECK(p.time_sig_den == 8);
  p.set_time_signature(2, 1);
  CHECK(p.time_sig_den == 1 && p.bar_ticks() == 8 * Q);

  twill::Project song = make_project();
  song.set_time_signature(7, 8);
  std::vector<uint8_t> bytes = twill::save_project(song);
  twill::Project back;
  std::string err;
  CHECK(twill::load_project(bytes.data(), bytes.size(), back, err) && back.time_sig_num == 7 && back.time_sig_den == 8);
  // A file saying 0/3 (from elsewhere): a whole number of ticks to a bar all the same.
  twill::Project odd = make_project();
  odd.time_sig_num = 0;
  odd.time_sig_den = 3;
  bytes = twill::save_project(odd);
  CHECK(twill::load_project(bytes.data(), bytes.size(), back, err) && back.time_sig_num == 1 && back.time_sig_den == 4);

  twill::Project q = make_project();
  twill::EditHistory h(q);
  h.set_time_signature(5, 4);
  h.set_time_signature(6, 4);  // one step, as the tempo's are
  CHECK(q.time_sig_num == 6);
  h.undo();
  CHECK(q.time_sig_num == 4 && q.time_sig_den == 4);
  h.redo();
  CHECK(q.time_sig_num == 6);

  // Synced LFOs: a bar is the song's.
  CHECK(twill::lfo_sync_beats(2.0f / 6, 3.5f) == 3.5f && twill::lfo_sync_beats(0, 3.5f) == 14.0f);
  CHECK(twill::lfo_sync_beats(4.0f / 6, 3.5f) == 1.0f);  // 1/4 stays a quarter
}

// Swing in odd bars: its pairs start at each bar, so every bar's first beat stays put, and a bar's
// odd last step plays straight. In 4/4 nothing changes.
void test_swing_odd_bars() {
  const twill::Tick e = Q / 2, bar = 7 * e;  // 7/8, swung on eighths
  CHECK(twill::swing_tick(bar, 66, e, bar) == bar);
  CHECK(twill::swing_tick(2 * bar, 66, e, bar) == 2 * bar);
  CHECK(std::fabs(twill::swing_tick(e, 66, e, bar) - 2 * e * 0.66) < 1e-9);
  CHECK(std::fabs(twill::swing_tick(bar + e, 66, e, bar) - (bar + 2 * e * 0.66)) < 1e-9);
  CHECK(twill::swing_tick(6 * e + 100, 66, e, bar) == 6 * e + 100);  // the seventh eighth: straight
  for (double t : {0.0, 100.0, 479.0, 480.0, 2900.0, 3359.0, 3360.0, 3500.0, 9999.5})
    CHECK_MSG(std::fabs(twill::unswing_tick(twill::swing_tick(t, 66, e, bar), 66, e, bar) - t) < 1e-6, "at %.1f", t);
  for (double t : {0.0, 100.0, 240.0, 1234.5, 3840.0, 5000.0})
    CHECK(twill::swing_tick(t, 66, Q / 4, 4 * Q) == twill::swing_tick(t, 66, Q / 4));
}

// Swing in a loop: nothing is lost or played twice, even when the loop ends where a swung note
// would play (it plays at the end, before the wrap) or starts in the middle of a pair of 16ths.
void test_swing_in_loop() {
  for (twill::Tick ls : {twill::Tick(0), twill::Tick(Q / 8)})
    for (twill::Tick le : {4 * Q, 4 * Q - Q / 8}) {
      twill::Project p = make_project();
      p.loop = true;
      p.loop_start = ls;
      p.loop_end = le;
      p.swing = 75;
      for (int i = 0; i < 16; ++i) p.clips[0].notes.push_back(note_at(i * Q / 4, uint8_t(40 + i)));
      Recorder rec;
      render(p, 6.0f, &rec);
      // Which pass each note falls in: the first runs from 0 to the loop's end, the rest its length.
      const double first = double(le) / Q * 24000, pass = double(le - ls) / Q * 24000;
      const int passes = int((288000 - first) / pass);  // whole passes after the first
      std::vector<std::vector<int>> got(size_t(passes + 2));
      for (const auto& on : rec.ons) {
        const size_t k = on.sample < first ? 0 : 1 + size_t((on.sample - first) / pass);
        if (k < got.size()) got[k].push_back(on.pitch - 40);
      }
      for (int k = 0; k <= passes; ++k) {
        std::vector<int> want;
        for (int i = 0; i < 16; ++i)
          if (i * Q / 4 < le && (k == 0 || i * Q / 4 >= ls)) want.push_back(i);
        CHECK_MSG(got[size_t(k)] == want, "loop %lld-%lld, pass %d: %zu notes, want %zu", (long long)ls,
                  (long long)le, k, got[size_t(k)].size(), want.size());
      }
    }
}

void test_placement_loops_its_clip() {
  // A half-bar clip placed at bar 2 for two bars: plays four times.
  twill::Project p = make_project(1, 2 * Q, 0);
  p.tracks[0].arrangement = {twill::Placement{4 * Q, p.clips[0].id, 0, 8 * Q}};
  p.clips[0].notes = {note_at(0, 48)};
  Recorder rec;
  render(p, 7.0f, &rec);
  CHECK(rec.ons.size() == 4);
  for (size_t i = 0; i < rec.ons.size(); ++i)
    CHECK(near_exact(rec.ons[i].sample, 96000.0 + i * 48000.0));
}

void test_placement_offset() {
  // Starting one beat into the clip skips the note on beat 1.
  twill::Project p = make_project(1, 4 * Q, 0);
  p.tracks[0].arrangement = {twill::Placement{0, p.clips[0].id, Q, 3 * Q}};
  p.clips[0].notes = {note_at(0, 60), note_at(2 * Q, 62)};
  Recorder rec;
  render(p, 2.0f, &rec);
  CHECK(rec.ons.size() == 1);
  if (!rec.ons.empty()) {
    CHECK(rec.ons[0].pitch == 62);
    CHECK(near_exact(rec.ons[0].sample, 24000));
  }
}

void test_probability() {
  twill::Project p = make_project(3, 100 * (Q / 4), 100 * (Q / 4));
  for (int t = 0; t < 3; ++t)
    for (int i = 0; i < 100; ++i) {
      twill::Note n = note_at(i * (Q / 4), uint8_t(60 + t), Q / 8);
      n.probability = t == 0 ? 0 : t == 1 ? 100 : 50;
      p.clips[size_t(t)].notes.push_back(n);
    }
  Recorder rec;
  render(p, 13.0f, &rec);
  int count[3] = {};
  for (auto& on : rec.ons) ++count[on.track];
  CHECK(count[0] == 0);
  CHECK(count[1] == 100);
  CHECK_MSG(count[2] > 30 && count[2] < 70, "50%% notes played %d of 100", count[2]);
}

void test_parameter_locks() {
  twill::Project p = make_project();
  p.tracks[0].macro.timbre = 0.25f;
  twill::Note locked = note_at(0);
  locked.set_lock(twill::kParamTimbre, 0.9f);
  locked.set_lock(twill::kParamEngine, 13);
  p.clips[0].notes = {locked, note_at(Q)};
  Recorder rec;
  render(p, 1.0f, &rec);
  CHECK(rec.ons.size() == 2);
  if (rec.ons.size() == 2) {
    CHECK(rec.ons[0].params.timbre == 0.9f);
    CHECK(rec.ons[0].params.engine == 13);
    CHECK(rec.ons[1].params.timbre == 0.25f);  // the lock belongs to its note only
    CHECK(rec.ons[1].params.engine == p.tracks[0].macro.engine);
  }
}

void test_mute_and_solo() {
  twill::Project p = make_project(3);
  for (int t = 0; t < 3; ++t) p.clips[size_t(t)].notes = {note_at(0, uint8_t(60 + t))};
  p.tracks[0].mute = true;
  Recorder rec;
  render(p, 0.5f, &rec);
  CHECK(rec.ons.size() == 2);
  p.tracks[0].mute = false;
  p.tracks[2].solo = true;
  Recorder rec2;
  render(p, 0.5f, &rec2);
  CHECK(rec2.ons.size() == 1 && rec2.ons[0].track == 2);
}

void test_track_limit() {
  // A device that plays two tracks keeps the third in the project but doesn't play it.
  twill::Project p = make_project(3);
  for (int t = 0; t < 3; ++t) p.clips[size_t(t)].notes = {note_at(0)};
  auto snap = twill::build_snapshot(p, 2, 1);
  CHECK(snap->tracks.size() == 2);
  CHECK(p.tracks.size() == 3);
}

void test_sound_is_produced() {
  twill::Project p = make_project();
  p.clips[0].notes = {note_at(0, 48, Q)};
  std::vector<float> out = render(p, 1.0f);
  float peak = 0;
  for (float s : out) peak = std::max(peak, std::fabs(s));
  CHECK_MSG(peak > 0.05f, "peak %.4f", peak);
  CHECK(peak <= 1.0f);
}

twill::Project rich_project() {
  twill::Project p = make_project(2, 8 * Q, 16 * Q);
  p.name = "Round trip";
  p.tempo = 97.25f;
  p.loop = true;
  p.loop_start = 2 * Q;
  p.loop_end = 14 * Q;
  p.tracks[0].macro.engine = 14;
  p.tracks[0].macro.timbre = 0.33f;
  p.tracks[0].macro.output = twill::MacroOutput::Mix;
  p.tracks[0].voices = 4;
  p.tracks[0].pan = -0.4f;
  p.tracks[0].timing_ms = -37;
  p.tracks[0].swing = 61;
  p.swing = 57;
  p.swing_grid = twill::SwingGrid::Eighths;
  p.mix.reverb_lofi = true;
  p.mix.delay_width = 0.25f;
  p.tracks[1].mute = true;
  p.tracks[1].colour = 3;
  p.key = 7;
  p.scale = twill::ScaleType::Dorian;
  p.tracks[1].instrument = twill::InstrumentType::Sampler;
  p.tracks[1].sampler.mode = twill::SamplerMode::Kit;
  p.tracks[1].sampler.sample = "samples/loop.wav";
  p.tracks[1].sampler.loop = twill::LoopMode::PingPong;
  p.tracks[1].sampler.slice_transients = true;
  p.tracks[1].sampler.kit[3] = twill::KitSlot{"/abs/snare.aif", -2, 0.5f, 0.25f, 2, 0.4f};
  p.tracks[1].tone.filter = twill::FilterType::BandPass;
  p.tracks[1].tone.cutoff = 0.4f;
  p.tracks[0].send_reverb = 0.6f;
  p.mix.reverb_size = 0.9f;
  p.midi_clock = twill::MidiClock::Send;
  p.tracks[1].midi_channel = 9;
  p.tracks[1].midi_cc[0] = 11;
  p.tracks[1].midi_cc[1] = 71;
  p.mix.eq_high = -0.25f;
  p.mix.comp_threshold = 0.5f;
  p.mix.comp_ratio = 0.7f;
  p.mix.comp_release = 0.2f;
  twill::Lane lane;
  lane.param = twill::kParamCutoff;
  lane.set_point(0, 0.2f);
  lane.set_point(4 * Q, 0.9f);
  p.clips[0].lanes.push_back(lane);
  p.tracks[0].mods[1] = twill::Modulator{twill::ModType::Lfo, twill::kParamTimbre, -0.3f, twill::LfoShape::Square, 0.7f, true, 0.1f, 0.2f, false};
  twill::Note n = note_at(Q / 3, 67, Q * 2);
  n.velocity = 90;
  n.probability = 75;
  n.glide = true;
  n.set_lock(twill::kParamMorph, 0.125f);
  p.tracks[0].macro.arp_rate = twill::ArpRate::ThirtySecond;
  p.tracks[1].sampler.preset = "Libraries/Piano/Piano.dspreset";
  p.tracks[0].tone.filter = twill::FilterType::LowHighPass;
  p.tracks[0].tone.cutoff = 0.7f;
  p.tracks[0].tone.hp_cutoff = 0.3f;
  twill::EditHistory h(p);
  h.add_note(p.clips[0].id, n);
  h.add_note(p.clips[1].id, note_at(Q, 40));
  p.tracks[1].arrangement.push_back(twill::Placement{8 * Q, p.clips[1].id, Q, 4 * Q});
  return p;
}

void test_file_round_trip() {
  twill::Project p = rich_project();
  std::vector<uint8_t> bytes = twill::save_project(p);
  twill::Project q;
  std::string err;
  CHECK(twill::load_project(bytes.data(), bytes.size(), q, err));
  CHECK_MSG(q == p, "loaded project differs (%s)", err.c_str());
  // Saved before the app was renamed: the old tag, the same format.
  CHECK(bytes.size() > 4 && std::memcmp(bytes.data(), "TWIL", 4) == 0);
  std::memcpy(bytes.data(), "FLUO", 4);
  twill::Project old;
  CHECK(twill::load_project(bytes.data(), bytes.size(), old, err) && old == p);
}

void test_file_skips_unknown_data() {
  // A file from a "newer version": an unknown chunk, and extra fields at the end of PROJ.
  twill::Project p = rich_project();
  std::vector<uint8_t> bytes = twill::save_project(p);
  // Find PROJ, grow it by 6 bytes of future fields.
  size_t proj = 8;
  CHECK(std::memcmp(&bytes[proj], "PROJ", 4) == 0);
  uint32_t len;
  std::memcpy(&len, &bytes[proj + 4], 4);
  const uint8_t extra[6] = {1, 2, 3, 4, 5, 6};
  bytes.insert(bytes.begin() + long(proj + 8 + len), extra, extra + 6);
  len += 6;
  std::memcpy(&bytes[proj + 4], &len, 4);
  const uint8_t chunk[] = {'Z', 'Z', 'Z', 'Z', 3, 0, 0, 0, 9, 9, 9};
  bytes.insert(bytes.end(), chunk, chunk + sizeof chunk);

  twill::Project q;
  std::string err;
  CHECK_MSG(twill::load_project(bytes.data(), bytes.size(), q, err), "%s", err.c_str());
  CHECK(q == p);
}

void test_file_rejects_damage() {
  twill::Project p = rich_project();
  std::vector<uint8_t> bytes = twill::save_project(p);
  twill::Project q;
  std::string err;
  CHECK(!twill::load_project(bytes.data(), bytes.size() / 2, q, err));  // truncated
  std::vector<uint8_t> junk(200, 0x5a);
  CHECK(!twill::load_project(junk.data(), junk.size(), q, err));
  bytes[4] = 99;  // a format version from the future
  CHECK(!twill::load_project(bytes.data(), bytes.size(), q, err));
}

void test_undo_redo() {
  twill::Project p = make_project();
  twill::EditHistory h(p);
  const twill::Project empty = p;
  uint32_t clip = p.clips[0].id;

  uint32_t id = h.add_note(clip, note_at(0, 60));
  CHECK(id != 0 && p.clips[0].notes.size() == 1);
  twill::Note moved = *p.clips[0].find(id);
  moved.start = Q;
  moved.pitch = 64;
  CHECK(h.change_note(clip, moved));
  for (float v : {0.1f, 0.2f, 0.3f}) h.set_track_param(0, twill::kParamTimbre, v);  // one step
  const twill::Project edited = p;

  CHECK(h.undo());  // the three timbre changes
  CHECK(p.tracks[0].macro.timbre == empty.tracks[0].macro.timbre);
  CHECK(h.undo());  // the move
  CHECK(p.clips[0].notes[0].start == 0 && p.clips[0].notes[0].pitch == 60);
  CHECK(h.undo());  // the add
  CHECK(p.clips[0].notes.empty());
  CHECK(!h.undo());
  while (h.redo()) {
  }
  CHECK(p == edited);

  // A group undoes as one step.
  h.begin_group();
  h.add_note(clip, note_at(2 * Q, 67));
  h.add_note(clip, note_at(3 * Q, 69));
  h.end_group();
  CHECK(p.clips[0].notes.size() == 3);
  CHECK(h.undo());
  // Same notes and tracks. (The clip's next note id stays advanced: ids are never reused.)
  CHECK(p.clips[0].notes == edited.clips[0].notes && p.tracks == edited.tracks);
}

void test_snapshot_handoff_under_load() {
  // The UI thread edits and submits snapshots as fast as it can while the audio thread renders.
#ifdef __EMSCRIPTEN__
  return;  // the web build has one thread, so there is no hand-off to race
#endif
  twill::Project p = make_project();
  twill::EditHistory h(p);
  twill::Engine e(16);
  e.submit(twill::build_snapshot(p, 16, h.revision()));
  e.play();
  std::atomic<bool> run{true};
  std::thread audio([&] {
    std::vector<float> buf(512);
    while (run.load()) e.render(buf.data(), 256);
  });
  for (int i = 0; i < 3000; ++i) {
    h.add_note(p.clips[0].id, note_at(Tick((i * 37) % (16 * Q)), uint8_t(48 + i % 24), Q / 8));
    if (i % 3 == 0) h.undo();
    e.submit(twill::build_snapshot(p, 16, h.revision()));
  }
  // Wait for the audio thread to pick up the last one.
  for (int i = 0; i < 2000 && e.playing_revision() != h.revision(); ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  CHECK(e.playing_revision() == h.revision());
  run.store(false);
  audio.join();
  e.collect_garbage();
}

void test_snapshot_retirement_backpressure() {
#ifdef __EMSCRIPTEN__
  return;
#endif
  for (int helpers : {0, 1, 3}) {
    struct Trace : twill::Engine::Observer {
      std::mutex lock;
      std::condition_variable ready;
      bool waiting = false, proceed = false;
      std::array<std::atomic<unsigned>, 19> events{};
      std::atomic<bool> ordered{true};

      Trace() {
        for (auto& state : events) state.store(0, std::memory_order_relaxed);
      }
      void note_on(int, uint8_t, uint64_t, const twill::MacroParams&) override {}
      void snapshot_event(SnapshotEvent event, uint64_t generation) override {
        if (event == SnapshotEvent::BeforeEnqueue) {
          if (generation != 18) return;
          std::unique_lock<std::mutex> hold(lock);
          waiting = true;
          ready.notify_one();
          ready.wait(hold, [&] { return proceed; });
        } else {
          auto& state = events[size_t(generation)];
          const unsigned bit = event == SnapshotEvent::LastRead ? 1u :
              event == SnapshotEvent::Published ? 2u : 4u;
          const unsigned was = state.fetch_or(bit, std::memory_order_relaxed);
          if ((was & bit) || (bit != 1u && !(was & 1u)))
            ordered.store(false, std::memory_order_relaxed);
        }
      }
    } trace;

    twill::Engine engine(8);
    engine.start_workers(helpers);
    engine.set_observer(&trace);
    auto project = make_project(2);
    project.clips[0].notes.push_back(note_at(0, 48, 4 * Q));
    project.clips[1].notes.push_back(note_at(0, 60, 4 * Q));
    std::array<float, 2 * 256> out{};
    const auto submit = [&](unsigned generation) {
      project.tempo = float(120 + generation);
      return engine.submit(twill::build_snapshot(project, 8, generation));
    };
    CHECK(submit(1));
    engine.play();
    engine.render(out.data(), 256);
    CHECK(engine.active_voices() == 2);
    for (unsigned generation = 2; generation <= 17; ++generation) CHECK(submit(generation));

    bool accepted = false;
    std::thread ui([&] { accepted = submit(18); });
    {
      std::unique_lock<std::mutex> hold(trace.lock);
      const bool ready = trace.ready.wait_for(hold, std::chrono::seconds(2), [&] { return trace.waiting; });
      CHECK(ready);
    }
    // The next submit has collected, and is between collection and enqueue.
    // Fill outgoing on the callback before allowing the pending UI enqueue.
    engine.render(out.data(), 256);
    CHECK(engine.playing_revision() == 17);
    {
      std::lock_guard<std::mutex> hold(trace.lock);
      trace.proceed = true;
    }
    trace.ready.notify_one();
    ui.join();
    CHECK(accepted);
    engine.render(out.data(), 256);
    CHECK(engine.playing_revision() == 17);
    CHECK(trace.events[17].load() == 0);
    engine.collect_garbage();
    for (unsigned revision = 1; revision < 17; ++revision) CHECK(trace.events[revision].load() == 7);
    engine.render(out.data(), 256);
    engine.collect_garbage();
    CHECK(engine.playing_revision() == 18);
    CHECK(trace.events[17].load() == 7);
    CHECK(trace.ordered.load());
    CHECK(engine.workers() == helpers);
    std::printf("    helpers=%d full_outgoing_kept=17 recovered=18 last_read/published/collected=%u\n",
                engine.workers(), trace.events[17].load());
    engine.set_observer(nullptr);
  }
}

twill::Project golden_project();

void test_same_output_at_any_block_size() {
  // Devices call back with different block sizes; the music must not depend on it.
  std::vector<float> a = render(golden_project(), 2.0f, nullptr, 256);
  for (int block : {1, 7, 441, 1024}) {
    std::vector<float> b = render(golden_project(), 2.0f, nullptr, block);
    CHECK_MSG(a == b, "block size %d renders differently", block);
  }
}

// The fixture for golden renders: a bass line, chords with locks, and a gliding lead.
twill::Project golden_project() {
  twill::Project p = make_project(3, 8 * Q, 16 * Q);
  p.tempo = 126;
  p.tracks[0].macro.engine = 8;  // virtual analog bass
  p.tracks[0].macro.decay = 0.4f;
  p.tracks[1].macro.engine = 13;  // wavetable chords
  p.tracks[1].voices = 3;
  p.tracks[1].level = 0.5f;
  p.tracks[1].pan = 0.3f;
  p.tracks[2].macro.engine = 11;  // formant lead
  p.tracks[2].pan = -0.3f;
  const uint8_t bass[] = {36, 36, 43, 36, 39, 36, 41, 43};
  for (int i = 0; i < 8; ++i) p.clips[0].notes.push_back(note_at(i * Q, bass[i], Q / 2));
  for (int bar = 0; bar < 2; ++bar)
    for (uint8_t pitch : {60, 63, 67}) {
      twill::Note n = note_at(bar * 4 * Q, uint8_t(pitch + bar * 5), 3 * Q);
      if (bar == 1) n.set_lock(twill::kParamTimbre, 0.8f);
      p.clips[1].notes.push_back(n);
    }
  const uint8_t lead[] = {72, 75, 79, 77};
  for (int i = 0; i < 4; ++i) {
    twill::Note n = note_at(i * 2 * Q, lead[i], 2 * Q);
    n.glide = i > 0;
    p.clips[2].notes.push_back(n);
  }
  for (twill::Clip& c : p.clips) {
    uint32_t id = 1;
    for (twill::Note& n : c.notes) n.id = id++;
    c.next_note_id = id;
    c.sort();
  }
  return p;
}

bool write_wav(const std::string& path, const std::vector<float>& stereo) {
  FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) return false;
  auto u32 = [&](uint32_t v) { std::fwrite(&v, 4, 1, f); };
  auto u16 = [&](uint16_t v) { std::fwrite(&v, 2, 1, f); };
  uint32_t bytes = uint32_t(stereo.size() * 2);
  std::fwrite("RIFF", 1, 4, f); u32(36 + bytes); std::fwrite("WAVEfmt ", 1, 8, f);
  u32(16); u16(1); u16(2); u32(kRate); u32(kRate * 4); u16(4); u16(16);
  std::fwrite("data", 1, 4, f); u32(bytes);
  for (float s : stereo) u16(uint16_t(int16_t(std::lround(std::max(-1.0f, std::min(1.0f, s)) * 32767))));
  return std::fclose(f) == 0;
}

bool read_wav(const std::string& path, std::vector<float>& stereo) {
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return false;
  std::vector<uint8_t> d;
  uint8_t buf[65536];
  size_t n;
  while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) d.insert(d.end(), buf, buf + n);
  std::fclose(f);
  if (d.size() < 44) return false;
  stereo.resize((d.size() - 44) / 2);
  for (size_t i = 0; i < stereo.size(); ++i) {
    int16_t v;
    std::memcpy(&v, &d[44 + 2 * i], 2);
    stereo[i] = v / 32767.0f;
  }
  return true;
}

// Four touching notes on a one-voice macro track (each ends where the next begins). Returns the
// loudness just after the 2nd, 3rd and 4th notes begin, relative to just before.
std::vector<double> touching_note_jumps(int voices, int amp_mode, float attack,
                                        const twill::Modulator* mod = nullptr) {
  twill::Project p;
  p.tempo = 112;
  twill::Track t;
  t.macro.engine = 11;
  t.voices = voices;
  t.level = 1;
  t.tone.amp_mode = amp_mode;
  t.tone.attack = attack;
  if (mod) {  // an envelope on a low cutoff: each restart is a bright, loud burst
    t.tone.filter = twill::FilterType::LowPass;
    t.tone.cutoff = 0.15f;
    t.mods[0] = *mod;
  }
  p.tracks.push_back(t);
  const Tick S = twill::kTicksPerQuarter / 4;
  twill::Clip& c = p.add_clip(0, 16 * S);
  const int pitches[4] = {67, 70, 74, 77};
  for (int i = 0; i < 4; ++i) {
    twill::Note n;
    n.id = c.next_note_id++;
    n.start = i * 4 * S;
    n.length = 4 * S;
    n.pitch = uint8_t(pitches[i]);
    c.notes.push_back(n);
  }
  p.tracks[0].arrangement.push_back(twill::Placement{0, c.id, 0, 16 * S});
  twill::Engine e(16);
  e.submit(twill::build_snapshot(p, 8, 1));
  e.play();
  std::vector<float> out(2 * 96000);
  for (size_t pos = 0; pos < out.size() / 2; pos += 256) e.render(&out[pos * 2], 256);
  auto rms = [&](long from, int len) {
    double sum = 0;
    for (int i = 0; i < len; ++i) sum += double(out[2 * size_t(from + i)]) * out[2 * size_t(from + i)];
    return std::sqrt(sum / len);
  };
  const double samples_per_s = 60.0 / 112 / 4 * 48000;
  std::vector<double> jumps;
  for (int b = 1; b < 4; ++b) {
    const long at = long(b * 4 * samples_per_s);
    jumps.push_back(rms(at + 480, 480) / std::max(1e-9, rms(at - 960, 480)));
  }
  return jumps;
}

void test_touching_notes_retrigger_unless_legato() {
  // The low-pass gate rings down through each note; every new note strikes it again.
  for (double j : touching_note_jumps(1, 0, 0)) CHECK(j > 3);
  // Legato: no new strike, the ringing just carries on.
  for (double j : touching_note_jumps(0, 0, 0)) CHECK(j < 1.5);
  // ADSR with a slow attack (63 ms): each note starts quiet again, 10-20 ms in.
  for (double j : touching_note_jumps(1, 1, 0.45f)) CHECK(j < 0.8);
  for (double j : touching_note_jumps(0, 1, 0.45f)) CHECK(j > 0.8);
}

// Low + high-pass: a band between the two cutoffs passes, both sides are cut, and with the cutoffs
// at their ends it is flat. A sine's level after the filter, at each frequency.
void test_low_high_pass_filter() {
  auto gain = [](float lp, float hp, double hz) {
    twill::ToneSettings t;
    t.filter = twill::FilterType::LowHighPass;
    t.cutoff = lp;
    t.hp_cutoff = hp;
    t.resonance = 1;  // not used in this mode
    twill::ToneStage st;
    st.reset();
    st.set(t, 48000);
    const int n = 48000;
    std::vector<float> l(n), r(n);
    for (int i = 0; i < n; ++i) l[i] = r[i] = float(std::sin(2 * M_PI * hz * i / 48000));
    st.process(l.data(), r.data(), n);
    double peak = 0;
    for (int i = n / 2; i < n; ++i) peak = std::max(peak, double(std::fabs(l[i])));
    return peak;
  };
  // 0-1 to 20 Hz - 20 kHz: 0.3 is about 159 Hz, 0.7 about 2.5 kHz.
  CHECK_MSG(gain(0.7f, 0.3f, 630) > 0.8, "band: %.3f", gain(0.7f, 0.3f, 630));
  CHECK_MSG(gain(0.7f, 0.3f, 40) < 0.1, "below: %.3f", gain(0.7f, 0.3f, 40));
  CHECK_MSG(gain(0.7f, 0.3f, 10000) < 0.1, "above: %.3f", gain(0.7f, 0.3f, 10000));
  // Wide open: flat from 100 Hz to 5 kHz (no resonant peak either).
  for (double hz : {100.0, 1000.0, 5000.0})
    CHECK_MSG(std::fabs(gain(1, 0, hz) - 1) < 0.05, "open at %.0f Hz: %.3f", hz, gain(1, 0, hz));
}

void test_legato_keeps_modulators() {
  // An envelope modulator opening the filter: it restarts with every struck note, but a legato
  // note carries it on, like the amp envelope.
  twill::Modulator env;
  env.type = twill::ModType::Envelope;
  env.dest = twill::kParamCutoff;
  env.depth = 0.8f;
  env.decay = 0.45f;  // about 60 ms
  for (double j : touching_note_jumps(1, 1, 0, &env)) CHECK_MSG(j > 2, "struck: %.2f", j);
  for (double j : touching_note_jumps(0, 1, 0, &env)) CHECK_MSG(j < 1.4, "legato: %.2f", j);
}

// Out of voices: a chord bigger than the engine's voice pool cuts held notes off, and says so. So
// does a synth chord bigger than the synth voices (a pool of 8 with 2 for the macro oscillator).
void test_voices_stolen_counted() {
  for (int pool : {8, 2, -2}) {
    twill::Project p;
    twill::Track t;
    t.voices = 4;
    t.level = 1;
    p.tracks.push_back(t);
    twill::Clip& c = p.add_clip(0, 4 * Q);
    for (int i = 0; i < 4; ++i) {
      twill::Note n;
      n.id = c.next_note_id++;
      n.start = 0;
      n.length = 4 * Q;
      n.pitch = uint8_t(60 + 4 * i);
      c.notes.push_back(n);
    }
    p.tracks[0].arrangement.push_back(twill::Placement{0, c.id, 0, 4 * Q});
    twill::Engine e(pool < 0 ? 8 : pool, pool < 0 ? -pool : 0);
    e.submit(twill::build_snapshot(p, 8, 1));
    e.play();
    std::vector<float> buf(512);
    for (int b = 0; b < 20; ++b) e.render(buf.data(), 256);
    CHECK(pool == 8 ? e.voices_stolen() == 0 : e.voices_stolen() == 2);
    CHECK_MSG(e.active_voices() == (pool == 8 ? 4 : 2), "pool %d: %d voices", pool, e.active_voices());
  }
}

// The master compressor at -20 dB, 4:1 (7.5 dB makeup): off leaves the signal alone; a steady
// -6 dB tone settles at -9 dB; one below the threshold just gets the makeup.
void test_master_compressor() {
  auto level_db = [](float amplitude, float threshold, float ratio) {
    twill::Effects fx;
    twill::MixSettings m;
    m.comp_threshold = threshold;
    m.comp_ratio = ratio;
    std::vector<float> buf(2 * 256);
    float peak = 0;
    for (int b = 0; b < 200; ++b) {  // about a second of a 375 Hz sine
      for (int i = 0; i < 256; ++i)
        buf[size_t(2 * i)] = buf[size_t(2 * i + 1)] = amplitude * std::sin(6.2831853f * float((b * 256 + i) % 128) / 128);
      fx.master_compressor(m, buf.data(), 256);
      if (b >= 190)
        for (float x : buf) peak = std::max(peak, std::fabs(x));
    }
    return 20 * std::log10(peak);
  };
  const float loud = std::pow(10.0f, -6.0f / 20), quiet = std::pow(10.0f, -30.0f / 20);
  const float ratio4 = (4.0f - 1.5f) / 8.5f;
  CHECK(std::fabs(level_db(loud, 0, ratio4) - -6) < 0.01f);  // off
  const float on = level_db(loud, 0.5f, ratio4);
  CHECK_MSG(std::fabs(on - -9) < 0.5f, "compressed to %.2f dB", on);
  const float under = level_db(quiet, 0.5f, ratio4);
  CHECK_MSG(std::fabs(under - (-30 + 7.5f)) < 0.3f, "under the threshold: %.2f dB", under);
}

// The master limiter: quiet audio passes untouched (only delayed); loud audio never goes over
// the ceiling; off, it's a soft clip.
void test_master_limiter() {
  const int n = 48000;
  std::vector<float> in(size_t(2 * n));
  for (int i = 0; i < n; ++i) {
    const float amp = i < n / 2 ? 0.5f : 3.0f;  // half a second quiet, then far too loud
    in[size_t(2 * i)] = in[size_t(2 * i + 1)] = amp * std::sin(6.2831853f * 220 * i / kRate);
  }
  for (bool on : {true, false}) {
    twill::Effects fx;
    twill::MixSettings m;
    m.limiter = on;
    std::vector<float> out = in;
    for (int pos = 0; pos < n; pos += 100) fx.master_out(m, &out[size_t(2 * pos)], std::min(100, n - pos));
    const int d = twill::Effects::kLimiterDelay;
    float quiet_err = 0, loud_peak = 0;
    for (int i = d; i < n / 2; ++i)
      quiet_err = std::max(quiet_err, std::fabs(out[size_t(2 * i)] - (on ? in[size_t(2 * (i - d))] : std::tanh(in[size_t(2 * (i - d))]))));
    for (int i = n / 2 + d; i < n; ++i) loud_peak = std::max(loud_peak, std::fabs(out[size_t(2 * i)]));
    CHECK_MSG(quiet_err < 1e-6f, "limiter %s: quiet audio changed by %g", on ? "on" : "off", quiet_err);
    if (on) CHECK_MSG(loud_peak <= 0.9661f && loud_peak > 0.9f, "limited peak %.4f", loud_peak);
    else CHECK_MSG(loud_peak > 0.99f, "soft-clipped peak %.4f", loud_peak);
  }
}

void test_golden_render() {
  std::vector<float> out = render(golden_project(), 4.0f);
  std::string path = g_golden_dir + "/m2-three-tracks.wav";
  if (g_update_golden) {
    CHECK(write_wav(path, out));
    std::printf("    wrote %s\n", path.c_str());
    return;
  }
  std::vector<float> ref;
  CHECK_MSG(read_wav(path, ref), "can't read %s (run with --update-golden to make it)", path.c_str());
  if (ref.size() != out.size()) {
    CHECK_MSG(false, "length %zu, golden %zu", out.size(), ref.size());
    return;
  }
  // Compare at the golden file's 16-bit resolution. On the machine that made it the match is
  // exact; elsewhere, within -40 dB leaves room for floating-point differences between compilers
  // and CPUs, while any change in timing, pitch or level fails.
  size_t identical = 0;
  double diff = 0, energy = 0;
  for (size_t i = 0; i < out.size(); ++i) {
    float q = std::lround(std::max(-1.0f, std::min(1.0f, out[i])) * 32767) / 32767.0f;
    identical += q == ref[i];
    double d = q - ref[i];
    diff += d * d;
    energy += double(ref[i]) * ref[i];
  }
  double db = 10 * std::log10((diff + 1e-20) / (energy + 1e-20));
  if (identical == out.size()) std::printf("    identical to golden\n");
  else std::printf("    difference from golden: %.1f dB (%zu of %zu samples differ)\n", db, out.size() - identical, out.size());
  CHECK_MSG(db < -40, "%.1f dB", db);
}

// --- Sampler ----------------------------------------------------------------------------------

// A one-second test sample: a 440 Hz sine on the left, silence on the right, 44.1 kHz mono-or-stereo.
std::vector<uint8_t> sine_wav(int rate, int channels, float seconds = 1.0f) {
  const int frames = int(rate * seconds);
  std::vector<float> st(size_t(frames) * 2);
  for (int i = 0; i < frames; ++i) st[size_t(2 * i)] = st[size_t(2 * i + 1)] = 0.5f * std::sin(6.2831853f * 440 * i / rate);
  std::vector<uint8_t> wav = twill::encode_wav16(st.data(), frames, rate);
  if (channels == 1) {  // rewrite as mono: header fields and every other sample
    std::vector<uint8_t> mono(wav.begin(), wav.begin() + 44);
    auto put16 = [&](size_t at, uint16_t v) { mono[at] = uint8_t(v); mono[at + 1] = uint8_t(v >> 8); };
    auto put32 = [&](size_t at, uint32_t v) { for (int k = 0; k < 4; ++k) mono[at + size_t(k)] = uint8_t(v >> (8 * k)); };
    put16(22, 1);
    put32(28, uint32_t(rate * 2));
    put16(32, 2);
    put32(40, uint32_t(frames * 2));
    put32(4, uint32_t(36 + frames * 2));
    for (int i = 0; i < frames; ++i) mono.insert(mono.end(), wav.begin() + 44 + 4 * i, wav.begin() + 46 + 4 * i);
    return mono;
  }
  return wav;
}

void test_sample_decode_and_resample() {
  std::string err;
  std::vector<uint8_t> w48 = sine_wav(48000, 2), w44 = sine_wav(44100, 1);
  auto a = twill::decode_sample(w48.data(), w48.size(), "a", err);
  auto b = twill::decode_sample(w44.data(), w44.size(), "b", err);
  CHECK(a && a->frames == 48000 && a->source_channels == 2);
  CHECK(b && b->source_rate == 44100 && b->source_channels == 1);
  CHECK_MSG(b && std::abs(b->frames - 48000) <= 1, "resampled to %d frames", b ? b->frames : 0);
  // Resampled audio keeps its pitch: compare a few samples with the ideal 440 Hz sine at 48 kHz.
  double err_sum = 0;
  for (int i = 1000; b && i < 1100; ++i) err_sum += std::fabs(b->left(i) - 0.5 * std::sin(6.2831853 * 440 * i / 48000));
  CHECK_MSG(err_sum / 100 < 0.01, "mean error %.4f", err_sum / 100);
  // Kept at 16 bits and the file's own channels: the mono one is one channel, read on both sides.
  CHECK(a && a->channels == 2 && a->bytes() == size_t(a->frames) * 4);
  CHECK(b && b->channels == 1 && b->bytes() == size_t(b->frames) * 2 && b->left(1234) == b->right(1234));
  std::vector<uint8_t> junk(100, 7);
  CHECK(!twill::decode_sample(junk.data(), junk.size(), "junk", err));
  // FLAC: a quarter second of a 440 Hz sine at half scale, 44.1 kHz mono (made with sox).
  std::vector<uint8_t> flac;
  if (FILE* f = std::fopen((g_golden_dir + "/sine-440-44k1-mono.flac").c_str(), "rb")) {
    uint8_t buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) flac.insert(flac.end(), buf, buf + n);
    std::fclose(f);
  }
  auto c = twill::decode_sample(flac.data(), flac.size(), "c", err);
  CHECK_MSG(c && c->source_rate == 44100 && c->channels == 1 && std::abs(c->frames - 12000) <= 1, "%s", err.c_str());
  double peak = 0, cerr = 0;
  for (int i = 0; c && i < c->frames; ++i) peak = std::max(peak, double(std::fabs(c->left(i))));
  // Its phase is the generator's, so compare the zero crossings' spacing: 440 Hz at 48 kHz.
  int first = -1, last = -1, crossings = 0;
  for (int i = 1; c && i < c->frames; ++i)
    if (c->left(i - 1) < 0 && c->left(i) >= 0) {
      if (first < 0) first = i;
      last = i;
      ++crossings;
    }
  if (crossings > 1) cerr = std::fabs((crossings - 1) * 48000.0 / (last - first) - 440);
  CHECK_MSG(peak > 0.45 && peak < 0.55 && crossings > 1 && cerr < 1, "peak %.3f, %.2f Hz off", peak, cerr);
}

// A sampler track whose sample is `sample`, and the resolver the snapshot needs.
struct SamplerFixture {
  std::shared_ptr<const twill::SampleData> sample;
  twill::Project p = make_project();
  explicit SamplerFixture(std::shared_ptr<const twill::SampleData> s) : sample(std::move(s)) {
    p.tracks[0].instrument = twill::InstrumentType::Sampler;
    p.tracks[0].sampler.sample = "test.wav";
    p.tracks[0].voices = 4;
  }
  std::vector<float> render(float seconds) {
    twill::Engine e(16);
    e.submit(twill::build_snapshot(p, 16, 1, [&](const std::string&) { return sample.get(); }));
    e.play();
    std::vector<float> out(size_t(seconds * kRate) * 2);
    for (size_t pos = 0; pos < out.size() / 2; pos += 256)
      e.render(&out[pos * 2], int(std::min<size_t>(256, out.size() / 2 - pos)));
    return out;
  }
};

// A note cut off for a new one fades out instead of stopping dead: on a one-voice track, at a
// track's polyphony, and with every voice in the engine in use. A steady sine is cut at points
// across its cycle; around the cut, no step between samples may be much bigger than the sine's own.
void test_cut_notes_fade() {
  std::string err;
  std::vector<uint8_t> w = sine_wav(48000, 2, 3.0f);
  struct Case {
    int voices, pool;
  };
  for (const Case& k : {Case{1, 16}, Case{2, 16}, Case{8, 2}}) {
    for (int offset : {0, 7, 13, 19, 25}) {
      SamplerFixture f(twill::decode_sample(w.data(), w.size(), "s", err));
      f.p.tracks[0].voices = k.voices;
      const Tick at = Q + offset * 4;  // where in the old note's cycle the cut lands
      f.p.clips[0].notes = {note_at(0, 60, 2 * Q), note_at(Q / 2, 64, 2 * Q), note_at(at, 67, Q)};
      twill::Engine e(k.pool);
      e.submit(twill::build_snapshot(f.p, 16, 1, [&](const std::string&) { return f.sample.get(); }));
      e.play();
      std::vector<float> o(size_t(1.2 * 48000) * 2);
      for (size_t pos = 0; pos < o.size() / 2; pos += 256) e.render(&o[pos * 2], int(std::min<size_t>(256, o.size() / 2 - pos)));
      // The steady steps: the notes before the cut, and those after it.
      double steady = 0, worst = 0;
      const size_t c = size_t(double(at) / Q * 60.0 / f.p.tempo * 48000);
      for (size_t i = 2 * (c - 8000); i < 2 * (c - 1000); i += 2) steady = std::max(steady, double(std::fabs(o[i] - o[i - 2])));
      for (size_t i = 2 * (c + 1000); i < 2 * (c + 8000); i += 2) steady = std::max(steady, double(std::fabs(o[i] - o[i - 2])));
      for (size_t i = 2 * (c - 200); i < 2 * (c + 400); i += 2) worst = std::max(worst, double(std::fabs(o[i] - o[i - 2])));
      CHECK_MSG(worst < 1.3 * steady, "voices %d, pool %d, offset %d: step %.4f at the cut, %.4f steady", k.voices,
                k.pool, offset, worst, steady);
    }
  }
}

// --- Multisamples ----------------------------------------------------------------------------

// A DecentSampler preset: the zones, and what the documentation says about each attribute.
void test_dspreset_reader() {
  const std::string xml = R"(<?xml version="1.0" encoding="UTF-8"?>
<DecentSampler minVersion="1.0.0">
  <ui><tab><labeled-knob parameterName="Tone"/></tab></ui>
  <effects><effect type="reverb"/></effects>
  <groups globalVolume="-6dB" globalTuning="0.5" pan="20" attack="0.01" release="0.4" loopEnabled="true">
    <group name="Soft" groupVolume="0.5" groupPan="-10">
      <sample path="Samples/Soft C4.wav" rootNote="60" loNote="0" hiNote="65" loVel="0" hiVel="63" volume="0.5"
              tuning="-0.25" loopStart="100" loopEnd="999" loopCrossfade="50"/>
      <sample path="Samples\Soft G4.flac" rootNote="67" loNote="66" hiNote="127" hiVel="63" pan="-100"/>
      <sample path="Samples/Soft release.wav" rootNote="60" trigger="release"/>
    </group>
    <group name="Hits" seqMode="round_robin" transpose="12" loopEnabled="false">
      <sample path="hit1.wav" rootNote="48" loNote="48" hiNote="48" seqPosition="1"/>
      <sample path="hit2.wav" rootNote="48" loNote="48" hiNote="48" seqPosition="2"/>
    </group>
    <group enabled="false"><sample path="off.wav" rootNote="60"/></group>
  </groups>
</DecentSampler>)";
  twill::Multisample m;
  std::string err;
  CHECK_MSG(twill::read_dspreset(xml, "Libraries/Piano/", m, err), "%s", err.c_str());
  CHECK_MSG(m.zones.size() == 4, "%zu zones", m.zones.size());
  if (m.zones.size() == 4) {
    const twill::Zone& a = m.zones[0];
    CHECK(a.sample == "Libraries/Piano/Samples/Soft C4.wav" && a.root == 60 && a.lo_key == 0 && a.hi_key == 65);
    CHECK(a.lo_vel == 0 && a.hi_vel == 63);
    // The volumes multiply: -6 dB, then 0.5 and 0.5.
    CHECK_MSG(std::fabs(a.gain - std::pow(10.0f, -6 / 20.0f) * 0.25f) < 1e-4f, "gain %.4f", a.gain);
    CHECK(std::fabs(a.tune - 0.25f) < 1e-5f);              // 0.5 + -0.25
    CHECK(std::fabs(a.pan - 0.1f) < 1e-5f);                // 20 inherited, -10 for the group
    CHECK(a.loop && a.loop_start == 100 && a.loop_end == 999);
    CHECK(a.loop_crossfade == 50 && !a.crossfade_linear);  // equal power unless said
    CHECK(m.zones[1].sample == "Libraries/Piano/Samples/Soft G4.flac");  // backslashes are folders
    CHECK(std::fabs(m.zones[1].pan - -1.0f) < 1e-5f);     // -100 - 10, clamped
    // Transposed up 12: the zone answers the key 12 below, at its own pitch.
    const twill::Zone& h = m.zones[2];
    CHECK(h.lo_key == 36 && h.hi_key == 36 && h.root == 36 && !h.loop);
    CHECK(h.seq == twill::SeqMode::RoundRobin && h.seq_length == 2 && h.seq_position == 1 && m.zones[3].seq_position == 2);
    CHECK(h.seq_group != a.seq_group);
  }
  CHECK(m.has_envelope && std::fabs(m.envelope.attack - 0.01f) < 1e-6f && std::fabs(m.envelope.release - 0.4f) < 1e-6f);
  std::string unused;
  for (const std::string& u : m.unused) unused += u + ", ";
  CHECK(unused.find("crossfade") == std::string::npos);  // played now
  for (const char* want : {"effects", "the controls", "release triggers"})
    CHECK_MSG(unused.find(want) != std::string::npos, "unused: %s (no %s)", unused.c_str(), want);
  CHECK(m.lowest_key() == 0 && m.highest_key() == 127);
  CHECK(!twill::read_dspreset("<html/>", "", m, err) && !err.empty());
  CHECK(!twill::read_dspreset("<DecentSampler><groups/></DecentSampler>", "", m, err));
}

// Playing a multisample: zones by key and velocity, layers, and each round-robin mode.
void test_multisample_playing() {
  // Each zone's sample is a constant level of its own, so the level heard says which played.
  std::map<std::string, std::shared_ptr<twill::SampleData>> samples;
  auto level_sample = [&](const std::string& name, float level) {
    auto d = std::make_shared<twill::SampleData>();
    d->source_rate = 48000;
    d->set_from_float(std::vector<float>(48000, level), 1);
    samples[name] = d;
  };
  twill::Multisample m;
  auto zone = [&](const char* name, float level, int lo, int hi, int lo_vel = 0, int hi_vel = 127) {
    level_sample(name, level);
    twill::Zone z;
    z.sample = name;
    z.lo_key = lo, z.hi_key = hi, z.lo_vel = lo_vel, z.hi_vel = hi_vel, z.root = lo;
    m.zones.push_back(z);
    return &m.zones.back();
  };
  zone("low", 0.1f, 0, 59);
  zone("soft", 0.2f, 60, 69, 0, 63);
  zone("loud", 0.3f, 60, 69, 64, 127);
  zone("layer1", 0.1f, 70, 70);
  zone("layer2", 0.1f, 70, 70);
  for (int i = 0; i < 3; ++i) {  // a round robin of three on key 80
    twill::Zone* z = zone(i == 0 ? "rr1" : i == 1 ? "rr2" : "rr3", 0.1f * (i + 1), 80, 80);
    z->seq = twill::SeqMode::RoundRobin, z->seq_group = 5, z->seq_length = 3, z->seq_position = i + 1;
  }
  for (int i = 0; i < 3; ++i) {  // random, never twice running, on key 90
    twill::Zone* z = zone(i == 0 ? "rand1" : i == 1 ? "rand2" : "rand3", 0.1f * (i + 1), 90, 90);
    z->seq = twill::SeqMode::Random, z->seq_group = 6;
  }
  twill::Project p = make_project();
  p.tracks[0].instrument = twill::InstrumentType::Sampler;
  p.tracks[0].sampler.mode = twill::SamplerMode::Multi;
  p.tracks[0].sampler.preset = "test.dspreset";
  p.tracks[0].voices = 8;
  p.tracks[0].tone.attack = 0;
  p.tracks[0].tone.sustain = 1;
  p.tracks[0].level = 0.5f;
  twill::Engine e(16);
  e.submit(twill::build_snapshot(p, 16, 1, [&](const std::string& path) { return samples.count(path) ? samples[path].get() : nullptr; },
                                 [&](const std::string&) { return &m; }));
  // One live note at a time: its level a moment in, and how many voices it took.
  std::vector<float> buf(2 * 4800);
  auto play = [&](int pitch, int velocity, int* voices = nullptr) {
    e.live_note(0, uint8_t(pitch), uint8_t(velocity));
    e.render(buf.data(), 4800);
    const float level = std::fabs(buf[2 * 4000]);
    if (voices) *voices = e.active_voices();
    e.live_note(0, uint8_t(pitch), 0);
    e.render(buf.data(), 4800);
    e.render(buf.data(), 4800);  // let it die away
    return level;
  };
  const float low = play(40, 127), soft = play(65, 40), loud = play(65, 127);
  CHECK_MSG(low > 0 && soft > 0 && loud > soft, "low %.3f, soft %.3f, loud %.3f", low, soft, loud);
  CHECK(play(65, 64) > 0 && play(127, 127) == 0);  // velocity 64 is the loud zone's; nothing up at 127
  int voices = 0;
  play(70, 127, &voices);
  CHECK_MSG(voices == 2, "%d voices for two layers", voices);
  // Round robin: 1, 2, 3, then 1 again.
  float rr[4];
  for (float& v : rr) v = play(80, 127);
  CHECK_MSG(rr[0] < rr[1] && rr[1] < rr[2] && std::fabs(rr[3] - rr[0]) < 1e-4f, "%.3f %.3f %.3f %.3f", rr[0], rr[1], rr[2], rr[3]);
  // Random: one zone each time, never the same twice running, and all three come up.
  float last = -1;
  bool repeat = false;
  std::set<int> heard;
  for (int i = 0; i < 30; ++i) {
    int vcount = 0;
    const float v = play(90, 127, &vcount);
    CHECK(vcount == 1);
    repeat |= std::fabs(v - last) < 1e-4f;
    heard.insert(int(std::lround(v * 1000)));
    last = v;
  }
  CHECK_MSG(!repeat && heard.size() == 3, "repeat %d, %zu different", repeat, heard.size());
  // A held note keeps playing through an edit (any new snapshot, such as a track renamed).
  // (Key 2, near the zone's root, so its second of sample lasts.)
  e.live_note(0, 2, 127);
  e.render(buf.data(), 4800);
  p.tracks.emplace_back();  // another track, renamed
  p.tracks.back().name = "Renamed";
  e.submit(twill::build_snapshot(p, 16, 2, [&](const std::string& path) { return samples.count(path) ? samples[path].get() : nullptr; },
                                 [&](const std::string&) { return &m; }));
  e.render(buf.data(), 4800);
  CHECK_MSG(e.active_voices() == 1 && std::fabs(buf[2 * 4000]) > 0, "%d voices after an edit", e.active_voices());
  // The zone map can see which zone it is ("low", the first).
  std::vector<int> sounding;
  e.sounding_zones(0, sounding);
  CHECK_MSG(sounding.size() == 1 && sounding[0] == 0, "%zu sounding", sounding.size());
  e.sounding_zones(1, sounding);
  CHECK(sounding.empty());
  e.live_note(0, 2, 0);
}

// A looped zone keeps playing past its sample's end while the note is held; an unlooped one stops.
// The send effects sleep once they have nothing left to play, and wake with the next thing sent:
// a burst into each plays its tail (the delay's echoes over a second later), then exact silence,
// then a second burst sounds again.
void test_effects_sleep_and_wake() {
  for (int which = 0; which < 3; ++which) {
    twill::Effects fx;
    twill::MixSettings m;
    const int n = 64;
    std::vector<float> in(2 * n), none(2 * n, 0.0f), out(2 * n);
    auto block = [&](bool burst) {
      for (int i = 0; i < 2 * n; ++i) in[size_t(i)] = burst ? 0.5f * std::sin(0.3f * float(i)) : 0;
      std::fill(out.begin(), out.end(), 0.0f);
      fx.process(m, 120, which == 0 ? in.data() : none.data(), which == 1 ? in.data() : none.data(),
                 which == 2 ? in.data() : none.data(), out.data(), n);
      float peak = 0;
      for (float x : out) peak = std::max(peak, std::fabs(x));
      return peak;
    };
    for (int b = 0; b < 40; ++b) block(true);
    float tail = 0;  // 1 to 1.5 s after the burst
    // The clean reverb's tail takes about 8 s to fall below -120 dB, then sleeps a second later.
    for (int b = 0; b < 12000; ++b) {
      const float p = block(false);
      if (b >= 750 && b < 1125) tail = std::max(tail, p);
    }
    const float asleep = block(false);
    float woke = 0;
    for (int b = 0; b < 640; ++b) woke = std::max(woke, block(b < 40));  // the delay's first echo: 375 ms
    CHECK_MSG(which == 0 || tail > 1e-3f, "effect %d: tail %g", which, tail);  // the chorus has none
    CHECK_MSG(asleep == 0, "effect %d: %g while asleep", which, asleep);
    CHECK_MSG(woke > 0.01f, "effect %d: %g after waking", which, woke);
  }
}

// The drive's tanh, approximated: within 0.0001 everywhere, and exactly +-1 far out.
// The reverb, clean and Lo-fi: the same at first; the Lo-fi tail stops at about 3.3 s (default size),
// the clean one fades on. Switching starts the other one empty.
void test_reverb_types() {
  float early[2] = {}, late[2] = {};
  for (int lofi = 0; lofi < 2; ++lofi) {
    twill::Effects fx;
    twill::MixSettings m;
    m.reverb_lofi = lofi == 1;
    const int n = 256;
    std::vector<float> in(2 * n), none(2 * n, 0.0f), out(2 * n);
    for (int b = 0; b < 48000 * 5 / n; ++b) {
      for (int i = 0; i < n; ++i) in[size_t(2 * i)] = in[size_t(2 * i + 1)] = b * n + i < 4800 ? 0.5f * std::sin(0.0576f * float(b * n + i)) : 0;
      std::fill(out.begin(), out.end(), 0.0f);
      fx.process(m, 120, none.data(), none.data(), in.data(), out.data(), n);
      const double t = double(b * n) / 48000;
      for (float x : out) {
        if (t >= 0.25 && t < 0.75) early[lofi] = std::max(early[lofi], std::fabs(x));
        if (t >= 4.0) late[lofi] = std::max(late[lofi], std::fabs(x));
      }
    }
  }
  CHECK_MSG(std::fabs(early[0] - early[1]) < 0.1f * early[0], "early peaks %g, %g", early[0], early[1]);
  CHECK_MSG(late[1] == 0, "Lo-fi still playing at 4 s: %g", late[1]);
  CHECK_MSG(late[0] > 1e-5f, "clean tail gone at 4 s: %g", late[0]);
}

void test_fast_tanh() {
  float worst = 0;
  for (int i = -20000; i <= 20000; ++i) {
    const float x = i / 1000.0f;
    worst = std::max(worst, std::fabs(twill::fast_tanh(x) - std::tanh(x)));
  }
  CHECK_MSG(worst < 1e-4f, "off by %g", worst);
  CHECK(twill::fast_tanh(50) == 1 && twill::fast_tanh(-50) == -1 && twill::fast_tanh(0) == 0);
}

// A note on a preset with two layers plays both, and counts once against the track's voices: two
// voices hold two notes, four layers sounding (they used to count twice, cutting the first note off).
void test_multisample_layers_count_once() {
  auto d = std::make_shared<twill::SampleData>();
  d->source_rate = 48000;
  d->set_from_float(std::vector<float>(48000, 0.3f), 1);
  twill::Multisample m;
  for (int layer = 0; layer < 2; ++layer) {
    twill::Zone z;
    z.sample = "layer.wav";
    z.root = 60;
    m.zones.push_back(z);
  }
  twill::Project p = make_project();
  p.tracks[0].instrument = twill::InstrumentType::Sampler;
  p.tracks[0].sampler.mode = twill::SamplerMode::Multi;
  p.tracks[0].sampler.preset = "x.dspreset";
  p.tracks[0].voices = 2;
  p.tracks[0].tone.attack = 0;
  p.tracks[0].tone.sustain = 1;
  twill::Engine e(8);
  e.submit(twill::build_snapshot(p, 16, 1, [&](const std::string&) { return d.get(); },
                                 [&](const std::string&) { return &m; }));
  std::vector<float> buf(2 * 4800);
  e.live_note(0, 60, 127);
  e.render(buf.data(), 2400);
  e.live_note(0, 64, 127);
  e.render(buf.data(), 4800);
  std::vector<int> zones;
  e.sounding_zones(0, zones);
  CHECK_MSG(zones.size() == 4, "%zu layers sounding", zones.size());
}

void test_multisample_loop() {
  auto d = std::make_shared<twill::SampleData>();
  d->source_rate = 48000;
  d->set_from_float(std::vector<float>(4800, 0.3f), 1);  // a tenth of a second
  for (bool looped : {false, true}) {
    twill::Multisample m;
    twill::Zone z;
    z.sample = "short.wav";
    z.root = 60;
    z.loop = looped;
    z.loop_start = 1000;
    z.loop_end = 3999;
    m.zones.push_back(z);
    twill::Project p = make_project();
    p.tracks[0].instrument = twill::InstrumentType::Sampler;
    p.tracks[0].sampler.mode = twill::SamplerMode::Multi;
    p.tracks[0].sampler.preset = "x.dspreset";
    p.tracks[0].tone.attack = 0;
    p.tracks[0].tone.sustain = 1;
    twill::Engine e(8);
    e.submit(twill::build_snapshot(p, 16, 1, [&](const std::string&) { return d.get(); },
                                   [&](const std::string&) { return &m; }));
    std::vector<float> buf(2 * 24000);
    e.live_note(0, 60, 127);
    e.render(buf.data(), 24000);  // half a second: five times the sample's length
    const float late = std::fabs(buf[2 * 20000]);
    CHECK_MSG(looped ? late > 0.05f : late == 0, "%s: %.3f at 0.42 s", looped ? "looped" : "not looped", late);
    e.live_note(0, 60, 0);
  }
}

// Zero crossings per second on the left channel: twice the frequency.
double frequency(const std::vector<float>& st, int from, int to) {
  int crossings = 0;
  for (int i = from + 1; i < to; ++i) crossings += (st[size_t(2 * i - 2)] < 0) != (st[size_t(2 * i)] < 0);
  return crossings / 2.0 / (double(to - from) / kRate);
}

void test_sampler_pitch_follows_note() {
  std::string err;
  std::vector<uint8_t> w = sine_wav(48000, 2);
  SamplerFixture f(twill::decode_sample(w.data(), w.size(), "s", err));
  f.p.clips[0].notes = {note_at(0, 60, 2 * Q), note_at(4 * Q, 72, 2 * Q)};  // root, then an octave up
  std::vector<float> out = f.render(3.0f);
  const double f1 = frequency(out, 2000, 20000), f2 = frequency(out, 98000, 116000);
  CHECK_MSG(std::fabs(f1 - 440) < 8, "root note plays at %.1f Hz", f1);
  CHECK_MSG(std::fabs(f2 - 880) < 12, "an octave up plays at %.1f Hz", f2);
}

void test_sampler_slices_and_kit() {
  // A sample of eight equal "slices", each a constant level 1/8, 2/8, ...
  auto s = std::make_shared<twill::SampleData>();
  std::vector<float> d(16000);
  for (int i = 0; i < 8000; ++i) d[size_t(2 * i)] = d[size_t(2 * i + 1)] = (i / 1000 + 1) / 8.0f;
  s->set_from_float(d, 2);
  SamplerFixture f(s);
  f.p.tracks[0].sampler.mode = twill::SamplerMode::Slice;
  f.p.tracks[0].sampler.slices = 8;
  f.p.tracks[0].sampler.root = 60;
  f.p.tracks[0].level = 1;
  f.p.tracks[0].tone.attack = 0;
  f.p.clips[0].notes = {note_at(0, 63, Q / 4)};  // slice 4: level 4/8
  std::vector<float> out = f.render(0.1f);
  // Mid-slice, past the attack: the envelope is up and the level is slice 4's.
  const float v = out[2 * 600];
  CHECK_MSG(std::fabs(v - std::tanh(0.5f * 100 / 127.0f)) < 0.05f, "slice 4 level %.3f", v);
  f.p.clips[0].notes = {note_at(0, 59, Q / 4)};  // below the root: no slice, silence
  out = f.render(0.1f);
  CHECK(*std::max_element(out.begin(), out.end()) == 0);

  // Kit: note 36 + i plays slot i; an empty slot is silent.
  f.p.tracks[0].sampler.mode = twill::SamplerMode::Kit;
  f.p.tracks[0].sampler.kit[2].sample = "test.wav";
  f.p.clips[0].notes = {note_at(0, twill::kKitFirstNote + 2, Q / 4)};
  out = f.render(0.05f);
  CHECK(*std::max_element(out.begin(), out.end()) > 0.05f);
  f.p.clips[0].notes = {note_at(0, twill::kKitFirstNote + 3, Q / 4)};
  out = f.render(0.05f);
  CHECK(*std::max_element(out.begin(), out.end()) == 0);
}

// In a kit, Voices counts per drum: two drums at once both play even at one voice, while a drum
// hit again still cuts off its own last hit.
// Slicing at transients: a "drum loop" of four decaying noise hits at uneven places and levels.
void test_sampler_transient_slices() {
  auto s = std::make_shared<twill::SampleData>();
  std::vector<float> buf(96000, 0.0f);
  const int hits[4] = {0, 9000, 21000, 33500};
  const float levels[4] = {0.9f, 0.6f, 0.15f, 0.8f};
  uint32_t rng = 1;
  for (int h = 0; h < 4; ++h)
    for (int i = 0; i < 6000; ++i) {
      rng = rng * 1664525u + 1013904223u;
      const float noise = (rng >> 8) / float(1 << 24) * 2 - 1;
      const float x = levels[h] * noise * std::exp(-i / 1200.0f);
      buf[size_t(2 * (hits[h] + i))] = buf[size_t(2 * (hits[h] + i) + 1)] = x;
    }
  s->set_from_float(buf, 2);
  s->onsets = twill::find_onsets(*s);
  // The hit at the very start is the sample's start, not an onset.
  CHECK_MSG(s->onsets.size() == 3, "%zu onsets", s->onsets.size());
  for (size_t i = 0; i < s->onsets.size() && i < 3; ++i)
    CHECK_MSG(s->onsets[i].frame <= hits[i + 1] && s->onsets[i].frame > hits[i + 1] - 100, "onset %zu at %d", i,
              s->onsets[i].frame);

  std::vector<int> all = twill::transient_slices(*s, 0, 1, 16);
  CHECK(all.size() == 5 && all.front() == 0 && all.back() == 48000);
  // Room for three slices: the quietest hit isn't a slice of its own.
  std::vector<int> three = twill::transient_slices(*s, 0, 1, 3);
  CHECK(three.size() == 4);
  if (three.size() == 4) CHECK(std::abs(three[1] - 9000) < 100 && std::abs(three[2] - 33500) < 100);

  // The engine plays slice 2 (root + 2) from the third hit.
  SamplerFixture f(s);
  f.p.tracks[0].sampler.mode = twill::SamplerMode::Slice;
  f.p.tracks[0].sampler.slice_transients = true;
  f.p.tracks[0].sampler.root = 60;
  f.p.tracks[0].tone.attack = 0;
  f.p.clips[0].notes = {note_at(0, 62, Q)};
  std::vector<float> out = f.render(0.2f);
  const int d = twill::Engine::kOutputDelay;
  float first = 0;
  for (int i = d; i < d + 200; ++i) first = std::max(first, std::fabs(out[size_t(2 * i)]));
  CHECK_MSG(first > 0.05f && first < 0.2f, "slice 2 starts at level %.3f", first);  // the 0.15 hit, not the 0.9
  // And slice 3 ends where the sample does: no slice 4.
  f.p.clips[0].notes = {note_at(0, 64, Q)};
  out = f.render(0.1f);
  float any = 0;
  for (float x : out) any = std::max(any, std::fabs(x));
  CHECK(any == 0);
}

void test_kit_voices_per_drum() {
  auto s = std::make_shared<twill::SampleData>();
  s->set_from_float(std::vector<float>(96000, 0.1f), 2);  // one second of a constant level, so overlapping hits add up
  SamplerFixture f(s);
  f.p.tracks[0].sampler.mode = twill::SamplerMode::Kit;
  f.p.tracks[0].sampler.kit[0].sample = "test.wav";
  f.p.tracks[0].sampler.kit[2].sample = "test.wav";
  f.p.tracks[0].voices = 1;
  f.p.tracks[0].level = 1;
  f.p.tracks[0].tone.attack = 0;
  f.p.tracks[0].tone.sustain = 1;
  auto level_at = [&](int frame) {
    std::vector<float> out = f.render(0.4f);
    return out[2 * size_t(frame)];
  };
  f.p.clips[0].notes = {note_at(0, twill::kKitFirstNote, Q)};
  const float one = level_at(2400);
  f.p.clips[0].notes = {note_at(0, twill::kKitFirstNote, Q), note_at(0, twill::kKitFirstNote + 2, Q)};
  const float two = level_at(2400);
  CHECK_MSG(two > 1.8f * one, "kick %.3f, kick + snare %.3f", one, two);
  f.p.clips[0].notes = {note_at(0, twill::kKitFirstNote, Q), note_at(Q / 4, twill::kKitFirstNote, Q)};
  const float again = level_at(9600);  // after the second hit: it replaced the first
  CHECK_MSG(again < 1.2f * one, "kick then kick %.3f", again);
}

void test_kit_one_shot() {
  // Kit drums play to the end of the sample: a very short note with the shortest release still
  // sounds after the note has ended. Voices per drum still decide whether hits of the same drum
  // overlap, and Single mode still stops at the note's end.
  auto s = std::make_shared<twill::SampleData>();
  s->set_from_float(std::vector<float>(96000, 0.1f), 2);  // one second at a constant level
  SamplerFixture f(s);
  twill::Track& t = f.p.tracks[0];
  t.sampler.mode = twill::SamplerMode::Kit;
  t.sampler.kit[0].sample = "test.wav";
  t.voices = 4;
  t.level = 1;
  t.tone.attack = 0;
  t.tone.sustain = 1;
  t.tone.release = 0;
  auto at = [](const std::vector<float>& o, double seconds) { return std::fabs(o[2 * size_t(seconds * 48000)]); };
  f.p.clips[0].notes = {note_at(0, twill::kKitFirstNote, Q / 16)};
  std::vector<float> out = f.render(1.2f);
  const float early = at(out, 0.02), late = at(out, 0.8), after = at(out, 1.1);
  CHECK_MSG(late > 0.9f * early, "kit drum at 0.02 s %.3f, at 0.8 s %.3f", early, late);
  CHECK_MSG(after == 0, "after the sample ends %.3f", after);
  // At one voice per drum, a second hit still replaces the first.
  t.voices = 1;
  f.p.clips[0].notes = {note_at(0, twill::kKitFirstNote, Q / 16), note_at(Q / 2, twill::kKitFirstNote, Q / 16)};
  out = f.render(1.2f);
  const float again = at(out, 0.5);  // well after the second hit (0.25 s at the fixture's tempo)
  CHECK_MSG(again < 1.2f * early, "hit twice %.3f, once %.3f", again, early);
  // At more, they overlap.
  t.voices = 4;
  out = f.render(1.2f);
  CHECK_MSG(at(out, 0.5) > 1.8f * early, "hit twice at 4 voices %.3f, once %.3f", at(out, 0.5), early);
  // A slot's decay fades the hit out: at 0.5 (about 300 ms to -60 dB) it's quieter at 0.1 s, gone by
  // 0.5 s, and the full sample still plays when it's back at 1.
  t.sampler.kit[0].decay = 0.5f;
  CHECK(twill::kit_decay_seconds(0.5f) > 0.25f && twill::kit_decay_seconds(0.5f) < 0.4f);
  CHECK(twill::kit_decay_seconds(1) == 0);
  f.p.clips[0].notes = {note_at(0, twill::kKitFirstNote, Q / 16)};
  out = f.render(1.2f);
  CHECK_MSG(at(out, 0.1) < 0.5f * early && at(out, 0.1) > 0.05f * early, "decay 0.5 at 0.1 s %.4f", at(out, 0.1));
  CHECK_MSG(at(out, 0.5) == 0, "decay 0.5 at 0.5 s %.4f", at(out, 0.5));
  t.sampler.kit[0].decay = 1;
  t.sampler.mode = twill::SamplerMode::Single;
  t.sampler.sample = "test.wav";
  f.p.clips[0].notes = {note_at(0, 60, Q / 16)};
  out = f.render(1.2f);
  CHECK_MSG(at(out, 0.8) < 0.01f * early, "single mode after the note %.3f", at(out, 0.8));
}

void test_sampler_loop_sustains() {
  // A 0.1 s sample, looped, under a 1 s note keeps sounding; unlooped it stops.
  std::string err;
  std::vector<uint8_t> w = sine_wav(48000, 2, 0.1f);
  SamplerFixture f(twill::decode_sample(w.data(), w.size(), "s", err));
  f.p.clips[0].notes = {note_at(0, 60, 2 * Q)};
  auto tail_peak = [](const std::vector<float>& o) {
    float pk = 0;
    for (size_t i = 2 * 24000; i < 2 * 30000; ++i) pk = std::max(pk, std::fabs(o[i]));
    return pk;
  };
  CHECK(tail_peak(f.render(1.0f)) == 0);
  f.p.tracks[0].sampler.loop = twill::LoopMode::Forward;
  CHECK(tail_peak(f.render(1.0f)) > 0.1f);
  f.p.tracks[0].sampler.loop = twill::LoopMode::PingPong;
  CHECK(tail_peak(f.render(1.0f)) > 0.1f);
}

void test_filter_darkens() {
  // White-ish noise through the low-pass at a low cutoff loses most of its high frequencies.
  auto s = std::make_shared<twill::SampleData>();
  std::vector<float> d(96000);
  uint32_t x = 1;
  for (float& v : d) {
    x = x * 1664525u + 1013904223u;
    v = (int32_t(x) >> 8) / float(1 << 23) * 0.5f;
  }
  s->set_from_float(d, 2);
  SamplerFixture f(s);
  f.p.clips[0].notes = {note_at(0, 60, 2 * Q)};
  auto hf = [](const std::vector<float>& o) {  // energy of the first difference: high frequencies
    double e = 0;
    for (size_t i = 2 * 2000 + 2; i < 2 * 20000; i += 2) e += double(o[i] - o[i - 2]) * (o[i] - o[i - 2]);
    return e;
  };
  const double open = hf(f.render(0.5f));
  f.p.tracks[0].tone.filter = twill::FilterType::LowPass;
  f.p.tracks[0].tone.cutoff = 0.3f;  // about 160 Hz
  const double closed = hf(f.render(0.5f));
  CHECK_MSG(closed < open * 0.05, "high-frequency energy %.3g open, %.3g filtered", open, closed);
}

void test_modulators() {
  // An LFO on pitch makes a steady sine waver; an envelope on cutoff makes noise bright, then dark.
  std::string err;
  std::vector<uint8_t> w = sine_wav(48000, 2, 2.0f);
  SamplerFixture f(twill::decode_sample(w.data(), w.size(), "s", err));
  f.p.clips[0].notes = {note_at(0, 60, 4 * Q)};
  const std::vector<float> plain = f.render(1.5f);
  twill::Modulator& lfo = f.p.tracks[0].mods[0];
  lfo.type = twill::ModType::Lfo;
  lfo.dest = twill::kParamPitch;
  lfo.depth = 0.5f;  // +-12 semitones
  lfo.rate = 0.25f;  // about 0.22 Hz: one slow sweep across the test
  const std::vector<float> wobbly = f.render(1.5f);
  const double a = frequency(wobbly, 2000, 14000), b = frequency(wobbly, 48000, 60000);
  CHECK_MSG(std::fabs(a - b) > 40, "pitch LFO: %.0f Hz then %.0f Hz", a, b);
  CHECK(std::fabs(frequency(plain, 2000, 14000) - frequency(plain, 48000, 60000)) < 8);

  auto noise = std::make_shared<twill::SampleData>();
  std::vector<float> nd(192000);
  uint32_t x = 7;
  for (float& v : nd) {
    x = x * 1664525u + 1013904223u;
    v = (int32_t(x) >> 8) / float(1 << 23) * 0.5f;
  }
  noise->set_from_float(nd, 2);
  SamplerFixture g(noise);
  g.p.clips[0].notes = {note_at(0, 60, 4 * Q)};
  g.p.tracks[0].tone.filter = twill::FilterType::LowPass;
  g.p.tracks[0].tone.cutoff = 0.2f;
  twill::Modulator& env = g.p.tracks[0].mods[2];
  env.type = twill::ModType::Envelope;
  env.dest = twill::kParamCutoff;
  env.depth = 0.8f;
  env.decay = 0.45f;  // about 60 ms
  std::vector<float> out = g.render(1.0f);
  auto hf = [&](int from, int to) {
    double e = 0;
    for (int i = from + 1; i < to; ++i) e += std::pow(double(out[size_t(2 * i)] - out[size_t(2 * i - 2)]), 2);
    return e;
  };
  CHECK_MSG(hf(500, 2500) > 20 * hf(30000, 32000), "bright %.3g, later %.3g", hf(500, 2500), hf(30000, 32000));
}

void test_lfo_phase_modes() {
  // A square LFO on pitch (+-12 semitones): high for the first half of each cycle, low after.
  // Returns the pitch near the start of a note at `at`.
  auto pitch_at = [](Tick at, bool sync, bool retrigger, float rate) {
    std::string err;
    std::vector<uint8_t> w = sine_wav(48000, 2, 2.0f);
    SamplerFixture f(twill::decode_sample(w.data(), w.size(), "s", err));
    f.p.clips[0].notes = {note_at(0, 60, Q), note_at(at, 60, Q)};
    twill::Modulator& lfo = f.p.tracks[0].mods[0];
    lfo.type = twill::ModType::Lfo;
    lfo.dest = twill::kParamPitch;
    lfo.depth = 0.5f;
    lfo.shape = twill::LfoShape::Square;
    lfo.sync = sync;
    lfo.rate = rate;
    lfo.retrigger = retrigger;
    const std::vector<float> out = f.render(2.5f);
    const int s = int(int64_t(at) * kRate * 60 / (120 * Q));  // 120 BPM
    return frequency(out, s + 1000, s + 6000);
  };
  // Free, about 0.67 Hz (1.5 s a cycle): a note 1 s in starts high when it restarts the LFO, low
  // when the LFO runs on.
  const float free_rate = std::log(0.667f / 0.05f) / std::log(400.0f);
  const double each = pitch_at(2 * Q, false, true, free_rate), run = pitch_at(2 * Q, false, false, free_rate);
  CHECK_MSG(each > 1.5 * run, "free LFO: each note %.0f Hz, running %.0f Hz", each, run);
  // Synced to 1 bar: a note on beat 3 is in the low half when following the song.
  const float bar = 2 / 6.0f;
  const double each_s = pitch_at(2 * Q, true, true, bar), song = pitch_at(2 * Q, true, false, bar);
  CHECK_MSG(each_s > 1.5 * song, "synced LFO: each note %.0f Hz, following the song %.0f Hz", each_s, song);
  // ... and on the next downbeat it is high again, whatever came before.
  const double downbeat = pitch_at(4 * Q, true, false, bar);
  CHECK_MSG(downbeat > 1.5 * song, "synced LFO on the downbeat: %.0f Hz", downbeat);
}

void test_automation_lane() {
  // A level lane from 0 to 1 across the clip: quiet at first, loud at the end.
  std::string err;
  std::vector<uint8_t> w = sine_wav(48000, 2, 2.0f);
  SamplerFixture f(twill::decode_sample(w.data(), w.size(), "s", err));
  f.p.clips[0].notes = {note_at(0, 60, 4 * Q)};
  twill::Lane lane;
  lane.param = twill::kParamLevel;
  lane.set_point(0, 0);
  lane.set_point(4 * Q, 1);
  f.p.clips[0].lanes = {lane};
  std::vector<float> out = f.render(1.9f);
  auto peak = [&](int from, int to) {
    float pk = 0;
    for (int i = from; i < to; ++i) pk = std::max(pk, std::fabs(out[size_t(2 * i)]));
    return pk;
  };
  const float early = peak(1000, 5000), late = peak(80000, 88000);
  CHECK_MSG(early < 0.1f && late > 0.25f, "level lane: %.3f early, %.3f late", early, late);
  CHECK(lane.value_at(2 * Q) == 0.5f);
  CHECK(lane.value_at(-10) == 0 && lane.value_at(99 * Q) == 1);
}

void test_send_effects() {
  // A 10 ms burst. Sent to the delay at 1/4 (120 BPM: 24000 samples), it echoes there.
  auto click = std::make_shared<twill::SampleData>();
  click->set_from_float(std::vector<float>(960, 0.5f), 2);
  SamplerFixture f(click);
  f.p.tracks[0].tone.attack = 0;
  f.p.clips[0].notes = {note_at(0, 60, Q / 8)};
  auto energy = [](const std::vector<float>& o, int from, int to) {
    double e = 0;
    for (int i = from; i < to; ++i) e += double(o[size_t(2 * i)]) * o[size_t(2 * i)] + double(o[size_t(2 * i + 1)]) * o[size_t(2 * i + 1)];
    return e;
  };
  const std::vector<float> dry = f.render(1.0f);
  CHECK(energy(dry, 1000, 48000) == 0);  // nothing after the click without sends

  f.p.tracks[0].send_delay = 1;
  f.p.mix.delay_time = 5 / 8.0f;  // 1/4
  f.p.mix.delay_feedback = 0;
  const std::vector<float> echo = f.render(1.0f);
  CHECK_MSG(energy(echo, 24000, 24500) > 1, "echo energy %.4f", energy(echo, 24000, 24500));
  CHECK(energy(echo, 1000, 23800) < 1e-6);

  f.p.tracks[0].send_delay = 0;
  f.p.tracks[0].send_reverb = 1;
  const std::vector<float> wet = f.render(1.0f);
  CHECK_MSG(energy(wet, 4800, 24000) > 1e-4, "reverb tail energy %.6f", energy(wet, 4800, 24000));
}

// Helper threads rendering voices change nothing: the demo song with a second Chords and Pad, sends
// on, renders the same, sample for sample, with none, one and three, at two callback sizes.
void test_worker_threads_same_output() {
  twill::NullPlatform pl;
  twill::App app{pl};
  app.start();
  twill::Project song = app.project();
  for (size_t t = 0; t < song.tracks.size(); ++t) song.tracks[t].send_reverb = song.tracks[t].send_delay = 0.2f;
  const size_t n = song.tracks.size();
  for (size_t t = 0; t < n; ++t)
    if (song.tracks[t].name == "Chords" || song.tracks[t].name == "Pad") song.tracks.push_back(song.tracks[t]);
  song.loop = true;
  auto render = [&](int threads, int block) {
    twill::Engine e(32);
    e.start_workers(threads);
    e.submit(twill::build_snapshot(song, 8, 1));
    e.play();
    std::vector<float> out(size_t(48000 * 6) * 2);
    for (size_t pos = 0; pos < out.size() / 2; pos += size_t(block)) {
      const int k = int(std::min<size_t>(size_t(block), out.size() / 2 - pos));
      e.render(&out[pos * 2], k);
    }
    return out;
  };
  const std::vector<float> alone = render(0, 256);
  double energy = 0;
  for (float x : alone) energy += double(x) * x;
  CHECK(energy > 1);
  for (int threads : {1, 3})
    for (int block : {256, 700}) {
      const std::vector<float> got = render(threads, block);
      size_t diff = 0;
      for (size_t i = 0; i < got.size(); ++i) diff += got[i] != alone[i];
      CHECK_MSG(diff == 0, "%d threads, %d-frame blocks: %zu samples differ", threads, block, diff);
    }
  const std::vector<float> again = render(0, 256);
  size_t diff = 0;
  for (size_t i = 0; i < again.size(); ++i) diff += again[i] != alone[i];
  size_t first = 0;
  while (first < again.size() && again[first] == alone[first]) ++first;
  CHECK_MSG(diff == 0, "no threads, again: %zu samples differ, the first at frame %zu (%g vs %g)", diff, first / 2,
            first < again.size() ? again[first] : 0.0f, first < again.size() ? alone[first] : 0.0f);
}

// The delay: the first echo centred, then left, right, left..., as far apart as the width says, each
// at the same power whatever the width. 120 BPM at 1/4: an echo every 24000 samples.
void test_delay_width() {
  auto echoes = [](float width) {
    twill::Effects fx;
    twill::MixSettings m;
    m.delay_time = 5 / 8.0f;
    m.delay_feedback = 0.5f;
    m.delay_width = width;
    const int n = 256, frames = 24000 * 4 + 1000;
    std::vector<float> in(2 * n), none(2 * n, 0.0f), out(2 * n), all;
    for (int b = 0; b * n < frames; ++b) {
      for (int i = 0; i < n; ++i) in[size_t(2 * i)] = in[size_t(2 * i + 1)] = b * n + i < 48 ? 0.5f : 0;
      std::fill(out.begin(), out.end(), 0.0f);
      fx.process(m, 120, none.data(), in.data(), none.data(), out.data(), n);
      all.insert(all.end(), out.begin(), out.end());
    }
    std::vector<std::pair<double, double>> e;  // each echo's energy, left and right
    for (int k = 1; k <= 4; ++k) {
      double l = 0, r = 0;
      for (int i = k * 24000 - 50; i < k * 24000 + 600; ++i) {
        l += double(all[size_t(2 * i)]) * all[size_t(2 * i)];
        r += double(all[size_t(2 * i + 1)]) * all[size_t(2 * i + 1)];
      }
      e.push_back({l, r});
    }
    return e;
  };
  const auto hard = echoes(1), half = echoes(0.5f), mono = echoes(0);
  for (const auto* e : {&hard, &half, &mono})
    CHECK_MSG(std::fabs((*e)[0].first - (*e)[0].second) < 1e-6 * (*e)[0].first, "first echo %g, %g", (*e)[0].first, (*e)[0].second);
  CHECK(hard[1].second < 1e-9 * hard[1].first && hard[2].first < 1e-9 * hard[2].second);  // left, then right
  CHECK(half[1].first > 2 * half[1].second && half[2].second > 2 * half[2].first && half[1].second > 0);
  for (int k = 1; k < 4; ++k) {
    CHECK_MSG(std::fabs(mono[size_t(k)].first - mono[size_t(k)].second) < 1e-6 * mono[size_t(k)].first, "mono echo %d", k);
    const double ph = hard[size_t(k)].first + hard[size_t(k)].second, pm = mono[size_t(k)].first + mono[size_t(k)].second;
    CHECK_MSG(std::fabs(ph - pm) < 1e-3 * ph, "echo %d power %g at width 1, %g at 0", k, ph, pm);
  }
}

// The delay's times run from 1/32 to a bar (3 beats in 3/4); songs saved with the seven older
// times (1/16 to 1/2) keep theirs, lanes included.
void test_delay_divisions() {
  CHECK(std::string(twill::delay_division_name(0)) == "1/32" && std::string(twill::delay_division_name(8)) == "1 bar");
  auto first_echo = [](float time, float bar_beats) {
    twill::Effects fx;
    twill::MixSettings m;
    m.delay_time = time;
    m.delay_feedback = 0;
    const int n = 256;
    std::vector<float> in(2 * n), none(2 * n, 0.0f), out(2 * n);
    for (int b = 0; b * n < 48000 * 3; ++b) {
      for (int i = 0; i < n; ++i) in[size_t(2 * i)] = in[size_t(2 * i + 1)] = b * n + i < 48 ? 0.5f : 0;
      std::fill(out.begin(), out.end(), 0.0f);
      fx.process(m, 120, none.data(), in.data(), none.data(), out.data(), n, bar_beats);
      for (int i = 0; i < n; ++i)
        if (b * n + i > 48 && std::fabs(out[size_t(2 * i)]) > 0.01f) return b * n + i;
    }
    return -1;
  };
  CHECK_MSG(std::abs(first_echo(0, 4) - 3000) < 5, "1/32 at %d", first_echo(0, 4));          // an eighth of a beat
  CHECK_MSG(std::abs(first_echo(1, 3) - 72000) < 5, "a bar of 3/4 at %d", first_echo(1, 3));  // three beats
  // An older song: 1/4 was 4/6 of the range then; a lane at 1/2 was 1.
  twill::Project p = make_project();
  p.mix.delay_time = 4 / 6.0f;
  twill::Lane lane;
  lane.param = twill::kParamDelayTime;
  lane.set_point(0, 1);
  p.clips[0].lanes = {lane};
  std::vector<uint8_t> bytes = twill::save_project(p);
  bool patched = false;
  for (size_t i = 0; i + 10 < bytes.size() && !patched; ++i)
    if (std::memcmp(&bytes[i], "PROJ", 4) == 0) bytes[i + 8] = 8, bytes[i + 9] = 0, patched = true;  // version 8
  twill::Project got;
  std::string err;
  CHECK(patched && twill::load_project(bytes.data(), bytes.size(), got, err));
  CHECK_MSG(std::string(twill::delay_division_name(twill::delay_division(got.mix.delay_time))) == "1/4", "%g", got.mix.delay_time);
  CHECK(!got.clips.empty() && !got.clips[0].lanes.empty() &&
        std::string(twill::delay_division_name(twill::delay_division(got.clips[0].lanes[0].points[0].value))) == "1/2");
}

// A kit drum's own sends: pad 1 to the delay echoes with the track's sends at zero, pad 2 stays dry,
// and the setting is kept in the file.
void test_kit_slot_sends() {
  auto click = std::make_shared<twill::SampleData>();
  click->set_from_float(std::vector<float>(960, 0.5f), 2);
  SamplerFixture f(click);
  twill::Track& t = f.p.tracks[0];
  t.sampler.mode = twill::SamplerMode::Kit;
  t.sampler.kit[0].sample = t.sampler.kit[1].sample = "test.wav";
  t.tone.attack = 0;
  f.p.mix.delay_time = 5 / 8.0f;  // 1/4: 24000 samples at 120 BPM
  f.p.mix.delay_feedback = 0;
  auto energy = [](const std::vector<float>& o, int from, int to) {
    double e = 0;
    for (int i = from; i < to; ++i) e += double(o[size_t(2 * i)]) * o[size_t(2 * i)] + double(o[size_t(2 * i + 1)]) * o[size_t(2 * i + 1)];
    return e;
  };
  t.sampler.kit[0].send_delay = 1;
  f.p.clips[0].notes = {note_at(0, twill::kKitFirstNote, Q / 8)};
  std::vector<float> out = f.render(1.0f);
  CHECK_MSG(energy(out, 24000, 24500) > 1, "pad 1's echo %.4f", energy(out, 24000, 24500));
  f.p.clips[0].notes = {note_at(0, twill::kKitFirstNote + 1, Q / 8)};
  out = f.render(1.0f);
  CHECK_MSG(energy(out, 1000, 48000) == 0, "pad 2, dry: %.6f after the hit", energy(out, 1000, 48000));
  // Kept in the file, and an old file's pads have none.
  t.sampler.kit[3].send_reverb = 0.25f;
  twill::Project q;
  std::string err;
  const std::vector<uint8_t> bytes = twill::save_project(f.p);
  CHECK(twill::load_project(bytes.data(), bytes.size(), q, err));
  CHECK(q.tracks[0].sampler.kit[0].send_delay == 1 && q.tracks[0].sampler.kit[3].send_reverb == 0.25f);
  CHECK(q.tracks[0].sampler.kit[1].send_delay == 0 && q.tracks[0].sampler.kit[1].send_chorus == 0);
}

// Lanes for the effects and the master, on any track: here a second track's clip (with no notes)
// moves the delay from 1/4 to 1/2, and the master level fades out.
void test_effect_automation() {
  auto click = std::make_shared<twill::SampleData>();
  click->set_from_float(std::vector<float>(960, 0.5f), 2);
  SamplerFixture f(click);
  f.p.tracks[0].send_delay = 1;
  f.p.mix.delay_time = 5 / 8.0f;  // 1/4: 24000 samples at 120 BPM
  f.p.mix.delay_feedback = 0;
  f.p.clips[0].notes = {note_at(0, 60, Q / 8), note_at(4 * Q, 60, Q / 8)};
  twill::Track other;
  f.p.tracks.push_back(other);
  twill::Clip& c = f.p.add_clip(1, 16 * Q);
  f.p.tracks[1].arrangement.push_back(twill::Placement{0, c.id, 0, 16 * Q});
  twill::Lane delay;
  delay.param = twill::kParamDelayTime;
  delay.set_point(0, 7 / 8.0f);  // 1/2
  twill::Lane fade;
  fade.param = twill::kParamMasterLevel;
  fade.set_point(0, 1);
  fade.set_point(2 * Q, 1);
  fade.set_point(3 * Q, 0);
  c.lanes = {delay, fade};
  CHECK(twill::automatable_params(twill::InstrumentType::Macro).back() == twill::kParamMasterLevel);
  auto energy = [](const std::vector<float>& o, int from, int to) {
    double e = 0;
    for (int i = from; i < to; ++i) e += double(o[size_t(2 * i)]) * o[size_t(2 * i)];
    return e;
  };
  const std::vector<float> out = f.render(2.5f);
  CHECK_MSG(energy(out, 23800, 24600) < 1e-6, "echo at 1/4: %.4f", energy(out, 23800, 24600));
  CHECK_MSG(energy(out, 48000, 48500) > 0.1, "echo at 1/2: %.4f", energy(out, 48000, 48500));
  // Faded out by beat 3: the second click, on beat 4, is silent.
  CHECK_MSG(energy(out, 96000, 97000) < 1e-9, "after the fade: %.6f", energy(out, 96000, 97000));
}

// --- MIDI -----------------------------------------------------------------------------------

void test_midi_parser() {
  twill::MidiParser p;
  std::vector<twill::MidiMessage> out;
  // Note on, then two more under running status, with a clock byte in the middle of one.
  const uint8_t bytes[] = {0x91, 60, 100, 62, 0xF8, 90, 64, 0, 0xF0, 1, 2, 3, 0xF7, 0xC2, 5, 0xB0, 7, 99};
  p.feed(bytes, sizeof bytes, out);
  CHECK(out.size() == 6);
  if (out.size() == 6) {
    CHECK(out[0].is_note_on() && out[0].channel() == 1 && out[0].data1 == 60 && out[0].data2 == 100);
    CHECK(out[1].status == 0xF8);
    CHECK(out[2].is_note_on() && out[2].data1 == 62 && out[2].data2 == 90);
    CHECK(out[3].is_note_off() && out[3].data1 == 64);  // velocity 0
    CHECK(out[4].type() == 0xC0 && out[4].data1 == 5 && out[4].size() == 2);
    CHECK(out[5].type() == 0xB0 && out[5].data1 == 7 && out[5].data2 == 99);
  }
  // A message split across two feeds.
  out.clear();
  const uint8_t a[] = {0x80, 60}, b[] = {0};
  p.feed(a, 2, out);
  CHECK(out.empty());
  p.feed(b, 1, out);
  CHECK(out.size() == 1 && out[0].is_note_off());
}

// MIDI out events, without the anchors, as (sample, message).
std::vector<std::pair<uint64_t, twill::MidiMessage>> drain_midi(twill::Engine& e) {
  std::vector<std::pair<uint64_t, twill::MidiMessage>> got;
  twill::Engine::MidiEvent ev;
  while (e.pop_midi_out(ev))
    if (ev.kind != twill::Engine::MidiEvent::Anchor) got.push_back({ev.sample, ev.m});
  return got;
}

void test_midi_out_track() {
  twill::Project p = make_project();  // 120 BPM: a beat is 24000 samples
  p.tracks[0].instrument = twill::InstrumentType::MidiOut;
  p.tracks[0].midi_channel = 4;
  p.clips[0].notes = {note_at(0, 60, Q / 2), note_at(Q, 64, Q / 2)};
  twill::Engine e(16);
  e.submit(twill::build_snapshot(p, 16, 1));
  e.play();
  std::vector<float> buf(512);
  std::vector<std::pair<uint64_t, twill::MidiMessage>> got;
  for (int b = 0; b < 200; ++b) {  // a little over a second
    e.render(buf.data(), 256);
    for (auto& x : drain_midi(e)) got.push_back(x);
  }
  CHECK(got.size() == 4);
  if (got.size() == 4) {
    // Stamped to the sample: on at 0, off half a beat later, the next on a beat in.
    CHECK(got[0].second.status == 0x94 && got[0].second.data1 == 60 && got[0].first == 0);
    CHECK_MSG(got[1].second.status == 0x84 && got[1].first == 12000, "note off at %llu", (unsigned long long)got[1].first);
    CHECK_MSG(got[2].second.status == 0x94 && got[2].second.data1 == 64 && got[2].first == 24000,
              "second note at %llu", (unsigned long long)got[2].first);
  }
  // A note still sounding when the transport stops gets its note off at once.
  e.locate(0);
  e.play();
  e.render(buf.data(), 256);
  e.stop();
  e.render(buf.data(), 256);
  int ons = 0, offs = 0;
  for (auto& x : drain_midi(e)) (x.second.is_note_on() ? ons : offs) += 1;
  CHECK(ons == 1 && offs == 1);
}

void test_realtime_command_and_wire_ownership() {
  twill::Project p = make_project();
  p.tracks[0].instrument = twill::InstrumentType::MidiOut;
  p.tracks[0].midi_channel = 3;
  p.clips[0].notes = {note_at(0, 60, 4 * Q)};
  for (int helpers : {0, 1, 3}) {
    twill::Engine engine(8);
    engine.start_workers(helpers);
    CHECK(engine.submit(twill::build_snapshot(p, 8, 1)));
    std::array<float, 2 * 256> out{};
    const auto render = [&] { engine.render(out.data(), 256); };
    engine.live_input(0, 0, 60, 100);
    engine.play();
    render();
    auto got = drain_midi(engine);
    CHECK(got.size() == 1 && got[0].second.is_note_on());

    // A Play already queued before an overflow Stop must not restart playback.
    engine.play();
    for (int i = 0; i < 63; ++i) engine.set_tempo_override(0);
    engine.stop();
    engine.stop();
    // The external owner keeps the physical key held when the arrangement stops.
    render();
    CHECK(!engine.playing());
    CHECK(drain_midi(engine).empty());
    p.tracks[0].midi_channel = 5;
    CHECK(engine.submit(twill::build_snapshot(p, 8, 2)));
    for (int i = 0; i < 64; ++i) engine.set_tempo_override(0);
    engine.live_input(0, 0, 60, 0);
    engine.live_input(0, 0, 60, 0);
    render();
    got = drain_midi(engine);
    CHECK(got.size() == 1 && got[0].second.is_note_off() && got[0].second.channel() == 3);
    engine.play();
    render();
    CHECK(engine.playing());
    std::printf("    helpers=%d overflow stop and repeated off conserved the original wire channel\n",
                engine.workers());
    p.tracks[0].midi_channel = 3;
  }
}

void test_midi_sender_shares_wire_with_keyboard() {
  twill::Project p = make_project();
  p.tracks[0].instrument = twill::InstrumentType::MidiOut;
  p.tracks[0].midi_channel = 3;
  p.clips[0].notes = {note_at(0, 60, Q)};
  twill::Engine engine(8);
  CHECK(engine.submit(twill::build_snapshot(p, 8, 1)));
  twill::NullPlatform::FakeMidi port;
  twill::MidiSender sender(engine, &port);
  sender.send_live(twill::MidiMessage{0x93, 60, 100}, 7);
  engine.play();
  std::array<float, 2 * 256> out{};
  engine.render(out.data(), 256);
  sender.pump(INT64_MAX);
  CHECK(port.sent.size() == 1);
  sender.send_live(twill::MidiMessage{0x83, 60, 0}, 7);
  CHECK(port.sent.size() == 1);
  engine.stop();
  engine.render(out.data(), 256);
  sender.pump(INT64_MAX);
  CHECK(port.sent.size() == 2 && port.sent.back().is_note_off());
  CHECK(port.sent_except.size() == 2 && port.sent_except.back() == 7);
}

// Controller lanes on a MIDI Out track send a CC when the lane's value changes; a note's lock sends
// its value just before the note and holds it until the note ends.
void test_midi_out_cc() {
  twill::Project p = make_project();  // 120 BPM: a beat is 24000 samples
  twill::Track& t = p.tracks[0];
  t.instrument = twill::InstrumentType::MidiOut;
  t.midi_channel = 2;
  t.midi_cc[0] = 74;
  t.midi_cc[1] = 1;
  twill::Lane lane;
  lane.param = twill::kParamMidiCcA;
  lane.set_point(0, 0);
  lane.set_point(4 * Q, 127);  // a ramp over two seconds
  p.clips[0].lanes.push_back(lane);
  twill::Note n = note_at(2 * Q, 60, Q);
  n.set_lock(twill::kParamMidiCcA, 10);
  n.set_lock(twill::kParamMidiCcB, 99);
  p.clips[0].notes = {n};
  twill::Engine e(16);
  e.submit(twill::build_snapshot(p, 16, 1));
  e.play();
  std::vector<float> buf(512);
  std::vector<std::pair<uint64_t, twill::MidiMessage>> got;
  for (int b = 0; b < 400; ++b) {  // about two seconds
    e.render(buf.data(), 256);
    for (auto& x : drain_midi(e)) got.push_back(x);
  }
  std::vector<std::pair<uint64_t, int>> a;  // CC 74
  int b_count = 0;
  bool b_before_note = false;
  for (size_t i = 0; i < got.size(); ++i) {
    const twill::MidiMessage& m = got[i].second;
    if (m.type() == 0xB0) {
      CHECK(m.channel() == 2);
      if (m.data1 == 74) a.push_back({got[i].first, m.data2});
      if (m.data1 == 1) {
        ++b_count;
        CHECK(m.data2 == 99);
        b_before_note = i + 1 < got.size() && got[i + 1].second.is_note_on();
      }
    }
  }
  CHECK(b_count == 1);  // no lane on CC B: only the lock's value
  CHECK(b_before_note);
  CHECK(!a.empty() && a.front().first == 0 && a.front().second == 0);
  // Rising, one message per new value, except under the note (beat 2 to 3): the lock's 10 holds.
  bool rising_outside = true, lock_held = true;
  for (size_t i = 1; i < a.size(); ++i) {
    const bool under_note = a[i].first >= 48000 && a[i].first < 72000;
    if (under_note) lock_held = lock_held && a[i].second == 10;
    else if (a[i - 1].first < 48000 || a[i - 1].first >= 72000) rising_outside = rising_outside && a[i].second > a[i - 1].second;
  }
  CHECK(rising_outside);
  CHECK(lock_held);
  // One message per new value (the ramp less the quarter the note covers), not one per block.
  CHECK_MSG(a.size() > 90 && a.size() < 110, "%zu CC messages", a.size());
}

// The clock follower on its own: the tempo from jittery pulses, a tempo change, song position.
void test_clock_follower() {
  twill::ClockFollower f;
  int64_t t = 1000000;
  uint32_t rng = 7;
  auto pulses = [&](int n, double bpm) {
    const double every = 60e6 / (bpm * 24);
    for (int i = 0; i < n; ++i) {
      rng = rng * 1664525u + 1013904223u;
      twill::MidiMessage m{0xF8, 0, 0};
      m.time_us = t + int64_t((rng >> 8) % 2000) - 1000;  // +-1 ms of jitter
      f.feed(m);
      t += int64_t(every);
    }
  };
  twill::MidiMessage spp{0xF2, 8, 1};  // sixteenth 136: bar 9 in 4/4
  twill::ClockFollower::Action a = f.feed(spp);
  CHECK(a.kind == twill::ClockFollower::Action::Locate && a.position == 136 * Q / 4);
  pulses(96, 128);
  CHECK_MSG(f.has_tempo() && std::fabs(f.bpm() - 128) < 0.3, "%.2f BPM", f.bpm());
  pulses(48, 90);  // two beats after a change
  CHECK_MSG(std::fabs(f.bpm() - 90) < 0.5, "after the change: %.2f BPM", f.bpm());
  twill::MidiMessage cont{0xFB, 0, 0};
  CHECK(f.feed(cont).kind == twill::ClockFollower::Action::None);  // waits for the next pulse
  twill::MidiMessage clock{0xF8, 0, 0};
  clock.time_us = t;
  a = f.feed(clock);
  CHECK(a.kind == twill::ClockFollower::Action::Play && !a.from_start && f.running());
  CHECK(f.feed(twill::MidiMessage{0xFC, 0, 0}).kind == twill::ClockFollower::Action::Stop);
}

// The sender holds each event until its audio reaches the speaker: the callback's time, plus the
// event's place in it, plus the latency.
void test_midi_sender_timing() {
  twill::Project p = make_project();
  p.tracks[0].instrument = twill::InstrumentType::MidiOut;
  p.clips[0].notes = {note_at(0, 60, Q / 2)};  // on at sample 0
  twill::Engine e(16);
  e.submit(twill::build_snapshot(p, 16, 1));
  e.play();
  twill::NullPlatform::FakeMidi port;
  twill::MidiSender sender(e, &port);
  sender.set_latency_us(10000);
  std::vector<float> buf(512);
  const int64_t before = twill::MidiSender::now_us();
  e.render(buf.data(), 256);
  const int64_t after = twill::MidiSender::now_us();
  sender.pump(before + 9000);  // before the note's audio reaches the speaker
  CHECK(port.sent.empty());
  sender.pump(after + 10001);
  CHECK(port.sent.size() == 1 && port.sent[0].is_note_on());
  // (Later events follow the same mapping; the engine tests check their sample stamps. Rendering
  // more here would run faster than real time, which the sender rightly treats as a stall.)
}

// The sender's own thread, with audio rendered at real-time pace on another: every note goes out.
void test_midi_sender_thread() {
#ifdef __EMSCRIPTEN__
  return;  // no threads in the web build (and no MIDI yet)
#endif
  twill::Project p = make_project();
  p.tracks[0].instrument = twill::InstrumentType::MidiOut;
  p.clips[0].notes = {note_at(0, 60, Q / 8), note_at(Q / 4, 62, Q / 8)};  // 0 and 125 ms
  twill::Engine e(16);
  e.submit(twill::build_snapshot(p, 16, 1));
  e.play();
  twill::NullPlatform::FakeMidi port;
  {
    twill::MidiSender sender(e, &port);
    sender.set_latency_us(10000);
    sender.start_thread();
    std::vector<float> buf(512);
    const auto t0 = std::chrono::steady_clock::now();
    for (int b = 0; b < 60; ++b) {  // 320 ms of audio, one block every 5.33 ms
      e.render(buf.data(), 256);
      std::this_thread::sleep_until(t0 + std::chrono::microseconds((b + 1) * 5333));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
  }  // the sender stops here
  int ons = 0, offs = 0;
  for (const twill::MidiMessage& m : port.sent) (m.is_note_on() ? ons : offs) += 1;
  CHECK_MSG(ons == 2 && offs == 2, "%d note ons, %d note offs", ons, offs);
}

void test_midi_clock_out() {
  twill::Project p = make_project();  // 120 BPM: a clock every 1000 samples
  p.midi_clock = twill::MidiClock::Send;
  twill::Engine e(16);
  e.submit(twill::build_snapshot(p, 16, 1));
  std::vector<float> buf(2 * 300);
  e.render(buf.data(), 100);  // stopped: nothing
  CHECK(drain_midi(e).empty());
  e.play();
  for (int b = 0; b < 40; ++b) e.render(buf.data(), 300);  // odd-sized blocks, 0.25 s
  e.stop();
  e.render(buf.data(), 300);
  auto got = drain_midi(e);
  CHECK(!got.empty() && got.front().second.status == 0xFA && got.front().first == 100);
  CHECK(!got.empty() && got.back().second.status == 0xFC);
  std::vector<uint64_t> clocks;
  for (auto& x : got)
    if (x.second.status == 0xF8) clocks.push_back(x.first);
  CHECK_MSG(clocks.size() == 12, "%zu clocks", clocks.size());
  for (size_t i = 0; i < clocks.size(); ++i)
    CHECK_MSG(clocks[i] == 100 + 1000 * i, "clock %zu at %llu", i, (unsigned long long)clocks[i]);
}

void test_live_notes() {
  twill::Project p = make_project();
  p.tracks[0].tone.amp_mode = 1;  // the ADSR, so the note holds while the key is down
  p.tracks[0].tone.release = 0.2f;
  twill::Engine e(16);
  e.submit(twill::build_snapshot(p, 16, 1));
  std::vector<float> buf(512);
  auto peak = [&](int blocks) {
    float pk = 0;
    for (int b = 0; b < blocks; ++b) {
      e.render(buf.data(), 256);
      for (float v : buf) pk = std::max(pk, std::fabs(v));
    }
    return pk;
  };
  CHECK(peak(4) == 0);
  e.live_note(0, 60, 110);
  CHECK(peak(20) > 0.05f);
  CHECK(peak(200) > 0.05f);  // still held, a second later
  e.live_note(0, 60, 0);
  peak(100);
  CHECK(peak(20) < 1e-3f);  // released
}

// --- UI: scripted button presses on the null platform (design §10) ------------------------

// The song the UI tests drive: the demo song as it was until 2026-11-15 (Kick, Snare and Hats
// tracks, then Bass, Chords, Lead, Pluck and Pad), kept fixed so the tests don't depend on the demo.
namespace ui_test_song {
using namespace twill;
namespace {

constexpr Tick Q = kTicksPerQuarter, S = Q / 4, BAR = 4 * Q;

struct Builder {
  Project& p;

  int track(const char* name, int engine, int voices, float level, float pan = 0) {
    Track t;
    t.name = name;
    t.macro.engine = engine;
    t.voices = voices;
    t.level = level;
    t.pan = pan;
    t.colour = uint32_t(p.tracks.size() % 8);
    p.tracks.push_back(t);
    return int(p.tracks.size()) - 1;
  }

  // A clip on `track`, placed at `at` for `placed` ticks (looping the clip if longer).
  Clip& clip(int track, Tick length, Tick at, Tick placed) {
    Clip& c = p.add_clip(track, length);
    p.tracks[size_t(track)].arrangement.push_back(Placement{at, c.id, 0, placed});
    return c;
  }

  static void note(Clip& c, Tick start, int pitch, Tick length, int velocity = 100, bool glide = false) {
    Note n;
    n.id = c.next_note_id++;
    n.start = start;
    n.pitch = uint8_t(pitch);
    n.length = length;
    n.velocity = uint8_t(velocity);
    n.glide = glide;
    c.notes.push_back(n);
  }
};

}  // namespace

Project make() {
  Project p;
  p.name = "Demo";  // the tests rename it to "Eemo"
  p.tempo = 112;
  p.key = 0;
  p.scale = ScaleType::Minor;
  p.loop_start = 0;
  p.loop_end = 8 * BAR;
  Builder b{p};

  int kick = b.track("Kick", 21, 1, 0.9f);
  int snare = b.track("Snare", 22, 1, 0.6f, 0.1f);
  int hat = b.track("Hats", 23, 1, 0.35f, 0.25f);
  int bass = b.track("Bass", 8, 1, 0.7f);
  int chords = b.track("Chords", 13, 3, 0.35f, -0.2f);
  int lead = b.track("Lead", 11, 1, 0.45f, 0.15f);
  int pluck = b.track("Pluck", 19, 3, 0.35f, -0.35f);
  int pad = b.track("Pad", 6, 3, 0.25f, 0.3f);
  p.tracks[size_t(bass)].macro.decay = 0.35f;
  p.tracks[size_t(pad)].macro.timbre = 0.3f;

  Clip& k = b.clip(kick, BAR, 0, 8 * BAR);
  for (Tick t : {Tick(0), Q, 2 * Q, 3 * Q, 3 * Q + 2 * S}) Builder::note(k, t, 36, S, t % Q ? 80 : 110);

  Clip& sn = b.clip(snare, BAR, 2 * BAR, 6 * BAR);
  Builder::note(sn, Q, 55, S);
  Builder::note(sn, 3 * Q, 55, S);

  Clip& h = b.clip(hat, BAR, 0, 8 * BAR);
  for (int i = 0; i < 8; ++i) Builder::note(h, i * 2 * S, 72, S, i % 2 ? 70 : 105);

  // Two bars of bass in C minor, with a slide into the last note.
  Clip& bs = b.clip(bass, 2 * BAR, 0, 8 * BAR);
  const int line[][3] = {{0, 36, 3}, {3, 36, 1}, {6, 48, 2}, {10, 46, 2}, {12, 43, 4},
                         {16, 32, 3}, {19, 32, 1}, {22, 44, 2}, {26, 46, 2}, {28, 43, 2}, {30, 46, 2}};
  for (const auto& n : line) Builder::note(bs, n[0] * S, n[1], n[2] * S, 100, n[0] == 30);

  // Cm7, Abmaj7, Ebmaj7, Bb: one chord per bar.
  Clip& ch = b.clip(chords, 4 * BAR, 0, 8 * BAR);
  const int chord_notes[4][3] = {{60, 63, 67}, {60, 63, 68}, {62, 67, 70}, {62, 65, 70}};
  for (int bar = 0; bar < 4; ++bar)
    for (int pitch : chord_notes[bar]) {
      Builder::note(ch, bar * BAR, pitch, 2 * Q + S, 90);
      Builder::note(ch, bar * BAR + 3 * Q, pitch, Q - S, 70);
    }

  Clip& ld = b.clip(lead, 4 * BAR, 4 * BAR, 4 * BAR);
  const int melody[][3] = {{0, 72, 6}, {6, 75, 2}, {8, 79, 8}, {16, 77, 4}, {20, 75, 4},
                           {24, 74, 8}, {32, 72, 6}, {38, 70, 2}, {40, 67, 8}, {48, 70, 8},
                           {56, 72, 8}};
  for (const auto& n : melody) Builder::note(ld, n[0] * S, n[1], n[2] * S, 100, n[0] == 6 || n[0] == 38);

  Clip& pl = b.clip(pluck, BAR, 2 * BAR, 6 * BAR);
  const int arp[] = {72, 79, 75, 79, 84, 79, 75, 79};
  for (int i = 0; i < 8; ++i) Builder::note(pl, i * 2 * S, arp[i], S, i % 4 ? 75 : 100);

  Clip& pd = b.clip(pad, 4 * BAR, 0, 8 * BAR);
  for (int bar = 0; bar < 4; ++bar)
    for (int pitch : chord_notes[bar]) Builder::note(pd, bar * BAR, pitch - 12, BAR - S, 80);

  for (Clip& c : p.clips) c.sort();
  return p;
}

}  // namespace ui_test_song

template<class TestPlatform = twill::NullPlatform>
struct UiDriverFor {
  TestPlatform platform;
  twill::App app{platform};
  twill::Canvas canvas;
  explicit UiDriverFor(bool no_audio = false) {
    platform.audio_fails = no_audio;
    canvas.resize(1024, 768);
    // Start on the fixed test song, as if it had been autosaved.
    platform.write_file(twill::App::kAutosaveName, twill::save_project(ui_test_song::make()));
    app.start();
    step(0);
  }
  ~UiDriverFor() { app.stop(); }
  bool audio = false;  // run the engine as an audio device would, a frame's worth per step
  // One frame with `held` buttons down.
  void step(uint32_t held) {
    if (audio) {
      std::vector<float> buf(2 * 256);
      for (int i = 0; i < 3; ++i) app.engine().render(buf.data(), 256);  // 16 ms
    }
    platform.set_held(held);
    platform.advance_ms(16);
    twill::InputState in;
    platform.poll_input(in);
    app.frame(in, canvas);
    canvas.take_dirty();
  }
  // The pointer: a click (or a finger's tap) at x, y; a drag from one place to another in `moves`
  // steps; the wheel turned by `notches` (positive: away from the user).
  void pointer(twill::PointerEvent::Type type, int x, int y, int button = 1, bool touch = false, int id = 0) {
    twill::PointerEvent e;
    e.type = type;
    e.source = touch ? twill::PointerEvent::Touch : twill::PointerEvent::Mouse;
    e.id = touch ? (id ? id : 1) : 0;
    e.button = button;
    e.x = x;
    e.y = y;
    platform.pointer.push_back(e);
  }
  void click(int x, int y, int button = 1) {
    pointer(twill::PointerEvent::Down, x, y, button);
    step(0);
    pointer(twill::PointerEvent::Up, x, y, button);
    step(0);
  }
  void click(const twill::Rect& r, int button = 1) { click(r.x + r.w / 2, r.y + r.h / 2, button); }
  void drag(int x0, int y0, int x1, int y1, int moves = 8, bool touch = false, bool shift = false) {
    pointer(twill::PointerEvent::Down, x0, y0, 1, touch);
    platform.pointer.back().shift = shift;
    step(0);
    for (int i = 1; i <= moves; ++i) {
      pointer(twill::PointerEvent::Move, x0 + (x1 - x0) * i / moves, y0 + (y1 - y0) * i / moves, 1, touch);
      step(0);
    }
    pointer(twill::PointerEvent::Up, x1, y1, 1, touch);
    step(0);
  }
  void wheel(int x, int y, float notches) {
    twill::PointerEvent e;
    e.type = twill::PointerEvent::Wheel;
    e.x = x;
    e.y = y;
    e.wheel_y = notches;
    platform.pointer.push_back(e);
    step(0);
  }
  void pause() { platform.advance_ms(500); }  // long enough that the next click is no double click
  // Press and release `buttons` (as a chord with `hold` held throughout).
  void tap(uint32_t buttons, uint32_t hold = 0) {
    step(hold);
    step(hold | buttons);
    step(hold);
  }
  void tap(uint32_t buttons, uint32_t hold, int times) {
    for (int i = 0; i < times; ++i) tap(buttons, hold);
  }
  // Moves the open panel's selection down to the row called `label`; false if there's none.
  bool go_to_row(const char* label) {
    const int tabs = app.inspector_tab_count();
    for (int tab = 0; tab < std::max(1, tabs); ++tab) {
      if (!app.inspector_open()) return false;
      const int start = app.inspector_selection();
      do {
        const auto& f = app.inspector_fields();
        const int sel = app.inspector_selection();
        if (sel >= 0 && sel < int(f.size()) && f[size_t(sel)].label == label) return true;
        tap(twill::kDown);
      } while (app.inspector_open() && app.inspector_selection() != start);
      if (tab + 1 < tabs) tap(twill::kR2);
    }
    return false;
  }
  // Frames until no preset is loading (they load on a thread; real time passes meanwhile).
  bool wait_for_loads() {
    std::string name;
    int done, total;
    for (int i = 0; i < 2000; ++i) {
      if (!app.loading_status(name, done, total)) {
        step(0);  // the frame that takes the result
        if (!app.loading_status(name, done, total)) return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      step(0);
    }
    return false;
  }
  const twill::Clip& clip() { return *app.open_clip(); }
  int notes_at(Tick start) {
    int n = 0;
    for (const twill::Note& note : clip().notes) n += note.start == start;
    return n;
  }
};
using UiDriver = UiDriverFor<>;

// A NullPlatform whose protected capture root is a real directory, and whose reads fall back to
// it: a Bounce publishes a real WAV there, exactly as it does on a device.
struct RootPlatform : twill::NullPlatform {
  std::string dir;
  int root = -1;
  RootPlatform() {
    static int counter = 0;
    const auto path = std::filesystem::temp_directory_path() /
        ("twill-bounce-" + std::to_string(::getpid()) + "-" + std::to_string(++counter));
    std::filesystem::create_directories(path / "samples" / "Recorded");
    dir = path.string();
    root = ::open(dir.c_str(), O_RDONLY);
  }
  ~RootPlatform() override {
    if (root >= 0) ::close(root);
    std::error_code ignored;
    std::filesystem::remove_all(dir, ignored);
  }
  int portable_root_fd() const override { return root; }
  std::string data_dir() const override { return dir + "/"; }
  bool read_file(const char* name, std::vector<uint8_t>& out) override {
    if (twill::NullPlatform::read_file(name, out)) return true;
    std::ifstream file(dir + "/" + name, std::ios::binary);
    if (!file) return false;
    out.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    return true;
  }
};

// Every note the engine's scheduler actually starts, as (track, pitch).
struct PadTrace : twill::Engine::Observer {
  std::vector<std::pair<int, uint8_t>> notes;
  void note_on(int track, uint8_t pitch, uint64_t, const twill::MacroParams&) override {
    notes.emplace_back(track, pitch);
  }
};

// One 2-bar clip with notes on a track whose arpeggiator is on, and an empty track to bounce to.
// The Session prototype is on, as it is on the handheld build: the pads live in Session.
struct BounceRig {
  RootPlatform platform;
  twill::App app{platform, true};
  twill::Canvas canvas;
  bool audio = true;  // run the engine as an audio device would, a frame's worth per step
  twill::ClipId clip = 0;
  int source = 1, target = -1;
  twill::Tick bar = 0;

  BounceRig() {
    canvas.resize(1024, 768);
    platform.write_file(twill::App::kAutosaveName, twill::save_project(ui_test_song::make()));
    app.start();
    step(0);
    auto& history = app.history();
    history.set_tempo(120);
    bar = app.project().bar_ticks();
    clip = history.add_clip(source, 2 * bar, 0);
    twill::Note n;
    n.start = 0;
    n.pitch = 60;
    n.length = bar / 2;
    history.add_note(clip, n);
    n.start = bar;
    n.pitch = 64;
    history.add_note(clip, n);
    twill::PerfArpSettings arp;
    arp.mode = twill::PerfArpMode::Up;
    arp.rate = twill::PerfArpRate::Sixteenth;
    history.set_track_performance_arp(source, arp);
    // The last track becomes the empty one a bounce lands on.
    target = int(app.project().tracks.size()) - 1;
    history.clear_track(target);
  }
  ~BounceRig() { app.stop(); }

  void step(uint32_t held) {
    if (audio) {
      std::vector<float> buf(2 * 256);
      for (int i = 0; i < 3; ++i) app.engine().render(buf.data(), 256);
    }
    platform.set_held(held);
    platform.advance_ms(16);
    twill::InputState in;
    platform.poll_input(in);
    app.frame(in, canvas);
    canvas.take_dirty();
  }
  void tap(uint32_t buttons) { step(buttons); step(0); }
  // Moves the open panel's selection to the row called `label`; false if there's none.
  bool go_to_row(const char* label) {
    const int tabs = app.inspector_tab_count();
    for (int tab = 0; tab < std::max(1, tabs); ++tab) {
      if (!app.inspector_open()) return false;
      const int start = app.inspector_selection();
      do {
        const auto& f = app.inspector_fields();
        const int sel = app.inspector_selection();
        if (sel >= 0 && sel < int(f.size()) && f[size_t(sel)].label == label) return true;
        tap(twill::kDown);
      } while (app.inspector_open() && app.inspector_selection() != start);
      if (tab + 1 < tabs) tap(twill::kR2);
    }
    return false;
  }
  // The selected row's value, as the panel would draw it.
  std::string menu_value() {
    const auto& f = app.inspector_fields();
    const int sel = app.inspector_selection();
    return sel >= 0 && sel < int(f.size()) && f[size_t(sel)].value ? f[size_t(sel)].value() : std::string();
  }

  std::string dir() const { return platform.dir; }
  // The WAV the bounce published, and its frame count.
  bool published(uint64_t& frames) {
    const auto folder = std::filesystem::path(dir()) / "samples" / "Recorded";
    if (!std::filesystem::exists(folder)) return false;
    for (const auto& entry : std::filesystem::directory_iterator(folder)) {
      if (entry.path().extension() != ".wav") continue;
      std::ifstream file(entry.path(), std::ios::binary);
      std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
      twill::PortableAudioInfo info;
      std::string error;
      if (!twill::portable_inspect_audio(bytes, info, error)) return false;
      frames = info.frames;
      return true;
    }
    return false;
  }
  void run_audio() {
    std::vector<float> buf(2 * 256);
    for (int i = 0; i < 3; ++i) app.engine().render(buf.data(), 256);
  }
  // Presses the eight pads in order, and returns every note the engine actually started for them.
  // A frame renders audio first and reads input second, so each press needs an audio callback of
  // its own before the Note On it queued is started.
  std::vector<std::pair<int, uint8_t>> pad_notes() {
    const twill::Button pads[8] = {twill::kDown, twill::kB, twill::kLeft, twill::kRight,
                                   twill::kY, twill::kA, twill::kUp, twill::kX};
    PadTrace trace;
    app.engine().set_observer(&trace);
    for (int i = 0; i < 4; ++i) step(0);  // let the layout reach the engine
    for (int i = 0; i < 8; ++i) {
      step(pads[i]);
      run_audio();
      if (app.engine().active_voices() <= 0) {
        app.engine().set_observer(nullptr);
        std::printf("pad %d started no voice: %s\n", i, app.message_text().c_str());
        return {};
      }
      step(0);
      run_audio();
    }
    app.engine().set_observer(nullptr);
    return trace.notes;
  }
};

void test_bounce_exact_length_and_dual_mapping() {
  {
    BounceRig rig;
    auto& app = rig.app;
    const int expected = twill::App::bounce_frames(app.project(), 2 * rig.bar);
    CHECK_MSG(expected > 0, "expected %d frames", expected);
    CHECK_MSG(app.bounce_clip(rig.source, rig.clip, false), "slicer bounce refused: %s", app.message_text().c_str());
    uint64_t frames = 0;
    CHECK(rig.published(frames));
    CHECK_MSG(frames == uint64_t(expected), "slicer wav has %llu frames, expected %d",
              (unsigned long long)frames, expected);

    const twill::Track& target = app.project().tracks[size_t(rig.target)];
    CHECK(target.instrument == twill::InstrumentType::Sampler);
    CHECK(target.sampler.mode == twill::SamplerMode::Slice);
    CHECK(target.sampler.slices == 8);
    CHECK(!target.sampler.sample.empty());
    CHECK(app.project().tracks[size_t(rig.source)].mute);

    // The eight pads address the eight slices: pad i starts note root + i on the bounced track.
    for (int i = 0; i < 8; ++i)
      CHECK_MSG(app.performance_pad_pitch(rig.target, size_t(i)) == uint8_t(target.sampler.root + i),
                "pad %d plays pitch %d", i, app.performance_pad_pitch(rig.target, size_t(i)));
    const std::vector<std::pair<int, uint8_t>> notes = rig.pad_notes();
    CHECK_MSG(notes.size() == 8, "the eight pads started %zu notes", notes.size());
    for (int i = 0; i < 8 && i < int(notes.size()); ++i)
      CHECK_MSG(notes[size_t(i)].first == rig.target && notes[size_t(i)].second == uint8_t(target.sampler.root + i),
                "pad %d started track %d pitch %d", i, notes[size_t(i)].first, notes[size_t(i)].second);
  }
  {
    BounceRig rig;
    auto& app = rig.app;
    const int expected = twill::App::bounce_frames(app.project(), 2 * rig.bar);
    CHECK_MSG(app.bounce_clip(rig.source, rig.clip, true), "sampler bounce refused: %s", app.message_text().c_str());
    uint64_t frames = 0;
    CHECK(rig.published(frames));
    CHECK_MSG(frames == uint64_t(expected), "sampler wav has %llu frames, expected %d",
              (unsigned long long)frames, expected);

    const twill::Track& target = app.project().tracks[size_t(rig.target)];
    CHECK(target.sampler.mode == twill::SamplerMode::Single);
    CHECK(!target.sampler.sample.empty());
    CHECK(app.project().tracks[size_t(rig.source)].mute);

    // The eight pads play eight scale degrees from the octave reference, on the bounced track.
    const auto scale = app.project().scale_context();
    for (int i = 0; i < 8; ++i)
      CHECK_MSG(app.performance_pad_pitch(rig.target, size_t(i)) == uint8_t(scale.degree_pitch(60, i)),
                "pad %d plays pitch %d, expected %d", i, app.performance_pad_pitch(rig.target, size_t(i)),
                scale.degree_pitch(60, i));
    const std::vector<std::pair<int, uint8_t>> notes = rig.pad_notes();
    CHECK_MSG(notes.size() == 8, "the eight pads started %zu notes", notes.size());
    for (int i = 0; i < 8 && i < int(notes.size()); ++i)
      CHECK_MSG(notes[size_t(i)].first == rig.target && notes[size_t(i)].second == uint8_t(scale.degree_pitch(60, i)),
                "pad %d started track %d pitch %d, expected %d", i, notes[size_t(i)].first,
                notes[size_t(i)].second, scale.degree_pitch(60, i));
  }
}

// The composite row itself, driven by the real keys: left/right picks the target, A bounces.
void test_bounce_menu_row_switches_and_executes() {
  BounceRig rig;
  auto& app = rig.app;
  const int expected = twill::App::bounce_frames(app.project(), 2 * rig.bar);

  twill::Placement pl;
  pl.start = 0;
  pl.clip_id = rig.clip;
  pl.offset = 0;
  pl.length = 2 * rig.bar;
  constexpr int shared_track = 2, moved_track = 3;
  app.history().set_arrangement(shared_track, {pl});  // this track hosts a reference to another track's Clip
  app.open(shared_track, pl);
  app.show(twill::App::View::PianoRoll);
  rig.step(0);
  CHECK_MSG(app.open_clip() && app.open_clip()->id == rig.clip, "the clip editor has another clip open");
  rig.tap(twill::kDown);  // off the note under the cursor: X is the Clip's settings, not the note's

  rig.tap(twill::kX);  // the Clip editor's X menu
  CHECK_MSG(rig.go_to_row("< Bounce:"), "the X menu has no Bounce row: %s", app.message_text().c_str());
  CHECK_MSG(rig.menu_value() == "Slicer  >", "the row shows \"%s\"", rig.menu_value().c_str());
  rig.tap(twill::kRight);
  CHECK_MSG(rig.menu_value() == "Sampler >", "right shows \"%s\"", rig.menu_value().c_str());
  rig.tap(twill::kLeft);
  CHECK_MSG(rig.menu_value() == "Slicer  >", "left shows \"%s\"", rig.menu_value().c_str());
  rig.tap(twill::kRight);  // leave it on the Sampler, and bounce with A

  // Change the track's index after the panel has captured the source.
  const auto id = app.project().tracks[shared_track].mix_track_id;
  app.history().move_track(shared_track, moved_track);
  CHECK(app.project().tracks[moved_track].mix_track_id == id);
  CHECK(app.project().find_clip(rig.clip)->track == rig.source);
  rig.tap(twill::kA);
  uint64_t frames = 0;
  CHECK_MSG(rig.published(frames), "A bounced nothing: %s", app.message_text().c_str());
  CHECK_MSG(frames == uint64_t(expected), "the menu's wav has %llu frames, expected %d",
            (unsigned long long)frames, expected);
  const twill::Track& target = app.project().tracks[size_t(rig.target)];
  CHECK(target.sampler.mode == twill::SamplerMode::Single);
  CHECK(app.project().tracks[moved_track].mute);
  CHECK(!app.project().tracks[shared_track].mute);
  CHECK(!app.project().tracks[size_t(rig.source)].mute);
}

// The tape: an armed deck starts writing at the exact bar head, and an overdub's Undo restores the
// main buffer sample for sample. The rig renders the engine itself, so it is the audio thread.
struct TapeRig {
  RootPlatform platform;
  twill::App app{platform, true};
  twill::Canvas canvas;
  twill::Tick bar = 0;
  std::vector<float> out;   // every frame rendered while `collecting`, from `out_start`
  uint64_t out_start = 0;
  bool collecting = false;

  explicit TapeRig(bool empty_last = false) {
    canvas.resize(1024, 768);
    auto song = ui_test_song::make();
    if (empty_last) {
      const auto index = int(song.tracks.size()) - 1;
      song.tracks.back().arrangement.clear();
      song.clips.erase(std::remove_if(song.clips.begin(), song.clips.end(),
          [index](const auto& clip){ return int(clip.track) == index; }), song.clips.end());
    }
    platform.write_file(twill::App::kAutosaveName, twill::save_project(song));
    app.start();
    step(0);
    bar = app.project().bar_ticks();
  }
  ~TapeRig() { app.stop(); }

  // One frame of audio, then one frame of the app. False when the app wants to quit.
  bool step(uint32_t held = 0) {
    std::vector<float> buf(2 * 256);
    app.engine().render(buf.data(), 256);
    if (collecting) out.insert(out.end(), buf.begin(), buf.end());
    platform.set_held(held);
    platform.advance_ms(16);
    twill::InputState in;
    platform.poll_input(in);
    const bool alive = app.frame(in, canvas);
    canvas.take_dirty();
    return alive;
  }
  template <class Done>
  bool run_until(Done done, int max_steps = 4000) {
    for (int i = 0; i < max_steps; ++i) {
      if (done()) return true;
      step(0);
    }
    return done();
  }
  twill::TapeDeck& deck() { return app.engine().tape(); }
  // Like the real UI, wait for the boundary to publish an immutable snapshot before copying.
  bool read(std::vector<float>& out, bool raw = false) {
    const auto token = deck().request_read();
    if (!token) return false;
    if (!run_until([&] {return deck().read_ready(token);}, 8)) {
      deck().release_read(token);
      return false;
    }
    const size_t n = raw ? deck().tape_frames() : deck().rendered_frames();
    out.assign(2 * n, 0.f);
    const bool ok = raw ? deck().copy_read(token, out.data(), n) : deck().render_read(token, out.data(), n);
    deck().release_read(token);
    return ok;
  }
  bool drop(twill::App::TapeDrop kind) {
    return app.tape_drop(kind) && run_until([&] {return !app.tape_drop_pending();}, 8);
  }
  // Opens the deck and waits for the audio thread to adopt the buffers.
  bool open(int bars, twill::TapeDeck::Source source = twill::TapeDeck::Source::MasterPerf) {
    app.set_tape_bars(bars);
    app.set_tape_source(source);
    if (!app.tape_open()) return false;
    return run_until([this] { return deck().state() == twill::TapeDeck::State::Empty; }, 100);
  }
  // Empties the last track, so a Drop has somewhere to land.
  void free_track() { app.history().clear_track(int(app.project().tracks.size()) - 1); }
  // Opens the deck, plays the song, and records one take until the loop closes and plays.
  bool record_take(int bars, twill::TapeDeck::Source source = twill::TapeDeck::Source::MasterPerf) {
    if (!open(bars, source)) return false;
    app.engine().play();
    if (!run_until([this] { return app.engine().playing(); }, 100)) return false;
    if (!app.tape_arm()) return false;
    return run_until([this] { return deck().state() == twill::TapeDeck::State::Playing; });
  }
  // The PCM of the WAV a Drop published, as 16-bit samples scaled to -1..1.
  bool published_pcm(std::vector<float>& out) {
    const auto folder = std::filesystem::path(platform.dir) / "samples" / "Recorded";
    if (!std::filesystem::exists(folder)) return false;
    for (const auto& entry : std::filesystem::directory_iterator(folder)) {
      if (entry.path().extension() != ".wav") continue;
      std::ifstream file(entry.path(), std::ios::binary);
      std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
      if (bytes.size() < 44) return false;
      for (size_t at = 12; at + 8 <= bytes.size();) {
        const std::string id(bytes.begin() + long(at), bytes.begin() + long(at) + 4);
        const uint32_t size = uint32_t(bytes[at + 4]) | uint32_t(bytes[at + 5]) << 8 |
                              uint32_t(bytes[at + 6]) << 16 | uint32_t(bytes[at + 7]) << 24;
        if (id == "data") {
          const size_t n = std::min<size_t>(size / 2, (bytes.size() - at - 8) / 2);
          out.resize(n);
          for (size_t i = 0; i < n; ++i) {
            const int16_t v = int16_t(uint16_t(bytes[at + 8 + 2 * i]) | uint16_t(bytes[at + 9 + 2 * i]) << 8);
            out[i] = float(v) / 32768.0f;
          }
          return true;
        }
        at += 8 + size + (size & 1);
      }
      return false;
    }
    return false;
  }
  // The WAV a Drop published, and its frame count.
  bool published(uint64_t& frames) {
    const auto folder = std::filesystem::path(platform.dir) / "samples" / "Recorded";
    if (!std::filesystem::exists(folder)) return false;
    for (const auto& entry : std::filesystem::directory_iterator(folder)) {
      if (entry.path().extension() != ".wav") continue;
      std::ifstream file(entry.path(), std::ios::binary);
      std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
      twill::PortableAudioInfo info;
      std::string error;
      if (!twill::portable_inspect_audio(bytes, info, error)) return false;
      frames = info.frames;
      return true;
    }
    return false;
  }
};

void test_tape_quantized_arm_and_overdub_undo() {
  TapeRig rig;
  auto& app = rig.app;
  app.history().set_tempo(125);
  rig.step();
  const int bars = 2;
  const int frames = app.tape_frames_for(bars);
  CHECK_MSG(frames > 0 && size_t(frames) <= twill::TapeDeck::kMainFrames, "%d frames for %d bars", frames, bars);
  CHECK_MSG(rig.open(bars), "the tape did not open: %s", app.message_text().c_str());

  const auto play_frame = app.engine().frames();  // Play takes effect at the next callback's start
  app.engine().play();
  CHECK(rig.run_until([&] { return app.engine().playing(); }, 100));
  rig.out_start = app.engine().frames();
  rig.collecting = true;
  CHECK_MSG(app.tape_arm(), "arming refused: %s", app.message_text().c_str());
  CHECK_MSG(rig.run_until([&] { return rig.deck().state() == twill::TapeDeck::State::Playing; }),
            "the tape never closed its loop: state %d, %s", int(rig.deck().state()), app.message_text().c_str());
  rig.collecting = false;

  // The take began on a bar head of the song, not merely somewhere near one.
  const double start_ticks = rig.deck().start_ticks();
  CHECK_MSG(start_ticks > 0 && std::fmod(start_ticks, double(rig.bar)) == 0.0,
            "the take started at %.4f ticks, not a bar head of %lld", start_ticks, (long long)rig.bar);
  CHECK_MSG(rig.deck().tape_frames() == size_t(frames), "the tape holds %zu frames, expected %d",
            rig.deck().tape_frames(), frames);

  // ...and its first frames are the engine's own output from exactly that frame.
  const uint64_t first = rig.deck().first_frame();
  // Start was at tick zero. The audio callback that consumes Play anchors it at play_frame.
  // Use that sample directly: elapsed_ticks() can be ahead by a partial scheduling block.
  const double tps = app.project().tempo * double(twill::kTicksPerQuarter) / (60.0 * 48000.0);
  CHECK(start_ticks == rig.bar);
  const uint64_t expected = play_frame + uint64_t(std::llround(rig.bar / tps));
  CHECK_MSG(first == expected, "the take starts at frame %llu, the bar head is at frame %llu",
            (unsigned long long)first, (unsigned long long)expected);
  CHECK_MSG(first >= rig.out_start && first + 48000 <= rig.out_start + rig.out.size() / 2,
            "the take starts at frame %llu, outside what was rendered", (unsigned long long)first);
  std::vector<float> initial;
  CHECK(rig.read(initial, true)); if (initial.empty()) return;
  const float* tape = initial.data();
  const float* source = rig.out.data() + 2 * size_t(first - rig.out_start);
  float loudest = 0;
  for (size_t i = 0; i < 2 * 48000; ++i) {
    CHECK_MSG(tape[i] == source[i], "tape frame %zu is %.9g, the engine rendered %.9g there", i,
              double(tape[i]), double(source[i]));
    loudest = std::max(loudest, std::fabs(source[i]));
  }
  CHECK_MSG(loudest > 1e-4f, "the source was silent, so the alignment proves nothing");

  // The main buffer before the overdub, and after it: the overdub must have changed the tape.
  const std::vector<float> before(tape, tape + 2 * size_t(frames));
  CHECK_MSG(app.tape_overdub(), "overdub refused: %s", app.message_text().c_str());
  CHECK_MSG(rig.run_until([&] { return rig.deck().state() == twill::TapeDeck::State::OverdubCopy ||
                                       rig.deck().state() == twill::TapeDeck::State::Overdub; }, 100),
            "the overdub never started: state %d", int(rig.deck().state()));
  CHECK_MSG(rig.run_until([&] { return rig.deck().state() == twill::TapeDeck::State::Playing; }),
            "the overdub never finished: state %d", int(rig.deck().state()));
  std::vector<float> modified;
  CHECK(rig.read(modified, true)); if (modified.size() != before.size()) return;
  const float* overdubbed = modified.data();
  int changed = 0;
  for (size_t i = 0; i < before.size(); ++i) changed += overdubbed[i] != before[i];
  CHECK_MSG(changed > 0, "the overdub changed nothing");

  // Undo restores the main buffer sample for sample.
  CHECK_MSG(app.tape_undo(), "undo refused: %s", app.message_text().c_str());
  CHECK_MSG(rig.run_until([&] { return rig.deck().state() == twill::TapeDeck::State::Playing &&
                                       !rig.deck().undo_available(); }, 200),
            "undo never landed: state %d", int(rig.deck().state()));
  std::vector<float> after;
  CHECK(rig.read(after, true)); if (after.size() != before.size()) return;
  const float* restored = after.data();
  for (size_t i = 0; i < before.size(); ++i)
    CHECK_MSG(restored[i] == before[i], "undo left frame %zu at %.9g, it was %.9g", i,
              double(restored[i]), double(before[i]));
}

void test_tape_varispeed_and_reverse() {
  TapeRig rig;
  auto& app = rig.app;
  CHECK_MSG(rig.record_take(2), "the take never closed: %s", app.message_text().c_str());
  app.engine().stop();
  const size_t tape = rig.deck().tape_frames();
  std::vector<float> saved;
  CHECK(rig.read(saved, true)); if (saved.empty()) return;
  const float* pcm = saved.data();
  CHECK(tape > 0);
  CHECK_MSG(tape % 2 == 0, "the take is %zu frames, which 2.0x cannot halve", tape);
  // Read modes are only worth checking against real signal.
  float loudest = 0;
  for (size_t i = 0; i < 2 * tape; ++i) loudest = std::max(loudest, std::fabs(pcm[i]));
  CHECK_MSG(loudest > 1e-4f, "the take was silent, so the read modes prove nothing");

  // One pass of the tape, exactly as it is heard, at the deck's current speed and direction.
  auto pass = [&](std::vector<float>& out) {
    return rig.read(out);
  };

  // 1.0x forward: the tape itself, sample for sample.
  CHECK(rig.deck().set_speed(twill::TapeDeck::Speed::Normal));
  CHECK(!rig.deck().reverse());
  std::vector<float> out;
  CHECK(pass(out));
  CHECK_MSG(out.size() == 2 * tape, "1.0x wrote %zu samples, expected %zu", out.size(), 2 * tape);
  for (size_t i = 0; i < 2 * tape; ++i)
    CHECK_MSG(out[i] == pcm[i], "1.0x sample %zu is %.9g, the tape holds %.9g", i, double(out[i]), double(pcm[i]));

  // 2.0x: half as long, every other frame, still exact. Decimating without filtering is the grain.
  CHECK(rig.deck().set_speed(twill::TapeDeck::Speed::Double));
  CHECK(pass(out));
  CHECK_MSG(out.size() == 2 * (tape / 2), "2.0x wrote %zu samples, expected %zu", out.size(), 2 * (tape / 2));
  for (size_t j = 0; j < tape / 2; ++j)
    for (size_t ch = 0; ch < 2; ++ch)
      CHECK_MSG(out[2 * j + ch] == pcm[2 * (2 * j) + ch], "2.0x frame %zu channel %zu is %.9g, the tape holds %.9g",
                j, ch, double(out[2 * j + ch]), double(pcm[2 * (2 * j) + ch]));

  // 0.5x: twice as long. Even frames are the tape's own; odd ones interpolate towards the next.
  CHECK(rig.deck().set_speed(twill::TapeDeck::Speed::Half));
  CHECK(pass(out));
  CHECK_MSG(out.size() == 2 * (2 * tape), "0.5x wrote %zu samples, expected %zu", out.size(), 2 * (2 * tape));
  for (size_t i = 0; i < tape; ++i)
    for (size_t ch = 0; ch < 2; ++ch) {
      // Output frame 2i sits exactly on tape frame i; output frame 2i+1 sits halfway to the next.
      CHECK_MSG(out[2 * (2 * i) + ch] == pcm[2 * i + ch], "0.5x frame %zu channel %zu is %.9g, the tape holds %.9g",
                2 * i, ch, double(out[2 * (2 * i) + ch]), double(pcm[2 * i + ch]));
      const float from = pcm[2 * i + ch];
      const float to = pcm[2 * ((i + 1) % tape) + ch];
      const float mid = from + (to - from) * 0.5f;
      CHECK_MSG(std::fabs(out[2 * (2 * i + 1) + ch] - mid) < 1e-6f,
                "0.5x frame %zu channel %zu is %.9g, expected %.9g", 2 * i + 1, ch,
                double(out[2 * (2 * i + 1) + ch]), double(mid));
    }

  // Reverse at 1.0x: the first frame, then the tape backwards.
  CHECK(rig.deck().set_speed(twill::TapeDeck::Speed::Normal));
  CHECK(rig.deck().set_reverse(true));
  CHECK(pass(out));
  CHECK_MSG(out.size() == 2 * tape, "reverse wrote %zu samples, expected %zu", out.size(), 2 * tape);
  for (size_t i = 0; i < tape; ++i) {
    const size_t at = i == 0 ? 0 : tape - i;
    for (size_t ch = 0; ch < 2; ++ch)
      CHECK_MSG(out[2 * i + ch] == pcm[2 * at + ch], "reverse frame %zu channel %zu is %.9g, the tape holds %.9g at frame %zu",
                i, ch, double(out[2 * i + ch]), double(pcm[2 * at + ch]), at);
  }

  // The live head moves at the read rate, on the audio thread.
  const int frames = 4800;  // 400 grid blocks, and far short of a whole tape
  auto head_moved = [&](bool backwards) {
    std::vector<float> buf(2 * size_t(frames));
    const size_t before = rig.deck().playhead();
    app.engine().render(buf.data(), frames);
    const size_t after = rig.deck().playhead();
    return backwards ? (before + tape - after) % tape : (after + tape - before) % tape;
  };
  CHECK(rig.deck().set_reverse(false));
  CHECK(rig.deck().set_speed(twill::TapeDeck::Speed::Normal));
  CHECK_MSG(head_moved(false) == size_t(frames), "at 1.0x the head moved %zu frames, expected %d",
            head_moved(false), frames);
  CHECK(rig.deck().set_speed(twill::TapeDeck::Speed::Double));
  CHECK_MSG(head_moved(false) == size_t(2 * frames), "at 2.0x the head moved %zu frames, expected %d",
            head_moved(false), 2 * frames);
  CHECK(rig.deck().set_speed(twill::TapeDeck::Speed::Half));
  CHECK_MSG(head_moved(false) == size_t(frames / 2), "at 0.5x the head moved %zu frames, expected %d",
            head_moved(false), frames / 2);
  CHECK(rig.deck().set_speed(twill::TapeDeck::Speed::Normal));
  CHECK(rig.deck().set_reverse(true));
  CHECK_MSG(head_moved(true) == size_t(frames), "reversed, the head moved back %zu frames, expected %d",
            head_moved(true), frames);

  // An overdub mixes new input at the tape head, so it is refused at every other read mode.
  CHECK_MSG(!app.tape_overdub(), "an overdub started while reversed");
  CHECK(rig.deck().set_reverse(false));
  CHECK(rig.deck().set_speed(twill::TapeDeck::Speed::Double));
  CHECK_MSG(!app.tape_overdub(), "an overdub started at 2.0x");
  CHECK(rig.deck().set_speed(twill::TapeDeck::Speed::Half));
  CHECK_MSG(!app.tape_overdub(), "an overdub started at 0.5x");
  CHECK(rig.deck().set_speed(twill::TapeDeck::Speed::Normal));
  CHECK_MSG(app.tape_overdub(), "an overdub was refused at 1.0x forward: %s", app.message_text().c_str());
}

void test_tape_block_exit_on_uncommitted_buffer() {
  TapeRig rig(true);
  auto& app = rig.app;
  rig.platform.quits_on_select_start = true;
  rig.free_track();
  CHECK_MSG(rig.record_take(2), "the take never closed: %s", app.message_text().c_str());

  // A take the project does not have yet.
  CHECK_MSG(app.tape_uncommitted(), "a recorded take is not flagged as uncommitted");
  const char* blocker = app.save_exit_blocker();
  CHECK_MSG(blocker != nullptr, "exiting with an undropped take is not blocked");
  CHECK_MSG(blocker && std::string(blocker).find("tape") != std::string::npos,
            "the blocker does not name the tape: %s", blocker ? blocker : "(none)");

  // Select + Start: the app must refuse, say why, and keep running.
  CHECK_MSG(rig.step(twill::kSelect | twill::kStart), "the app quit with an undropped take");
  CHECK_MSG(app.message_text().find("tape") != std::string::npos,
            "the refusal does not mention the tape: %s", app.message_text().c_str());
  rig.step(0);  // release the chord

  // Dropping the take is what lifts the block. The song has to be stopped first: a Drop replaces
  // a track's sound, which is a stopped edit.
  app.engine().stop();
  CHECK(rig.run_until([&] { return !app.engine().playing(); }, 100));
  CHECK_MSG(rig.drop(twill::App::TapeDrop::Sampler), "drop refused: %s", app.message_text().c_str());
  CHECK_MSG(!app.tape_uncommitted(), "the tape is still uncommitted after a Drop");
  const char* after = app.save_exit_blocker();
  CHECK_MSG(after == nullptr || std::string(after).find("tape") == std::string::npos,
            "the tape still blocks exiting after a Drop: %s", after ? after : "(none)");
}

void test_tape_drop_targets() {
  struct Case {
    twill::App::TapeDrop target;
    twill::TapeDeck::Source source;
    twill::TapeDeck::Speed speed;
    bool reverse;
  };
  const Case cases[] = {
    {twill::App::TapeDrop::Slicer, twill::TapeDeck::Source::MasterPerf, twill::TapeDeck::Speed::Normal, false},
    {twill::App::TapeDrop::Sampler, twill::TapeDeck::Source::MasterPerf, twill::TapeDeck::Speed::Normal, false},
    {twill::App::TapeDrop::Clip, twill::TapeDeck::Source::MasterPerf, twill::TapeDeck::Speed::Normal, false},
    // The one source with a single track behind it: only that track may be muted.
    {twill::App::TapeDrop::Slicer, twill::TapeDeck::Source::SoloTrack, twill::TapeDeck::Speed::Normal, false},
    // A Drop carries the read mode: at 0.5x it is twice as long, reversed it plays backwards.
    {twill::App::TapeDrop::Slicer, twill::TapeDeck::Source::MasterPerf, twill::TapeDeck::Speed::Half, false},
    {twill::App::TapeDrop::Sampler, twill::TapeDeck::Source::MasterPerf, twill::TapeDeck::Speed::Normal, true},
  };
  for (const Case& c : cases) {
    TapeRig rig(true);
    auto& app = rig.app;
    rig.free_track();
    CHECK_MSG(rig.record_take(2, c.source), "the take never closed: %s", app.message_text().c_str());
    app.engine().stop();
    CHECK(rig.run_until([&] { return !app.engine().playing(); }, 100));
    CHECK(rig.deck().set_speed(c.speed));
    CHECK(rig.deck().set_reverse(c.reverse));

    const size_t tape = rig.deck().tape_frames();
    std::vector<float> saved;
    CHECK(rig.read(saved, true)); if (saved.empty()) return;
    const float* pcm = saved.data();
    CHECK(tape > 0);
    float loudest = 0;
    for (size_t i = 0; i < 2 * tape; ++i) loudest = std::max(loudest, std::fabs(pcm[i]));
    CHECK_MSG(loudest > 1e-4f, "the take was silent, so the Drop proves nothing");
    const std::vector<float> tape_pcm(pcm, pcm + 2 * tape);
    // Worked out from the song's own tempo, not from anything the deck reports about itself.
    const uint64_t base = uint64_t(app.tape_frames_for(2));
    CHECK_MSG(uint64_t(tape) == base, "the tape holds %llu frames, 2 bars are %llu",
              (unsigned long long)tape, (unsigned long long)base);
    const uint64_t expected = c.speed == twill::TapeDeck::Speed::Half ? 2 * base
        : c.speed == twill::TapeDeck::Speed::Double ? base / 2 : base;
    const std::vector<twill::Track> before = app.project().tracks;
    std::vector<twill::ClipId> ids;
    for (const auto& clip : app.project().clips) ids.push_back(clip.id);

    if (c.target == twill::App::TapeDrop::Clip) app.set_track(int(app.project().tracks.size()) - 1);
    CHECK_MSG(rig.drop(c.target), "drop refused: %s", app.message_text().c_str());
    uint64_t frames = 0;
    CHECK(rig.published(frames));
    CHECK_MSG(frames == expected, "the dropped WAV has %llu frames, expected %llu",
              (unsigned long long)frames, (unsigned long long)expected);

    // What the Drop wrote is the tape as heard, not the plain forward pass.
    std::vector<float> dropped;
    CHECK(rig.published_pcm(dropped));
    CHECK_MSG(dropped.size() == 2 * size_t(expected), "the dropped WAV holds %zu samples, expected %llu",
              dropped.size(), (unsigned long long)(2 * expected));
    int unlike_plain = 0;
    for (size_t j = 0; j < 512 && 2 * j + 1 < dropped.size(); ++j) {
      if (c.speed == twill::TapeDeck::Speed::Half && j % 2) continue;  // a midpoint between frames
      const size_t at = c.reverse ? (j == 0 ? 0 : tape - j)
                                  : c.speed == twill::TapeDeck::Speed::Half ? j / 2
                                  : c.speed == twill::TapeDeck::Speed::Double ? 2 * j : j;
      for (size_t ch = 0; ch < 2; ++ch) {
        CHECK_MSG(std::fabs(dropped[2 * j + ch] - tape_pcm[2 * at + ch]) < 2e-4f,
                  "dropped frame %zu channel %zu is %.6f, the tape holds %.6f at frame %zu", j, ch,
                  double(dropped[2 * j + ch]), double(tape_pcm[2 * at + ch]), at);
        if (std::fabs(dropped[2 * j + ch] - tape_pcm[2 * j + ch]) > 1e-3f) ++unlike_plain;
      }
    }
    if (c.reverse || c.speed != twill::TapeDeck::Speed::Normal)
      CHECK_MSG(unlike_plain > 0, "the Drop ignored the read mode: it is the plain forward pass");

    // Exactly one track took the tape's sample.
    int landed = -1, landed_count = 0;
    for (size_t i = 0; i < app.project().tracks.size(); ++i)
      if (app.project().tracks[i].sampler.sample != before[i].sampler.sample) { landed = int(i); ++landed_count; }
    CHECK_MSG(landed_count == 1 && landed >= 0, "%d tracks took the tape's sample", landed_count);
    if (landed < 0) continue;
    const twill::Track& t = app.project().tracks[size_t(landed)];
    CHECK_MSG(t.instrument == twill::InstrumentType::Sampler, "the target track is not a Sampler");
    CHECK_MSG(!t.sampler.sample.empty(), "the target track has no sample");
    CHECK_MSG(t.sampler.mode == (c.target == twill::App::TapeDrop::Slicer ? twill::SamplerMode::Slice
                                                                         : twill::SamplerMode::Single),
              "the target track is in mode %d", int(t.sampler.mode));
    CHECK_MSG(t.sampler.root == 60, "the target track's root is %d", int(t.sampler.root));
    if (c.target == twill::App::TapeDrop::Slicer)
      CHECK_MSG(t.sampler.slices == 8, "the Slicer has %d slices", t.sampler.slices);

    // A Solo Track take has one source, and a Drop must stop it doubling the new track.
    if (c.source == twill::TapeDeck::Source::SoloTrack && c.target != twill::App::TapeDrop::Clip) {
      CHECK_MSG(app.project().tracks[size_t(app.track())].mute,
                "the Solo Track source was not muted after the Drop");
      CHECK_MSG(landed != app.track(), "the Drop landed on its own source track");
    }

    if (c.target == twill::App::TapeDrop::Clip) {
      // A Session slot holds notes, so the sound goes on the track and the slot plays it.
      CHECK_MSG(landed == app.track(), "the Clip landed on track %d, not the current track %d", landed,
                app.track());
      const twill::Clip* made = nullptr;
      for (const auto& clip : app.project().clips)
        if (std::find(ids.begin(), ids.end(), clip.id) == ids.end()) made = &clip;
      CHECK_MSG(made != nullptr, "no Session clip was created");
      if (!made) continue;
      CHECK_MSG(made->track == app.track(), "the new clip is on track %d", made->track);
      CHECK_MSG(made->notes.size() == 1, "the new clip has %zu notes", made->notes.size());
      if (made->notes.size() == 1) {
        CHECK_MSG(made->notes[0].start == 0, "the note starts at %lld", (long long)made->notes[0].start);
        CHECK_MSG(made->notes[0].pitch == 60, "the note is pitch %d", int(made->notes[0].pitch));
        CHECK_MSG(made->notes[0].length == made->length, "the note is %lld ticks, the clip is %lld",
                  (long long)made->notes[0].length, (long long)made->length);
      }
      CHECK_MSG(made->length % rig.bar == 0 && made->length >= rig.bar, "the clip is %lld ticks, not whole bars",
                (long long)made->length);
      const double seconds = double(frames) / 48000.0;
      const double span = double(made->length) / double(twill::kTicksPerQuarter) * 60.0 / app.project().tempo;
      CHECK_MSG(span + 1e-9 >= seconds, "the clip spans %.3f s, the tape pass is %.3f s", span, seconds);
      const twill::ClipId id = made->id;
      CHECK(app.history().undo());
      CHECK(!app.project().find_clip(id));
      CHECK(app.project().tracks[size_t(landed)] == before[size_t(landed)]);
      CHECK(app.history().redo());
      CHECK(app.project().find_clip(id));
      CHECK(app.project().tracks[size_t(landed)].instrument == twill::InstrumentType::Sampler);
    }
  }
}

void test_tape_drop_follows_reordered_target() {
  TapeRig rig(true);
  auto& app = rig.app;
  const int target = int(app.project().tracks.size()) - 1;
  constexpr int moved = 1;
  const auto target_id = app.project().tracks[size_t(target)].mix_track_id;
  const auto neighbor_id = app.project().tracks[moved].mix_track_id;
  const auto neighbor_clip = app.project().tracks[moved].arrangement.front().clip_id;
  const auto track_before = app.project().tracks[size_t(target)];
  const auto clip_count = app.project().clips.size();

  CHECK(rig.record_take(1));
  app.engine().stop();
  CHECK(rig.run_until([&] { return !app.engine().playing(); }, 100));
  app.set_track(target);
  CHECK(app.tape_drop(twill::App::TapeDrop::Clip));
  CHECK(app.tape_drop_pending());
  // No callback has granted the read lease yet. Move the selected empty track
  // into the index previously occupied by a track with authored material.
  app.history().move_track(target, moved);
  CHECK(app.project().tracks[moved].mix_track_id == target_id);
  CHECK(app.project().find_clip(neighbor_clip)->track == moved + 1);
  CHECK(rig.run_until([&] { return !app.tape_drop_pending(); }, 32));
  CHECK_MSG(app.project().clips.size() == clip_count + 1, "Drop failed: %s", app.message_text().c_str());
  if (app.project().clips.size() != clip_count + 1) return;
  const auto created = app.project().clips.back().id;
  CHECK(app.project().clips.back().track == moved);
  CHECK(app.project().tracks[moved].instrument == twill::InstrumentType::Sampler);
  CHECK(app.project().tracks[moved + 1].mix_track_id == neighbor_id);
  CHECK(!app.project().tracks[moved + 1].mute);
  CHECK(!app.tape_uncommitted());

  CHECK(app.history().undo());
  CHECK(!app.project().find_clip(created) && app.project().tracks[moved] == track_before);
  CHECK(app.history().undo());
  CHECK(app.project().tracks[size_t(target)].mix_track_id == target_id);
  CHECK(app.project().find_clip(neighbor_clip)->track == moved);
  CHECK(app.history().redo());
  CHECK(app.history().redo());
  CHECK(app.project().find_clip(created) && app.project().find_clip(created)->track == moved);
}

void test_tape_late_arm_and_input_lifetime() {
  using Deck = twill::TapeDeck;
  using Drop = twill::App::TapeDrop;
  TapeRig rig(true);
  auto& app = rig.app;
  auto& engine = app.engine();
  app.history().set_tempo(125);
  rig.step();
  rig.platform.default_input = true;  // synthetic NullPlatform input, no audio device
  app.set_tape_bars(1);
  app.set_tape_source(Deck::Source::MixExtIn);
  CHECK(app.tape_open());
  // The UI may run before the first callback adopts the tape.
  rig.platform.capture_feed = {.31f, .62f};
  app.pump_tape_input();
  CHECK(app.tape_owns_input());
  rig.step();
  const auto origin = engine.frames();
  const int bar = app.tape_frames_for(1);
  CHECK(bar == 92160);
  std::vector<float> stereo(2 * bar);
  engine.play();
  engine.render(stereo.data(), bar - 1);  // Arm arrives inside a split scheduler grid.
  CHECK(app.tape_arm());
  engine.render(stereo.data(), 2);
  CHECK(rig.deck().first_frame() == origin + bar);
  CHECK(rig.deck().state() == Deck::State::Recording);
  engine.render(stereo.data(), bar);
  CHECK(rig.deck().state() == Deck::State::Playing);
  // A later input loss must not strand an already completed take.
  rig.platform.capture_feed.resize(Deck::kExtFrames + 1);
  app.pump_tape_input();
  CHECK(!app.tape_owns_input() && !app.tape_overdub());
  CHECK(rig.drop(Drop::Sampler));
  CHECK(!app.tape_uncommitted());
  CHECK(app.tape_set_reverse(true) && app.tape_uncommitted() && app.save_exit_blocker());
  CHECK(app.tape_set_reverse(false) && !app.tape_uncommitted());
  CHECK(app.tape_set_speed(Deck::Speed::Double) && app.tape_uncommitted());
  CHECK(app.tape_set_speed(Deck::Speed::Normal) && !app.tape_uncommitted());
}

void test_tape_drop_refusals_preserve_take() {
  using Deck = twill::TapeDeck;
  using Drop = twill::App::TapeDrop;
  TapeRig rig(true);
  auto& app = rig.app;
  auto& edits = app.history();
  const int source = app.track();
  const int target = int(app.project().tracks.size()) - 1;
  CHECK(rig.record_take(1, Deck::Source::SoloTrack));
  auto unchanged = [&] {
    const auto revision = edits.revision();
    CHECK(!app.tape_drop(Drop::Sampler));
    CHECK(edits.revision() == revision && app.tape_uncommitted() && !app.tape_drop_pending());
    uint64_t n = 0;
    CHECK(!rig.published(n));
  };
  auto track = app.project().tracks[size_t(target)];
  track.level = 0;
  edits.change_track(target, track);
  unchanged();
  CHECK(edits.undo());
  edits.set_track_flags(source, false, true, app.project().tracks[size_t(source)].voices);
  unchanged();
  CHECK(edits.undo());
  CHECK(edits.set_track_mix_group(target, 1));
  auto group = app.project().mix_groups.front();
  group.mute = true;
  CHECK(edits.set_mix_group(1, group));
  unchanged();
  CHECK(edits.undo());
  CHECK(app.tape_drop(Drop::Sampler));
  edits.clear_track(source);  // the request is queued, the read lease has not been granted
  const auto before = twill::save_project(app.project());
  rig.step();
  CHECK(!app.tape_drop_pending() && app.tape_uncommitted());
  CHECK(twill::save_project(app.project()) == before);
  unchanged();  // the same replacement must also be caught at request time
}

void test_tape_panel_and_screen() {
  TapeRig rig(true);
  auto& app = rig.app;
  rig.free_track();
  // Session closes a stopped-only panel as soon as playback starts, and the deck records and plays
  // while the song runs: its panel has to survive that in every view. (A view switch closes any
  // panel, so the view is chosen before the panel opens.)
  app.show(twill::App::View::Session);
  app.open_tape();
  CHECK_MSG(app.tape_panel(), "the tape panel did not open: %s", app.message_text().c_str());
  rig.step(0);
  CHECK_MSG(app.tape_panel(), "the panel closed itself on the first frame");

  // Amber: red-dominant, a mid green and very little blue. Red message text antialiases towards the
  // paper and keeps far more blue than this, and no track colour is this saturated.
  auto warm = [&] {
    int n = 0;
    for (int y = 0; y < rig.canvas.height(); ++y)
      for (int x = 0; x < rig.canvas.width(); ++x) {
        const twill::Color c{rig.canvas.pixels()[size_t(y) * size_t(rig.canvas.width()) + size_t(x)]};
        if (c.r() > 180 && c.g() >= 115 && c.g() <= 190 && c.b() < 70) ++n;
      }
    return n;
  };

  CHECK_MSG(rig.record_take(2), "the take never closed: %s", app.message_text().c_str());
  rig.step(0);
  CHECK_MSG(app.tape_panel(), "the Session view closed the tape panel during playback");
  const int before = warm();

  // An overdub puts the live layer on screen, over the recorded tape.
  CHECK_MSG(app.tape_overdub(), "overdub refused: %s", app.message_text().c_str());
  CHECK(rig.run_until([&] { return rig.deck().live_active(); }, 400));
  rig.step(0);
  const int during = warm();
  CHECK_MSG(during > before, "the live overdub layer was not drawn: %d warm pixels, %d before", during, before);
  // ...and Undo takes it off again.
  CHECK_MSG(app.tape_undo(), "undo refused: %s", app.message_text().c_str());
  CHECK(rig.run_until([&] { return !rig.deck().live_active(); }, 400));
  rig.step(0);
  CHECK_MSG(warm() < during, "the live layer is still drawn after Undo: %d warm pixels, %d during",
            warm(), during);

  app.engine().stop();
  CHECK(rig.run_until([&] { return !app.engine().playing(); }, 100));

  // The composite row is the panel's last, so Up wraps to it from the top. Five switches from the
  // default Slicer must land on Sampler, and A must drop.
  rig.step(twill::kUp); rig.step(0);
  rig.step(twill::kRight); rig.step(0);  // Slicer -> Sampler
  rig.step(twill::kRight); rig.step(0);  // Sampler -> Clip
  rig.step(twill::kLeft); rig.step(0);   // Clip -> Sampler
  rig.step(twill::kLeft); rig.step(0);   // Sampler -> Slicer
  rig.step(twill::kRight); rig.step(0);  // Slicer -> Sampler
  const std::vector<twill::Track> tracks = app.project().tracks;
  rig.step(twill::kA); rig.step(0);
  int landed = -1;
  for (size_t i = 0; i < app.project().tracks.size(); ++i)
    if (app.project().tracks[i].sampler.sample != tracks[i].sampler.sample) landed = int(i);
  CHECK_MSG(landed >= 0, "A on the composite row did not drop: %s", app.message_text().c_str());
  if (landed >= 0)
    CHECK_MSG(app.project().tracks[size_t(landed)].sampler.mode == twill::SamplerMode::Single,
              "five switches from the default left the row on mode %d, expected Sampler",
              int(app.project().tracks[size_t(landed)].sampler.mode));
  CHECK_MSG(!app.tape_panel(), "the panel stayed open after a Drop");
}

void test_ui_quick_drum_steps() {
  using namespace twill;
  UiDriver ui;
  auto& app = ui.app;
  Track kit = app.project().tracks[0];
  kit.instrument = InstrumentType::Sampler;
  load_factory_kit(kit.sampler);
  app.history().change_track(0, kit);
  app.show(App::View::PianoRoll);
  ui.step(0);
  auto& roll = app.roll();
  const ClipId cid = ui.clip().id;
  const uint32_t first = ui.clip().notes.front().id;
  Note flam = ui.clip().notes.front();
  flam.start += 23;
  flam.length = 93;
  flam.velocity = 64;
  flam.probability = 73;
  flam.enabled = false;
  flam.set_lock(kParamCutoff, 0.45f);
  const uint32_t second = app.history().add_note(cid, flam);
  CHECK(second != 0);
  app.history().set_time_signature(7, 8);
  const Tick bar = app.project().bar_ticks();
  CHECK(app.history().set_clip_loop_length(cid, bar * 2 + 67));
  CHECK(roll.grid_ticks() == Q / 4 && roll.cursor_pitch() == 36);
  const Clip unchanged = ui.clip();
  const auto revision = app.history().revision();
  const auto pin = [&] { ui.tap(kY, kR); ui.step(0); };
  pin(); CHECK(roll.cursor_pitch() == 38);
  // Modifier order reversed. R1 released before Y must not also advance the flam.
  ui.step(kY); ui.step(kY | kR); ui.step(kY); ui.step(0);
  CHECK(roll.cursor_pitch() == 42);
  pin(); CHECK(roll.cursor_pitch() == 36);
  ui.tap(kRight);  // within-bar location survives a page
  const Tick s = roll.grid_ticks();
  ui.tap(kRight, kY); ui.step(0);
  CHECK(roll.cursor() == bar + s);
  ui.tap(kRight, kY); ui.step(0);
  CHECK(roll.cursor() == 2 * bar);  // the last, partial bar contains only one legal step
  ui.tap(kRight, kY); ui.step(0); CHECK(roll.cursor() == 2 * bar);
  ui.tap(kUp, kY); ui.step(0);  // empty pad: no insertion, toggling or transposition
  CHECK(roll.cursor_pitch() == 36 && ui.clip() == unchanged);
  ui.tap(kLeft, kY); ui.step(0); ui.tap(kLeft, kY); ui.step(0);
  CHECK(roll.cursor() == 0 && app.history().revision() == revision);
  ui.tap(kY);  // select the quiet disabled flam, not the louder hit on the beat
  ui.step(kY); ui.step(kY | kUp);
  for (int i = 0; i < 23; ++i) ui.step(kY | kUp);  // key repeat
  CHECK(app.history().revision() == revision && ui.clip() == unchanged);
  ui.step(kUp);  // Y released first: commit once and drain the still-held arrow
  for (int i = 0; i < 22; ++i) ui.step(kUp);
  ui.step(0);
  CHECK(roll.cursor_pitch() == 36 && app.history().revision() == revision + 1);
  CHECK(ui.clip().find(first) && ui.clip().find(second));
  if (!ui.clip().find(first) || !ui.clip().find(second)) return;
  CHECK(ui.clip().find(first)->velocity == unchanged.find(first)->velocity);
  Note expected = *unchanged.find(second);
  expected.velocity = ui.clip().find(second)->velocity;
  CHECK(expected.velocity > 72 && expected == *ui.clip().find(second));
  ui.tap(kB, kSelect); ui.step(0);
  CHECK(ui.clip() == unchanged);  // exactly one undo for repeated changes
  // Arrow-first starts from the row already selected by the arrow, not the row just left.
  ui.step(kUp); ui.step(kUp | kY); ui.step(kY); ui.step(0);
  CHECK(roll.cursor_pitch() == 37 && ui.clip() == unchanged);  // empty pad; no stray flam or toggle
  ui.tap(kDown); CHECK(roll.cursor_pitch() == 36);
  // A queued gesture interrupted by another face button cannot toggle or delete a drum hit.
  ui.step(kY); ui.step(kY | kUp); ui.step(kY | kB); ui.step(0); CHECK(ui.clip() == unchanged);
  // Leaving a gesture via tab, Select shortcut or disconnect must not leak its pending edit.
  ui.step(kY); ui.step(kY | kUp); ui.step(kY | kR2); ui.step(0);
  app.show(App::View::PianoRoll); ui.step(0); CHECK(ui.clip() == unchanged);
  ui.step(kY); ui.step(kY | kUp); ui.step(kSelect); ui.step(0); CHECK(ui.clip() == unchanged);
  ui.step(kY); ui.step(kY | kUp);
  InputState lost; lost.input_discontinuity = true;
  CHECK(app.frame(lost, ui.canvas)); ui.step(0); CHECK(ui.clip() == unchanged);
  // Bare directions still reach every pad (including unpinned); both shoulders still set grid.
  for (int i = 0; i < 15; ++i) ui.tap(kUp);
  CHECK(roll.cursor_pitch() == kKitFirstNote + kKitSlots - 1);
  for (int i = 0; i < 13; ++i) ui.tap(kDown);
  CHECK(roll.cursor_pitch() == 38);
  const auto initial_grid = roll.grid_ticks();
  ui.tap(kLeft, kR); ui.step(0); CHECK(roll.grid_ticks() != initial_grid);
  ui.tap(kRight, kL); ui.step(0); CHECK(roll.grid_ticks() == initial_grid);
  auto toggle_pin = [&] {
    ui.tap(kX);
    CHECK(app.inspector_open() && app.inspector_title() == "Step details");
    CHECK(ui.go_to_row("Pin this pad"));
    ui.tap(kA); ui.tap(kX); ui.step(0);
  };
  toggle_pin();  // drop 38
  ui.tap(kUp); CHECK(roll.cursor_pitch() == 39); toggle_pin();  // add custom slot 4
  pin(); CHECK(roll.cursor_pitch() == 42);
  pin(); CHECK(roll.cursor_pitch() == 36);
  pin(); CHECK(roll.cursor_pitch() == 39);
  CHECK(ui.clip() == unchanged);
  ui.tap(kX, kR); ui.step(0); CHECK(app.clip_clipboard_full());  // global R1+X still wins
  // Preference persists across restart without editing the user's project or leaking to another kit.
  std::vector<uint8_t> bytes;
  CHECK(ui.platform.read_file("settings.txt", bytes));
  std::string data(bytes.begin(), bytes.end());
  const auto begin = data.find("steps.pins."), end = data.find('=', begin);
  CHECK(begin != std::string::npos && end != std::string::npos);
  if (begin == std::string::npos || end == std::string::npos) return;
  const std::string key = data.substr(begin, end - begin);
  NullPlatform fresh; fresh.write_file("settings.txt", bytes);
  App reopened(fresh);
  CHECK(reopened.start() && reopened.setting(key) == "1001001000000000");
  reopened.stop();
  kit.sampler.kit[0].sample = kit.sampler.kit[1].sample;
  app.history().change_track(0, kit); ui.step(0);
  pin(); pin(); pin(); CHECK(roll.cursor_pitch() == 38);  // 39 -> 42 -> 36 -> default 38
}

void test_ui_note_panel_start_length_snap() {
  UiDriver ui;
  ui.tap(twill::kRight, twill::kSelect);  // to the piano roll
  ui.tap(twill::kRight);               // an empty 1/16 cell
  ui.tap(twill::kA);                   // a 1/16 note at Q/4
  const Tick fine = Q / 4 / 8;
  const auto& selected = ui.app.roll().selection();
  CHECK(selected.size() == 1);
  if (selected.size() != 1) return;
  const uint32_t id = selected.front();
  const uint8_t pitch = ui.app.roll().cursor_pitch();
  const auto* n = ui.clip().find(id);
  CHECK(n && n->start == Q / 4 && n->length == Q / 4 && n->pitch == pitch);
  if (!n) return;
  const twill::Note before = *n;
  twill::Note muted = before;
  muted.enabled = false;
  ui.tap(twill::kX, twill::kL);  // toggle the trigger directly on the time/pitch grid
  n = ui.clip().find(id);
  CHECK(n && *n == muted);
  ui.tap(twill::kA);  // re-enable the same note without leaving the grid
  n = ui.clip().find(id);
  CHECK(n && *n == before);
  ui.tap(twill::kX);
  CHECK(ui.app.inspector_open());
  CHECK(ui.go_to_row("Start"));
  ui.tap(twill::kRight);  // Start: an eighth of a step later
  CHECK(ui.go_to_row("Length"));
  ui.tap(twill::kLeft);   // Length: an eighth of a step shorter
  n = ui.clip().find(id);
  CHECK(n && n->start == Q / 4 + fine && n->length == Q / 4 - fine && n->pitch == pitch);
  CHECK(ui.go_to_row("Snap to grid"));
  ui.tap(twill::kA);
  n = ui.clip().find(id);
  CHECK(n && n->start == Q / 4 && n->length == Q / 4 && n->pitch == pitch);
}

// An undo after a paste takes back the paste and nothing more, however the edit before it ended:
// a held A let go while Select was down (copying, or going into the clip) is still its own step.
void test_ui_undo_paste_alone() {
  // In the roll: add a note, its A let go only after Select is down.
  for (int flow = 0; flow < 3; ++flow) {
    UiDriver ui;
    ui.tap(twill::kRight, twill::kSelect);  // the Kick clip
    ui.tap(twill::kUp);                     // an empty row
    if (flow == 0) {
      ui.tap(twill::kA);
    } else if (flow == 1) {  // A still held for Select + Y
      ui.step(twill::kA);
      ui.step(twill::kA | twill::kSelect);
      ui.step(twill::kA | twill::kSelect | twill::kY);
      ui.step(twill::kSelect);
      ui.step(0);
    } else {  // Select down before A comes up
      ui.step(twill::kA);
      ui.step(twill::kA | twill::kSelect);
      ui.step(twill::kSelect);
      ui.step(0);
    }
    const size_t added = ui.clip().notes.size();
    ui.tap(twill::kA);                  // select it
    ui.tap(twill::kY, twill::kSelect);  // copy
    for (int i = 0; i < 6; ++i) ui.tap(twill::kRight);
    ui.tap(twill::kR, twill::kSelect);  // paste
    CHECK(ui.clip().notes.size() == added + 1);
    ui.tap(twill::kB, twill::kSelect);  // undo: the paste only
    CHECK_MSG(ui.clip().notes.size() == added, "flow %d: %zu notes after undo, %zu before the paste", flow,
              ui.clip().notes.size(), added);
  }
  // The arrangement: lengthen a clip (A held + Right), go into it, paste notes, undo.
  for (int flow = 0; flow < 2; ++flow) {
    UiDriver ui;
    const twill::Tick was = ui.app.project().tracks[0].arrangement.front().length;
    ui.step(twill::kA);
    ui.step(twill::kA | twill::kRight);
    ui.step(twill::kA);
    if (flow == 0) {  // A let go, then into the clip
      ui.step(0);
      ui.tap(twill::kRight, twill::kSelect);
    } else {  // into the clip with A still held
      ui.step(twill::kA | twill::kSelect);
      ui.step(twill::kA | twill::kSelect | twill::kRight);
      ui.step(twill::kSelect);
      ui.step(0);
    }
    const twill::Tick longer = ui.app.project().tracks[0].arrangement.front().length;
    CHECK(longer > was);
    CHECK(ui.app.view() == twill::App::View::PianoRoll);
    ui.tap(twill::kA);                  // select the note under the cursor
    ui.tap(twill::kY, twill::kSelect);  // copy
    ui.tap(twill::kUp);
    ui.tap(twill::kR, twill::kSelect);  // paste
    ui.tap(twill::kB, twill::kSelect);  // undo: the paste only
    CHECK_MSG(ui.app.project().tracks[0].arrangement.front().length == longer, "flow %d: the clip went back to %d ticks",
              flow, int(ui.app.project().tracks[0].arrangement.front().length));
  }
}

void test_ui_copy_paste() {
  UiDriver ui;
  // Roll: select the kicks on beats 1 and 2 (an area from the first cell to the fifth), copy,
  // and paste them a sixteenth later.
  ui.tap(twill::kRight, twill::kSelect);  // the Kick clip, cursor on its first note
  ui.step(twill::kY);
  for (int i = 0; i < 4; ++i) {
    ui.step(twill::kY | twill::kRight);
    ui.step(twill::kY);
  }
  ui.step(0);
  for (int i = 0; i < 4; ++i) ui.tap(twill::kLeft);
  ui.tap(twill::kY, twill::kSelect);  // copy
  CHECK(ui.app.note_clipboard().size() == 2);
  ui.tap(twill::kRight);
  const size_t before = ui.clip().notes.size();
  ui.tap(twill::kR, twill::kSelect);  // paste at the second sixteenth
  CHECK(ui.clip().notes.size() == before + 2);
  CHECK(ui.notes_at(Q / 4) == 1 && ui.notes_at(Q + Q / 4) == 1);
  ui.tap(twill::kB, twill::kSelect);  // one undo takes the whole paste back
  CHECK(ui.clip().notes.size() == before);

  // Copy the Kick placement with its eight-bar playback range. Bar 1 on Snare is empty,
  // but pasting there would overlap the existing placement that starts at bar 3.
  ui.tap(twill::kLeft, twill::kSelect);
  ui.tap(twill::kY, twill::kSelect);
  ui.tap(twill::kDown);
  ui.tap(twill::kR, twill::kSelect);
  const twill::Project& p = ui.app.project();
  CHECK(p.tracks[1].arrangement.size() == 1 && ui.app.clip_clipboard_full());
  ui.tap(twill::kUp);
  ui.tap(twill::kRight);  // first bar after the Kick placement
  ui.tap(twill::kDown);
  ui.tap(twill::kR, twill::kSelect);
  CHECK(p.tracks[1].arrangement.size() == 2 && !ui.app.clip_clipboard_full());
  if (p.tracks[1].arrangement.size() == 2) {
    const auto& source = p.tracks[0].arrangement.front();
    const auto& destination = p.tracks[1].arrangement.back();
    const twill::Clip* pasted = p.find_clip(destination.clip_id);
    const twill::Clip* kick = p.find_clip(source.clip_id);
    CHECK(destination.start == 8 * p.bar_ticks() && destination.offset == source.offset && destination.length == source.length);
    CHECK(pasted && kick && pasted != kick && pasted->notes.size() == kick->notes.size());
    CHECK(pasted && pasted->track == 1);
  }
}

void test_ui_roll_fine_nudge() {
  UiDriver ui;
  ui.tap(twill::kRight, twill::kSelect);  // to the piano roll
  ui.tap(twill::kRight);               // an empty 1/16 cell
  ui.tap(twill::kA);                   // add a 1/16 note at Q/4
  CHECK(ui.notes_at(Q / 4) == 1);
  const Tick fine = Q / 4 / 8;
  auto note = [&]() -> const twill::Note* {
    const twill::Note* found = nullptr;
    for (const twill::Note& x : ui.clip().notes)
      if (x.start >= Q / 4 && x.start < Q / 2) found = &x;
    return found;
  };
  // A + L + Left: an eighth of a step shorter.
  ui.step(twill::kA);
  ui.step(twill::kA | twill::kL);
  ui.step(twill::kA | twill::kL | twill::kLeft);
  ui.step(twill::kA | twill::kL);
  ui.step(twill::kL);
  ui.step(0);
  CHECK(note() && note()->length == Q / 4 - fine);
  // B + L + Right twice: starts two eighths later; the cursor stays on the grid and still finds it.
  ui.step(twill::kB);
  ui.step(twill::kB | twill::kL);
  ui.step(twill::kB | twill::kL | twill::kRight);
  ui.step(twill::kB | twill::kL);
  ui.step(twill::kB | twill::kL | twill::kRight);
  ui.step(twill::kB | twill::kL);
  ui.step(twill::kL);
  ui.step(0);
  CHECK(note() && note()->start == Q / 4 + 2 * fine);
  CHECK(ui.app.track() == 0);  // releasing L after a nudge doesn't switch tracks
  ui.tap(twill::kB);              // deletes it: the cursor's cell still finds the nudged note
  CHECK(!note());
}

void test_ui_roll_add_move_resize_delete_undo() {
  UiDriver ui;
  ui.tap(twill::kRight, twill::kSelect);  // to the piano roll (Kick track, cursor on its first note)
  CHECK(ui.app.view() == twill::App::View::PianoRoll);
  const size_t before = ui.clip().notes.size();
  const twill::Project original = ui.app.project();

  ui.tap(twill::kRight);  // one 1/16 step to an empty cell
  ui.tap(twill::kA);      // add
  CHECK(ui.clip().notes.size() == before + 1);
  CHECK(ui.notes_at(Q / 4) == 1);

  // A held + right: one step longer (one undo step for the whole hold).
  ui.step(twill::kA);
  ui.step(twill::kA | twill::kRight);
  ui.step(twill::kA);
  ui.step(0);
  const twill::Note* n = nullptr;
  for (const twill::Note& x : ui.clip().notes)
    if (x.start == Q / 4) n = &x;
  CHECK(n && n->length == Q / 2);

  // B held + right twice: moves two steps; B released after moving doesn't delete.
  ui.step(twill::kB);
  ui.step(twill::kB | twill::kRight);
  ui.step(twill::kB);
  ui.step(twill::kB | twill::kRight);
  ui.step(twill::kB);
  ui.step(0);
  CHECK(ui.notes_at(Q / 4) == 0);
  CHECK(ui.notes_at(3 * Q / 4) == 1);
  CHECK(ui.clip().notes.size() == before + 1);

  // B tap deletes it.
  ui.tap(twill::kB);
  CHECK(ui.clip().notes.size() == before);

  // Undo: delete, move (one step), resize, add.
  for (int i = 0; i < 4; ++i) ui.tap(twill::kB, twill::kSelect);
  // Same notes and tracks as before (note ids are never reused, so the next id stays advanced).
  bool same = ui.app.project().tracks == original.tracks;
  for (size_t i = 0; i < original.clips.size(); ++i)
    same = same && ui.app.project().clips[i].notes == original.clips[i].notes;
  CHECK(same);
  CHECK(!ui.app.history().can_undo());
}

void test_ui_rectangle_select_and_delete() {
  UiDriver ui;
  ui.tap(twill::kRight, twill::kSelect);
  const size_t before = ui.clip().notes.size();  // the Kick clip: beats 1-4 and an extra
  // Y held from the first note, across a whole beat and a half: selects the first two beats' notes.
  ui.step(twill::kY);
  for (int i = 0; i < 5; ++i) {
    ui.step(twill::kY | twill::kRight);
    ui.step(twill::kY);
  }
  ui.step(0);
  // Back to the first note and delete: the whole selection goes.
  for (int i = 0; i < 5; ++i) ui.tap(twill::kLeft);
  ui.tap(twill::kB);
  CHECK(ui.clip().notes.size() == before - 2);
}

void test_ui_arrangement_new_clip_and_undo() {
  UiDriver ui;
  CHECK(ui.app.view() == twill::App::View::Arrangement);
  ui.tap(twill::kDown);  // Snare, whose clip starts at bar 3: bar 1 is empty
  const size_t clips = ui.app.project().clips.size();
  const size_t placed = ui.app.project().tracks[1].arrangement.size();
  ui.tap(twill::kA);
  CHECK(ui.app.project().clips.size() == clips + 1);
  CHECK(ui.app.project().tracks[1].arrangement.size() == placed + 1);
  ui.tap(twill::kB, twill::kSelect);  // undo: one step removes both the clip and its placement
  CHECK(ui.app.project().clips.size() == clips);
  CHECK(ui.app.project().tracks[1].arrangement.size() == placed);
}

// In 7/8, the arrangement's bars are the song's: a new clip is a bar of 7/8, the cursor steps by
// them, and the menu's Time signature sets it.
void test_ui_time_signature() {
  UiDriver ui;
  ui.tap(twill::kMenu);
  int row = -1;
  const auto& fields = ui.app.inspector_fields();
  for (size_t i = 0; i < fields.size(); ++i)
    if (fields[i].label == "Time signature") row = int(i);
  CHECK(row >= 0);
  if (row < 0) return;
  CHECK(fields[size_t(row)].value() == "4/4");
  // Left/Right: every time signature in order; R: a top number at a time.
  auto adjust = [&](int step, bool coarse) { fields[size_t(row)].adjust(step, coarse); return fields[size_t(row)].value(); };
  CHECK(adjust(1, false) == "4/8");
  CHECK(adjust(1, false) == "4/16");
  CHECK(adjust(1, false) == "5/1");
  CHECK(adjust(-1, false) == "4/16");
  CHECK(adjust(-1, false) == "4/8");
  CHECK(adjust(-1, false) == "4/4");
  CHECK(adjust(1, true) == "5/4");
  CHECK(adjust(-1, true) == "4/4");
  for (int i = 0; i < 20; ++i) adjust(1, true);
  CHECK(adjust(0, false) == "16/4");  // as far as it goes
  for (int i = 0; i < 20; ++i) adjust(-1, true);
  CHECK(adjust(0, false) == "1/4");
  for (int i = 0; i < 10; ++i) adjust(-1, false);
  CHECK(adjust(0, false) == "1/1");
  for (int i = 0; i < 6; ++i) adjust(1, true);
  CHECK(adjust(0, false) == "7/1");
  adjust(1, false), adjust(1, false), adjust(1, false);
  CHECK_MSG(fields[size_t(row)].value() == "7/8", "%s", fields[size_t(row)].value().c_str());
  ui.tap(twill::kMenu);  // closed
  const Tick bar = 7 * Q / 2;
  CHECK(ui.app.project().bar_ticks() == bar);
  ui.tap(twill::kDown);  // Snare: bar 1 is empty
  ui.tap(twill::kA);
  const auto& arr = ui.app.project().tracks[1].arrangement;
  bool found = false;
  for (const twill::Placement& pl : arr)
    if (pl.start == 0) {
      found = true;
      CHECK(pl.length == bar);
      const twill::Clip* c = ui.app.project().find_clip(pl.clip_id);
      CHECK(c && c->length == bar);
    }
  CHECK(found);
  ui.tap(twill::kRight);
  CHECK(ui.app.arrangement().cursor_song_position() % bar == 0 && ui.app.arrangement().cursor_song_position() > 0);
}

// Left and Right step a clip at a time: on a four-bar clip the cursor goes straight past it, never
// part way along it where nothing shows it moving.
void test_ui_arrangement_steps_over_clips() {
  UiDriver ui;
  const uint32_t id = ui.app.project().tracks[0].arrangement.at(0).clip_id;
  const Tick bar = 4 * twill::kTicksPerQuarter;
  ui.app.history().set_arrangement(0, {twill::Placement{0, id, 0, 4 * bar}, twill::Placement{5 * bar, id, 0, 2 * bar}});
  auto at = [&](int want) {
    const int got = int(ui.app.arrangement().cursor_song_position() / bar);
    CHECK_MSG(got == want, "cursor at bar %d, wanted %d", got + 1, want + 1);
  };
  at(0);
  ui.tap(twill::kRight); at(4);  // past the four-bar clip, to the empty bar after it
  ui.tap(twill::kRight); at(5);  // the next clip
  ui.tap(twill::kRight); at(7);  // past it
  ui.tap(twill::kLeft);  at(5);  // back onto its start
  ui.tap(twill::kLeft);  at(4);
  ui.tap(twill::kLeft);  at(0);  // the long clip, at its start
  ui.tap(twill::kLeft);          // the track's header
  CHECK(ui.app.arrangement().cursor_song_position() == 0);
}

// Undo after deleting a clip, letting go of Select before B: the clip comes back and stays. (B's
// release used to reach the arrangement as a plain B, which deletes on release.)
void test_ui_undo_delete_select_first() {
  UiDriver ui;
  const size_t placed = ui.app.project().tracks[0].arrangement.size();
  CHECK(placed > 0 && ui.app.project().tracks[0].arrangement[0].start == 0);  // the cursor's on it
  ui.tap(twill::kB);  // delete
  CHECK(ui.app.project().tracks[0].arrangement.size() == placed - 1);
  ui.step(twill::kSelect);
  ui.step(twill::kSelect | twill::kB);  // undo
  ui.step(twill::kB);                   // Select up first
  ui.step(0);
  CHECK_MSG(ui.app.project().tracks[0].arrangement.size() == placed, "%zu clips, wanted %zu",
            ui.app.project().tracks[0].arrangement.size(), placed);
  // And the other way round, B up first.
  ui.tap(twill::kB);
  ui.step(twill::kSelect);
  ui.step(twill::kSelect | twill::kB);
  ui.step(twill::kSelect);
  ui.step(0);
  CHECK(ui.app.project().tracks[0].arrangement.size() == placed);
}

// The app loads a preset with its samples in the background, keeps them while a track uses it, and
// refuses one that needs more memory than the platform allows.
void test_app_multisample() {
  UiDriver ui;
  ui.audio = true;
  const std::string xml = R"(<DecentSampler><groups release="0.5">
    <group><sample path="s/low.wav" rootNote="48" loNote="0" hiNote="59"/>
           <sample path="s/high.wav" rootNote="72" loNote="60" hiNote="127"/>
           <sample path="s/gone.wav" rootNote="100" loNote="100" hiNote="100"/></group>
  </groups></DecentSampler>)";
  ui.platform.write_file("lib/Test.dspreset", std::vector<uint8_t>(xml.begin(), xml.end()));
  ui.platform.write_file("lib/s/low.wav", sine_wav(48000, 1));
  ui.platform.write_file("lib/s/high.wav", sine_wav(48000, 2));
  std::string err;
  // Not there at once: it's on its way. (The web build has no threads: it loads at once.)
#ifndef __EMSCRIPTEN__
  CHECK(!ui.app.load_multisample("lib/Test.dspreset", &err) && err.empty());
  CHECK(ui.app.multisample_loading("lib/Test.dspreset"));
#else
  ui.app.load_multisample("lib/Test.dspreset", &err);
#endif
  ui.app.finish_loading();
  CHECK(!ui.app.multisample_loading("lib/Test.dspreset"));
  const twill::Multisample* m = ui.app.load_multisample("lib/Test.dspreset", &err);
  CHECK_MSG(m && m->zones.size() == 3 && m->name == "Test", "%s", err.c_str());
  CHECK(ui.app.multisample_missing("lib/Test.dspreset") == 1);
  CHECK(m && m->zones[0].sample == "lib/s/low.wav");
  CHECK(ui.app.multisample_bytes("lib/Test.dspreset") == 48000 * 2 + 48000 * 2 * 2);  // 16-bit: mono, then stereo
  // On a track, it plays; its samples stay loaded while it's used, though no track names them.
  twill::Track t = ui.app.project().tracks[0];
  t.instrument = twill::InstrumentType::Sampler;
  t.sampler.mode = twill::SamplerMode::Multi;
  t.sampler.preset = "lib/Test.dspreset";
  ui.app.history().change_track(0, t);
  ui.step(0);
  ui.app.engine().live_note(0, 50, 100);
  for (int i = 0; i < 5; ++i) ui.step(0);
  CHECK(ui.app.engine().active_voices() == 1);
  ui.app.engine().live_note(0, 50, 0);
  for (int i = 0; i < 120; ++i) ui.step(0);  // two seconds: the unused check runs
  CHECK(ui.app.loaded_samples() >= 2);
  CHECK(ui.app.load_multisample("lib/Test.dspreset") == m);
  // Past the budget: not loaded, and said.
  ui.platform.budget = 1000;
  std::string big = xml;  // samples of its own: shared ones cost nothing more
  for (size_t at; (at = big.find("\"s/")) != std::string::npos;) big.replace(at, 3, "\"s2/");
  ui.platform.write_file("lib/Big.dspreset", std::vector<uint8_t>(big.begin(), big.end()));
  ui.platform.write_file("lib/s2/low.wav", sine_wav(48000, 1));
  const size_t before = ui.app.loaded_samples();
  ui.app.load_multisample("lib/Big.dspreset", &err);
  ui.app.finish_loading();
  CHECK_MSG(!ui.app.load_multisample("lib/Big.dspreset", &err) && err.find("Too big") == 0, "%s", err.c_str());
  CHECK(ui.app.loaded_samples() == before);
  ui.app.load_multisample("lib/Nothing.dspreset", &err);
  ui.app.finish_loading();
  CHECK(!ui.app.load_multisample("lib/Nothing.dspreset", &err) && !err.empty());
  // A preset that loads while the song plays reaches the engine without an edit.
  ui.platform.budget = 0;
  t.sampler.preset = "lib/Other.dspreset";
  ui.platform.write_file("lib/Other.dspreset", std::vector<uint8_t>(xml.begin(), xml.end()));
  ui.app.history().change_track(0, t);
  CHECK(ui.wait_for_loads());
  ui.app.engine().live_note(0, 50, 100);
  for (int i = 0; i < 5; ++i) ui.step(0);
  CHECK_MSG(ui.app.engine().active_voices() == 1, "%d voices", ui.app.engine().active_voices());
  ui.app.engine().live_note(0, 50, 0);
  // The one no track uses any more is let go.
  for (int i = 0; i < 120; ++i) ui.step(0);
  CHECK(!ui.app.multisample_loading("lib/Test.dspreset"));
  ui.app.load_multisample("lib/Test.dspreset");
#ifndef __EMSCRIPTEN__
  CHECK(ui.app.multisample_loading("lib/Test.dspreset"));  // loading again
#endif
  ui.app.finish_loading();
}

// Picking a preset in the sound view: Multi mode, the browser showing presets, the preset loading,
// then its amp envelope becoming the track's.
void test_ui_pick_multisample() {
  UiDriver ui;
  const std::string xml = R"(<DecentSampler><groups attack="0.02" release="0.5">
    <group><sample path="s/c4.wav" rootNote="60"/></group></groups></DecentSampler>)";
  ui.platform.write_file("samples/Piano/Piano.dspreset", std::vector<uint8_t>(xml.begin(), xml.end()));
  ui.platform.write_file("samples/Piano/s/c4.wav", sine_wav(48000, 1));
  ui.tap(twill::kLeft, twill::kSelect);  // arrangement -> mixer
  ui.tap(twill::kLeft, twill::kSelect);  // -> sound view
  for (int i = 0; i < 6; ++i) ui.tap(twill::kRight);  // engine -> Sampler, Slicer, Drum kit, Multisampler
  CHECK(ui.app.project().tracks[0].sampler.mode == twill::SamplerMode::Multi);
  CHECK(std::string(twill::App::sound_name(ui.app.project().tracks[0])) == "Multisampler");
  ui.tap(twill::kDown, 0, 3);  // past Load and Save: Library preset
  ui.tap(twill::kA);     // the browser, in samples/: [Up a folder], Factory/ (selected), Piano/
  ui.tap(twill::kDown);
  ui.tap(twill::kA);     // into Piano/: [Up a folder], s/ (selected), Piano.dspreset; no WAVs listed
  ui.tap(twill::kDown);
  ui.tap(twill::kA);     // pick it
  CHECK(ui.wait_for_loads());
  const twill::Track& t = ui.app.project().tracks[0];
  CHECK_MSG(t.sampler.preset == "samples/Piano/Piano.dspreset", "preset \"%s\"", t.sampler.preset.c_str());
  CHECK_MSG(std::fabs(twill::env_seconds(t.tone.release) - 0.5f) < 0.01f, "release %.3f s", twill::env_seconds(t.tone.release));
  CHECK(std::fabs(twill::env_seconds(t.tone.attack) - 0.02f) < 0.001f);
  // Everything in it plays: no notice, unless the track plays one note at a time.
  CHECK(ui.app.notice_open() == (t.voices <= 1));
  ui.tap(twill::kA);
  ui.tap(twill::kB, twill::kSelect);  // one undo takes the preset and its envelope back
  CHECK(ui.app.project().tracks[0].sampler.preset.empty());
  {
    twill::Track one = ui.app.project().tracks[0];
    one.voices = 1;
    ui.app.history().change_track(0, one);
    ui.app.pick_multisample(0, "samples/Piano/Piano.dspreset");
    CHECK(ui.wait_for_loads());
    CHECK(ui.app.notice_open() && ui.app.notice_text().find("raise Voices") != std::string::npos);
    ui.tap(twill::kA);
    one = ui.app.project().tracks[0];
    one.voices = 8;
    ui.app.history().change_track(0, one);
    ui.app.pick_multisample(0, "samples/Piano/Piano.dspreset");
    CHECK(ui.wait_for_loads());
    CHECK(!ui.app.notice_open());
    CHECK(ui.app.project().tracks[0].voices == 8);  // the voices are the user's to set
  }

  // One with things the app doesn't play: a notice says what, until A.
  const std::string fx = R"(<DecentSampler><effects><effect type="reverb"/></effects>
    <groups><group><sample path="s/c4.wav" rootNote="60" trigger="release"/><sample path="s/c4.wav" rootNote="60"/></group></groups></DecentSampler>)";
  ui.platform.write_file("samples/Piano/Wet.dspreset", std::vector<uint8_t>(fx.begin(), fx.end()));
  ui.app.pick_multisample(0, "samples/Piano/Wet.dspreset");
  CHECK(ui.wait_for_loads());
  CHECK(ui.app.project().tracks[0].sampler.preset == "samples/Piano/Wet.dspreset");
  CHECK(ui.app.notice_open());
  const std::string text = ui.app.notice_text();
  CHECK(text.find("raise Voices") == std::string::npos);  // eight voices: no reminder
  CHECK_MSG(text.find("effects") != std::string::npos && text.find("release triggers") != std::string::npos, "%s", text.c_str());
  const uint64_t before = ui.app.history().revision();
  ui.tap(twill::kRight);  // the notice holds the buttons: nothing changes
  CHECK(ui.app.history().revision() == before);
  ui.tap(twill::kA);
  CHECK(!ui.app.notice_open());
  // A preset that can't load leaves the track as it was.
  ui.app.pick_multisample(0, "samples/Piano/None.dspreset");
  CHECK(ui.wait_for_loads());
  CHECK(ui.app.project().tracks[0].sampler.preset == "samples/Piano/Wet.dspreset");
}

// An SFZ file: headers and what they pass down, defines and includes, note names, and the opcodes
// as the format's documentation describes them.
void test_sfz_reader() {
  const std::string sfz = R"(// a comment
<control> default_path=Samples\Piano/ note_offset=0
#define $LOUD 64
<global> volume=-6 ampeg_release=0.8 /* a block
comment */ fil_type=lpf_2p cutoff=2000
#include "env.sfzh"
<group> lovel=1 hivel=$LOUD amp_veltrack=50
<region> sample=Soft C4.wav lokey=c4 hikey=e4 pitch_keycenter=c4 tune=-25 pan=-50
<region> sample=Soft F#4.flac key=f#4 transpose=1 loop_mode=loop_continuous loop_start=10 loop_end=999 loop_crossfade=0.02
<group> lovel=65 seq_length=2
<region> sample=hit1.wav key=36 seq_position=1 loop_mode=one_shot pitch_keytrack=0
<region> sample=hit2.wav key=36 seq_position=2 trigger=release
<group> lorand=0 hirand=0.5
<region> sample=r1.wav key=48
<group> lorand=0.5 hirand=1
<region> sample=r2.wav key=48 locc64=64
<region> sample=r3.wav key=48 hicc64=63
<region> sample=*sine key=50
<curve> v000=0
)";
  const std::string env = "<master> ampeg_attack=0.005 ampeg_sustain=50\n";
  twill::Multisample m;
  std::string err;
  auto includes = [&](const std::string& path, std::string& text) {
    if (path != "lib/env.sfzh") return false;
    text = env;
    return true;
  };
  CHECK_MSG(twill::read_multisample("lib/Piano.sfz", sfz, m, err, includes), "%s", err.c_str());
  CHECK_MSG(m.zones.size() == 5, "%zu zones", m.zones.size());
  CHECK(m.name == "Piano");
  if (m.zones.size() == 5) {
    const twill::Zone& a = m.zones[0];
    CHECK_MSG(a.sample == "lib/Samples/Piano/Soft C4.wav", "%s", a.sample.c_str());  // spaces kept, backslash a folder
    CHECK(a.lo_key == 60 && a.hi_key == 64 && a.root == 60 && a.lo_vel == 0 && a.hi_vel == 64);
    CHECK(std::fabs(a.tune - -0.25f) < 1e-5f && a.tune_after_keytrack);
    CHECK(std::fabs(a.gain - std::pow(10.0f, -6 / 20.0f)) < 1e-4f && std::fabs(a.pan - -0.5f) < 1e-5f);
    CHECK(std::fabs(a.veltrack - 0.5f) < 1e-5f && a.loop_if_marked && !a.loop);
    const twill::Zone& b = m.zones[1];
    CHECK(b.lo_key == 66 && b.hi_key == 66 && b.root == 66 && std::fabs(b.tune - 1) < 1e-5f);  // transpose: pitch only
    CHECK(b.loop && !b.loop_if_marked && b.loop_start == 10 && b.loop_end == 999 && b.loop_crossfade_s == 0.02f);
    const twill::Zone& h = m.zones[2];
    CHECK(h.one_shot && h.keytrack == 0 && h.seq == twill::SeqMode::RoundRobin && h.seq_length == 2 && h.lo_vel == 65);
    CHECK(h.veltrack == 1);  // the earlier group's veltrack ended with it
    // Random ranges, and the controller range played as if the pedal were up.
    CHECK(m.zones[3].sample == "lib/Samples/Piano/r1.wav" && m.zones[3].hi_rand == 0.5f);
    CHECK(m.zones[4].sample == "lib/Samples/Piano/r3.wav" && m.zones[4].lo_rand == 0.5f);
  }
  CHECK(m.has_envelope && std::fabs(m.envelope.attack - 0.005f) < 1e-6f && std::fabs(m.envelope.sustain - 0.5f) < 1e-6f &&
        std::fabs(m.envelope.release - 0.8f) < 1e-6f);
  std::string unused;
  for (const std::string& u : m.unused) unused += u + ", ";
  for (const char* want : {"filters", "release triggers", "built-in waveforms", "velocity curves", "controller ranges"})
    CHECK_MSG(unused.find(want) != std::string::npos, "unused: %s (no %s)", unused.c_str(), want);
  // Key switches: only the default articulation plays.
  const std::string ks = "<control> sw_default=c1\n<group> sw_last=c1\n<region> sample=a.wav\n<group> sw_last=d1\n<region> sample=b.wav\n";
  CHECK(twill::read_multisample("k.sfz", ks, m, err) && m.zones.size() == 1 && m.zones[0].sample == "a.wav");
  CHECK(!twill::read_multisample("e.sfz", "<control> default_path=x/\n", m, err) && !err.empty());
  CHECK(twill::is_multisample_file("A.SFZ") && twill::is_multisample_file("b.dspreset") && !twill::is_multisample_file("c.wav"));
}

// SFZ playing: a one-shot plays past its note's end, key tracking off keeps the pitch, velocity
// tracking off keeps the level, and random ranges pick one zone a note.
void test_sfz_playing() {
  std::map<std::string, std::shared_ptr<twill::SampleData>> samples;
  auto level_sample = [&](const std::string& name, float level, int frames) {
    auto d = std::make_shared<twill::SampleData>();
    d->source_rate = 48000;
    d->set_from_float(std::vector<float>(size_t(frames), level), 1);
    samples[name] = d;
  };
  level_sample("long.wav", 0.2f, 48000);
  level_sample("lo.wav", 0.1f, 48000);
  level_sample("hi.wav", 0.3f, 48000);
  std::string err;
  twill::Multisample m;
  CHECK(twill::read_sfz("<region> sample=long.wav key=36 loop_mode=one_shot pitch_keytrack=0 amp_veltrack=0\n"
                        "<region> sample=lo.wav key=48 lorand=0 hirand=0.5\n<region> sample=hi.wav key=48 lorand=0.5\n",
                        "", m, err));
  twill::Project p = make_project();
  p.tracks[0].instrument = twill::InstrumentType::Sampler;
  p.tracks[0].sampler.mode = twill::SamplerMode::Multi;
  p.tracks[0].sampler.preset = "x.sfz";
  p.tracks[0].voices = 8;
  p.tracks[0].tone.attack = 0;
  p.tracks[0].tone.sustain = 1;
  p.tracks[0].tone.release = 0;
  p.tracks[0].level = 0.5f;
  twill::Engine e(16);
  e.submit(twill::build_snapshot(p, 16, 1, [&](const std::string& path) { return samples.count(path) ? samples[path].get() : nullptr; },
                                 [&](const std::string&) { return &m; }));
  std::vector<float> buf(2 * 4800);
  e.live_note(0, 36, 30);  // soft, but velocity doesn't matter here
  e.render(buf.data(), 4800);
  const float held = std::fabs(buf[2 * 4000]);
  e.live_note(0, 36, 0);
  e.render(buf.data(), 4800);
  CHECK_MSG(held > 0 && std::fabs(std::fabs(buf[2 * 4000]) - held) < 1e-4f, "one-shot %.3f then %.3f", held, std::fabs(buf[2 * 4000]));
  for (int i = 0; i < 12; ++i) e.render(buf.data(), 4800);
  std::set<int> heard;
  for (int i = 0; i < 40; ++i) {
    e.live_note(0, 48, 127);
    e.render(buf.data(), 4800);
    CHECK(e.active_voices() == 1);
    heard.insert(int(std::lround(std::fabs(buf[2 * 4000]) * 1000)));
    e.live_note(0, 48, 0);
    e.render(buf.data(), 4800);
  }
  CHECK_MSG(heard.size() == 2, "%zu levels", heard.size());
}

void test_ui_track_settings_engine_to_sampler() {
  UiDriver ui;
  ui.tap(twill::kLeft);  // Kick's header
  ui.tap(twill::kX);     // its settings, on Engine
  for (int i = 0; i < 3; ++i) ui.tap(twill::kRight);  // bass drum -> snare -> hi-hat -> sampler
  CHECK(ui.app.project().tracks[0].instrument == twill::InstrumentType::Sampler);
  CHECK(std::string(twill::App::sound_name(ui.app.project().tracks[0])) == "Sampler");
  CHECK(ui.app.inspector_open());
  ui.tap(twill::kDown);  // "Sound settings"
  ui.tap(twill::kA);     // goes to the Sound view, where the sample is chosen
  CHECK(!ui.app.inspector_open());
  CHECK(ui.app.view() == twill::App::View::Instrument);
  ui.tap(twill::kB, twill::kSelect);  // undo: a synth again
  CHECK(ui.app.project().tracks[0].instrument == twill::InstrumentType::Macro);
}

void test_ui_browser_up_a_folder() {
  UiDriver ui;
  ui.tap(twill::kLeft, twill::kSelect);  // arrangement -> mixer
  ui.tap(twill::kLeft, twill::kSelect);  // -> sound view
  for (int i = 0; i < 3; ++i) ui.tap(twill::kRight);  // engine -> sampler
  auto& inst = ui.app.instrument();
  const int sample = inst.find_row("Sample");
  CHECK(sample >= 0);
  if (sample < 0) return;
  for (int i = 0; i < 32 && inst.selection() != sample; ++i) ui.tap(twill::kDown);
  CHECK(inst.selection() == sample);
  ui.tap(twill::kA);     // samples/: [Up a folder], Factory/ (selected)
  CHECK(inst.browsing() && inst.browser_selection() == 1);
  ui.tap(twill::kA);     // Factory/: [Up a folder], 36 Kick.wav (selected)
  CHECK(inst.browsing() && inst.browser_selection() == 1);
  ui.tap(twill::kUp);    // select ".." inside Factory/
  CHECK(inst.browsing() && inst.browser_selection() == 0);
  ui.tap(twill::kA);     // back in samples/, Factory/ selected again
  CHECK(inst.browsing() && inst.browser_selection() == 1);
  ui.tap(twill::kA);     // into Factory/ again
  CHECK(inst.browsing() && inst.browser_selection() == 1);
  ui.tap(twill::kA);     // pick 36 Kick
  CHECK(!inst.browsing());
  CHECK(ui.app.project().tracks[0].sampler.sample == "samples/Factory/36 Kick.wav");
}

// A loop crossfade: a sample that rises steadily, looped from a tenth of the way to the end, jumps
// at each turn of a plain loop; crossfaded (either curve), its steps stay small.
void test_multisample_loop_crossfade() {
  auto d = std::make_shared<twill::SampleData>();
  d->source_rate = 48000;
  std::vector<float> ramp(4800);
  for (size_t i = 0; i < ramp.size(); ++i) ramp[i] = 0.8f * float(i) / float(ramp.size());
  d->set_from_float(ramp, 1);
  auto biggest_step = [&](int xfade, bool linear) {
    twill::Multisample m;
    twill::Zone z;
    z.sample = "ramp.wav";
    z.root = 60;
    z.loop = true;
    z.loop_start = 1000;
    z.loop_end = 4499;
    z.loop_crossfade = xfade;
    z.crossfade_linear = linear;
    m.zones.push_back(z);
    twill::Project p = make_project();
    p.tracks[0].instrument = twill::InstrumentType::Sampler;
    p.tracks[0].sampler.mode = twill::SamplerMode::Multi;
    p.tracks[0].sampler.preset = "x.dspreset";
    p.tracks[0].tone.attack = 0;
    p.tracks[0].tone.sustain = 1;
    p.tracks[0].send_reverb = p.tracks[0].send_delay = p.tracks[0].send_chorus = 0;
    twill::Engine e(8);
    e.submit(twill::build_snapshot(p, 16, 1, [&](const std::string&) { return d.get(); },
                                   [&](const std::string&) { return &m; }));
    std::vector<float> buf(2 * 24000);
    e.live_note(0, 60, 127);
    e.render(buf.data(), 24000);
    float most = 0;
    for (int i = 6000; i < 24000; ++i) most = std::max(most, std::fabs(buf[size_t(2 * i)] - buf[size_t(2 * i - 2)]));
    return most;
  };
  const float plain = biggest_step(0, false), equal = biggest_step(800, false), linear = biggest_step(800, true);
  CHECK_MSG(plain > 0.1f, "plain loop's jump %.4f", plain);
  CHECK_MSG(equal < plain / 10 && linear < plain / 10, "steps: plain %.4f, equal power %.4f, linear %.4f", plain, equal, linear);
}

// The preset browser and DecentSampler library bundles: one with a single preset is listed as that
// preset, by the bundle's name; one with several opens to just its presets.
void test_ui_browser_bundles() {
  UiDriver ui;
  const std::string xml = R"(<DecentSampler><groups><group><sample path="Samples/c4.wav" rootNote="60"/></group></groups></DecentSampler>)";
  for (const char* f : {"samples/Libs/Piano.dsbundle/Piano.dspreset", "samples/Libs/Museum.dsbundle/A Lead.dspreset",
                        "samples/Libs/Museum.dsbundle/B Bass.dspreset"})
    ui.platform.write_file(f, std::vector<uint8_t>(xml.begin(), xml.end()));
  for (const char* f : {"samples/Libs/Piano.dsbundle/Samples/c4.wav", "samples/Libs/Museum.dsbundle/Samples/c4.wav"})
    ui.platform.write_file(f, sine_wav(48000, 1, 0.1f));
  ui.platform.write_file("samples/Libs/Museum.dsbundle/Images/bg.png", {1, 2, 3});
  ui.tap(twill::kLeft, twill::kSelect);
  ui.tap(twill::kLeft, twill::kSelect);  // sound view
  for (int i = 0; i < 6; ++i) ui.tap(twill::kRight);  // Multisampler
  ui.tap(twill::kDown, 0, 3);  // past Load and Save: Library preset
  ui.tap(twill::kA);     // samples/: [Up a folder], Factory/ (selected), Libs/
  ui.tap(twill::kDown);
  ui.tap(twill::kA);     // Libs/: [Up a folder], Museum (selected; a folder of presets), Piano (its preset)
  ui.tap(twill::kDown);
  ui.tap(twill::kA);     // Piano: picked, no folder to go into
  CHECK(ui.wait_for_loads());
  CHECK_MSG(ui.app.project().tracks[0].sampler.preset == "samples/Libs/Piano.dsbundle/Piano.dspreset", "%s",
            ui.app.project().tracks[0].sampler.preset.c_str());
  if (ui.app.notice_open()) ui.tap(twill::kA);
  ui.tap(twill::kA);     // the browser again: in Libs/, on Piano
  ui.tap(twill::kUp);    // Museum
  ui.tap(twill::kA);     // inside: [Up a folder], A Lead (selected), B Bass; no Samples/ or Images/
  ui.tap(twill::kLeft);  // the top, [Up a folder]
  ui.tap(twill::kDown);  // the first entry: A Lead (were the folders listed, Images/ would come first)
  ui.tap(twill::kA);
  CHECK(ui.wait_for_loads());
  CHECK_MSG(ui.app.project().tracks[0].sampler.preset == "samples/Libs/Museum.dsbundle/A Lead.dspreset", "%s",
            ui.app.project().tracks[0].sampler.preset.c_str());
}

// The browser: Left to the top of the list, Right to the end, R + Up/Down ten at a time.
void test_ui_browser_jumps() {
  UiDriver ui;
  for (int i = 0; i < 25; ++i) {
    char name[64];
    std::snprintf(name, sizeof name, "samples/Many/f%02d.wav", i);
    ui.platform.write_file(name, sine_wav(48000, 1, 0.05f));
  }
  ui.tap(twill::kLeft, twill::kSelect);
  ui.tap(twill::kLeft, twill::kSelect);  // sound view
  for (int i = 0; i < 3; ++i) ui.tap(twill::kRight);  // Sampler
  ui.tap(twill::kDown, 0, 3);  // past Load and Save: Sample
  ui.tap(twill::kA);     // samples/: [Up a folder], Factory/ (selected), Many/
  ui.tap(twill::kDown);
  ui.tap(twill::kA);     // Many/: [Up a folder], f00 (selected) ... f24
  ui.tap(twill::kRight);  // the end
  ui.tap(twill::kA);
  CHECK(ui.app.project().tracks[0].sampler.sample == "samples/Many/f24.wav");
  ui.tap(twill::kA);      // the browser again, on f24
  ui.tap(twill::kLeft);   // the top: [Up a folder]
  ui.tap(twill::kDown, twill::kR);  // ten on: f09
  ui.tap(twill::kDown, twill::kR);  // f19
  ui.tap(twill::kDown, twill::kR);  // stops at the end: f24
  ui.tap(twill::kUp, twill::kR);    // f14
  ui.tap(twill::kA);
  CHECK_MSG(ui.app.project().tracks[0].sampler.sample == "samples/Many/f14.wav", "%s",
            ui.app.project().tracks[0].sampler.sample.c_str());
}

void test_ui_sound_view_kit() {
  UiDriver ui;
  CHECK(ui.platform.files.count("samples/Factory/36 Kick.wav") == 1);  // factory sounds were made
  {
    // An older version's file is replaced on the next start; an unchanged one is left alone.
    twill::NullPlatform pl;
    pl.write_file("samples/Factory/46 Open Hat.wav", std::vector<uint8_t>{1, 2, 3});
    CHECK(twill::make_factory_sounds(pl) > 1);
    CHECK(pl.files["samples/Factory/46 Open Hat.wav"].size() > 3);
    CHECK(twill::make_factory_sounds(pl) == 0);
  }
  ui.tap(twill::kLeft, twill::kSelect);  // arrangement -> mixer
  ui.tap(twill::kLeft, twill::kSelect);  // -> sound view
  CHECK(ui.app.view() == twill::App::View::Instrument);
  // Engine: bass drum -> snare -> hi-hat -> Sampler -> Slicer -> Drum kit, which, with no drums yet,
  // starts as the factory kit.
  for (int i = 0; i < 5; ++i) ui.tap(twill::kRight);
  CHECK(std::string(twill::App::sound_name(ui.app.project().tracks[0])) == "Drum kit");
  CHECK(ui.app.project().tracks[0].sampler.kit[0].sample == "samples/Factory/36 Kick.wav");
  ui.tap(twill::kDown);  // Load a kit
  ui.tap(twill::kA);      // the list: the factory kit first
  CHECK(ui.app.inspector_open() && ui.app.inspector_fields().size() == 1);
  ui.tap(twill::kA);      // load it
  const twill::Track& t = ui.app.project().tracks[0];
  CHECK(t.instrument == twill::InstrumentType::Sampler);
  CHECK(t.sampler.mode == twill::SamplerMode::Kit);
  CHECK(t.sampler.kit[0].sample == "samples/Factory/36 Kick.wav");
  CHECK(ui.app.load_sample(t.sampler.kit[0].sample) != nullptr);
  // With the kit's settings: General MIDI notes, hats in a choke group, the open hat decayed.
  CHECK(t.sampler.kit[38 - twill::kKitFirstNote].sample == "samples/Factory/38 Snare.wav");
  CHECK(t.sampler.kit[42 - twill::kKitFirstNote].choke == 1 && t.sampler.kit[46 - twill::kKitFirstNote].choke == 1);
  CHECK(t.sampler.kit[46 - twill::kKitFirstNote].decay < 1 && t.sampler.kit[51 - twill::kKitFirstNote].decay == 1);
  // Loading is one edit: undo brings back the kit before it (the factory kit Drum kit started with),
  // and once more the Slicer with no pads; the list stays open to try another.
  CHECK(ui.app.inspector_open());
  ui.tap(twill::kB);  // close the list
  ui.tap(twill::kB, twill::kSelect);
  CHECK(ui.app.project().tracks[0].sampler.mode == twill::SamplerMode::Kit);
  CHECK(ui.app.project().tracks[0].sampler.kit[0].sample == "samples/Factory/36 Kick.wav");
  ui.tap(twill::kB, twill::kSelect);
  CHECK(ui.app.project().tracks[0].sampler.mode == twill::SamplerMode::Slice);
  CHECK(ui.app.project().tracks[0].sampler.kit[0].sample.empty());
  for (int i = 0; i < 4; ++i) ui.tap(twill::kB, twill::kSelect);  // undo the other engine changes
  CHECK(ui.app.project().tracks[0].instrument == twill::InstrumentType::Macro);
}

// Sound presets: a file keeps a track's whole sound and nothing of its mix; loading puts back
// exactly that.
void test_sound_preset_file() {
  twill::Project p = rich_project();
  twill::Track src = p.tracks[1];  // a kit, with a filter
  src.voices = 0;                  // legato
  src.mods[2] = twill::Modulator{twill::ModType::Envelope, twill::kParamCutoff, 0.6f, twill::LfoShape::Sine, 0.5f, false, 0.1f, 0.3f, true};
  src.level = 0.33f;
  src.pan = 0.5f;
  src.send_delay = 0.7f;
  src.timing_ms = -42;  // part of the sound
  src.swing = 70;       // not: the music's
  const std::vector<uint8_t> bytes = twill::save_sound(src, "Crunchy Kit");
  twill::Track got;
  std::string err;
  CHECK(twill::load_sound(bytes.data(), bytes.size(), got, err));
  CHECK(got.name == "Crunchy Kit");
  twill::Track want;
  twill::copy_sound(src, want);
  want.name = "Crunchy Kit";
  CHECK(got == want);  // the sound, and none of the mix (level, pan, sends at their defaults)
  // Onto another track: its mix and name stay.
  twill::Track dest = p.tracks[0];
  twill::copy_sound(got, dest);
  CHECK(dest.level == p.tracks[0].level && dest.pan == p.tracks[0].pan && dest.name == p.tracks[0].name);
  CHECK(dest.sampler == src.sampler && dest.tone == src.tone && dest.voices == 0 && dest.mods[2] == src.mods[2]);
  CHECK(dest.timing_ms == -42);
  CHECK(dest.swing == p.tracks[0].swing);
  // Not a sound: refused with a reason.
  std::vector<uint8_t> junk = {1, 2, 3};
  CHECK(!twill::load_sound(junk.data(), junk.size(), got, err) && !err.empty());
}

// Matrix files are optional. Old tracks must keep both their modulation and byte representation.
void test_mod_matrix() {
  using namespace twill;
  Track old;
  old.mods[2].type = ModType::Lfo;
  old.mods[2].dest = kParamMorph;
  auto legacy = save_sound(old, "Old");
  Track t;
  std::string why;
  CHECK(load_sound(legacy.data(), legacy.size(), t, why));
  CHECK(t.matrix == Matrix{} && t.mods[2] == old.mods[2] && save_sound(t, "Old") == legacy);
  auto& m = t.matrix;
  for (int i = 0; i < 8; i++) m.routes[i] = {uint8_t(MEnv1 + i), kParamCutoff, float(i - 4) / 5, i == 3};
  m.env[0].mode = 2;
  m.env[1].curve = -.61f;
  m.lfo[1].shape = 7;
  m.lfo[1].sync = 12;
  m.lfo[2].fade = 1.4f;
  m.macro[0] = -.35f;
  m.names[1] = "Drift";
  auto bytes = save_sound(t, "Matrix");
  Track got;
  CHECK(load_sound(bytes.data(), bytes.size(), got, why));
  CHECK(got.matrix == m && got.mods[2] == old.mods[2]);
  CHECK(save_sound(got, "Matrix") == bytes);
  const auto saved = got;
  bytes.pop_back();
  CHECK(!load_sound(bytes.data(), bytes.size(), got, why) && got == saved);
  m.routes[0].dest = MXRate;
  CHECK(save_sound(t, "Invalid feedback").empty());
  m = Matrix{};
  m.lfo[0].sync = 16;
  CHECK(save_sound(t, "Bad clock").empty());
  m = Matrix{};
  m.routes[0] = {MEnv1, kParamCutoff, .3f, false};
  m.routes[1] = {MEnv1, kParamPan, -.6f, false};
  CHECK(m.mask() == (1u << MEnv1));
  MatrixVoice voice;
  MatrixFrame shared;
  m.env[0] = {.01f, .02f, .45f, .1f, 0, 0, true};
  for (int i = 0; i < 50; ++i) voice.step(m, m.mask(), shared, .001f, i * .001f, -1, 1, 1, 0);
  CHECK(std::abs(voice.src[MEnv1] - .45f) < .001f);
  voice.step(m, m.mask(), shared, .001f, .05f, .05f, 1, 1, 0);
  CHECK(std::abs(voice.src[MEnv1] - .225f) < .001f);
  for (int shape = 0; shape < 8; shape++) {
    m.lfo[0].shape = uint8_t(shape);
    for (int j = 0; j < 128; j++) CHECK(std::abs(matrix_wave(m.lfo[0], j / 128.f, .2f, -.7f)) <= 1);
  }
  UiDriver ui;
  ui.audio = true;
  ui.app.show(App::View::Instrument);
  ui.app.set_track(1);
  ui.step(0);
  ui.app.history().change_track(1, t);
  ui.step(0);
  CHECK(ui.app.instrument().find_row("Mod Matrix") >= 0);
  ui.tap(kA, kL);
  ui.tap(kX);
  CHECK(ui.app.project().tracks[1].matrix.routes[0].bypass);
  ui.tap(kB, kSelect);
  CHECK(!ui.app.project().tracks[1].matrix.routes[0].bypass);
  ui.tap(kL, 0, 4);
  ui.tap(kRight);
  CHECK(ui.app.project().tracks[1].matrix.lfo[0].shape == 0);
  ui.tap(kDown);
  ui.tap(kA);
  CHECK(ui.app.project().tracks[1].matrix.lfo[0].sync == 6);
  ui.tap(kB);
  ui.tap(kB);
}

void test_atlas_banks() {
  UiDriver ui;
  ui.audio = true;
  ui.tap(twill::kLeft, twill::kSelect);
  ui.tap(twill::kLeft, twill::kSelect);
  ui.app.set_track(1);
  ui.step(0);
  twill::Track t = ui.app.project().tracks[1];
  t.macro.engine = 13;
  for (int i = 0; i < 150; ++i)
    ui.platform.files["sounds/User" + std::to_string(i) + ".twillsound"] = twill::save_sound(t, "User");
  for (int i = 0; i < 30; ++i) {
    t.macro.timbre = i / 30.f;
    ui.platform.files["sounds/Atlas/13 Table/" + std::to_string(10+i) + ".twillsound"] =
        twill::save_sound(t, "Table");
  }
  ui.tap(twill::kDown);
  ui.tap(twill::kA);
  CHECK(ui.app.inspector_fields().front().label == "Atlas 13 Table");
  ui.tap(twill::kA);
  CHECK(ui.app.inspector_fields().size() == 30);
  ui.tap(twill::kA);
  CHECK(ui.app.project().tracks[1].macro.engine == 13);
  ui.tap(twill::kB);
  ui.tap(twill::kX, twill::kL);
  for (int j = 0; j < 12 && ui.app.inspector_fields().front().value() != "13 Table"; ++j)
    ui.tap(twill::kDown);
  CHECK(ui.app.inspector_fields().front().value() == "13 Table");
  ui.tap(twill::kLeft);
  CHECK(ui.app.inspector_fields()[1].value() == "39");
  ui.tap(twill::kA);
  CHECK(ui.app.project().tracks[1].macro.timbre == t.macro.timbre);
}

// Saving a sound from the sound view and loading it back, with the buttons.
void test_ui_sound_presets() {
  UiDriver ui;
  ui.tap(twill::kLeft, twill::kSelect);
  ui.tap(twill::kLeft, twill::kSelect);  // sound view
  ui.app.set_track(1);                   // a synth track
  ui.step(0);
  twill::Track t = ui.app.project().tracks[1];
  t.macro.engine = 3;
  t.macro.timbre = 0.2f;
  t.tone.filter = twill::FilterType::LowHighPass;
  t.tone.hp_cutoff = 0.4f;
  t.voices = 0;
  ui.app.history().change_track(1, t);
  const twill::Track saved = ui.app.project().tracks[1];
  ui.tap(twill::kDown, 0, 2);  // Save the sound
  ui.tap(twill::kA);           // the name editor, with the track's name
  ui.tap(twill::kA);           // save
  const std::string path = std::string("sounds/") + saved.name + ".twillsound";
  CHECK_MSG(ui.platform.files.count(path) == 1, "no %s", path.c_str());
  // Change the sound and the mix, then load the preset: the sound comes back, the mix stays.
  t = ui.app.project().tracks[1];
  t.macro.engine = 7;
  t.tone.filter = twill::FilterType::Off;
  t.level = 0.25f;
  ui.app.history().change_track(1, t);
  ui.tap(twill::kUp);  // Load a sound preset
  ui.tap(twill::kA);   // the list
  CHECK(ui.app.inspector_open());
  CHECK(ui.app.inspector_fields().size() == 1 && ui.app.inspector_fields()[0].label == saved.name);
  ui.tap(twill::kA);   // load it
  const twill::Track& now = ui.app.project().tracks[1];
  CHECK(now.macro == saved.macro && now.tone == saved.tone && now.voices == 0);
  CHECK(now.level == 0.25f);
  CHECK(now.name == saved.name);
  ui.tap(twill::kB);                  // close the list
  ui.tap(twill::kB, twill::kSelect);  // undo the load
  CHECK(ui.app.project().tracks[1].macro.engine == 7);
  // Saving over it with a different sound asks first; the first A leaves the file as it was.
  const std::vector<uint8_t> before = ui.platform.files[path];
  ui.tap(twill::kDown);  // Save the sound
  ui.tap(twill::kA);
  ui.tap(twill::kA);     // asks
  CHECK(ui.platform.files[path] == before);
  ui.tap(twill::kA);     // replaces
  CHECK(ui.platform.files[path] != before);
  // A track still called "Track N" takes the preset's name; a kit goes to kits/.
  t = ui.app.project().tracks[1];
  t.name = "Track 2";
  ui.app.history().change_track(1, t);
  ui.tap(twill::kUp);
  ui.tap(twill::kA);
  ui.tap(twill::kA);
  CHECK(ui.app.project().tracks[1].name == saved.name);
  ui.tap(twill::kB);
  ui.app.set_track(0);
  t = ui.app.project().tracks[0];
  t.instrument = twill::InstrumentType::Sampler;
  t.sampler.mode = twill::SamplerMode::Kit;
  ui.app.history().change_track(0, t);
  ui.step(0);
  ui.tap(twill::kDown);  // from Load (the row the selection was left on): Save the kit
  ui.tap(twill::kA);
  ui.tap(twill::kA);
  CHECK(ui.platform.files.count("kits/" + ui.app.project().tracks[0].name + ".twillkit") == 1);
}

// A sample the project stops using is freed once the engine has let go of it, and comes back when
// it's used again.
void test_ui_unused_samples_freed() {
  UiDriver ui;
  ui.audio = true;
  const std::string kick = "samples/Factory/36 Kick.wav", snare = "samples/Factory/38 Snare.wav";
  twill::Track t = ui.app.project().tracks[0];
  t.instrument = twill::InstrumentType::Sampler;
  t.sampler.sample = kick;
  ui.app.history().change_track(0, t);
  for (int i = 0; i < 5; ++i) ui.step(0);
  std::weak_ptr<const twill::SampleData> kick_data = ui.app.load_sample(kick);
  CHECK(!kick_data.expired());
  ui.app.audition(0, 60);  // a voice on it, which the change below must stop
  ui.step(0);
  t.sampler.sample = snare;
  ui.app.history().change_track(0, t);
  for (int i = 0; i < 80; ++i) ui.step(0);  // over a second
  CHECK(kick_data.expired());
  CHECK(ui.app.loaded_samples() >= 1);
  ui.tap(twill::kB, twill::kSelect);  // undo: the kick again, loaded again
  for (int i = 0; i < 5; ++i) ui.step(0);
  CHECK(ui.app.load_sample(kick) != nullptr);
  CHECK(ui.app.project().tracks[0].sampler.sample == kick);
}

void test_ui_lane_velocity_and_automation() {
  UiDriver ui;
  ui.tap(twill::kRight, twill::kSelect);  // roll, Kick clip, cursor on the first note
  ui.tap(twill::kDown, twill::kSelect);   // focus the lane strip (velocity)
  const int before = ui.clip().notes[0].velocity;
  ui.tap(twill::kUp);
  CHECK(ui.clip().notes[0].velocity == std::min(127, before + 4));
  ui.tap(twill::kB, twill::kSelect);
  CHECK(ui.clip().notes[0].velocity == before);
  // Holding Down repeats; the whole hold is one undo step.
  for (int i = 0; i < 30; ++i) ui.step(twill::kDown);
  ui.step(0);
  CHECK(ui.clip().notes[0].velocity < before - 4);
  ui.tap(twill::kB, twill::kSelect);
  CHECK(ui.clip().notes[0].velocity == before);

  // Switch the lane to Timbre in the clip panel, then raise it at the cursor: a point appears.
  ui.tap(twill::kUp, twill::kSelect);  // back to the notes
  ui.tap(twill::kRight);            // an empty cell, so X opens the clip panel
  ui.tap(twill::kX);
  CHECK(ui.app.inspector_open());
  CHECK(ui.go_to_row("Lane"));
  ui.tap(twill::kRight);   // Velocity -> Harmonics
  ui.tap(twill::kRight);   // -> Timbre
  ui.tap(twill::kX);
  ui.tap(twill::kDown, twill::kSelect);
  ui.tap(twill::kUp);
  const twill::Lane* lane = ui.clip().lane(twill::kParamTimbre);
  CHECK(lane && lane->points.size() == 1);
  CHECK(lane && std::fabs(lane->points[0].value - 0.52f) < 1e-4f);
}

// Menu, or Select + X, opens the settings of what the screen shows.
void test_ui_menu_opens_project() {
  UiDriver ui;
  ui.tap(twill::kMenu);  // the arrangement: the main menu
  CHECK(ui.app.inspector_title() == "Main menu");
  const float tempo = ui.app.project().tempo;
  CHECK(ui.go_to_row("Tempo"));
  ui.tap(twill::kRight);
  CHECK(ui.app.project().tempo == tempo + 1);
  const size_t placed = ui.app.project().tracks[0].arrangement.size();
  ui.tap(twill::kB);  // close
  CHECK(!ui.app.inspector_open());
  CHECK_MSG(ui.app.project().tracks[0].arrangement.size() == placed, "B closing the panel deleted a clip");
  // A second tap of Menu puts the panel away, as does B.
  ui.tap(twill::kMenu);
  CHECK(ui.app.inspector_open());
  ui.tap(twill::kMenu);
  CHECK(!ui.app.inspector_open());
  // About: version and build.
  ui.tap(twill::kMenu);
  CHECK(ui.go_to_row("About"));
  ui.tap(twill::kA);
  CHECK_MSG(ui.app.inspector_title() == "About Twill Move", "panel \"%s\"", ui.app.inspector_title().c_str());
  ui.tap(twill::kMenu);  // from the About panel too
  CHECK(!ui.app.inspector_open());

  // The roll: Menu is the clip's panel, wherever the cursor is; its last row is the main menu.
  ui.tap(twill::kRight, twill::kSelect);  // the roll, cursor on the first note
  ui.tap(twill::kMenu);
  CHECK_MSG(ui.app.inspector_title() == "Clip", "panel \"%s\"", ui.app.inspector_title().c_str());
  CHECK(ui.app.inspector_fields().front().label == "Loop length");
  CHECK(ui.app.inspector_fields().back().label == "Main menu");
  ui.tap(twill::kUp);  // wraps to Main menu
  ui.tap(twill::kA);
  CHECK(ui.app.inspector_title() == "Main menu");
  ui.tap(twill::kMenu);  // still Menu's: a tap puts it away
  CHECK(!ui.app.inspector_open());
  // X on the note is still the note's panel; Select + X is Menu: the clip's panel, and again to
  // close it.
  ui.tap(twill::kX);
  CHECK(ui.app.inspector_title() == "1 note");
  ui.tap(twill::kB);
  ui.tap(twill::kX, twill::kSelect);
  CHECK_MSG(ui.app.inspector_title() == "Clip", "panel \"%s\"", ui.app.inspector_title().c_str());
  ui.tap(twill::kX, twill::kSelect);
  CHECK(!ui.app.inspector_open());
  // The sound view: the track's settings, from Menu and from Select + X; their last row is the main
  // menu.
  ui.tap(twill::kRight, twill::kSelect);
  ui.tap(twill::kMenu);
  CHECK(ui.app.inspector_open() && ui.app.inspector_title() != "Main menu" && ui.app.inspector_title() != "Clip");
  const std::string track_panel = ui.app.inspector_title();
  CHECK(ui.app.inspector_fields().back().label == "Main menu");
  ui.tap(twill::kMenu);
  CHECK(!ui.app.inspector_open());
  ui.tap(twill::kX, twill::kSelect);
  CHECK(ui.app.inspector_title() == track_panel);
  CHECK(ui.go_to_row("Main menu"));
  ui.tap(twill::kA);
  CHECK(ui.app.inspector_title() == "Main menu");
  ui.tap(twill::kX, twill::kSelect);
  CHECK(!ui.app.inspector_open());
  // The mixer and the arrangement: the main menu, from Select + X as from Menu.
  ui.tap(twill::kRight, twill::kSelect);
  ui.tap(twill::kX, twill::kSelect);
  CHECK(ui.app.inspector_title() == "Main menu");
  ui.tap(twill::kX, twill::kSelect);
  CHECK(!ui.app.inspector_open());
}

// In the arrangement, A + Y + Right plays a clip for longer, repeating its loop (which stays as
// it is); the clip panel's Fit loop then makes the loop that long, so it doesn't repeat.
void test_ui_arrange_no_repeat() {
  UiDriver ui;  // the cursor starts on the Kick's clip (one bar, played for eight)
  const twill::Placement pl = ui.app.project().tracks[0].arrangement[0];
  const twill::Clip* c = ui.app.project().find_clip(pl.clip_id);
  CHECK(c != nullptr);
  if (!c) return;
  const Tick loop = c->length;
  const size_t notes = c->notes.size();
  ui.step(twill::kA);
  ui.step(twill::kA | twill::kY);
  ui.step(twill::kA | twill::kY | twill::kRight);
  ui.step(twill::kA | twill::kY);
  ui.step(twill::kA);
  ui.step(0);
  const twill::Placement& now = ui.app.project().tracks[0].arrangement[0];
  CHECK_MSG(now.length == pl.length + 4 * Q, "plays %d", int(now.length));
  c = ui.app.project().find_clip(pl.clip_id);
  CHECK_MSG(c && c->length == loop, "loop %d", c ? int(c->length) : -1);  // repeats
  CHECK(ui.app.project().tracks[0].arrangement.size() == 1);  // Y didn't duplicate
  ui.tap(twill::kX);  // open it in the roll
  ui.tap(twill::kRight);  // an empty cell, so X opens the clip panel
  ui.tap(twill::kX);
  CHECK(ui.go_to_row("Fit loop"));
  ui.tap(twill::kA);
  c = ui.app.project().find_clip(pl.clip_id);
  CHECK_MSG(c && c->length == now.offset + now.length, "loop %d", c ? int(c->length) : -1);
  CHECK(c && c->notes.size() == notes);  // the notes stay
  ui.tap(twill::kX, twill::kSelect);  // close the panel
  ui.tap(twill::kB, twill::kSelect);  // one undo: the loop back
  ui.tap(twill::kB, twill::kSelect);  // and the length
  c = ui.app.project().find_clip(pl.clip_id);
  CHECK(c && c->length == loop && ui.app.project().tracks[0].arrangement[0].length == pl.length);
}

// A new clip stretched with A + Right gets a longer loop, not repeats; shrinking it leaves the loop,
// so stretching back shows the same notes. Each stretch is one undo step, loop and all.
void test_ui_arrange_stretch_extends() {
  UiDriver ui;
  const Tick bar = 4 * Q;
  const size_t before = ui.app.project().tracks[0].arrangement.size();
  // Past the end of the Kick's clips: a new clip there.
  Tick end = 0;
  for (const twill::Placement& p : ui.app.project().tracks[0].arrangement) end = std::max(end, p.start + p.length);
  for (int i = 0; i < int(end / bar) + 1; ++i) ui.tap(twill::kRight);
  ui.tap(twill::kA);
  const auto& arr = ui.app.project().tracks[0].arrangement;
  CHECK_MSG(arr.size() == before + 1, "%zu placements", arr.size());
  if (arr.size() != before + 1) return;
  const twill::Placement pl = arr.back();
  CHECK(pl.length == bar);
  ui.step(twill::kA);
  ui.step(twill::kA | twill::kRight);
  ui.step(twill::kA);
  ui.step(twill::kA | twill::kRight);
  ui.step(twill::kA);
  ui.step(0);
  const twill::Placement* now = nullptr;
  for (const twill::Placement& p : ui.app.project().tracks[0].arrangement)
    if (p.start == pl.start) now = &p;
  const twill::Clip* c = ui.app.project().find_clip(pl.clip_id);
  CHECK(now && c && now->length == 3 * bar && c->length == 3 * bar);
  // Shrink: the placement only.
  ui.step(twill::kA);
  ui.step(twill::kA | twill::kLeft);
  ui.step(twill::kA);
  ui.step(0);
  for (const twill::Placement& p : ui.app.project().tracks[0].arrangement)
    if (p.start == pl.start) now = &p;
  c = ui.app.project().find_clip(pl.clip_id);
  CHECK(now && c && now->length == 2 * bar && c->length == 3 * bar);
  // Undo the shrink, then the stretch (both bars, with the loop).
  ui.tap(twill::kB, twill::kSelect);
  ui.tap(twill::kB, twill::kSelect);
  for (const twill::Placement& p : ui.app.project().tracks[0].arrangement)
    if (p.start == pl.start) now = &p;
  c = ui.app.project().find_clip(pl.clip_id);
  CHECK_MSG(now && c && now->length == bar && c->length == bar, "plays %d, loop %d", now ? int(now->length) : -1,
            c ? int(c->length) : -1);
}

// A clip stretched or moved past the side of the view, with buttons or the pointer: the view follows
// its moving end (GitHub issue 4).
void test_ui_arrange_edge_follows() {
  using twill::PointerEvent;
  using twill::Tick;
  const Tick bar = 4 * twill::kTicksPerQuarter;
  auto in_view = [](twill::ArrangementView& arr, int track, int b) {
    const twill::Rect r = arr.bar_rect(track, b);
    return !r.empty() && r.right() <= arr.ruler_rect().right();
  };
  {
    UiDriver ui;
    twill::ArrangementView& arr = ui.app.arrangement();
    const auto& snare = ui.app.project().tracks[1].arrangement;
    CHECK(snare.size() == 1 && snare[0].start == 2 * bar);
    ui.tap(twill::kDown);
    ui.tap(twill::kRight);
    ui.tap(twill::kRight);
    CHECK(arr.cursor_bar() == 2 && arr.scroll_bar() == 0);
    // A + Right until it reaches well past the right side.
    ui.step(twill::kA);
    for (int i = 0; i < 24; ++i) {
      ui.step(twill::kA | twill::kRight);
      ui.step(twill::kA);
      const int last = int((snare[0].start + snare[0].length - 1) / bar);
      CHECK_MSG(in_view(arr, 1, last), "step %d: bar %d, view from %d", i, last, arr.scroll_bar());
    }
    ui.step(0);
    CHECK(snare[0].length > 20 * bar && arr.scroll_bar() > 0);
    // B + Left: its start in view as it goes.
    ui.step(twill::kB);
    ui.step(twill::kB | twill::kLeft);
    ui.step(twill::kB);
    CHECK(snare[0].start == bar && in_view(arr, 1, 1));
    ui.step(twill::kB | twill::kRight);
    ui.step(twill::kB);
    const int last = int((snare[0].start + snare[0].length - 1) / bar);
    CHECK(snare[0].start == 2 * bar && in_view(arr, 1, last));
    ui.step(0);
  }
  {
    // The pointer: its end taken past the right side and held there, the view scrolls and the clip
    // grows with it, a bar at a time; back from the side, it stops.
    UiDriver ui;
    twill::ArrangementView& arr = ui.app.arrangement();
    const auto& snare = ui.app.project().tracks[1].arrangement;
    ui.tap(twill::kLeft, twill::kL);  // zoomed out: twelve bars in view
    const Tick length = snare[0].length;
    const int end_bar = int((snare[0].start + length) / bar);
    const twill::Rect e = arr.bar_rect(1, end_bar);
    const int y = e.y + e.h / 2, right = arr.ruler_rect().right();
    CHECK(!e.empty());
    ui.pointer(PointerEvent::Down, e.x - 2, y);
    ui.step(0);
    ui.pointer(PointerEvent::Move, e.x + 20, y);
    ui.step(0);
    ui.pointer(PointerEvent::Move, right + 10, y);
    ui.step(0);
    const Tick reached = snare[0].length;
    for (int i = 0; i < 40; ++i) ui.step(0);  // 640 ms
    CHECK_MSG(arr.scroll_bar() >= 3 && snare[0].length >= reached + 3 * bar, "view from %d, %d bars",
              arr.scroll_bar(), int(snare[0].length / bar));
    CHECK(in_view(arr, 1, int((snare[0].start + snare[0].length - 1) / bar)));
    ui.pointer(PointerEvent::Move, (e.x + right) / 2, y);
    ui.step(0);
    const int view = arr.scroll_bar();
    for (int i = 0; i < 20; ++i) ui.step(0);
    CHECK(arr.scroll_bar() == view);
    ui.pointer(PointerEvent::Up, (e.x + right) / 2, y);
    ui.step(0);
    // One undo: back to how it was.
    ui.app.history().undo();
    CHECK(snare[0].length == length);
  }
}

// While A is held, Y previews: down, the stretched clip repeats its loop; up, its new bars are
// empty again. Letting go of A keeps whichever it is, as one undo step.
void test_ui_arrange_repeat_preview() {
  UiDriver ui;
  const Tick bar = 4 * Q;
  Tick end = 0;
  for (const twill::Placement& p : ui.app.project().tracks[0].arrangement) end = std::max(end, p.start + p.length);
  for (int i = 0; i < int(end / bar) + 1; ++i) ui.tap(twill::kRight);
  ui.tap(twill::kA);  // a new one-bar clip
  const twill::Placement pl = ui.app.project().tracks[0].arrangement.back();
  auto now = [&] {
    for (const twill::Placement& p : ui.app.project().tracks[0].arrangement)
      if (p.start == pl.start) return std::make_pair(p.length, ui.app.project().find_clip(p.clip_id)->length);
    return std::make_pair(Tick(-1), Tick(-1));
  };
  ui.step(twill::kA);
  ui.step(twill::kA | twill::kRight);
  ui.step(twill::kA);
  ui.step(twill::kA | twill::kRight);
  ui.step(twill::kA);
  CHECK(now() == std::make_pair(3 * bar, 3 * bar));  // extended
  ui.step(twill::kA | twill::kY);
  CHECK(now() == std::make_pair(3 * bar, bar));  // repeating
  ui.step(twill::kA);
  CHECK(now() == std::make_pair(3 * bar, 3 * bar));  // empty bars again
  ui.step(twill::kA | twill::kY);
  ui.step(twill::kY);  // A up first: repeating, kept
  ui.step(0);
  CHECK(now() == std::make_pair(3 * bar, bar));
  ui.tap(twill::kB, twill::kSelect);  // one undo: the clip as it was
  CHECK(now() == std::make_pair(bar, bar));
}

// Select all in the roll: Y + A, or the clip panel's row.
void test_ui_select_all() {
  UiDriver ui;
  ui.tap(twill::kRight, twill::kSelect);  // the roll, on the demo's first clip
  const size_t notes = ui.clip().notes.size();
  CHECK(notes > 1);
  // Y + A selects them all, without adding a note; B then deletes them all.
  ui.step(twill::kY);
  ui.step(twill::kY | twill::kA);
  ui.step(twill::kY);
  ui.step(0);
  CHECK(ui.clip().notes.size() == notes);
  ui.tap(twill::kB);
  CHECK_MSG(ui.clip().notes.empty(), "%zu of %zu notes left", ui.clip().notes.size(), notes);
  ui.tap(twill::kB, twill::kSelect);  // undo
  CHECK(ui.clip().notes.size() == notes);
}

// Choosing the chiptune engine plays a short preview, which ends: its voice is freed (it used to
// hold on forever, the engine's own envelope never decaying).
void test_ui_chiptune_preview_ends() {
  UiDriver ui;
  ui.audio = true;
  twill::Track t = ui.app.project().tracks[0];
  t.instrument = twill::InstrumentType::Macro;
  t.macro.engine = 6;
  ui.app.history().change_track(0, t);
  ui.app.step_sound(0, 1);  // string machine -> chiptune, with its preview note
  CHECK(ui.app.project().tracks[0].macro.engine == 7);
  bool sounded = false;
  for (int i = 0; i < 10; ++i) {
    ui.step(0);
    sounded |= ui.app.engine().active_voices() > 0;
  }
  CHECK(sounded);
  for (int i = 0; i < 600; ++i) ui.step(0);  // ten seconds
  CHECK_MSG(ui.app.engine().active_voices() == 0, "%d voices still playing", ui.app.engine().active_voices());
}

// A stepped setting reads and moves by its steps wherever it's shown: the sound view, a note's lock
// and a lane all use format_track_param and step_track_param.
void test_stepped_param_names() {
  twill::Track t;
  t.instrument = twill::InstrumentType::Macro;
  t.macro.engine = 7;
  float v = 0;
  for (int i = 0; i < 3; ++i) v = twill::step_track_param(t, twill::kParamHarmonics, v, 1, false, 0.01f);
  CHECK_MSG(twill::format_track_param(t, twill::kParamHarmonics, v) == "Minor", "%s",
            twill::format_track_param(t, twill::kParamHarmonics, v).c_str());
  CHECK(twill::format_track_param(t, twill::kParamHarmonics, 1) == "Major");
  CHECK(twill::format_track_param(t, twill::kParamTimbre, 0) == "Up, 1 octave");
  CHECK(twill::format_track_param(t, twill::kParamTimbre, twill::step_track_param(t, twill::kParamTimbre, 0, 1, true, 0.01f)) ==
        "Down, 1 octave");  // coarse: a direction at a time
  t.macro.engine = 14;  // chords: the chord, but Timbre is the inversion, a plain amount
  CHECK(twill::format_track_param(t, twill::kParamHarmonics, 1) == "Major");
  CHECK(twill::format_track_param(t, twill::kParamTimbre, 0.5f) == twill::format_param(twill::kParamTimbre, 0.5f));
  t.macro.engine = 8;
  CHECK(twill::format_track_param(t, twill::kParamHarmonics, 0.5f) == twill::format_param(twill::kParamHarmonics, 0.5f));
  CHECK(std::fabs(twill::step_track_param(t, twill::kParamHarmonics, 0.5f, 1, false, 0.01f) - 0.51f) < 1e-5f);
}

// The settings menu: the song, its music, export, MIDI, then the app's own settings and help.
void test_ui_settings_order() {
  UiDriver ui;
  ui.tap(twill::kMenu);
  std::string got;
  for (const twill::InspectorField& f : ui.app.inspector_fields()) got += (got.empty() ? "" : ", ") + f.label;
  const std::string want = "Song, Startup, Name, New project, Load, Save, Drafts, Render to WAV, Render stems, Music, Tempo, Time signature, Swing, "
                           "Swing on, Key, Scale, MIDI, Record from MIDI, MIDI clock, MIDI devices, Settings, Theme, New song "
                           "names, Output boost, Audio buffer, Help, Controls, About, Quit Twill";
  CHECK_MSG(got == want, "%s", got.c_str());
  CHECK(ui.app.inspector_title() == "Main menu");
  CHECK(ui.app.inspector_fields()[size_t(ui.app.inspector_selection())].label == "Startup");  // past the heading
}

// Output boost: louder live playback (peaks still under the limiter's ceiling), kept in
// settings.txt; renders are as mixed.
void test_ui_output_boost() {
  UiDriver ui;
  ui.audio = true;
  const std::vector<float> plain = ui.app.render_offline(ui.app.project(), true);
  auto live_rms = [&] {
    std::vector<float> buf(2 * 48000);
    ui.app.engine().locate(0);
    ui.app.engine().play();
    for (int pos = 0; pos < 48000; pos += 256) ui.app.engine().render(&buf[size_t(pos) * 2], std::min(256, 48000 - pos));
    ui.app.engine().stop();
    for (int i = 0; i < 20; ++i) ui.app.engine().render(&buf[0], 256);  // let it stop
    double s = 0, peak = 0;
    for (float v : buf) s += double(v) * v, peak = std::max(peak, double(std::fabs(v)));
    CHECK(peak <= 1.0);
    return std::sqrt(s / buf.size());
  };
  const double before = live_rms();
  ui.tap(twill::kMenu);
  CHECK(ui.go_to_row("Output boost"));
  ui.tap(twill::kRight);
  ui.tap(twill::kRight);  // +6 dB
  CHECK(ui.app.output_boost_db() == 6);
  ui.tap(twill::kB);
  const double after = live_rms();
  CHECK_MSG(after > before * 1.5, "rms %.4f -> %.4f", before, after);
  // Renders are as mixed.
  const std::vector<float> again = ui.app.render_offline(ui.app.project(), true);
  CHECK(again.size() == plain.size() && again == plain);
  // Kept for the next start.
  twill::App next(ui.platform);
  next.start();
  CHECK(next.output_boost_db() == 6);
  next.stop();
  // The same setting in the mixer's effects panel (X).
  ui.app.show(twill::App::View::Mixer);
  ui.tap(twill::kX);
  CHECK(ui.go_to_row("Output boost"));
  ui.tap(twill::kLeft);
  CHECK(ui.app.output_boost_db() == 3);
  ui.tap(twill::kB);
}

// The battery from the kernel's power supplies: the supply of type Battery that reports a charge,
// not the USB or mains ones beside it (a handheld's axp2202-usb has a type and nothing else).
void test_power_supply() {
  auto write = [](const std::string& path, const std::string& text) {
    FILE* f = std::fopen(path.c_str(), "w");
    CHECK(f != nullptr);
    if (!f) return;
    std::fputs(text.c_str(), f);
    std::fclose(f);
  };
  const char* tmp = std::getenv("TMPDIR");
  std::string root = std::string(tmp && *tmp ? tmp : "/tmp") + "/twill-power-XXXXXX";
  CHECK(mkdtemp(&root[0]) != nullptr);
  auto supply = [&](const std::string& name, const std::string& type, const std::string& capacity,
                    const std::string& status) {
    const std::string dir = root + "/" + name;
    mkdir(dir.c_str(), 0755);
    write(dir + "/type", type + "\n");
    // An empty value means the file isn't there (not left over from the last call).
    if (!capacity.empty()) write(dir + "/capacity", capacity + "\n");
    else std::remove((dir + "/capacity").c_str());
    if (!status.empty()) write(dir + "/status", status + "\n");
    else std::remove((dir + "/status").c_str());
  };
  CHECK(!twill::read_power_supply(root).present);  // nothing there
  supply("axp2202-usb", "USB", "", "");
  CHECK(!twill::read_power_supply(root).present);  // no battery, just a supply
  supply("axp2202-battery", "Battery", "56", "Discharging");
  twill::PowerInfo p = twill::read_power_supply(root);
  CHECK(p.present && p.percent == 56 && !p.charging);
  supply("axp2202-battery", "Battery", "81", "Charging");
  p = twill::read_power_supply(root);
  CHECK(p.present && p.percent == 81 && p.charging);
  supply("axp2202-battery", "Battery", "100", "Full");
  p = twill::read_power_supply(root);
  CHECK(p.present && p.percent == 100 && !p.charging);
  supply("axp2202-battery", "Battery", "12", "Not charging");  // on the charger, but not taking any
  p = twill::read_power_supply(root);
  CHECK(p.present && p.percent == 12 && p.charging);
  supply("axp2202-battery", "Battery", "12", "Unknown");
  p = twill::read_power_supply(root);
  CHECK(p.present && !p.charging);
  supply("axp2202-battery", "Battery", "", "Discharging");  // a battery that won't say how full
  CHECK(!twill::read_power_supply(root).present);
  supply("axp2202-battery", "Battery", "250", "Discharging");  // nonsense
  CHECK(!twill::read_power_supply(root).present);
  supply("axp2202-battery", "Battery", "oops", "Discharging");
  CHECK(!twill::read_power_supply(root).present);
  supply("axp2202-battery", "Battery", "40", "");  // no status: not charging
  p = twill::read_power_supply(root);
  CHECK(p.present && p.percent == 40 && !p.charging);
  CHECK(!twill::read_power_supply(root + "/missing").present);

  // KNULLI's calibrated percentage (/tmp/battery.percent, from batteryplus) beats the gauge's own
  // figure (a handheld's said 51% where the home screen said 60%); charging is still the supply's.
  const std::string cal = root + ".percent";
  supply("axp2202-battery", "Battery", "51", "Discharging");
  write(cal, "60\n");
  p = twill::read_power_supply(root, cal);
  CHECK(p.present && p.percent == 60 && !p.charging);
  supply("axp2202-battery", "Battery", "51", "Charging");
  p = twill::read_power_supply(root, cal);
  CHECK(p.present && p.percent == 60 && p.charging);
  p = twill::read_power_supply(root);  // no file asked for: the gauge's
  CHECK(p.present && p.percent == 51);
  write(cal, "0\n");
  p = twill::read_power_supply(root, cal);
  CHECK(p.present && p.percent == 0);  // empty is a reading, not a missing one
  for (const char* bad : {"", "\n", "abc\n", "101\n", "-3\n", "60%\n", "6 0\n"}) {  // not a percentage: the gauge's
    write(cal, bad);
    p = twill::read_power_supply(root, cal);
    CHECK_MSG(p.present && p.percent == 51, "'%s' gave %d", bad, p.percent);
  }
  std::remove(cal.c_str());  // the daemon isn't running: the gauge's
  p = twill::read_power_supply(root, cal);
  CHECK(p.present && p.percent == 51);
  // A gauge that won't say, but the calibrated figure does.
  supply("axp2202-battery", "Battery", "", "Discharging");
  write(cal, "60\n");
  p = twill::read_power_supply(root, cal);
  CHECK(p.present && p.percent == 60);
  // It can't make a battery of a supply that isn't one, or of no supply at all.
  supply("axp2202-battery", "Mains", "", "");
  CHECK(!twill::read_power_supply(root, cal).present);
  CHECK(!twill::read_power_supply(root + "/missing", cal).present);
  std::remove(cal.c_str());

  // Clean up.
  for (const char* name : {"axp2202-usb", "axp2202-battery"})
    for (const char* file : {"type", "capacity", "status"}) std::remove((root + "/" + name + "/" + file).c_str());
  rmdir((root + "/axp2202-usb").c_str());
  rmdir((root + "/axp2202-battery").c_str());
  rmdir(root.c_str());
}

// TWILL_BATTERY: "56", "56,charging" or "none"; anything else isn't a setting.
void test_battery_hook() {
  bool set = false;
  twill::PowerInfo p = twill::parse_battery_hook("56", set);
  CHECK(set && p.present && p.percent == 56 && !p.charging);
  p = twill::parse_battery_hook("80,charging", set);
  CHECK(set && p.present && p.percent == 80 && p.charging);
  p = twill::parse_battery_hook("none", set);
  CHECK(set && !p.present);
  p = twill::parse_battery_hook("0", set);
  CHECK(set && p.present && p.percent == 0);
  for (const char* bad : {"", "abc", "101", "-5", "56,dancing", "56 charging", "56%"}) {
    twill::parse_battery_hook(bad, set);
    CHECK_MSG(!set, "'%s'", bad);
  }
  twill::parse_battery_hook(nullptr, set);
  CHECK(!set);
}

// What the top bar says: the percent, "+" ahead of it while charging, nothing without a reading.
void test_battery_label() {
  using twill::App;
  using twill::PowerInfo;
  CHECK(App::battery_label({true, 73, false}) == "73%");
  CHECK(App::battery_label({true, 100, false}) == "100%");
  CHECK(App::battery_label({true, 0, false}) == "0%");
  CHECK(App::battery_label({true, 80, true}) == "80%");
  CHECK(App::battery_label({false, 73, false}).empty());  // no battery
  CHECK(App::battery_label({true, -1, false}).empty());   // not known
  CHECK(App::battery_label({true, 101, false}).empty());
  CHECK(App::battery_label(PowerInfo{}).empty());
}

// The Battery setting: its row only where there's a battery, off to start with, kept for the next
// start, and the top bar's readout redrawn when the charge changes (asked every few seconds, not every frame).
void test_ui_battery() {
  using twill::App;
  {  // No battery here (a desktop, the browser): no row, and turning it on shows nothing.
    UiDriver ui;
    ui.tap(twill::kMenu);
    for (const twill::InspectorField& f : ui.app.inspector_fields()) CHECK(f.label != "Battery");
    ui.tap(twill::kB);
    ui.app.set_battery_shown(true);
    ui.step(0);
    CHECK(ui.app.battery_text().empty());
    // Switched on, the row stays, though nothing can be read: so it can be switched off again.
    ui.tap(twill::kMenu);
    CHECK(ui.go_to_row("Battery"));
    ui.tap(twill::kRight);
    CHECK(!ui.app.battery_shown());
    ui.tap(twill::kB);
  }
  UiDriver ui;
  ui.platform.power = {true, 56, false};
  CHECK(!ui.app.battery_shown());
  CHECK(ui.app.battery_text().empty());
  const int asked_while_off = ui.platform.power_asks;
  ui.platform.advance_ms(120000);
  ui.step(0);
  CHECK(ui.platform.power_asks == asked_while_off);  // off: never asked
  // The row is in the settings, after Output boost.
  ui.tap(twill::kMenu);
  std::string labels;
  for (const twill::InspectorField& f : ui.app.inspector_fields()) labels += f.label + ",";
  CHECK_MSG(labels.find("Output boost,Battery,") != std::string::npos, "%s", labels.c_str());
  CHECK(ui.go_to_row("Battery"));
  const auto value = [&] { return ui.app.inspector_fields()[size_t(ui.app.inspector_selection())].value(); };
  CHECK(value() == "Off");
  const auto top_bar = [&] {  // the top bar's pixels
    const int rows = 40;
    return std::vector<uint32_t>(ui.canvas.pixels(), ui.canvas.pixels() + size_t(rows) * size_t(ui.canvas.stride()));
  };
  ui.tap(twill::kB);
  ui.step(0);
  const std::vector<uint32_t> off_bar = top_bar();
  ui.tap(twill::kMenu);
  CHECK(ui.go_to_row("Battery"));
  ui.tap(twill::kRight);
  CHECK(value() == "Percent");
  CHECK(ui.app.battery_shown());
  CHECK(ui.app.battery_text() == "56%");
  ui.tap(twill::kB);
  ui.step(0);
  CHECK(top_bar() != off_bar);  // drawn
  // The charge falls: not noticed until the next poll, then shown.
  ui.platform.power = {true, 55, false};
  ui.platform.advance_ms(App::kBatteryPollUs / 1000 / 2);
  ui.step(0);
  CHECK(ui.app.battery_text() == "56%");
  ui.platform.advance_ms(App::kBatteryPollUs / 1000 / 2 + 1000);
  ui.step(0);
  CHECK(ui.app.battery_text() == "55%");
  const std::vector<uint32_t> on_battery_bar = top_bar();
  // Charging, and then low.
  ui.platform.power = {true, 55, true};
  ui.platform.advance_ms(App::kBatteryPollUs / 1000 + 1000);
  ui.step(0);
  CHECK(ui.app.battery_text() == "55%");
  CHECK(top_bar() != on_battery_bar);  // the bolt
  ui.platform.power = {true, App::kBatteryLow, false};
  ui.platform.advance_ms(App::kBatteryPollUs / 1000 + 1000);
  ui.step(0);
  CHECK(ui.app.battery_text() == "15%");
  // Nothing redrawn when nothing changed.
  ui.canvas.take_dirty();
  ui.platform.advance_ms(App::kBatteryPollUs / 1000 + 1000);
  ui.step(0);
  // The battery goes (unplugged from a dock that had one): the readout goes with it.
  ui.platform.power = {};
  ui.platform.advance_ms(App::kBatteryPollUs / 1000 + 1000);
  ui.step(0);
  CHECK(ui.app.battery_text().empty());
  ui.platform.power = {true, 90, false};
  ui.platform.advance_ms(App::kBatteryPollUs / 1000 + 1000);
  ui.step(0);
  CHECK(ui.app.battery_text() == "90%");
  // While REC shows, the readout gives way to it: the bar is as it is with the battery off.
  ui.app.toggle_recording();
  ui.step(0);
  const std::vector<uint32_t> rec_bar = top_bar();
  ui.app.set_battery_shown(false);
  ui.step(0);
  CHECK(top_bar() == rec_bar);
  ui.app.set_battery_shown(true);
  ui.step(0);
  CHECK(top_bar() == rec_bar);
  ui.app.toggle_recording();
  ui.step(0);
  CHECK(top_bar() != rec_bar);

  // Kept for the next start; and off stays out of settings.txt.
  {
    twill::App next(ui.platform);
    next.start();
    CHECK(next.battery_shown());
    next.stop();
  }
  ui.app.set_battery_shown(false);
  CHECK(ui.app.battery_text().empty());
  std::vector<uint8_t> bytes;
  CHECK(ui.platform.read_file("settings.txt", bytes));
  CHECK(std::string(bytes.begin(), bytes.end()).find("battery") == std::string::npos);
  twill::App again(ui.platform);
  again.start();
  CHECK(!again.battery_shown());
  again.stop();
}

// A settings value too long for its row is cut short with "...", never past the room it has.
void test_fit_text() {
  const twill::Font& f = twill::Font::get(twill::FontFace::CondensedBold, 16);
  CHECK(twill::fit_text(f, "Short", 500) == "Short");
  const std::string longer = "UMP: Studio Keys 37 MIDI 1, Roland A-49 MIDI 1, Through Port-0";
  const std::string fitted = twill::fit_text(f, longer, 120);
  CHECK_MSG(fitted.size() > 3 && fitted.compare(fitted.size() - 3, 3, "...") == 0 && f.measure(fitted.c_str()) <= 120,
            "\"%s\"", fitted.c_str());
  CHECK(longer.compare(0, fitted.size() - 3, fitted, 0, fitted.size() - 3) == 0);  // the start, kept
  CHECK(twill::fit_text(f, longer, 1).empty());
}

void test_ui_dark_mode_setting() {
  UiDriver ui;
  CHECK(ui.app.dark_mode());  // M3 Expressive Studio Indigo Dark is the default
  ui.tap(twill::kMenu);       // settings
  CHECK(ui.go_to_row("Theme"));
  ui.tap(twill::kRight);      // light
  CHECK(!ui.app.dark_mode());
  CHECK(ui.platform.files.count("settings.txt") == 1);
  ui.tap(twill::kB);
  // A new start of the app reads it back.
  twill::App again(ui.platform);
  again.start();
  CHECK(!again.dark_mode());
  again.stop();
}

void test_ui_move_and_clear_track() {
  UiDriver ui;
  ui.tap(twill::kLeft);  // Kick's header
  ui.tap(twill::kDown);  // Snare's
  CHECK(ui.app.track() == 1);
  ui.tap(twill::kX);     // Snare's settings, on Engine
  ui.tap(twill::kUp);    // Name,
  ui.tap(twill::kUp);    // then from the top round to the last rows: Main menu,
  ui.tap(twill::kUp);    // Clear track,
  ui.tap(twill::kUp);    // then Position
  const uint32_t colour = ui.app.project().tracks[1].colour;
  ui.tap(twill::kRight);  // one place down
  CHECK(ui.app.project().tracks[2].name == "Snare");
  CHECK(ui.app.project().tracks[1].name == "Hats");
  CHECK(ui.app.track() == 2);
  CHECK(ui.app.inspector_open());
  ui.tap(twill::kRight, twill::kR);  // to the end
  const int last = int(ui.app.project().tracks.size()) - 1;
  CHECK(ui.app.project().tracks[size_t(last)].name == "Snare");
  CHECK(ui.app.project().tracks[size_t(last)].colour == colour);  // its colour goes with it
  CHECK(ui.app.track() == last);
  ui.tap(twill::kDown);  // Clear track
  ui.tap(twill::kA);
  const twill::Track& t = ui.app.project().tracks[size_t(last)];
  CHECK(t.arrangement.empty());
  CHECK(t.name == "Synth");
  CHECK(t.colour == colour);
  // Clearing is one undo step, and so is each move.
  CHECK(ui.app.history().undo());
  CHECK(ui.app.project().tracks[size_t(last)].name == "Snare");
  CHECK(!ui.app.project().tracks[size_t(last)].arrangement.empty());
  CHECK(ui.app.history().undo());
  CHECK(ui.app.history().undo());
  CHECK(ui.app.project().tracks[1].name == "Snare");
  CHECK(ui.app.project().tracks[2].name == "Hats");
}

void test_ui_add_note_on_midi_out_track() {
  // Adding a note auditions it; on a MIDI Out track that is a MIDI note, not a synth voice.
  UiDriver ui;
  ui.audio = true;
  for (int i = 0; i < 40 && ui.app.project().tracks[0].instrument != twill::InstrumentType::MidiOut; ++i)
    ui.app.step_sound(0, 1);  // Kick: on through the list to MIDI out, the last sound
  CHECK(ui.app.project().tracks[0].instrument == twill::InstrumentType::MidiOut);
  ui.tap(twill::kX);  // open Kick's clip in the roll
  CHECK(ui.app.open_clip() != nullptr);
  const size_t before = ui.app.open_clip()->notes.size();
  ui.tap(twill::kRight);
  ui.tap(twill::kA);
  for (int i = 0; i < 60; ++i) ui.step(0);  // a second of audio with the audition sounding
  CHECK(ui.app.open_clip()->notes.size() == before + 1);
  // The audition went to the MIDI device: a note on, then its note off.
  int ons = 0, offs = 0;
  for (const twill::MidiMessage& m : ui.platform.fake_midi.sent) {
    ons += (m.status & 0xF0) == 0x90 && m.data2 > 0;
    offs += (m.status & 0xF0) == 0x80 || ((m.status & 0xF0) == 0x90 && m.data2 == 0);
  }
  CHECK(ons == 1);
  CHECK(offs == 1);
}

void test_ui_keyboard_into_midi_out_track() {
  // Notes from a device, played into a MIDI Out track, go out on the track's channel to the other
  // devices, never back to the one they came from; the engine plays nothing.
  UiDriver ui;
  for (int i = 0; i < 40 && ui.app.project().tracks[0].instrument != twill::InstrumentType::MidiOut; ++i)
    ui.app.step_sound(0, 1);
  twill::Track t = ui.app.project().tracks[0];
  t.midi_channel = 3;
  ui.app.history().change_track(0, t);
  ui.step(0);
  auto& midi = ui.platform.fake_midi;
  midi.sent.clear();
  midi.sent_except.clear();
  twill::MidiMessage on{0x90, 64, 100};
  on.source = 7;
  midi.in.push_back(on);
  ui.step(0);
  CHECK(midi.sent.size() == 1);
  CHECK(midi.sent[0].status == 0x93 && midi.sent[0].data1 == 64 && midi.sent[0].data2 == 100);
  CHECK(midi.sent_except[0] == 7);
  ui.app.set_track(1);  // the note off still goes where the note on went
  twill::MidiMessage off{0x80, 64, 0};
  off.source = 7;
  midi.in.push_back(off);
  ui.step(0);
  CHECK(midi.sent.size() == 2);
  CHECK(midi.sent[1].status == 0x83 && midi.sent[1].data1 == 64);
  CHECK(midi.sent_except[1] == 7);
}

void test_ui_midi_project_change_releases_old_route() {
  UiDriver ui;
  twill::Track track = ui.app.project().tracks[0];
  track.instrument = twill::InstrumentType::MidiOut;
  track.midi_channel = 2;
  ui.app.history().change_track(0, track);
  ui.step(0);
  auto& port = ui.platform.fake_midi;
  auto deliver = [&](uint8_t status, uint8_t velocity, int32_t source) {
    port.in.push_back(twill::MidiMessage{status, 64, velocity, source});
    ui.step(0);
  };
  deliver(0x90, 100, 10);
  CHECK(port.sent.size() == 1 && port.sent.back().channel() == 2);

  auto replacement = make_project();
  replacement.tracks[0].instrument = twill::InstrumentType::MidiOut;
  replacement.tracks[0].midi_channel = 5;
  ui.platform.write_file("projects/m0-replacement.twill", twill::save_project(replacement));
  CHECK(ui.app.load_project_file("m0-replacement"));
  CHECK(port.sent.size() == 2 && port.sent.back().is_note_off() && port.sent.back().channel() == 2);

  deliver(0x90, 100, 20);
  deliver(0x90, 100, 10);  // source 10 has not yet released its old physical key
  deliver(0x90, 0, 10);
  CHECK(port.sent.size() == 3 && port.sent.back().is_note_on() && port.sent.back().channel() == 5);
  deliver(0x80, 0, 20);
  CHECK(port.sent.size() == 4 && port.sent.back().is_note_off() && port.sent.back().channel() == 5);
  CHECK(port.sent_except.size() == 4 && port.sent_except.back() == 20);
  deliver(0x90, 100, 10);
  deliver(0x80, 0, 10);
  CHECK(port.sent.size() == 6 && port.sent.back().channel() == 5);
}

// Made-up song names: two words, varied, fit for the name editor; X there makes up another; the
// setting can turn them off.
void test_ui_song_names() {
  std::set<std::string> seen;
  for (uint32_t i = 0; i < 200; ++i) {
    const std::string n = twill::song_name(i);
    seen.insert(n);
    const size_t space = n.find(' ');
    CHECK(space != std::string::npos && n.find(' ', space + 1) == std::string::npos);
    for (char c : n) CHECK(std::isalpha(static_cast<unsigned char>(c)) || c == ' ');
  }
  CHECK_MSG(seen.size() > 190, "%zu different names in 200", seen.size());
  CHECK(twill::song_name(42) == twill::song_name(42));

  UiDriver ui;
  ui.tap(twill::kDown);  // Snare row, bar 1 empty
  ui.tap(twill::kX);     // settings panel
  CHECK(ui.go_to_row("Name"));
  ui.tap(twill::kA);  // the name editor
  ui.tap(twill::kX);  // make one up
  ui.tap(twill::kA);
  CHECK_MSG(ui.app.project().name != "Demo" && ui.app.project().name.find(' ') != std::string::npos, "name \"%s\"",
            ui.app.project().name.c_str());
  ui.app.set_auto_names(false);
  ui.app.new_project();
  CHECK(ui.app.project().name == "Untitled");
  CHECK(ui.platform.files.count("settings.txt") == 1);
}

// L2 / R2 step through the views; a tap of L or R on its own changes nothing; Select + Up / Down
// choose the track in the sound view; Select + X opens and closes the settings panel.
void test_ui_shoulder_buttons() {
  using V = twill::App::View;
  UiDriver ui;
  CHECK(ui.app.view() == V::Arrangement);
  ui.tap(twill::kR2);
  CHECK(ui.app.view() == V::PianoRoll);
  const int track = ui.app.track();
  ui.tap(twill::kR);
  ui.tap(twill::kL);
  CHECK(ui.app.track() == track);  // L1 / R1 taps no longer change track
  CHECK(ui.app.view() == V::PianoRoll);
  ui.tap(twill::kR2);
  CHECK(ui.app.view() == V::Instrument);
  ui.tap(twill::kDown, twill::kSelect);
  CHECK(ui.app.track() == track + 1);
  ui.tap(twill::kUp, twill::kSelect);
  CHECK(ui.app.track() == track);
  ui.tap(twill::kR2);
  CHECK(ui.app.view() == V::Mixer);
  ui.tap(twill::kR2);
  CHECK(ui.app.view() == V::Arrangement);  // wraps round
  ui.tap(twill::kL2);
  CHECK(ui.app.view() == V::Mixer);
  ui.tap(twill::kX, twill::kSelect);
  CHECK(ui.app.inspector_open());
  ui.tap(twill::kX, twill::kSelect);
  CHECK(!ui.app.inspector_open());
}

void test_ui_x_and_y_in_sound_and_mixer() {
  // X in the sound view opens the track's settings; Y in the mixer plays the track's sound.
  using V = twill::App::View;
  UiDriver ui;
  ui.app.show(V::Instrument);
  ui.tap(twill::kX);
  CHECK(ui.app.inspector_open());
  ui.tap(twill::kX);
  CHECK(!ui.app.inspector_open());
  ui.app.show(V::Mixer);
  ui.audio = true;
  for (int i = 0; i < 4; ++i) ui.step(0);
  CHECK(ui.app.engine().active_voices() == 0);
  ui.tap(twill::kY);
  CHECK(ui.app.engine().active_voices() > 0);
}

void test_ui_playhead_redraws_cleanly() {
  // While playing, only the playhead's strip is redrawn each frame; that must leave the screen as a
  // full redraw would (the marker in the ruler once left a trail).
  using V = twill::App::View;
  for (V v : {V::Arrangement, V::PianoRoll}) {
    UiDriver ui;
    ui.app.show(v);
    ui.audio = true;
    ui.tap(twill::kStart);
    for (int i = 0; i < 90; ++i) ui.step(0);
    ui.audio = false;  // the playhead stays where it is
    ui.step(0);
    std::vector<uint32_t> partial(ui.canvas.pixels(), ui.canvas.pixels() + 1024 * 768);
    ui.app.invalidate_all();
    ui.step(0);
    std::vector<uint32_t> full(ui.canvas.pixels(), ui.canvas.pixels() + 1024 * 768);
    CHECK(partial == full);
  }
}

void test_ui_play_from_cursor() {
  // L or R + Start plays from the cursor, and the shoulder button's release doesn't change track.
  // Select + Start does nothing: it's left to the handhelds' "close the app" shortcut.
  UiDriver ui;
  ui.audio = true;
  ui.tap(twill::kRight, twill::kSelect);  // the roll
  for (int i = 0; i < 4; ++i) ui.tap(twill::kRight);  // a beat in
  const int track = ui.app.track();
  ui.tap(twill::kStart, twill::kR);
  ui.step(0);
  CHECK(ui.app.engine().playing());
  CHECK_MSG(ui.app.engine().position() >= Q, "played from %d", int(ui.app.engine().position()));
  CHECK(ui.app.track() == track);
  ui.tap(twill::kStart);  // stop
  CHECK(!ui.app.engine().playing());
  ui.tap(twill::kStart, twill::kSelect);
  ui.step(0);
  CHECK(!ui.app.engine().playing());
}

void test_keep_awake() {
  // The device is kept from dimming or sleeping while a song plays, and for five minutes after a
  // MIDI keyboard was last played; otherwise it's left to save its battery.
  UiDriver ui;
  ui.audio = true;
  CHECK(!ui.platform.awake);
  ui.tap(twill::kStart);
  ui.step(0);
  CHECK(ui.app.engine().playing() && ui.platform.awake);
  ui.tap(twill::kStart);  // stop
  ui.step(0);
  CHECK(!ui.platform.awake);
  ui.platform.fake_midi.in.push_back({0x90, 60, 100});
  ui.step(0);
  CHECK(ui.platform.awake);
  ui.platform.fake_midi.in.push_back({0x80, 60, 0});
  ui.step(0);
  ui.platform.advance_ms(301000);
  ui.step(0);
  CHECK(!ui.platform.awake);
  ui.tap(twill::kStart);
  ui.step(0);
  CHECK(ui.platform.awake);
  ui.app.stop();
  CHECK(!ui.platform.awake);
}

void test_audio_buffer_setting() {
  // Safe asks the platform for a longer buffer, reopening the audio, and is remembered.
  UiDriver ui;
  CHECK(!ui.app.safe_audio());
  ui.tap(twill::kMenu);
  CHECK(ui.go_to_row("Audio buffer"));
  ui.tap(twill::kRight);
  CHECK(ui.app.safe_audio());
  CHECK(ui.platform.opened_block == 1024);
  CHECK(ui.app.audio_buffer_text().rfind("Safe", 0) == 0);
  const auto it = ui.platform.files.find("settings.txt");
  CHECK(it != ui.platform.files.end() &&
        std::string(it->second.begin(), it->second.end()).find("audio=safe") != std::string::npos);
  ui.tap(twill::kRight);
  CHECK(!ui.app.safe_audio() && ui.platform.opened_block == 256);
  // Until chosen, it's what the platform suggests (Safe where PipeWire runs on a handheld), and
  // saving other settings doesn't fix it.
  twill::NullPlatform pw;
  pw.long_buffer = true;
  twill::App fresh(pw);
  fresh.start();
  CHECK(fresh.safe_audio() && pw.opened_block == 1024);
  fresh.set_dark_mode(!fresh.dark_mode());
  const auto s = pw.files.find("settings.txt");
  CHECK(s != pw.files.end() && std::string(s->second.begin(), s->second.end()).find("audio=") == std::string::npos);
  fresh.set_safe_audio(false);  // chosen: Low stays Low
  CHECK(!fresh.safe_audio() && pw.opened_block == 256);
  fresh.stop();
}

void test_ui_project_tempo() {
  UiDriver ui;
  ui.tap(twill::kDown);  // Snare: bar 1 is empty
  ui.tap(twill::kX);     // settings panel
  CHECK(ui.app.inspector_open());
  const float tempo = ui.app.project().tempo;
  CHECK(ui.go_to_row("Tempo"));
  ui.tap(twill::kRight);
  ui.tap(twill::kRight, twill::kR);
  CHECK(ui.app.project().tempo == tempo + 11);
}

// The chiptune engine arpeggiates a held note at the set rate, and every note starts on its own
// pitch (the engine alone steps on from wherever the last note left it).
void test_chiptune_arpeggio() {
  // Frequency over [from, to) samples, from rising zero crossings.
  auto freq = [](const std::vector<float>& x, int from, int to) {
    int first = -1, last = -1, n = 0;
    for (int i = from + 1; i < to; ++i)
      if (x[size_t(i - 1)] < 0 && x[size_t(i)] >= 0) {
        if (first < 0) first = i;
        last = i;
        ++n;
      }
    return n > 1 ? (n - 1) * 48000.0 / (last - first) : 0.0;
  };
  auto near = [](double f, double want) { return std::fabs(std::log2(f / want)) < 0.03; };  // half a semitone
  twill::PlaitsVoice v;
  v.seed_random(1);
  twill::MacroParams p;
  p.engine = 7;
  p.note = 57;          // A3, 220 Hz
  p.harmonics = 1;      // the major chord: 0, 4 and 7 semitones
  p.timbre = 0;         // upwards, one octave
  p.morph = 0.25f;      // a plain pulse wave
  p.use_lpg = false;
  p.arp_step = 4800;    // a step every 0.1 s
  const int len = 4 * 4800;
  std::vector<float> out(static_cast<size_t>(len)), aux(static_cast<size_t>(len));
  v.note_on();
  v.render(p, out.data(), aux.data(), len);
  // The arpeggio runs over the chord's three notes and starts again.
  const double root = 220, steps[] = {root, root * std::pow(2, 4 / 12.0), root * std::pow(2, 7 / 12.0), root};
  for (int i = 0; i < 4; ++i) {
    const double f = freq(out, i * 4800 + 600, i * 4800 + 4400);
    CHECK_MSG(near(f, steps[i]), "step %d: %.1f Hz, wanted %.1f", i, f, steps[i]);
  }
  // A new note starts on its root, not on the next step.
  v.note_off();
  v.render(p, out.data(), aux.data(), 240);
  v.note_on();
  v.render(p, out.data(), aux.data(), 4800);
  CHECK_MSG(near(freq(out, 600, 4400), root), "next note: %.1f Hz", freq(out, 600, 4400));
  // With the low-pass gate (the default amplifier), a released note dies away like any other.
  {
    twill::PlaitsVoice w;
    twill::MacroParams q;
    q.engine = 7;
    q.note = 60;
    q.arp_step = 4800;
    q.decay = 0.25f;     // about 0.9 s to -60 dB
    std::vector<float> o(48000), x(48000);
    w.note_on();
    w.render(q, o.data(), x.data(), 4800);
    double held = 0;
    for (int i = 2400; i < 4800; ++i) held = std::max(held, double(std::fabs(o[size_t(i)])));
    w.note_off();
    w.render(q, o.data(), x.data(), 48000);
    double tail = 0;
    for (int i = 43200; i < 48000; ++i) tail = std::max(tail, double(std::fabs(o[size_t(i)])));
    CHECK_MSG(held > 0.05 && tail < 0.001, "held %.3f, 0.9 s after release %.4f", held, tail);
  }
  // Without a rate it holds the note.
  p.arp_step = 0;
  v.note_off();
  v.render(p, out.data(), aux.data(), 240);
  v.note_on();
  v.render(p, out.data(), aux.data(), len);
  CHECK_MSG(near(freq(out, 3 * 4800 + 600, 3 * 4800 + 4400), root), "held: %.1f Hz", freq(out, 3 * 4800 + 600, 3 * 4800 + 4400));
}

// With the ADSR as the amplifier, the FM, timbre and morph amounts follow the ADSR, not the
// internal decay envelope: Decay changes nothing, and the ADSR's level does.
void test_adsr_drives_modulation_amounts() {
  auto render = [](float decay, float envelope) {
    twill::PlaitsVoice v;
    v.seed_random(1);
    twill::MacroParams p;
    p.engine = 8;
    p.note = 48;
    p.decay = decay;
    p.timbre_amount = p.morph_amount = 0.8f;
    p.fm_amount = 0.4f;
    p.use_lpg = false;
    p.envelope = envelope;
    std::vector<float> out(24000), aux(24000);
    v.note_on();
    v.render(p, out.data(), aux.data(), int(out.size()));
    return out;
  };
  CHECK(render(0.1f, 0.7f) == render(0.9f, 0.7f));
  CHECK(render(0.5f, 0.2f) != render(0.5f, 0.9f));
}

// The audio load: measured around every callback, as a share of the time its block lasts.
void test_audio_load() {
  twill::NullPlatform platform(1024, 768, 2);
  twill::App app(platform);
  app.start();
  CHECK(app.engine().load_highest() == 0);
  std::vector<float> buf(2 * 512);
  for (int i = 0; i < 20; ++i) app.engine().render(buf.data(), 512);
  const float avg = app.engine().load_average(), peak = app.engine().take_load_peak();
  CHECK(avg > 0 && peak > 0 && peak <= app.engine().load_highest());
  CHECK(app.engine().take_load_peak() == 0);  // taking it starts it again
  CHECK(app.load_text().find("%, peaks ") != std::string::npos);
  app.stop();
}

void test_ui_track_names() {
  UiDriver ui;
  ui.tap(twill::kLeft);  // Kick's header
  ui.tap(twill::kX);     // its settings, on Engine
  ui.tap(twill::kUp);    // Name
  ui.tap(twill::kRight);  // the next part name after Kick
  CHECK(ui.app.project().tracks[0].name == "Snare");
  ui.tap(twill::kB, twill::kSelect);  // a rename is undoable
  CHECK(ui.app.project().tracks[0].name == "Kick");
  ui.tap(twill::kA);  // spell one out
  CHECK(!ui.app.inspector_open());
  ui.tap(twill::kY);  // the cursor is past the end: nothing to delete
  ui.tap(twill::kLeft);
  ui.tap(twill::kY);  // "Kic"
  ui.tap(twill::kA);  // done: back in the panel
  CHECK(ui.app.project().tracks[0].name == "Kic");
  CHECK(ui.app.inspector_open());
  ui.tap(twill::kA);
  ui.tap(twill::kX);  // a part name in place of the draft
  ui.tap(twill::kB);  // cancel keeps the old name
  CHECK(ui.app.project().tracks[0].name == "Kic");
  ui.tap(twill::kA);
  ui.tap(twill::kX);  // "Kic" isn't a part name, so the list starts again: Drums
  ui.tap(twill::kA);
  CHECK(ui.app.project().tracks[0].name == "Drums");
  // Part names match whatever their case, and the list goes round.
  CHECK(twill::App::next_role_name("bass", 1) == "Sub");
  CHECK(twill::App::next_role_name("Drums", -1) == "FX");
}

// The pointer's gestures: a click is a tap, two quick ones a double tap; moving past the slop is a
// drag; a finger held still is a long press, and two fingers pan.
void test_pointer_gestures() {
  using twill::Gesture;
  using twill::PointerEvent;
  twill::PointerTracker t;
  uint64_t now = 1000000;
  auto ev = [](PointerEvent::Type type, int x, int y, bool touch = false, int id = 0) {
    PointerEvent e;
    e.type = type;
    e.source = touch ? PointerEvent::Touch : PointerEvent::Mouse;
    e.id = id;
    e.x = x;
    e.y = y;
    return e;
  };
  // The gestures but the presses, which go into `presses`.
  std::vector<Gesture> presses;
  auto run = [&](std::vector<PointerEvent> evs, uint64_t ms = 16) {
    now += ms * 1000;
    t.update(evs, now, 4);
    std::vector<Gesture> rest;
    presses.clear();
    for (const Gesture& x : t.gestures()) (x.kind == Gesture::Press ? presses : rest).push_back(x);
    return rest;
  };
  auto g = run({ev(PointerEvent::Down, 10, 10), ev(PointerEvent::Move, 12, 11), ev(PointerEvent::Up, 12, 11)});
  CHECK(g.size() == 1 && g[0].kind == Gesture::Tap && g[0].taps == 1 && g[0].x == 10);
  CHECK(presses.size() == 1 && presses[0].x == 10 && presses[0].taps == 1);
  g = run({ev(PointerEvent::Down, 11, 10), ev(PointerEvent::Up, 11, 10)}, 100);
  CHECK(g.size() == 1 && g[0].kind == Gesture::Tap && g[0].taps == 2);
  CHECK(presses.size() == 1 && presses[0].taps == 2);  // the press knows it's a double already
  g = run({ev(PointerEvent::Down, 11, 10), ev(PointerEvent::Up, 11, 10)}, 1000);
  CHECK(g.size() == 1 && g[0].taps == 1);  // too late for a double

  g = run({ev(PointerEvent::Down, 100, 100), ev(PointerEvent::Move, 110, 100)});
  CHECK(g.size() == 2 && g[0].kind == Gesture::DragStart && g[0].x == 100 && g[1].kind == Gesture::Drag && g[1].dx == 10);
  g = run({ev(PointerEvent::Move, 115, 104)});
  CHECK(g.size() == 1 && g[0].kind == Gesture::Drag && g[0].dx == 5 && g[0].dy == 4 && g[0].start_x == 100);
  g = run({ev(PointerEvent::Up, 115, 104)});
  CHECK(g.size() == 1 && g[0].kind == Gesture::DragEnd);

  // A finger: the same slop would be a drag for a mouse, not for a finger.
  g = run({ev(PointerEvent::Down, 50, 50, true, 7), ev(PointerEvent::Move, 58, 50, true, 7), ev(PointerEvent::Up, 58, 50, true, 7)}, 1000);
  CHECK(g.size() == 1 && g[0].kind == Gesture::Tap && g[0].touch());
  // Held still: a long press, then a drag that says it began with one, and no tap at the end.
  run({ev(PointerEvent::Down, 50, 50, true, 7)}, 1000);
  g = run({}, 500);
  CHECK(g.size() == 1 && g[0].kind == Gesture::LongPress);
  g = run({ev(PointerEvent::Move, 90, 50, true, 7)});
  CHECK(g.size() == 2 && g[1].kind == Gesture::Drag && g[1].long_press);
  g = run({ev(PointerEvent::Up, 90, 50, true, 7)});
  CHECK(g.size() == 1 && g[0].kind == Gesture::DragEnd);
  // Two fingers: a pan by their middle, and no tap from the first.
  run({ev(PointerEvent::Down, 100, 100, true, 1)});
  g = run({ev(PointerEvent::Down, 200, 100, true, 2)});
  CHECK(g.empty());
  g = run({ev(PointerEvent::Move, 100, 120, true, 1), ev(PointerEvent::Move, 200, 120, true, 2)});
  int dy = 0;
  for (const Gesture& x : g) {
    CHECK(x.kind == Gesture::Pan || x.kind == Gesture::Pinch);  // their spread changed a little too
    if (x.kind == Gesture::Pan) dy += x.dy;
  }
  CHECK(dy == 20);
  g = run({ev(PointerEvent::Up, 100, 120, true, 1), ev(PointerEvent::Up, 200, 120, true, 2)});
  CHECK(g.empty());
  // The wheel passes straight through.
  PointerEvent w = ev(PointerEvent::Wheel, 5, 6);
  w.wheel_y = -1.5f;
  g = run({w});
  CHECK(g.size() == 1 && g[0].kind == Gesture::Wheel && g[0].wheel_y == -1.5f && g[0].x == 5);
}

// The pointer in the top bar and the panels: a view's tab shows it, the transport starts and stops;
// a panel's row is selected by a tap and does its job on the next; a sideways drag changes a value;
// the wheel moves through the rows; a tap off the panel, or a right-click, puts it away.
void test_ui_pointer_panels() {
  UiDriver ui;
  ui.audio = true;
  ui.click(ui.app.tab_rect(twill::App::View::Mixer));
  CHECK(ui.app.view() == twill::App::View::Mixer);
  ui.click(ui.app.tab_rect(twill::App::View::Arrangement));
  CHECK(ui.app.view() == twill::App::View::Arrangement);
  ui.click(ui.app.transport_rect());
  ui.step(0);
  CHECK(ui.app.engine().playing());
  ui.pause();
  ui.click(ui.app.transport_rect());
  ui.step(0);
  CHECK(!ui.app.engine().playing());
  ui.audio = false;

  ui.tap(twill::kLeft);  // Kick's header
  ui.tap(twill::kX);     // its settings
  CHECK(ui.app.inspector_open());
  const int first = ui.app.inspector_selection();
  // The next row that isn't a heading and changes a value.
  int row = -1;
  for (int i = first + 1; i < int(ui.app.inspector_fields().size()); ++i) {
    const auto& f = ui.app.inspector_fields()[size_t(i)];
    if (!f.heading && f.adjust && !f.press && !ui.app.inspector_row_rect(i).empty()) {
      row = i;
      break;
    }
  }
  CHECK(row > first);
  if (row < 0) return;
  ui.pause();
  const std::string before = ui.app.inspector_fields()[size_t(row)].value();
  ui.click(ui.app.inspector_row_rect(row));
  CHECK(ui.app.inspector_selection() == row);
  CHECK(ui.app.inspector_fields()[size_t(row)].value() == before);  // only selected
  ui.pause();
  ui.click(ui.app.inspector_row_rect(row));
  CHECK(ui.app.inspector_fields()[size_t(row)].value() != before);  // and now stepped
  ui.tap(twill::kLeft);
  CHECK(ui.app.inspector_fields()[size_t(row)].value() == before);
  // Dragged to the right across the row: stepped on, a step every few pixels.
  const twill::Rect rr = ui.app.inspector_row_rect(row);
  ui.pause();
  ui.drag(rr.x + rr.w / 2, rr.y + rr.h / 2, rr.x + rr.w / 2 + 200, rr.y + rr.h / 2);
  CHECK(ui.app.inspector_fields()[size_t(row)].value() != before);
  ui.tap(twill::kB);
  CHECK(!ui.app.inspector_open());

  // The wheel, and putting the panel away.
  ui.tap(twill::kX);
  CHECK(ui.app.inspector_open());
  const int sel = ui.app.inspector_selection();
  const twill::Rect panel = ui.app.inspector_rect();
  ui.wheel(panel.x + panel.w / 2, panel.y + panel.h / 2, -1);
  CHECK(ui.app.inspector_selection() != sel);
  ui.wheel(panel.x + panel.w / 2, panel.y + panel.h / 2, 1);
  CHECK(ui.app.inspector_selection() == sel);
  ui.pause();
  ui.click(panel, 2);
  CHECK(!ui.app.inspector_open());
  ui.tap(twill::kX);
  ui.pause();
  ui.click(panel.x > 20 ? 5 : panel.right() + 5, panel.y + panel.h / 2);
  CHECK(!ui.app.inspector_open());
}

// A row that opens another panel, double-clicked: the second click isn't for the new panel's row.
void test_ui_pointer_double_click_opens_once() {
  UiDriver ui;
  ui.app.open_main_menu();
  ui.step(0);
  CHECK(ui.app.inspector_open());
  int row = -1;
  for (int i = 0; i < int(ui.app.inspector_fields().size()); ++i)
    if (ui.app.inspector_fields()[size_t(i)].label == "Controls") row = i;
  CHECK(row >= 0);
  if (row < 0) return;
  ui.app.select_inspector_row(row);
  ui.step(0);
  const twill::Rect r = ui.app.inspector_row_rect(row);
  CHECK(!r.empty());
  ui.click(r);  // the selected row: its job, the controls panel
  const std::string title = ui.app.inspector_title();
  CHECK(title != twill::App::kMainMenuTitle);
  const int sel = ui.app.inspector_selection();
  ui.click(r);  // the double click's second
  CHECK(ui.app.inspector_open() && ui.app.inspector_title() == title && ui.app.inspector_selection() == sel);
}

// The pointer in the piano roll: a click on an empty cell adds a note at once, a drag from its end
// changes its length, a drag of the note moves it, a double click deletes it; a click and drag on
// empty cells draws a note's length; Shift + a drag over empty cells selects; a right-click
// deletes; the wheel scrolls; the lane strip takes a velocity.
void test_ui_pointer_roll() {
  using twill::Tick;
  UiDriver ui;
  ui.tap(twill::kRight, twill::kSelect);  // the roll, on Kick
  ui.step(0);                             // Select let go of: the roll scrolls to the clip's notes
  CHECK(ui.app.view() == twill::App::View::PianoRoll);
  twill::PianoRollView& roll = ui.app.roll();
  const size_t before = ui.clip().notes.size();
  const twill::Note first = ui.clip().notes.front();
  const Tick s = roll.grid_ticks();
  const int p = first.pitch + 1;
  for (const twill::Note& n : ui.clip().notes) CHECK(n.pitch != p);
  auto find = [&](Tick start, int pitch) -> const twill::Note* {
    for (const twill::Note& n : ui.clip().notes)
      if (n.start == start && n.pitch == pitch) return &n;
    return nullptr;
  };
  auto mid = [](const twill::Rect& r, int& x, int& y) {
    x = r.x + r.w / 2;
    y = r.y + r.h / 2;
  };

  // A click: a note, selected.
  ui.click(roll.cell_rect(2 * s, p));
  CHECK(ui.clip().notes.size() == before + 1);
  const twill::Note* n = find(2 * s, p);
  CHECK(n && roll.selection().size() == 1 && roll.selection()[0] == n->id);
  if (!n) return;
  const Tick len = n->length;
  // Its right end dragged two cells on: two steps longer.
  ui.pause();
  const twill::Rect end_cell = roll.cell_rect(2 * s + len, p);
  ui.drag(end_cell.x - 1, end_cell.y + end_cell.h / 2, end_cell.x - 1 + 2 * end_cell.w, end_cell.y + end_cell.h / 2);
  n = find(2 * s, p);
  CHECK(n && n->length == len + 2 * s);
  // The note dragged a cell on and a row up.
  ui.pause();
  int x, y;
  mid(roll.cell_rect(2 * s, p), x, y);
  const twill::Rect c0 = roll.cell_rect(2 * s, p);
  ui.drag(x, y, x + c0.w, y - c0.h);
  CHECK(!find(2 * s, p));
  n = find(3 * s, p + 1);
  CHECK(n != nullptr);
  CHECK(ui.clip().notes.size() == before + 1);
  // A double click on it: deleted.
  ui.pause();
  mid(roll.cell_rect(3 * s, p + 1), x, y);
  ui.click(x, y);
  ui.click(x, y);
  CHECK(!find(3 * s, p + 1));
  CHECK(ui.clip().notes.size() == before);

  // Pressed on an empty cell and dragged on: a note as long as the drag.
  ui.pause();
  mid(roll.cell_rect(4 * s, p), x, y);
  ui.drag(x, y, x + 3 * c0.w, y);
  n = find(4 * s, p);
  CHECK(n && n->length > s);
  ui.tap(twill::kB, twill::kSelect);  // undone in one step
  CHECK(!find(4 * s, p));
  CHECK(ui.clip().notes.size() == before);

  // Shift + a drag over empty cells, across the first note's row: it's selected, and no note added.
  ui.pause();
  const twill::Rect a = roll.cell_rect(first.start, first.pitch + 2);
  const twill::Rect b = roll.cell_rect(first.start + s, first.pitch - 1);
  CHECK(!a.empty() && !b.empty());
  ui.drag(a.x + a.w / 2, a.y + a.h / 2, b.x + b.w / 2, b.y + b.h / 2, 8, false, true);
  CHECK(ui.clip().notes.size() == before);
  bool selected = false;
  for (uint32_t id : roll.selection()) selected = selected || id == first.id;
  CHECK(selected);
  // A right-click on it: deleted (with whatever else the area selected).
  ui.pause();
  mid(roll.cell_rect(first.start, first.pitch), x, y);
  ui.click(x, y, 2);
  CHECK(!find(first.start, first.pitch));
  ui.tap(twill::kB, twill::kSelect);
  CHECK(find(first.start, first.pitch) != nullptr);

  // The lane strip (velocity): pressed low under the first note, it's quieter.
  const twill::Rect lane = roll.lane_rect();
  CHECK(!lane.empty());
  if (!lane.empty()) {
    ui.pause();
    const twill::Rect col = roll.cell_rect(first.start, first.pitch);
    ui.click(col.x + col.w / 2, lane.bottom() - lane.h / 5);
    const twill::Note* f = find(first.start, first.pitch);
    CHECK_MSG(f && f->velocity < 50, "velocity %d", f ? int(f->velocity) : -1);
  }

  // A key: the cursor to its row (and its note heard). The ruler: the cursor to that step.
  {
    ui.pause();
    const twill::Rect keys = roll.keys_rect();
    const twill::Rect row = roll.cell_rect(first.start, first.pitch + 3);
    ui.pointer(twill::PointerEvent::Down, keys.x + keys.w / 2, row.y + row.h / 2);
    ui.step(0);
    CHECK_MSG(roll.cursor_pitch() == first.pitch + 3, "cursor pitch %d", roll.cursor_pitch());
    CHECK(roll.key_held() == first.pitch + 3);  // sounding while held
    ui.pointer(twill::PointerEvent::Up, keys.x + keys.w / 2, row.y + row.h / 2);
    ui.step(0);
    CHECK(roll.key_held() < 0);
    ui.pause();
    const twill::Rect ruler = roll.ruler_rect();
    const twill::Rect col = roll.cell_rect(5 * s, first.pitch);
    ui.click(col.x + col.w / 2, ruler.y + ruler.h / 2);
    CHECK_MSG(roll.cursor() == 5 * s, "cursor %d", int(roll.cursor()));
    CHECK(!ui.app.engine().playing());  // stopped: only the cursor
    // Playing: playback goes there too.
    ui.audio = true;
    ui.tap(twill::kStart);
    ui.step(0);
    CHECK(ui.app.engine().playing());
    ui.pause();
    const twill::Rect col2 = roll.cell_rect(12 * s, first.pitch);
    ui.click(col2.x + col2.w / 2, ruler.y + ruler.h / 2);
    ui.step(0);
    const Tick pos = ui.app.engine().position();
    CHECK_MSG(pos >= 12 * s && pos < 14 * s, "playing from %d", int(pos));
    ui.tap(twill::kStart);
    ui.audio = false;
  }

  // The wheel: rows scroll; Shift + wheel... (time) is covered by the gestures.
  const int top = roll.top_row();
  const twill::Rect grid_cell = roll.cell_rect(first.start, first.pitch);
  ui.wheel(grid_cell.x, grid_cell.y, -2);
  CHECK(roll.top_row() > top);
  ui.wheel(grid_cell.x, grid_cell.y, 2);
  CHECK(roll.top_row() == top);
}

// A finger in the piano roll: a tap adds a note when it's let go of; a drag over empty cells
// scrolls and adds nothing; a long press, then a drag, selects.
void test_ui_touch_roll() {
  using twill::PointerEvent;
  using twill::Tick;
  UiDriver ui;
  ui.tap(twill::kRight, twill::kSelect);
  ui.step(0);
  twill::PianoRollView& roll = ui.app.roll();
  const size_t before = ui.clip().notes.size();
  const twill::Note first = ui.clip().notes.front();
  const Tick s = roll.grid_ticks();
  const twill::Rect c = roll.cell_rect(2 * s, first.pitch + 1);
  const int x = c.x + c.w / 2, y = c.y + c.h / 2;
  ui.pointer(PointerEvent::Down, x, y, 1, true);
  ui.step(0);
  CHECK(ui.clip().notes.size() == before);  // not yet: it may be a scroll
  ui.pointer(PointerEvent::Up, x, y, 1, true);
  ui.step(0);
  CHECK(ui.clip().notes.size() == before + 1);
  ui.tap(twill::kB, twill::kSelect);
  CHECK(ui.clip().notes.size() == before);

  ui.pause();
  const int top = roll.top_row();
  const twill::Rect e = roll.cell_rect(6 * s, first.pitch + 3);
  ui.drag(e.x + e.w / 2, e.y + e.h / 2, e.x + e.w / 2, e.y + e.h / 2 + 6 * e.h, 8, true);
  CHECK(roll.top_row() < top);  // dragged down: the rows above come into view
  CHECK(ui.clip().notes.size() == before);

  // A long press on an empty cell, then a drag down over the first note: selected.
  ui.pause();
  const twill::Rect a = roll.cell_rect(first.start, first.pitch + 2);
  const twill::Rect b = roll.cell_rect(first.start, first.pitch - 1);
  CHECK(!a.empty() && !b.empty());
  ui.pointer(PointerEvent::Down, a.x + a.w / 2, a.y + a.h / 2, 1, true);
  ui.step(0);
  ui.platform.advance_ms(600);
  ui.step(0);
  for (int i = 1; i <= 6; ++i) {
    ui.pointer(PointerEvent::Move, a.x + a.w / 2, a.y + a.h / 2 + (b.y - a.y) * i / 6, 1, true);
    ui.step(0);
  }
  ui.pointer(PointerEvent::Up, b.x + b.w / 2, b.y + b.h / 2, 1, true);
  ui.step(0);
  bool selected = false;
  for (uint32_t id : roll.selection()) selected = selected || id == first.id;
  CHECK(selected);
  CHECK(ui.clip().notes.size() == before);
}

void test_ui_pointer_arrangement() {
  using twill::PointerEvent;
  using twill::Tick;
  const Tick bar = 4 * twill::kTicksPerQuarter;
  UiDriver ui;
  CHECK(ui.app.view() == twill::App::View::Arrangement);
  twill::ArrangementView& arr = ui.app.arrangement();
  auto snare = [&]() -> const std::vector<twill::Placement>& { return ui.app.project().tracks[1].arrangement; };
  auto find = [&](Tick start) {
    for (const twill::Placement& pl : snare())
      if (pl.start == start) return &pl;
    return static_cast<const twill::Placement*>(nullptr);
  };
  CHECK(snare().size() == 1 && snare()[0].start == 2 * bar);
  ui.tap(twill::kLeft, twill::kL);  // zoomed out: twelve bars in view
  CHECK(arr.bars_per_cell() == 2);

  // A click on an empty bar: a one-bar clip there, at once, on that track.
  ui.click(arr.bar_rect(1, 0));
  CHECK(ui.app.track() == 1);
  CHECK(snare().size() == 2 && find(0) && find(0)->length == bar);

  // A drag from an empty bar: the new clip as long as it went.
  ui.pause();
  const twill::Rect b9 = arr.bar_rect(1, 9), b11 = arr.bar_rect(1, 11);
  CHECK(!b9.empty() && !b11.empty());
  ui.drag(b9.x + b9.w / 2, b9.y + b9.h / 2, b11.x + b11.w / 2, b11.y + b11.h / 2);
  CHECK(find(9 * bar) && find(9 * bar)->length == 3 * bar);
  ui.app.history().undo();  // one step for the new clip and its length
  CHECK(!find(9 * bar));

  // A clip dragged a bar back, then its end a bar on.
  ui.pause();
  const twill::Rect b3 = arr.bar_rect(1, 3), b2 = arr.bar_rect(1, 2);
  ui.drag(b3.x + b3.w / 2, b3.y + b3.h / 2, b2.x + b2.w / 2, b2.y + b2.h / 2);
  CHECK(find(bar) && find(bar)->length == 6 * bar && !find(2 * bar));
  ui.pause();
  const twill::Rect b7 = arr.bar_rect(1, 7);
  ui.drag(b7.x - 2, b7.y + b7.h / 2, b7.x - 2 + b7.w, b7.y + b7.h / 2);
  CHECK(find(bar) && find(bar)->length == 7 * bar);
  // Into the clip at bar 0: no room, so it stays.
  ui.pause();
  ui.drag(b3.x + b3.w / 2, b3.y + b3.h / 2, b2.x + b2.w / 2 - b2.w, b2.y + b2.h / 2);
  CHECK(find(bar) && find(0));

  // A double click on a clip: open in the roll.
  ui.pause();
  ui.click(b3);
  ui.click(b3);
  CHECK(ui.app.view() == twill::App::View::PianoRoll);
  CHECK(ui.app.open_placement() && ui.app.open_placement()->start == bar);
  ui.app.show(twill::App::View::Arrangement);
  ui.step(0);

  // A right-click on a clip: its menu, which deletes it.
  ui.pause();
  ui.click(b3, 2);
  CHECK(ui.app.inspector_open());
  CHECK(ui.go_to_row("Delete"));
  ui.tap(twill::kA);
  CHECK(!ui.app.inspector_open());
  CHECK(!find(bar) && snare().size() == 1);

  // The header: selects the track; a right-click, its settings.
  ui.pause();
  ui.click(arr.header_rect(3));
  CHECK(ui.app.track() == 3 && arr.cursor_bar() == -1 && !ui.app.inspector_open());
  ui.pause();
  ui.click(arr.header_rect(3), 2);
  CHECK(ui.app.inspector_open() && ui.app.inspector_title() == ui.app.project().tracks[3].name);
  ui.click(0, ui.canvas.height() - 1);  // off the panel: put away
  CHECK(!ui.app.inspector_open());

  // The ruler: the cursor to that bar.
  ui.pause();
  const twill::Rect r = arr.ruler_rect(), b5 = arr.bar_rect(3, 5);
  ui.click(b5.x + b5.w / 2, r.y + r.h / 2);
  CHECK(arr.cursor_bar() == 5);

  // Shift + wheel: along the bars.
  twill::PointerEvent e;
  e.type = PointerEvent::Wheel;
  e.x = b5.x;
  e.y = b5.y;
  e.wheel_y = -2;
  e.shift = true;
  ui.platform.pointer.push_back(e);
  ui.step(0);
  CHECK(arr.scroll_bar() == 4);
}

void test_ui_touch_arrangement() {
  using twill::PointerEvent;
  using twill::Tick;
  const Tick bar = 4 * twill::kTicksPerQuarter;
  UiDriver ui;
  twill::ArrangementView& arr = ui.app.arrangement();
  auto snare = [&]() -> const std::vector<twill::Placement>& { return ui.app.project().tracks[1].arrangement; };
  ui.tap(twill::kLeft, twill::kL);  // zoomed out: twelve bars in view
  // A tap on an empty bar: a clip, on the tap (the press might have been a scroll).
  const twill::Rect b0 = arr.bar_rect(1, 0);
  ui.pointer(PointerEvent::Down, b0.x + b0.w / 2, b0.y + b0.h / 2, 1, true);
  ui.step(0);
  CHECK(snare().size() == 1);
  ui.pointer(PointerEvent::Up, b0.x + b0.w / 2, b0.y + b0.h / 2, 1, true);
  ui.step(0);
  CHECK(snare().size() == 2 && snare()[0].start == 0);

  // A drag over empty bars: a scroll, and no clip.
  ui.pause();
  const twill::Rect b11 = arr.bar_rect(0, 11), b8 = arr.bar_rect(0, 8);
  CHECK(!b11.empty() && !b8.empty());
  ui.drag(b11.x + b11.w / 2, b11.y + b11.h / 2, b8.x + b8.w / 2, b8.y + b8.h / 2, 8, true);
  CHECK(arr.scroll_bar() == 3);
  CHECK(ui.app.project().tracks[0].arrangement.size() == 1);

  // A long press on a clip: its menu.
  ui.pause();
  const twill::Rect c = arr.bar_rect(1, 4);
  CHECK(!c.empty());
  ui.pointer(PointerEvent::Down, c.x + c.w / 2, c.y + c.h / 2, 1, true);
  ui.step(0);
  ui.platform.advance_ms(600);
  ui.step(0);
  CHECK(ui.app.inspector_open());
  CHECK(ui.go_to_row("Delete"));
  ui.pointer(PointerEvent::Up, c.x + c.w / 2, c.y + c.h / 2, 1, true);
  ui.step(0);
  CHECK(ui.app.inspector_open());  // letting go of the long press does nothing more
  (void)bar;
}

void test_ui_pointer_mixer() {
  UiDriver ui;
  ui.app.show(twill::App::View::Mixer);
  ui.step(0);
  twill::MixerView& mx = ui.app.mixer();
  const twill::Project& p = ui.app.project();
  // Kick's level: a press at the foot of its bar, then a drag to the top.
  const twill::Rect lv = mx.cell_rect(0, twill::MixerView::kLevelRow);
  ui.click(lv.x + lv.w / 2, lv.bottom() - 1);
  CHECK(p.tracks[0].level == 0);
  CHECK(mx.strip() == 0 && mx.row() == twill::MixerView::kLevelRow);
  ui.pause();
  ui.drag(lv.x + lv.w / 2, lv.bottom() - 1, lv.x + lv.w / 2, lv.y);
  CHECK(p.tracks[0].level > 0.99f);
  ui.app.history().undo();  // the drag is one step
  CHECK(p.tracks[0].level == 0);
  // A double click: its default.
  ui.pause();
  ui.click(lv);
  ui.click(lv);
  CHECK(std::fabs(p.tracks[0].level - 0.8f) < 1e-4f);

  // Snare's pan: the left end; a right-click, the middle.
  ui.pause();
  const twill::Rect pan = mx.cell_rect(1, twill::MixerView::kPanRow);
  ui.click(pan.x, pan.y + pan.h / 2);
  CHECK(p.tracks[1].pan == -1);
  CHECK(ui.app.track() == 1);
  ui.pause();
  ui.click(pan, 2);
  CHECK(p.tracks[1].pan == 0);
  ui.wheel(pan.x + pan.w / 2, pan.y + pan.h / 2, 2);
  CHECK(std::fabs(p.tracks[1].pan - 0.08f) < 1e-4f);

  // M switches on the press.
  ui.pause();
  const twill::Rect m = mx.cell_rect(2, twill::MixerView::kMuteRow);
  ui.click(m);
  CHECK(p.tracks[2].mute);
  ui.pause();
  ui.click(m);
  CHECK(!p.tracks[2].mute);
}

void test_ui_pointer_sound() {
  UiDriver ui;
  ui.app.show(twill::App::View::Instrument);
  ui.step(0);
  twill::InstrumentView& iv = ui.app.instrument();
  const twill::Project& p = ui.app.project();
  const int r = iv.find_row("Timbre");
  CHECK(r > 0);
  const twill::Rect bar = iv.value_bar_rect(r), row = iv.row_rect(r);
  CHECK(!bar.empty());
  // A press on its bar: selected and set there; a drag goes on setting it, as one undo step.
  ui.click(bar.x, bar.y);
  CHECK(iv.selection() == r);
  CHECK(p.tracks[0].macro.timbre == 0);
  ui.pause();
  ui.drag(bar.x, bar.y, bar.right() + 20, bar.y);
  CHECK(p.tracks[0].macro.timbre == 1);
  ui.app.history().undo();
  CHECK(p.tracks[0].macro.timbre == 0);
  // A right-click: its default.
  ui.pause();
  ui.click(row, 2);
  CHECK(p.tracks[0].macro.timbre == 0.5f);
  // A click on the selected row, off the bar: a step.
  ui.pause();
  ui.click(row.x + 10, row.y + row.h / 2);
  CHECK(p.tracks[0].macro.timbre > 0.5f);
  // The wheel off the bars: through the list.
  ui.wheel(row.x + 10, row.y + row.h / 2, -1);
  CHECK(iv.selection() == r + 1);

  // A drag across the engine's row: three engines on, to the sampler.
  ui.pause();
  const twill::Rect er = iv.row_rect(0);
  const int step = int(ui.app.u(12));
  ui.drag(er.x + 10, er.y + er.h / 2, er.x + 10 + 3 * step + step / 2, er.y + er.h / 2);
  CHECK(p.tracks[0].instrument == twill::InstrumentType::Sampler);

  // The sample's row: selected, then opened (the browser); in it, Factory/ opened, then the first
  // sample picked.
  const int sr = iv.find_row("Sample");
  CHECK(sr > 0);
  ui.pause();
  ui.click(iv.row_rect(sr));
  CHECK(iv.selection() == sr && !iv.browsing());
  ui.pause();
  ui.click(iv.row_rect(sr));
  CHECK(iv.browsing());
  CHECK(iv.browser_selection() == 1);  // Factory/
  ui.pause();
  ui.click(iv.entry_rect(1));
  CHECK(iv.browsing() && iv.browser_selection() == 1);  // in Factory/: 36 Kick.wav
  ui.pause();
  ui.click(iv.entry_rect(1));
  CHECK(!iv.browsing());
  CHECK(p.tracks[0].sampler.sample == "samples/Factory/36 Kick.wav");
  // Opened again and put away with a right-click.
  ui.pause();
  ui.click(iv.row_rect(sr));
  CHECK(iv.browsing());
  ui.pause();
  ui.click(iv.entry_rect(1), 2);
  CHECK(!iv.browsing());
}

// The recorder on its own: waiting for a sound keeps a moment from before it; the take is trimmed
// to just before the sound and to where it dies away, normalized, and saved as a WAV.
// Stereo: the first two channels kept apart, through the wait, the trim and the file.
void test_recorder_stereo() {
  twill::NullPlatform p;
  p.inputs = {"USB Synth"};
  p.capture_info = {48000, 2};
  twill::Recorder r(p);
  std::string err;
  CHECK(r.open("", err));
  r.channel = twill::Recorder::kStereo;
  r.normalize = false;
  for (int i = 0; i < 4800; ++i) p.capture_feed.insert(p.capture_feed.end(), {0.0f, 0.0f});
  r.tick();
  r.start(true);
  CHECK(r.state() == twill::Recorder::State::Listening && r.take_channels() == 2);
  // Left loud, right half as loud and the other way up: a decaying tone.
  for (int i = 0; i < 24000; ++i) {
    const float x = 0.5f * std::exp(-float(i) / 4800) * std::sin(float(i) * 0.06f);
    p.capture_feed.insert(p.capture_feed.end(), {x, -0.5f * x});
  }
  for (int i = 0; i < 4800; ++i) p.capture_feed.insert(p.capture_feed.end(), {0.0f, 0.0f});
  r.tick();
  CHECK(r.state() == twill::Recorder::State::Recording);
  r.stop();
  CHECK(r.state() == twill::Recorder::State::Review);
  CHECK(r.take().size() == r.take_frames() * 2);
  CHECK(r.keep_end() > r.keep_start() && r.keep_end() <= r.take_frames());
  const std::vector<float> out = r.result();
  CHECK(out.size() == (r.keep_end() - r.keep_start()) * 2);
  bool apart = true;
  for (size_t i = 0; i + 1 < out.size(); i += 2) apart = apart && std::fabs(out[i + 1] + 0.5f * out[i]) < 1e-5f;
  CHECK(apart);
  const std::vector<uint8_t> wav = r.wav();
  CHECK(wav.size() > 44 && wav[22] == 2);  // two channels in the header
  // Mono from the same input: one channel.
  r.cancel();
  r.channel = 1;
  r.start(false);
  CHECK(r.take_channels() == 1);
}

// The output converted from the engine's 48 kHz to a device's 44.1 kHz: a tone keeps its pitch,
// its level, and a tone above the new Nyquist doesn't fold back down.
void test_resampler() {
  struct Tone {
    double phase = 0, hz = 1000;
    static void pull(void* u, float* buf, int n) {
      Tone* t = static_cast<Tone*>(u);
      for (int i = 0; i < n; ++i) {
        buf[2 * i] = float(0.5 * std::sin(t->phase));
        buf[2 * i + 1] = -buf[2 * i];
        t->phase += 2 * 3.14159265358979 * t->hz / 48000;
      }
    }
  };
  for (int rate : {44100, 32000, 96000}) {
    twill::Resampler rs;
    rs.reset(48000, rate);
    Tone tone;
    std::vector<float> out(2 * size_t(rate));  // a second, in blocks of odd sizes
    for (size_t done = 0, k = 0; done < size_t(rate); ++k) {
      const int n = int(std::min<size_t>(size_t(rate) - done, 37 + (k * 101) % 600));
      rs.process(&out[2 * done], n, &Tone::pull, &tone);
      done += size_t(n);
    }
    // Pitch: rising zero crossings in the last half second, past the start.
    int rises = 0;
    double peak = 0;
    bool apart = true;
    for (size_t i = size_t(rate / 2) + 1; i < size_t(rate); ++i) {
      if (out[2 * (i - 1)] < 0 && out[2 * i] >= 0) ++rises;
      peak = std::max(peak, double(std::fabs(out[2 * i])));
      apart = apart && std::fabs(out[2 * i] + out[2 * i + 1]) < 1e-4f;
    }
    CHECK_MSG(std::abs(rises - 500) <= 1, "%d Hz: %d rises in half a second (1 kHz is 500)", rate, rises);
    CHECK_MSG(std::fabs(peak - 0.5) < 0.01, "%d Hz: peak %.4f", rate, peak);
    CHECK(apart);
  }
  // 23 kHz is above 44.1 kHz's Nyquist: filtered out, not folded down to 21.1 kHz.
  twill::Resampler rs;
  rs.reset(48000, 44100);
  Tone high;
  high.hz = 23000;
  std::vector<float> out(2 * 44100);
  rs.process(out.data(), 44100, &Tone::pull, &high);
  double sum = 0;
  for (size_t i = 22050; i < 44100; ++i) sum += double(out[2 * i]) * out[2 * i];
  const double db = 10 * std::log10(sum / 22050 / 0.125 + 1e-20);  // against the tone's own power
  CHECK_MSG(db < -40, "23 kHz left %.1f dB", db);
}

// A device at 44.1 kHz: Twill's own output callback, called as the device would, keeps the song at
// its tempo (a second of the device's frames is a second of the song).
void test_output_at_44k() {
  UiDriver ui;
  ui.platform.audio_rate = 44100;
  CHECK(ui.platform.audio_cb != nullptr);
  ui.app.start_or_stop();
  std::vector<float> buf(2 * 441);
  ui.platform.audio_cb(ui.platform.audio_user, buf.data(), 441);  // the engine takes the command
  CHECK(ui.app.engine().playing());
  const twill::Tick start = ui.app.engine().position();
  for (int i = 0; i < 100; ++i) ui.platform.audio_cb(ui.platform.audio_user, buf.data(), 441);  // one second
  const double beats = double(ui.app.engine().position() - start) / twill::kTicksPerQuarter;
  const double want = ui.app.project().tempo / 60.0;
  CHECK_MSG(std::fabs(beats - want) < 0.02, "%.3f beats in a second (want %.3f)", beats, want);
}

// A card's samples read directly (AlsaCapture, on Linux handhelds): each format to float.
void test_alsa_formats() {
  float f[2];
  const uint8_t s16[] = {0x00, 0x40, 0x00, 0xC0};  // +0.5, -0.5
  twill::AlsaCapture::to_float(s16, 2, 2, false, f);
  CHECK(std::fabs(f[0] - 0.5f) < 1e-6f && std::fabs(f[1] + 0.5f) < 1e-6f);
  const uint8_t s24_3[] = {0x00, 0x00, 0x40, 0xFF, 0xFF, 0xFF};  // +0.5, the smallest below 0
  twill::AlsaCapture::to_float(s24_3, 2, 3, false, f);
  CHECK(std::fabs(f[0] - 0.5f) < 1e-6f && f[1] < 0 && f[1] > -1e-6f);
  const uint8_t s24[] = {0x00, 0x00, 0xC0, 0x00, 0x00, 0x00, 0x40, 0x00};  // -0.5, +0.5 (top byte unused)
  twill::AlsaCapture::to_float(s24, 2, 4, true, f);
  CHECK(std::fabs(f[0] + 0.5f) < 1e-6f && std::fabs(f[1] - 0.5f) < 1e-6f);
  const uint8_t s32[] = {0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00, 0x80};  // +0.5, -1
  twill::AlsaCapture::to_float(s32, 2, 4, false, f);
  CHECK(std::fabs(f[0] - 0.5f) < 1e-6f && f[1] == -1.0f);
}

void test_recorder() {
  twill::NullPlatform p;
  p.inputs = {"Test mic"};
  twill::Recorder r(p);
  std::string err;
  CHECK(r.open("", err));
  CHECK(r.state() == twill::Recorder::State::Ready);
  auto noise = [&](float seconds, float amp) {
    uint32_t seed = 7;
    for (int i = 0; i < int(seconds * 48000); ++i) {
      seed = seed * 1664525u + 1013904223u;
      p.capture_feed.push_back(amp * (float(seed >> 8) / float(1 << 23) - 1));
    }
  };
  auto hit = [&](float seconds) {  // a decaying 440 Hz tone
    for (int i = 0; i < int(seconds * 48000); ++i)
      p.capture_feed.push_back(0.5f * std::exp(-float(i) / 48000 * 6) * std::sin(float(i) * 2 * 3.14159265f * 440 / 48000));
  };
  noise(0.2f, 0.001f);
  r.tick();
  CHECK(r.level_db() < -50 && r.level_db() > -70);
  r.start(true);
  CHECK(r.state() == twill::Recorder::State::Listening);
  noise(0.3f, 0.001f);
  r.tick();
  CHECK(r.state() == twill::Recorder::State::Listening);
  hit(1.0f);
  noise(0.5f, 0.001f);
  r.tick();
  CHECK(r.state() == twill::Recorder::State::Recording);
  // The 50 ms kept from before the sound came first (it triggers a sample or two into the tone).
  CHECK(r.take().size() <= size_t(2400 + 48000 + 24000) && r.take().size() > size_t(2400 + 48000 + 24000 - 10));
  r.stop();
  CHECK(r.state() == twill::Recorder::State::Review);
  // Trimmed to 5 ms before the tone, and after it has died down into the noise.
  CHECK(r.keep_start() > 2400 - 240 - 30 && r.keep_start() <= 2400 - 240 + 30);
  CHECK(r.keep_end() > 2400 + 24000 && r.keep_end() < 2400 + 48000 + 2000);
  const std::vector<float> out = r.result();
  float peak = 0;
  for (float x : out) peak = std::max(peak, std::fabs(x));
  CHECK(std::fabs(peak - std::pow(10.0f, -1.0f / 20)) < 1e-3f);
  CHECK(std::fabs(out.back()) < 1e-6f);  // faded out
  const std::vector<uint8_t> wav = r.wav();
  CHECK(wav.size() == 44 + out.size() * 2 && wav[0] == 'R' && wav[22] == 1);  // mono
  std::string e2;
  auto decoded = twill::decode_sample(wav.data(), wav.size(), "take", e2);
  CHECK(decoded && decoded->frames == int(out.size()));

  // On A, at once; and it stops by itself at 30 s.
  r.cancel();
  r.start(false);
  CHECK(r.state() == twill::Recorder::State::Recording);
  noise(31, 0.01f);
  r.tick();
  CHECK(r.state() == twill::Recorder::State::Review);
  CHECK(r.take().size() == size_t(30 * 48000));

  // A stereo input: one channel, or the mix; and the gain.
  p.capture_info = twill::Platform::CaptureInfo{44100, 2};
  CHECK(r.open("Test mic", err));
  CHECK(r.rate() == 44100 && r.input_channels() == 2);
  r.channel = 1;
  r.gain_db = 6;
  r.start(false);
  for (int i = 0; i < 100; ++i) p.capture_feed.insert(p.capture_feed.end(), {0.1f, 0.2f});
  r.tick();
  CHECK(std::fabs(r.take().back() - 0.2f * std::pow(10.0f, 6.0f / 20)) < 1e-5f);
  r.channel = -1;
  r.gain_db = 0;
  p.capture_feed.insert(p.capture_feed.end(), {0.1f, 0.3f});
  r.tick();
  CHECK(std::fabs(r.take().back() - 0.2f) < 1e-6f);
  r.close();
  CHECK(p.capture_opened == "(closed)");
}

// Device ingress faults are injected without opening audio. A Stop must not hide a fault that
// appeared during its last drain, and a fault after a clean completed take must not taint it.
void test_recorder_device_faults() {
  struct FaultInput : twill::NullPlatform {
    CaptureHealth health;
    CaptureFault during_read = CaptureFault::None;
    bool capture_open(const std::string& name, CaptureInfo& info, std::string& error) override {
      health = {};
      during_read = CaptureFault::None;
      return NullPlatform::capture_open(name, info, error);
    }
    size_t capture_read(std::vector<float>& out) override {
      const size_t frames = NullPlatform::capture_read(out);
      health.accepted_frames += frames;
      if (during_read != CaptureFault::None) health.fault = during_read;
      return frames;
    }
    CaptureHealth capture_health() override { return health; }
  } p;
  using State = twill::Recorder::State;
  using Fault = twill::Platform::CaptureFault;
  p.inputs = {"USB synth"};
  p.capture_info = {44100, 2, "Exact USB synth"};
  auto feed = [&](size_t n) {
    for (size_t i = 0; i < n; ++i) p.capture_feed.insert(p.capture_feed.end(), {0.2f, -0.1f});
  };
  twill::Recorder r(p);
  std::string error;
  r.monitor = true;  // stale flag from the previous source is never restored by open()
  CHECK(r.open("USB synth", error));
  CHECK(r.input_name() == "Exact USB synth" && r.rate() == 44100 && r.input_channels() == 2);
  CHECK(!r.monitor && !p.monitor_on);
  r.channel = twill::Recorder::kStereo;
  feed(10);  // old, unpolled Ready frames aren't added to a new take
  r.start(false);
  CHECK(r.state() == State::Recording && r.take_frames() == 0);
  feed(40);
  r.monitor = true;
  r.tick();
  CHECK(r.take_frames() == 40 && p.monitor_on);
  feed(15);
  r.stop();  // includes the exact healthy unread prefix, even before the next frame tick
  CHECK(r.state() == State::Review && r.completion() == twill::Recorder::Completion::Manual);
  CHECK(r.take_frames() == 55 && r.take_channels() == 2 && !p.monitor_on);
  CHECK(r.take()[0] == 0.2f && r.take()[1] == -0.1f);
  p.health.fault = Fault::Disconnected;
  r.tick();
  CHECK(r.state() == State::Review && !r.wav().empty());
  r.cancel();
  CHECK(r.state() == State::Failed && p.capture_opened == "(closed)" && r.wav().empty());

  CHECK(r.open(r.requested_input(), error));  // explicitly retry exactly the named source
  CHECK(r.requested_input() == "USB synth" && !r.monitor && !p.monitor_on);
  r.start(false);
  feed(24);
  r.tick();
  feed(12);
  p.during_read = Fault::Overflow;
  p.health.refused_frames = 17;
  r.stop();
  CHECK(r.state() == State::Failed && r.take().empty() && r.result().empty() && r.wav().empty());
  CHECK(r.capture_health().fault == Fault::Overflow && r.capture_health().refused_frames == 17);
  CHECK(r.failure_reason().find("discarded") != std::string::npos && !p.monitor_on);

  for (int bad = 0; bad < 2; ++bad) {
    CHECK(r.open("USB synth", error));
    r.start(true);
    p.capture_feed = {bad == 1 ? std::numeric_limits<float>::quiet_NaN() : 0.2f};
    if (bad == 1) p.capture_feed.push_back(-0.1f);  // complete shape, but nonfinite
    r.tick();
    CHECK(r.state() == State::Failed && r.capture_health().fault == Fault::InvalidBlock && r.wav().empty());
  }
  p.capture_info.channels = 0;
  CHECK(!r.open("USB synth", error));
  CHECK(r.state() == State::Failed && p.capture_opened == "(closed)" && !r.failure_reason().empty());
}

// The real atomic WAV writer uses the pinned data root. Keep every other fixture file in memory
// and use a fresh private temporary directory only for actual recorded WAVs.
struct RecorderUiPlatform : twill::NullPlatform {
  RecorderUiPlatform() {
    const char* tmp = std::getenv("TMPDIR");
    root = std::string(tmp && *tmp ? tmp : "/tmp") + "/twill-device-take-test-XXXXXX";
    if (::mkdtemp(&root[0])) fd = ::open(root.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    else root.clear();
  }
  ~RecorderUiPlatform() override {
    if (fd >= 0) {
      ::unlinkat(fd, "samples/Recorded/Kick Input take.wav", 0);
      ::unlinkat(fd, "samples/Recorded/Kick Input take 2.wav", 0);
      ::unlinkat(fd, "samples/Recorded", AT_REMOVEDIR);
      ::unlinkat(fd, "samples", AT_REMOVEDIR);
      ::close(fd);
    }
    if (!root.empty()) ::rmdir(root.c_str());
  }
  int portable_root_fd() const override { return fd; }
  std::vector<uint8_t> recorded(const char* path) const {
    std::vector<uint8_t> out;
    const int file = ::openat(fd, path, O_NOFOLLOW | O_RDONLY | O_CLOEXEC);
    if (file < 0) return out;
    uint8_t buf[4096];
    for (ssize_t got; (got = ::read(file, buf, sizeof buf)) > 0;) out.insert(out.end(), buf, buf + got);
    ::close(file);
    return out;
  }
  int fd = -1;
  std::string root;
};

using RecorderUi = UiDriverFor<RecorderUiPlatform>;

bool finish_device_keep(RecorderUi& ui) {
  for (int i = 0; i < 2000 && ui.app.capture_saving(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    ui.step(0);
  }
  return !ui.app.capture_saving() && !ui.app.instrument().recorder_open();
}

// The recorder in the sound view: open / choose exact device, threshold and trim, then explicitly
// keep and assign. The authentic file and one-step edit are audited separately.
void test_ui_recorder() {
  RecorderUi ui;
  CHECK(ui.platform.portable_root_fd() >= 0);
  if (ui.platform.portable_root_fd() < 0) return;
  ui.platform.inputs = {"Test mic", "USB Synth"};
  ui.app.set_setting("rec.monitor", "on"); // preexisting preference is ignored for safety
  ui.app.show(twill::App::View::Instrument);
  ui.step(0);
  for (int i = 0; i < 3; ++i) ui.tap(twill::kRight);  // Kick: engine -> sampler
  CHECK(ui.app.project().tracks[0].instrument == twill::InstrumentType::Sampler);
  twill::InstrumentView& iv = ui.app.instrument();
  const int rec = iv.find_row("Record");
  CHECK(rec > 0);
  while (iv.selection() != rec) ui.tap(twill::kDown);
  const std::string before = ui.app.project().tracks[0].sampler.sample;
  ui.tap(twill::kA);
  CHECK(iv.recorder_open());
  CHECK(ui.platform.capture_opened == "");  // the default input
  twill::Recorder& r = *iv.recorder();

  // The input: the next one, remembered.
  CHECK(iv.find_row("Input") == 0);
  ui.tap(twill::kRight);
  CHECK(ui.platform.capture_opened == "");  // choosing alone never opens another source
  ui.tap(twill::kA);
  CHECK(ui.platform.capture_opened == "Test mic");
  CHECK(ui.app.setting("rec.input") == "Test mic");
  ui.tap(twill::kDown);  // Channel: mono, nothing to change
  ui.tap(twill::kDown);  // Gain
  ui.tap(twill::kRight);
  CHECK(r.gain_db == 1 && ui.app.setting("rec.gain") == "1");
  std::vector<uint8_t> settings;
  CHECK(ui.platform.read_file("settings.txt", settings));
  CHECK(std::string(settings.begin(), settings.end()).find("rec.gain=1\n") != std::string::npos);
  ui.tap(twill::kLeft);
  // Monitoring: off on open, changed only by explicit input for this open session.
  ui.step(0);
  CHECK(!ui.platform.monitor_on);
  ui.tap(twill::kDown);  // Monitor
  CHECK(iv.find_row("Monitor") == iv.selection());
  ui.tap(twill::kRight);
  ui.step(0);
  CHECK(ui.platform.monitor_on && ui.app.setting("rec.monitor") == "on");
  CHECK(std::fabs(ui.platform.monitor_gain - 1.0f) < 1e-4f);
  ui.tap(twill::kLeft);
  ui.step(0);
  CHECK(!ui.platform.monitor_on && ui.app.setting("rec.monitor") == "on");
  ui.tap(twill::kRight);  // on, for the take
  ui.step(0);
  CHECK(ui.platform.monitor_on);
  ui.tap(twill::kUp);

  ui.tap(twill::kA);  // listening
  CHECK(r.state() == twill::Recorder::State::Listening);
  for (int i = 0; i < 4800; ++i) ui.platform.capture_feed.push_back(0.0005f);
  ui.step(0);
  CHECK(r.state() == twill::Recorder::State::Listening);
  for (int i = 0; i < 24000; ++i)
    ui.platform.capture_feed.push_back(0.6f * std::exp(-float(i) / 4800) * std::sin(float(i) * 0.06f));
  ui.step(0);
  CHECK(r.state() == twill::Recorder::State::Recording);
  for (int i = 0; i < 4800; ++i) ui.platform.capture_feed.push_back(0.0005f);
  ui.step(0);
  ui.tap(twill::kA);  // stop
  CHECK(r.state() == twill::Recorder::State::Review);
  ui.step(0);
  CHECK(!ui.platform.monitor_on);  // not over the take's playback
  ui.tap(twill::kDown);  // Keep + assign, not the default Keep WAV
  CHECK(iv.find_row("Keep + assign") == iv.selection());
  ui.tap(twill::kA);
  CHECK(finish_device_keep(ui));
  CHECK(ui.platform.capture_opened == "(closed)");
  const std::string path = "samples/Recorded/Kick Input take.wav";
  const auto wav = ui.platform.recorded(path.c_str());
  std::string error;
  auto sample = twill::decode_sample(wav.data(), wav.size(), path, error);
  CHECK(wav.size() > 44 && sample && sample->frames > 0);
  CHECK(ui.app.project().tracks[0].sampler.sample == path);
  ui.app.history().undo();
  CHECK(ui.app.project().tracks[0].sampler.sample == before);

  // Again: the next name; leaving the view puts it away.
  ui.tap(twill::kA);
  CHECK(iv.recorder_open());
  CHECK(ui.platform.capture_opened == "Test mic");  // remembered
  CHECK(!ui.platform.monitor_on && !iv.recorder()->monitor);
  ui.app.show(twill::App::View::Mixer);
  ui.step(0);
  CHECK(!iv.recorder_open() && ui.platform.capture_opened == "(closed)");
}

// An unavailable remembered input stays explicit; enumerate, select, then confirm a working input.
void test_ui_recorder_bad_input() {
  UiDriver ui;
  ui.platform.inputs = {"Held codec", "USB Synth"};
  ui.platform.refuse = "Held codec";
  ui.app.set_setting("rec.input", "Held codec");
  ui.app.show(twill::App::View::Instrument);
  ui.step(0);
  for (int i = 0; i < 3; ++i) ui.tap(twill::kRight);  // Kick: engine -> sampler
  twill::InstrumentView& iv = ui.app.instrument();
  const int rec = iv.find_row("Record");
  CHECK(rec > 0);
  while (iv.selection() != rec) ui.tap(twill::kDown);
  ui.tap(twill::kA);
  CHECK(iv.recorder_open());
  CHECK(iv.recorder()->state() == twill::Recorder::State::Failed);
  CHECK(ui.platform.capture_opened == "(closed)");
  CHECK(ui.app.setting("rec.input") == "Held codec" && iv.find_row("Input unavailable") >= 0);
  ui.tap(twill::kRight);  // choose USB, but no active input until explicit confirmation
  CHECK(ui.platform.capture_opened == "(closed)");
  ui.tap(twill::kA);
  CHECK(iv.recorder_open());
  CHECK(iv.recorder()->state() == twill::Recorder::State::Ready);
  CHECK(ui.platform.capture_opened == "USB Synth");
  CHECK(ui.app.setting("rec.input") == "USB Synth");
  ui.tap(twill::kLeft);  // choosing a refused input does not secretly select default
  CHECK(ui.platform.capture_opened == "USB Synth");
  ui.tap(twill::kA);
  CHECK(iv.recorder()->state() == twill::Recorder::State::Failed);
  CHECK(ui.platform.capture_opened == "(closed)" && ui.app.setting("rec.input") == "USB Synth");
}

// A handheld whose own inputs are all held by its sound system lists none, and still records
// through the default.
void test_ui_recorder_default_only() {
  UiDriver ui;
  ui.platform.default_input = true;
  ui.platform.refuse = "Held codec";
  ui.app.set_setting("rec.input", "Held codec");  // remembered, not listed now
  ui.app.show(twill::App::View::Instrument);
  ui.step(0);
  for (int i = 0; i < 3; ++i) ui.tap(twill::kRight);  // Kick: engine -> sampler
  twill::InstrumentView& iv = ui.app.instrument();
  const int rec = iv.find_row("Record");
  CHECK(rec > 0);
  while (iv.selection() != rec) ui.tap(twill::kDown);
  ui.tap(twill::kA);
  CHECK(iv.recorder_open());
  CHECK(iv.recorder()->state() == twill::Recorder::State::Failed);
  CHECK(ui.platform.capture_opened == "(closed)");
  ui.tap(twill::kRight);  // explicitly select System default
  ui.tap(twill::kA);
  CHECK(ui.platform.capture_opened == "");
  CHECK(iv.find_row("Input") == 0);
  ui.tap(twill::kRight);  // nothing else to choose
  CHECK(ui.platform.capture_opened == "");
  CHECK(iv.recorder_open());
}

// A USB synth is often a MIDI input as well: while the recorder is open its keys don't play the
// track (only the synth being sampled), and once it's closed they do again.
void test_ui_recorder_midi_hushed() {
  UiDriver ui;
  ui.audio = true;
  ui.platform.inputs = {"USB Synth"};
  twill::Track t = ui.app.project().tracks[0];
  t.instrument = twill::InstrumentType::Sampler;
  t.sampler.sample = "samples/Factory/36 Kick.wav";
  ui.app.history().change_track(0, t);
  for (int i = 0; i < 5; ++i) ui.step(0);
  ui.app.show(twill::App::View::Instrument);
  ui.step(0);
  twill::InstrumentView& iv = ui.app.instrument();
  const int rec = iv.find_row("Record");
  CHECK(rec > 0);
  while (iv.selection() != rec) ui.tap(twill::kDown);
  ui.tap(twill::kA);
  CHECK(iv.recorder_open());
  auto& midi = ui.platform.fake_midi.in;
  midi.push_back(twill::MidiMessage{0x90, 60, 100});
  for (int i = 0; i < 4; ++i) ui.step(16);
  CHECK(ui.app.engine().active_voices() == 0);
  midi.push_back(twill::MidiMessage{0x80, 60, 0});
  ui.step(16);
  ui.app.show(twill::App::View::Mixer);  // puts the recorder away
  ui.step(0);
  CHECK(!iv.recorder_open());
  midi.push_back(twill::MidiMessage{0x90, 60, 100});
  for (int i = 0; i < 4; ++i) ui.step(16);
  CHECK(ui.app.engine().active_voices() > 0);
}

// No output device: the screen says so at the start, and again at Start, which then doesn't
// "play" a song whose clock (the audio) never runs.
void test_ui_no_sound_said() {
  UiDriver ui(true);
  CHECK(!ui.app.audio_ok());
  CHECK(ui.app.message_text() == twill::App::kNoSoundMessage);
  ui.app.message("something else");
  ui.tap(twill::kStart);
  CHECK(!ui.app.engine().playing());
  CHECK(ui.app.message_text() == twill::App::kNoSoundMessage);
  UiDriver fine;
  CHECK(fine.app.audio_ok() && fine.app.message_text() != twill::App::kNoSoundMessage);
}

// A default with nothing to record from: do not open the first alternative until explicitly chosen.
void test_ui_recorder_default_fails() {
  UiDriver ui;
  ui.platform.inputs = {"Felucca"};
  ui.platform.refuse = "";  // the default
  ui.app.show(twill::App::View::Instrument);
  ui.step(0);
  for (int i = 0; i < 3; ++i) ui.tap(twill::kRight);  // Kick: engine -> sampler
  twill::InstrumentView& iv = ui.app.instrument();
  const int rec = iv.find_row("Record");
  while (iv.selection() != rec) ui.tap(twill::kDown);
  ui.tap(twill::kA);
  CHECK(iv.recorder_open());
  CHECK(iv.recorder()->state() == twill::Recorder::State::Failed);
  CHECK(ui.platform.capture_opened == "(closed)");
  ui.tap(twill::kRight);
  CHECK(ui.platform.capture_opened == "(closed)");
  ui.tap(twill::kA);
  CHECK(ui.platform.capture_opened == "Felucca");
  CHECK(ui.app.setting("rec.input") == "Felucca");
  ui.tap(twill::kRight);  // choose default without touching current input
  CHECK(ui.platform.capture_opened == "Felucca");
  ui.tap(twill::kA);
  CHECK(iv.recorder_open() && iv.recorder()->state() == twill::Recorder::State::Failed);
  CHECK(ui.platform.capture_opened == "(closed)" && ui.app.setting("rec.input") == "Felucca");
}

// The recorder with the pointer: the picture is one big button (record, stop), and the rows act
// as the settings do: Keep, pressed when selected.
void test_ui_recorder_pointer() {
  RecorderUi ui;
  CHECK(ui.platform.portable_root_fd() >= 0);
  if (ui.platform.portable_root_fd() < 0) return;
  ui.platform.inputs = {"Test mic"};
  ui.app.set_setting("rec.start", "press");
  ui.app.show(twill::App::View::Instrument);
  ui.step(0);
  for (int i = 0; i < 3; ++i) ui.tap(twill::kRight);
  twill::InstrumentView& iv = ui.app.instrument();
  const std::string before = ui.app.project().tracks[0].sampler.sample;
  const int rec = iv.find_row("Record");
  ui.click(iv.row_rect(rec));
  ui.pause();
  ui.click(iv.row_rect(rec));
  CHECK(iv.recorder_open());
  ui.pause();
  ui.click(iv.picture_rect());
  CHECK(iv.recorder()->state() == twill::Recorder::State::Recording);
  for (int i = 0; i < 9600; ++i) ui.platform.capture_feed.push_back(0.3f * std::sin(float(i) * 0.05f));
  ui.step(0);
  ui.pause();
  ui.click(iv.picture_rect());
  CHECK(iv.recorder()->state() == twill::Recorder::State::Review);
  const int keep = iv.find_row("Keep WAV");
  CHECK(keep >= 0);
  if (keep < 0) return;
  ui.pause();
  ui.click(iv.row_rect(keep));
  ui.pause();
  if (iv.recorder_open() && !ui.app.capture_saving()) ui.click(iv.row_rect(keep));
  CHECK(finish_device_keep(ui));
  CHECK(ui.app.project().tracks[0].sampler.sample == before);  // Keep WAV is not Keep + assign
  const auto wav = ui.platform.recorded("samples/Recorded/Kick Input take.wav");
  std::string error;
  auto sample = twill::decode_sample(wav.data(), wav.size(), "pointer take", error);
  CHECK(wav.size() > 44 && sample && sample->frames > 0);
}

// The speakers card: recording from a mic while the song plays asks once; B stops the song.
void test_ui_recorder_speakers() {
  UiDriver ui;
  ui.audio = true;
  ui.platform.inputs = {"Built-in Microphone"};
  ui.app.show(twill::App::View::Instrument);
  ui.step(0);
  for (int i = 0; i < 3; ++i) ui.tap(twill::kRight);
  twill::InstrumentView& iv = ui.app.instrument();
  const int rec = iv.find_row("Record");
  while (iv.selection() != rec) ui.tap(twill::kDown);
  ui.tap(twill::kA);
  CHECK(iv.recorder_open());
  ui.tap(twill::kStart);
  ui.step(0);
  CHECK(ui.app.engine().playing());
  while (iv.selection() != 5) ui.tap(twill::kDown);  // the Record row
  ui.tap(twill::kA);
  CHECK(iv.recorder_warning());
  CHECK(iv.recorder()->state() == twill::Recorder::State::Ready);
  ui.tap(twill::kB);
  ui.step(0);
  CHECK(!iv.recorder_warning() && !ui.app.engine().playing());
  CHECK(iv.recorder()->state() == twill::Recorder::State::Listening);
  ui.tap(twill::kB);  // cancel
  ui.tap(twill::kStart);
  ui.step(0);
  ui.tap(twill::kA);  // once only: straight to listening
  CHECK(!iv.recorder_warning() && iv.recorder()->state() == twill::Recorder::State::Listening);
}

void test_ui_inspector_scrolls() {
  UiDriver ui;
  std::vector<twill::InspectorField> fields;
  for (int i = 0; i < 30; ++i)
    fields.push_back({"Preset " + std::to_string(i), [] { return std::string("press A"); }, nullptr});
  ui.app.open_inspector("Library", std::move(fields)); // long asset lists should not gain synthetic tabs
  ui.step(0);
  CHECK(ui.app.inspector_tab_count() == 0);
  CHECK(ui.app.inspector_scroll() == 0);
  ui.tap(twill::kUp);  // wraps to the last row, which scrolls into view
  CHECK(ui.app.inspector_scroll() > 0);
  ui.tap(twill::kDown);
  CHECK(ui.app.inspector_scroll() == 0);
}

void test_synth_categories_caps_and_macros() {
  using namespace twill;
  // 1. All 26 synth engines (24 Plaits + 2 native) belong to exactly one of the 5 synth categories with semantic labels.
  CHECK(PlaitsVoice::kNumEngines == 26);
  std::set<int> seen;
  for (int c = 0; c < kSynthCategoryCount; ++c) {
    const auto cat = SynthCategory(c);
    const auto& list = synth_category_engines(cat);
    CHECK(!list.empty());
    for (int eng : list) {
      CHECK(eng >= 0 && eng < PlaitsVoice::kNumEngines);
      CHECK(synth_engine_category(eng) == cat);
      CHECK(seen.insert(eng).second);
      for (ParamId pid : {kParamHarmonics, kParamTimbre, kParamMorph}) {
        const char* lbl = synth_param_label(eng, pid);
        CHECK(lbl && lbl[0] != '\0');
      }
    }
  }
  CHECK(int(seen.size()) == PlaitsVoice::kNumEngines);
  CHECK(synth_category_engines(SynthCategory::Analog).front() == 24);
  CHECK(synth_category_engines(SynthCategory::FmHarmonic).front() == 25);
  {
    const auto& fm_list = synth_category_engines(SynthCategory::FmHarmonic);
    CHECK(std::find(fm_list.begin(), fm_list.end(), 10) != fm_list.end());
    CHECK(std::string(synth_param_label(10, kParamHarmonics)) == "Ratio");
    CHECK(std::string(synth_param_label(10, kParamTimbre)) == "Index");
    CHECK(std::string(synth_param_label(10, kParamMorph)) == "Feedback");
  }

  // 2. All 24 factory collection voices have valid Mod Matrix macros, round-trip through save_sound,
  //    keep factory_voice_index recognition, and produce audible Macro 1 response in the audio engine.
  for (int set = 0; set < kFactoryCollectionCount; ++set) {
    for (int role = 0; role < kFactoryRoleCount; ++role) {
      Track t = factory_voice_track(set, role);
      CHECK_MSG(factory_voice_index(t) == set * kFactoryRoleCount + role, "set=%d role=%d", set, role);
      const unsigned mask = t.matrix.mask();
      CHECK((mask & (1u << MMacro1)) != 0 && (mask & (1u << MMacro2)) != 0);
      auto bytes = save_sound(t, t.name);
      CHECK_MSG(!bytes.empty(), "save_sound failed set=%d role=%d", set, role);
      Track loaded;
      std::string err;
      CHECK(load_sound(bytes.data(), bytes.size(), loaded, err));
      CHECK(loaded.matrix == t.matrix);
    }
  }

  // Real audio test: twisting Macro 1 on Bass changes rendered PCM audibly without clipping or silence.
  auto render_bass = [](float macro1) {
    Project p;
    p.tempo = 120;
    Track t = factory_voice_track(0, 1);  // Late Train Bass
    t.matrix.macro[0] = macro1;
    p.tracks.push_back(t);
    Clip& cl = p.add_clip(0, kTicksPerQuarter);
    Note n;
    n.id = cl.next_note_id++;
    n.start = 0;
    n.length = kTicksPerQuarter / 2;
    n.pitch = 40;
    n.velocity = 100;
    cl.notes.push_back(n);
    p.tracks[0].arrangement.push_back({0, cl.id, 0, kTicksPerQuarter});
    Engine e(16);
    e.submit(build_snapshot(p, 1, {}));
    e.play();
    std::vector<float> buf(2 * 12000, 0.f);
    e.render(buf.data(), 12000);
    return buf;
  };
  const auto bass_base = render_bass(0.f);
  const auto bass_bright = render_bass(0.9f);
  double diff_energy = 0, base_energy = 0;
  float peak = 0;
  for (size_t i = 0; i < bass_base.size(); ++i) {
    const double d = bass_bright[i] - bass_base[i];
    diff_energy += d * d;
    base_energy += double(bass_base[i]) * bass_base[i];
    peak = std::max(peak, std::abs(bass_bright[i]));
  }
  CHECK(base_energy > 1.0 && diff_energy > 0.5 && peak <= 1.05f);

  // 3. UI: categorized Engine picker (shoulder tabs), strict SOUND parameter counts, and 4-param Matrix tabs.
  UiDriver ui;
  ui.audio = true;
  ui.app.new_project();
  ui.app.show(App::View::Instrument);
  ui.app.set_track(1);  // Bass (Virtual analog, Macro-routed)
  ui.step(0);
  // Row 0 is Engine -> pressing A opens categorized Engine picker with shoulder tabs.
  CHECK(ui.app.instrument().selection() == 0);
  ui.tap(kA);
  CHECK(ui.app.inspector_open() && ui.app.inspector_title() == "Engine");
  CHECK(ui.app.inspector_tab_count() == kSynthCategoryCount + 2);  // 5 synth cats + Sampler + External
  ui.tap(kR2);  // switch to FM & Harm tab
  CHECK(ui.app.inspector_tab() == 1);
  ui.tap(kA);   // pick first FM & Harm engine (4-op FM, engine 25)
  CHECK(!ui.app.inspector_open());
  CHECK(ui.app.project().tracks[1].instrument == InstrumentType::Macro &&
        ui.app.project().tracks[1].macro.engine == 25);
  // Semantic oscillator labels update to 4-op FM (Algorithm / Mod index / Ratio / FB).
  CHECK(ui.app.instrument().find_row("Algorithm") >= 0);
  CHECK(ui.app.instrument().find_row("Mod index") >= 0);
  CHECK(ui.app.instrument().find_row("Ratio / FB") >= 0);
  // Compact SOUND layout: no empty legacy Modulator rows cluttering the list.
  CHECK(ui.app.instrument().find_row("Modulator 1") == -1);
  // MatrixView: ENV 1..2 and LFO 1..3 wrap at 4 rows; MACRO wraps at 4 rows; MATRIX stays 8 routes.
  ui.tap(kA, kL);  // open Mod Matrix (page 0)
  ui.tap(kL);      // page 1: AMP (4 rows)
  ui.tap(kDown, 0, 4);  // wraps cleanly back to row 0 (Attack)
  ui.tap(kL, 0, 3);     // page 4: LFO 1 (4 rows)
  ui.tap(kDown, 0, 3);  // row 3: Fade in
  const float fade_before = ui.app.project().tracks[1].matrix.lfo[0].fade;
  ui.tap(kRight);
  CHECK(ui.app.project().tracks[1].matrix.lfo[0].fade > fade_before);
  ui.tap(kB);
  ui.tap(kB);
}

void test_s1_four_macros_and_sound_tabs() {
  using namespace twill;

  // 1. MMTX v1/v2 backward-compatible serialization.
  auto mmtx_version = [](const std::vector<uint8_t>& bytes) -> uint16_t {
    for (size_t i = 0; i + 10 <= bytes.size(); ++i) {
      if (bytes[i] == 'M' && bytes[i + 1] == 'M' && bytes[i + 2] == 'T' && bytes[i + 3] == 'X') {
        return uint16_t(bytes[i + 8] | (bytes[i + 9] << 8));
      }
    }
    return 0;
  };
  {
    Track v1;
    v1.instrument = InstrumentType::Macro;
    v1.matrix.routes[0] = {MMacro1, kParamCutoff, 0.25f, false};
    v1.matrix.routes[1] = {MMacro2, kParamTimbre, 0.30f, false};
    v1.matrix.macro[0] = 0.2f;
    v1.matrix.macro[1] = -0.1f;
    CHECK(!v1.matrix.uses_extended_macros());
    auto bytes = save_sound(v1, "v1_test");
    CHECK(!bytes.empty());
    CHECK(mmtx_version(bytes) == 1);
    Track loaded;
    std::string err;
    CHECK(load_sound(bytes.data(), bytes.size(), loaded, err));
    CHECK(loaded.matrix == v1.matrix);
  }
  {
    Track v2;
    v2.instrument = InstrumentType::Macro;
    v2.matrix.routes[0] = {MMacro1, kParamCutoff, 0.25f, false};
    v2.matrix.routes[1] = {MMacro2, kParamTimbre, 0.30f, false};
    v2.matrix.routes[2] = {MMacro3, kParamResonance, 0.40f, false};
    v2.matrix.routes[3] = {MMacro4, kParamDrive, 0.35f, false};
    v2.matrix.macro = {0.1f, -0.2f, 0.45f, -0.35f};
    v2.matrix.names[2] = "Motion";
    v2.matrix.names[3] = "Grit";
    CHECK(v2.matrix.uses_extended_macros());
    auto bytes = save_sound(v2, "v2_test");
    CHECK(!bytes.empty());
    CHECK(mmtx_version(bytes) == 2);
    Track loaded;
    std::string err;
    CHECK(load_sound(bytes.data(), bytes.size(), loaded, err));
    CHECK(loaded.matrix == v2.matrix);
    CHECK(loaded.matrix.names[2] == "Motion" && loaded.matrix.names[3] == "Grit");
    CHECK(std::abs(loaded.matrix.macro[2] - 0.45f) < 1e-5f);
    CHECK(std::abs(loaded.matrix.macro[3] - (-0.35f)) < 1e-5f);
  }
  for (int set = 0; set < kFactoryCollectionCount; ++set) {
    for (int role = 0; role < kFactoryRoleCount; ++role) {
      Track t = factory_voice_track(set, role);
      const unsigned mask = t.matrix.mask();
      CHECK_MSG((mask & (1u << MMacro1)) != 0 && (mask & (1u << MMacro2)) != 0 &&
                    (mask & (1u << MMacro3)) != 0 && (mask & (1u << MMacro4)) != 0,
                "set=%d role=%d", set, role);
      auto bytes = save_sound(t, t.name);
      CHECK_MSG(!bytes.empty(), "save_sound failed set=%d role=%d", set, role);
      Track loaded;
      std::string err;
      CHECK(load_sound(bytes.data(), bytes.size(), loaded, err));
      CHECK(loaded.matrix == t.matrix);
    }
  }

  // 2. 4-Macro DSP response & headroom safety.
  auto render_bass_macros = [](std::array<float, kMatrixMacros> macros) {
    Project p;
    p.tempo = 120;
    Track t = factory_voice_track(0, 1);  // Late Train Bass
    t.matrix.macro = macros;
    p.tracks.push_back(t);
    Clip& cl = p.add_clip(0, kTicksPerQuarter);
    Note n;
    n.id = cl.next_note_id++;
    n.start = 0;
    n.length = kTicksPerQuarter / 2;
    n.pitch = 40;
    n.velocity = 100;
    cl.notes.push_back(n);
    p.tracks[0].arrangement.push_back({0, cl.id, 0, kTicksPerQuarter});
    Engine e(16);
    e.submit(build_snapshot(p, 1, {}));
    e.play();
    std::vector<float> buf(2 * 12000, 0.f);
    e.render(buf.data(), 12000);
    return buf;
  };
  const auto bass_base = render_bass_macros({0.f, 0.f, 0.f, 0.f});
  const auto bass_all = render_bass_macros({0.8f, 0.8f, 0.8f, 0.8f});
  const auto bass_m3 = render_bass_macros({0.f, 0.f, 0.9f, 0.f});
  double diff_all = 0, diff_m3 = 0;
  float peak_all = 0;
  bool finite_all = true;
  for (size_t i = 0; i < bass_base.size(); ++i) {
    if (!std::isfinite(bass_all[i])) finite_all = false;
    const double da = bass_all[i] - bass_base[i];
    const double dm = bass_m3[i] - bass_base[i];
    diff_all += da * da;
    diff_m3 += dm * dm;
    peak_all = std::max(peak_all, std::abs(bass_all[i]));
  }
  CHECK(finite_all && diff_all > 0.5 && peak_all <= 1.1f);
  CHECK(diff_m3 > 0.01);

  // 3. SOUND 5-tab zero-scroll navigation & non-collision.
  UiDriver ui;
  ui.audio = true;
  ui.app.new_project();
  ui.app.show(App::View::Instrument);
  ui.app.set_track(1);  // Bass (Synth)
  ui.step(0);
  auto& iv = ui.app.instrument();
  CHECK(iv.sound_page() == InstrumentView::SoundPage::Main);
  ui.tap(kR);
  CHECK(iv.sound_page() == InstrumentView::SoundPage::Macro);
  ui.tap(kR);
  CHECK(iv.sound_page() == InstrumentView::SoundPage::Filter);
  ui.tap(kR);
  CHECK(iv.sound_page() == InstrumentView::SoundPage::Env);
  ui.tap(kR);
  CHECK(iv.sound_page() == InstrumentView::SoundPage::Track);
  ui.tap(kR);
  CHECK(iv.sound_page() == InstrumentView::SoundPage::Main);
  ui.tap(kL);
  CHECK(iv.sound_page() == InstrumentView::SoundPage::Track);
  ui.tap(kR);
  CHECK(iv.sound_page() == InstrumentView::SoundPage::Main);
  // Chord R + Right must not switch sound_page().
  ui.tap(kRight, kR);
  CHECK(iv.sound_page() == InstrumentView::SoundPage::Main);
  // Chord L + A still opens Mod Matrix and does not switch sound_page().
  ui.tap(kA, kL);
  CHECK(iv.sound_page() == InstrumentView::SoundPage::Main);
  // Switch to MACRO tab (kL x 7), adjust M1, move down 3x to M4, adjust M4.
  ui.tap(kL, 0, 7);
  ui.tap(kRight);
  ui.tap(kDown, 0, 3);
  ui.tap(kRight);
  CHECK(ui.app.project().tracks[1].matrix.macro[3] > 0.f);
  // Pointer bounds check on MatrixView page 7 (MACRO) rows y = 6..9.
  const Rect content = ui.app.content_rect();
  ui.click(content.x + content.w / 2, content.y + content.h * 7 / 13);
  ui.click(content.x + content.w / 2, content.y + content.h * 9 / 13);
  ui.tap(kRight);
  ui.tap(kA);
  for (float m : ui.app.project().tracks[1].matrix.macro) {
    CHECK(std::isfinite(m) && m >= -1.f && m <= 1.f);
  }
  ui.tap(kB);

  // 4. PLAY Stick Preset + PerformanceMapping round-trip.
  Project p;
  CHECK(p.performance_axes.target(0) == PerformanceTarget::Macro1);
  CHECK(p.performance_axes.assign(1, PerformanceTarget::Macro2));
  CHECK(p.performance_axes.assign(2, PerformanceTarget::Macro3));
  CHECK(p.performance_axes.assign(3, PerformanceTarget::Macro4));
  auto pbytes = save_project(p);
  CHECK(!pbytes.empty());
  Project loaded_p;
  std::string perr;
  CHECK(load_project(pbytes.data(), pbytes.size(), loaded_p, perr));
  CHECK(loaded_p.performance_axes.target(0) == PerformanceTarget::Macro1);
  CHECK(loaded_p.performance_axes.target(1) == PerformanceTarget::Macro2);
  CHECK(loaded_p.performance_axes.target(2) == PerformanceTarget::Macro3);
  CHECK(loaded_p.performance_axes.target(3) == PerformanceTarget::Macro4);

  NullPlatform sp;
  Canvas sc;
  sc.resize(1024, 768);
  App sapp(sp, true);
  CHECK(sapp.start());
  auto sframe = [&](uint32_t keys, float lx = 0.f) {
    sp.set_held(keys);
    sp.advance_ms(16);
    InputState st{};
    sp.poll_input(st);
    st.stick_source = 1;
    st.stick_axis_mask = (1u << kStickLX) | (1u << kStickLY);
    st.stick_axes[kStickLX] = lx;
    st.stick_axes[kStickLY] = 0.f;
    std::vector<float> pcm(2 * 256);
    sapp.engine().render(pcm.data(), 256);
    sapp.frame(st, sc);
    sapp.engine().render(pcm.data(), 256);
  };
  auto stap = [&](uint32_t key, uint32_t mod = 0) {
    if (mod) sframe(mod);
    sframe(key | mod);
    sframe(mod);
    sframe(0);
  };
  sframe(0);
  sapp.new_project();
  sapp.show(App::View::Session);
  sframe(0);
  stap(kRight);   // select Track 1 (Bass)
  stap(kY, kL);   // enter PLAY
  stap(kB, kL);  // toggle Control layer
  stap(kX);      // open Stick map
  CHECK(sapp.inspector_open() && sapp.inspector_title() == "Stick map");
  CHECK(!sapp.inspector_fields().empty() && sapp.inspector_fields()[0].label == "Stick preset");
  CHECK(sapp.inspector_fields()[0].value() == "Expr + 2M");
  stap(kA);      // toggle to 4 Macros
  CHECK(sapp.project().performance_axes.target(0) == PerformanceTarget::Macro1);
  CHECK(sapp.project().performance_axes.target(1) == PerformanceTarget::Macro2);
  CHECK(sapp.project().performance_axes.target(2) == PerformanceTarget::Macro3);
  CHECK(sapp.project().performance_axes.target(3) == PerformanceTarget::Macro4);
  CHECK(sapp.inspector_fields()[0].value() == "4 Macros");
  stap(kB);      // close Stick map
  stap(kB, kL);  // return to PLAY pads layer
  sframe(0, 0.f);
  for (int i = 0; i < 6; ++i) sframe(0, 0.8f);
  sframe(kL | kR, 0.8f);
  sframe(0, 0.f);
  CHECK(sapp.project().tracks[1].matrix.macro[0] > 0.2f);
  sapp.history().undo();
  CHECK(sapp.project().tracks[1].matrix.macro[0] == 0.f);
  sapp.stop();
}

void test_s2_stereo_lp24_kit_fx_and_collections() {
  using namespace twill;
  constexpr double kSr = 48000.0;
  constexpr int kFrames = 12000;

  auto render_track = [](const Track& t, uint8_t pitch, const SampleResolver& samples = nullptr, int frames = kFrames) {
    Project p;
    p.tempo = 120;
    p.tracks.push_back(t);
    Clip& cl = p.add_clip(0, kTicksPerQuarter);
    Note n;
    n.id = cl.next_note_id++;
    n.start = 0;
    n.length = kTicksPerQuarter / 2;
    n.pitch = pitch;
    n.velocity = 110;
    cl.notes.push_back(n);
    p.tracks[0].arrangement.push_back({0, cl.id, 0, kTicksPerQuarter});
    Engine e(16);
    e.submit(build_snapshot(p, 1, 1, samples));
    e.play();
    std::vector<float> buf(size_t(2 * frames), 0.f);
    e.render(buf.data(), frames);
    return buf;
  };

  auto energy_stats = [&](const std::vector<float>& buf) {
    double side = 0.0, mid = 0.0, total = 0.0, hf = 0.0;
    float max_diff = 0.f;
    size_t frames = buf.size() / 2;
    float prev_m = 0.f;
    for (size_t i = 0; i < frames; ++i) {
      float l = buf[i * 2];
      float r = buf[i * 2 + 1];
      float d = l - r;
      float m = (l + r) * 0.5f;
      side += double(d) * d;
      mid += double(m) * m;
      total += double(l) * l + double(r) * r;
      max_diff = std::max(max_diff, std::abs(d));
      if (i > 0) {
        float dm = m - prev_m;
        hf += double(dm) * dm;
      }
      prev_m = m;
    }
    struct Stats { double side; double mid; double total; double hf_ratio; float max_diff; };
    return Stats{side, mid, total, total > 1e-12 ? hf / total : 0.0, max_diff};
  };

  // 1) Stereo & Wide synth output
  {
    Track base;
    base.instrument = InstrumentType::Macro;
    base.macro.engine = 8;  // Virtual analog
    base.tone.filter = FilterType::Off;
    base.tone.amp_mode = 1;
    base.tone.sustain = 1.f;
    base.level = 1.0f;

    base.macro.output = MacroOutput::Main;
    auto st_main = energy_stats(render_track(base, 60, nullptr));
    CHECK(st_main.max_diff < 1e-5f);
    CHECK(st_main.mid > 0.5);

    base.macro.output = MacroOutput::Stereo;
    auto st_stereo = energy_stats(render_track(base, 60, nullptr));
    CHECK(st_stereo.side > 0.05);
    CHECK(st_stereo.mid > 0.5);

    base.macro.output = MacroOutput::Wide;
    auto st_wide = energy_stats(render_track(base, 60, nullptr));
    CHECK(st_wide.side > 0.05);
    CHECK(st_wide.mid > 0.5);

    std::vector<uint8_t> bytes = save_sound(base, "Wide");
    CHECK(!bytes.empty());
    Track restored;
    std::string err;
    CHECK_MSG(load_sound(bytes.data(), bytes.size(), restored, err), "%s", err.c_str());
    CHECK(restored.macro.output == MacroOutput::Wide);
  }

  // 2) 24 dB/oct LowPass24 filter
  {
    Track lp12;
    lp12.instrument = InstrumentType::Macro;
    lp12.macro.engine = 8;  // Virtual analog
    lp12.tone.filter = FilterType::LowPass;
    lp12.tone.cutoff = 0.35f;
    lp12.tone.resonance = 0.2f;
    lp12.tone.amp_mode = 1;
    lp12.tone.sustain = 1.f;
    lp12.level = 1.0f;

    Track lp24 = lp12;
    lp24.tone.filter = FilterType::LowPass24;

    auto st12 = energy_stats(render_track(lp12, 48, nullptr));
    auto st24 = energy_stats(render_track(lp24, 48, nullptr));
    CHECK(st12.total > 0.05);
    CHECK(st24.total > 0.05);
    CHECK(st24.hf_ratio < st12.hf_ratio);

    std::vector<uint8_t> bytes = save_sound(lp24, "LP24");
    Track restored;
    std::string err;
    CHECK_MSG(load_sound(bytes.data(), bytes.size(), restored, err), "%s", err.c_str());
    CHECK(restored.tone.filter == FilterType::LowPass24);
  }

  // 3) Kit per-slot DJ Filter, Drive, Start & optional KTFX chunk
  {
    auto has_ktfx = [](const std::vector<uint8_t>& b) {
      const char tag[] = "KTFX";
      return std::search(b.begin(), b.end(), tag, tag + 4) != b.end();
    };

    Track kit_default;
    kit_default.instrument = InstrumentType::Sampler;
    kit_default.sampler.mode = SamplerMode::Kit;
    kit_default.level = 1.0f;
    kit_default.sampler.kit[0].sample = "samples/test_drum.wav";

    std::vector<uint8_t> def_bytes = save_sound(kit_default, "KitDef");
    CHECK(!def_bytes.empty());
    CHECK(!has_ktfx(def_bytes));

    Track kit_fx = kit_default;
    kit_fx.sampler.kit[0].filter = -0.55f;
    kit_fx.sampler.kit[0].drive = 0.5f;
    kit_fx.sampler.kit[0].start = 0.2f;
    std::vector<uint8_t> fx_bytes = save_sound(kit_fx, "KitFx");
    CHECK(has_ktfx(fx_bytes));
    Track kit_restored;
    std::string err;
    CHECK_MSG(load_sound(fx_bytes.data(), fx_bytes.size(), kit_restored, err), "%s", err.c_str());
    CHECK(std::abs(kit_restored.sampler.kit[0].filter - (-0.55f)) < 1e-6f);
    CHECK(std::abs(kit_restored.sampler.kit[0].drive - 0.5f) < 1e-6f);
    CHECK(std::abs(kit_restored.sampler.kit[0].start - 0.2f) < 1e-6f);

    // Synthetic broadband sample (mixed low + high sine with decay envelope)
    auto drum_sample = std::make_shared<SampleData>();
    drum_sample->source_rate = 48000;
    std::vector<float> pcm(24000, 0.f);
    for (size_t i = 0; i < pcm.size(); ++i) {
      double t = double(i) / kSr;
      double env = std::exp(-t * 4.0);
      pcm[i] = float(env * (0.45 * std::sin(2.0 * 3.14159265358979 * 110.0 * t) +
                            0.45 * std::sin(2.0 * 3.14159265358979 * 3600.0 * t)));
    }
    drum_sample->set_from_float(pcm, 1);
    SampleResolver samples = [&drum_sample](const std::string& path) -> const SampleData* {
      return path == "samples/test_drum.wav" ? drum_sample.get() : nullptr;
    };

    auto render_kit = [&](float filter, float drive, float start) {
      Track kt = kit_default;
      kt.sampler.kit[0].filter = filter;
      kt.sampler.kit[0].drive = drive;
      kt.sampler.kit[0].start = start;
      auto buf = render_track(kt, uint8_t(kKitFirstNote), samples, kFrames);
      float peak = 0.f;
      for (float v : buf) {
        CHECK(std::isfinite(v));
        peak = std::max(peak, std::abs(v));
      }
      CHECK(peak <= 1.2f);
      return buf;
    };

    auto diff_energy = [](const std::vector<float>& a, const std::vector<float>& b) {
      double sum = 0.0;
      for (size_t i = 0; i < a.size(); ++i) {
        double d = double(a[i]) - double(b[i]);
        sum += d * d;
      }
      return sum;
    };

    auto buf_def = render_kit(0.f, 0.f, 0.f);
    auto buf_lp = render_kit(-0.6f, 0.f, 0.f);
    auto buf_hp = render_kit(0.6f, 0.f, 0.f);
    auto buf_drv = render_kit(0.f, 0.7f, 0.f);
    auto buf_st = render_kit(0.f, 0.f, 0.3f);

    auto s_def = energy_stats(buf_def);
    auto s_lp = energy_stats(buf_lp);
    auto s_hp = energy_stats(buf_hp);
    CHECK(s_lp.hf_ratio < s_def.hf_ratio);
    CHECK(s_hp.hf_ratio > s_def.hf_ratio);
    CHECK(diff_energy(buf_def, buf_drv) > 0.01);
    CHECK(diff_energy(buf_def, buf_st) > 0.01);
  }

  // 4) 5 Factory Collections (40 voices + Demo scores)
  {
    CHECK(kFactoryCollectionCount == 5);
    for (int set = 0; set < kFactoryCollectionCount; ++set) {
      SessionFileLayout layout;
      Project demo = factory_collection(set, true, layout);
      CHECK(demo.tracks.size() == size_t(kFactoryRoleCount));
      CHECK(!demo.clips.empty());

      std::vector<uint8_t> bytes = save_project(demo, &layout);
      CHECK(!bytes.empty());
      Project back;
      SessionFileLayout back_layout;
      std::string err;
      CHECK_MSG(load_project(bytes.data(), bytes.size(), back, err, &back_layout), "%s", err.c_str());

      for (int role = 0; role < kFactoryRoleCount; ++role) {
        CHECK(factory_voice_index(demo.tracks[size_t(role)]) == set * kFactoryRoleCount + role);
      }
    }
  }
}

void test_s3_duck_and_creative_insert_fx() {
  using namespace twill;
  constexpr double kSr = 48000.0;
  constexpr int kFrames = 4096;

  auto has_ifx2 = [](const std::vector<uint8_t>& b) {
    const char tag[] = "IFX2";
    return std::search(b.begin(), b.end(), tag, tag + 4) != b.end();
  };

  // 1) IFX2 serialization & legacy byte-compat
  {
    Project legacy = make_project();
    while (legacy.tracks.size() < 2) legacy.tracks.emplace_back();
    legacy.tracks[0].insert_fx.type = InsertFxType::EQ;
    legacy.tracks[0].insert_fx.low_db = 3.f;
    legacy.tracks[1].insert_fx.type = InsertFxType::Compressor;
    legacy.tracks[1].insert_fx.threshold_db = -12.f;
    legacy.tracks[1].insert_fx.ratio = 4.f;
    legacy.group_inserts[0].type = InsertFxType::BusComp;
    legacy.group_inserts[0].bus_comp = 50;
    legacy.group_inserts[0].bus_attack = 2;
    auto legacy_bytes = save_project(legacy);
    CHECK(!legacy_bytes.empty());
    CHECK(!has_ifx2(legacy_bytes));

    // BusComp on a track is STILL rejected by valid_insert_fx.
    Project bad_bus = make_project();
    bad_bus.tracks[0].insert_fx.type = InsertFxType::BusComp;
    bad_bus.tracks[0].insert_fx.bus_comp = 40;
    CHECK(!valid_insert_fx(bad_bus));

    Project creative = make_project();
    while (creative.tracks.size() < 2) creative.tracks.emplace_back();

    InsertFxSettings duck;
    duck.type = InsertFxType::Duck;
    duck.fx_mode = 2;
    duck.fx_a = 0.8f;
    duck.fx_b = 0.3f;
    duck.fx_c = -0.25f;
    duck.fx_mix = 0.9f;
    creative.tracks[0].insert_fx = duck;

    InsertFxSettings lofi;
    lofi.type = InsertFxType::LoFi;
    lofi.fx_mode = 1;
    lofi.fx_a = 0.6f;
    lofi.fx_b = 0.4f;
    lofi.fx_c = 0.2f;
    lofi.fx_mix = 0.75f;
    creative.tracks[1].insert_fx = lofi;

    InsertFxSettings sat;
    sat.type = InsertFxType::Saturator;
    sat.fx_mode = 2;
    sat.fx_a = 0.7f;
    sat.fx_b = 0.35f;
    sat.fx_c = -0.1f;
    sat.fx_mix = 0.85f;
    creative.group_inserts[0] = sat;

    InsertFxSettings mod;
    mod.type = InsertFxType::ModFx;
    mod.fx_mode = 1;
    mod.fx_a = 0.55f;
    mod.fx_b = 0.65f;
    mod.fx_c = 0.15f;
    mod.fx_mix = 0.5f;
    creative.group_inserts[1] = mod;

    InsertFxSettings df;
    df.type = InsertFxType::DualFilter;
    df.fx_mode = 0;
    df.fx_a = 0.3f;
    df.fx_b = 0.7f;
    df.fx_c = 0.4f;
    df.fx_mix = 1.f;
    creative.master_insert = df;

    CHECK(valid_insert_fx(creative));
    auto bytes = save_project(creative);
    CHECK(!bytes.empty());
    CHECK(has_ifx2(bytes));

    Project loaded;
    std::string err;
    CHECK_MSG(load_project(bytes.data(), bytes.size(), loaded, err), "%s", err.c_str());
    CHECK(loaded.tracks[0].insert_fx == duck);
    CHECK(loaded.tracks[1].insert_fx == lofi);
    CHECK(loaded.group_inserts[0] == sat);
    CHECK(loaded.group_inserts[1] == mod);
    CHECK(loaded.master_insert == df);
  }

  // 2) Duck DSP (Kick trigger & 1/4 Beat) + Gain Reduction meter
  {
    InsertFxSettings duck;
    duck.type = InsertFxType::Duck;
    duck.fx_mode = 2;  // Kick
    duck.fx_a = 0.8f;
    duck.fx_b = 0.3f;
    InsertProcessor proc;
    proc.adopt(prepare_insert(duck), true);

    std::vector<float> buf(size_t(2 * 256), 0.5f);
    proc.process(buf.data(), 256, InsertContext{-1.0, false});
    CHECK(proc.gain_reduction_db() < 0.1f);
    CHECK(std::abs(buf[0] - 0.5f) < 1e-4f);

    std::fill(buf.begin(), buf.end(), 0.5f);
    proc.process(buf.data(), 256, InsertContext{-1.0, true});
    CHECK(buf[0] < 0.2f);
    const float gr_peak = proc.gain_reduction_db();
    CHECK(gr_peak > 6.f);

    for (int b = 0; b < 60; ++b) {
      std::fill(buf.begin(), buf.end(), 0.5f);
      proc.process(buf.data(), 256, InsertContext{-1.0, false});
    }
    CHECK(proc.gain_reduction_db() < gr_peak);

    // 1/4 Beat mode: wraps from 0.95 to 0.02
    InsertFxSettings duck_beat = duck;
    duck_beat.fx_mode = 0;
    InsertProcessor beat_proc;
    beat_proc.adopt(prepare_insert(duck_beat), true);
    std::fill(buf.begin(), buf.end(), 0.5f);
    beat_proc.process(buf.data(), 256, InsertContext{0.95, false});
    std::fill(buf.begin(), buf.end(), 0.5f);
    beat_proc.process(buf.data(), 256, InsertContext{0.02, false});
    CHECK(buf[0] < 0.2f);
    CHECK(beat_proc.gain_reduction_db() > 6.f);
  }

  // 3) LoFi, Saturator (Tape/Tube/Fold), ModFx (Chorus/Phaser/Flanger), DualFilter DSP
  {
    std::vector<float> dry(size_t(2 * kFrames));
    for (int i = 0; i < kFrames; ++i) {
      double t = double(i) / kSr;
      float s = float(0.28 * std::sin(2.0 * 3.14159265358979 * 220.0 * t) +
                      0.22 * std::sin(2.0 * 3.14159265358979 * 554.37 * t) +
                      0.18 * std::sin(2.0 * 3.14159265358979 * 1318.5 * t));
      dry[size_t(2 * i)] = s;
      dry[size_t(2 * i + 1)] = s * 0.85f;
    }

    struct Case {
      InsertFxType type;
      uint8_t mode;
      float a, b, c;
    };
    const Case cases[] = {
        {InsertFxType::LoFi, 0, 0.7f, 0.6f, 0.2f},
        {InsertFxType::Saturator, 0, 0.75f, 0.5f, 0.f},
        {InsertFxType::Saturator, 1, 0.75f, 0.5f, 0.f},
        {InsertFxType::Saturator, 2, 0.75f, 0.5f, 0.f},
        {InsertFxType::ModFx, 0, 0.6f, 0.7f, 0.2f},
        {InsertFxType::ModFx, 1, 0.6f, 0.7f, 0.2f},
        {InsertFxType::ModFx, 2, 0.6f, 0.7f, 0.2f},
        {InsertFxType::DualFilter, 0, 0.35f, 0.65f, 0.4f},
    };

    for (const Case& tc : cases) {
      InsertFxSettings s;
      s.type = tc.type;
      s.fx_mode = tc.mode;
      s.fx_a = tc.a;
      s.fx_b = tc.b;
      s.fx_c = tc.c;
      s.fx_mix = 1.f;

      std::vector<float> wet = dry;
      InsertProcessor proc;
      proc.adopt(prepare_insert(s), true);
      proc.process(wet.data(), kFrames, InsertContext{});

      float peak = 0.f;
      double diff_energy = 0.0;
      for (size_t i = 0; i < wet.size(); ++i) {
        CHECK(std::isfinite(wet[i]));
        peak = std::max(peak, std::abs(wet[i]));
        double d = double(wet[i]) - double(dry[i]);
        diff_energy += d * d;
      }
      CHECK(peak <= 1.5f);
      CHECK(diff_energy > 0.01);

      s.bypass = true;
      std::vector<float> byp = dry;
      InsertProcessor byp_proc;
      byp_proc.adopt(prepare_insert(s), true);
      byp_proc.process(byp.data(), kFrames, InsertContext{});
      CHECK(std::memcmp(byp.data(), dry.data(), dry.size() * sizeof(float)) == 0);
    }
  }
}

void test_startup_hub() {
  using namespace twill;
  UiDriver ui;
  // Seed two saved projects in projects/.
  const auto bytes = save_project(ui.app.project());
  ui.platform.write_file("projects/Alpha Beat.twill", bytes);
  ui.platform.write_file("projects/Beta Pad.twill", bytes);

  // Open Startup Hub from Main Menu (Menu / X -> Startup).
  ui.tap(kMenu);
  CHECK(ui.go_to_row("Startup"));
  ui.tap(kA);
  CHECK(ui.app.startup_open());
  CHECK(ui.app.startup_tab() == 0);
  CHECK(ui.app.startup_project_count() == 2);

  // Switch tabs with L1 / R1 and L2 / R2.
  ui.tap(kR);
  CHECK(ui.app.startup_tab() == 1);
  // Duplicate first saved project with Y.
  ui.tap(kY);
  CHECK(ui.app.startup_project_count() == 3);

  // Switch to NEW tab with R1 and toggle Demo/Starter with Right.
  ui.tap(kR);
  CHECK(ui.app.startup_tab() == 2);
  ui.tap(kRight);

  // Switch back to HOME with L2 + L2, press B to resume workspace.
  ui.tap(kL2);
  ui.tap(kL2);
  CHECK(ui.app.startup_tab() == 0);
  ui.tap(kB);
  CHECK(!ui.app.startup_open());
}

void test_ui_menu_tabs() {
  using namespace twill;
  UiDriver ui;
  auto show = [&](int n) {
    InspectorField heading{"Basics", nullptr, nullptr};
    heading.heading = true;
    std::vector<InspectorField> fields{heading};
    for (int i = 0; i < n; ++i) {
      fields.push_back({"Option " + std::to_string(i), [] { return std::string(""); }, [](int, bool) {}});
      fields.back().menu_group = i < 6 ? "Clip" : "Track";
    }
    ui.app.open_inspector("Test menu", std::move(fields));
    ui.step(0);
  };
  show(10);
  CHECK(ui.app.inspector_tab_count() == 0);  // ten actual rows, not eleven with the heading
  ui.tap(kB);
  show(11);
  CHECK(ui.app.inspector_tab_count() == 2 && ui.app.inspector_tab() == 0);
  ui.tap(kDown);
  CHECK(ui.app.inspector_selection() == 2);
  ui.tap(kR2);
  CHECK(ui.app.inspector_tab() == 1 && ui.app.view() == App::View::Arrangement);
  CHECK(ui.app.inspector_selection() == 7 && ui.app.inspector_row_rect(2).w == 0);
  ui.tap(kDown);
  CHECK(ui.app.inspector_selection() == 8);
  ui.tap(kL2);
  CHECK(ui.app.inspector_tab() == 0 && ui.app.inspector_selection() == 2);
  ui.tap(kR2);
  CHECK(ui.app.inspector_selection() == 8);
  // L1 / R1 taps also switch menu tabs; R1+Right coarse-adjust chord must NOT switch tabs.
  ui.tap(kL);
  CHECK(ui.app.inspector_tab() == 0 && ui.app.inspector_selection() == 2);
  ui.tap(kR);
  CHECK(ui.app.inspector_tab() == 1 && ui.app.inspector_selection() == 8);
  ui.step(kR);
  ui.step(kR | kRight);
  ui.step(kR);
  ui.step(0);
  CHECK(ui.app.inspector_tab() == 1 && ui.app.inspector_selection() == 8);
  ui.tap(kB);
  ui.tap(kR2);
  CHECK(!ui.app.inspector_open() && ui.app.view() == App::View::PianoRoll);
  ui.tap(kR2);
  CHECK(ui.app.view() == App::View::Instrument);
  ui.tap(kX);
  CHECK(ui.app.inspector_title() == "Sound actions");
  CHECK(ui.app.inspector_fields().size() >= 4 && ui.app.inspector_fields()[0].label == "Change sound");
  CHECK(ui.go_to_row("Track settings"));
  ui.tap(kA);
  CHECK(ui.app.inspector_title() == ui.app.project().tracks[size_t(ui.app.track())].name);
  CHECK(ui.go_to_row("Position"));
  ui.tap(kRight);
  CHECK(ui.app.track() == 1);
  CHECK(ui.app.inspector_fields()[size_t(ui.app.inspector_selection())].label == "Position");
  ui.tap(kB);
  CHECK(ui.app.inspector_title() == "Sound actions");
  CHECK(ui.app.inspector_fields()[size_t(ui.app.inspector_selection())].label == "Track settings");
  ui.tap(kA);  // reopen from the same Sound action
  CHECK(ui.go_to_row("Name"));
  const auto track_name = ui.app.project().tracks[size_t(ui.app.track())].name;
  ui.tap(kA);
  CHECK(!ui.app.inspector_open());
  ui.tap(kX); // change the name draft, then cancel
  ui.tap(kB);
  CHECK(ui.app.inspector_title() == track_name);
  CHECK(ui.app.project().tracks[size_t(ui.app.track())].name == track_name);
  ui.tap(kB);
  CHECK(ui.app.inspector_title() == "Sound actions");
  CHECK(ui.app.inspector_fields()[size_t(ui.app.inspector_selection())].label == "Track settings");
}

void test_bus_comp_dsp() {
  using namespace twill;
  InsertFxSettings s;
  s.type = InsertFxType::BusComp; s.bus_comp = 100; s.bus_attack = 0;
  // At steady state the *input-referred* 3:1 characteristic, including the
  // 6 dB knee. Both outputs must receive the same attenuation on the same frame.
  const auto db = [](float x) { return 20.f * std::log10(x); };
  for (float over : {-12.f, -3.f, -2.f, 0.f, 1.f, 2.f, 3.f, 12.f, 24.f, 36.f}) {
    const float peak = std::pow(10.f, (over-36.f)/20.f);
    std::vector<float> a(2*32000);
    for (size_t i=0; i<a.size(); i+=2) { a[i] = -.25f*peak; a[i+1] = peak; }
    InsertProcessor proc;
    proc.adopt(prepare_insert(s), true); proc.process(a.data(), int(a.size()/2));
    const float want = over <= -3 ? 0 : over >= 3 ? over*2.f/3 : (over+3)*(over+3)/18.f;
    CHECK(std::abs(-db(a.back()/peak)-want) < .015f);
    CHECK(a[0] != 0 && a[a.size()-2] == -.25f*a.back());
  }
  for (unsigned j=0; j<kBusAttackMs.size(); ++j) {
    s.bus_attack = uint8_t(j);
    InsertProcessor proc; proc.adopt(prepare_insert(s), true);
    const int frames = int(std::round(48.f*kBusAttackMs[j]));
    std::vector<float> a(size_t(2*frames), 1.f);
    proc.process(a.data(), frames);
    const float want = 24.f*(1.f-std::exp(-float(frames)/(48.f*kBusAttackMs[j])));
    CHECK(std::abs(-db(a.back())-want) < .02f);
    auto zero = s; zero.bus_comp = 0;
    proc.adopt(prepare_insert(zero), false);
    float wire[]{-0.f, 2.f, -.125f, 1.f}, unchanged[4];
    std::memcpy(unchanged, wire, sizeof wire);
    proc.process(wire, 2);
    CHECK(std::memcmp(unchanged, wire, sizeof wire)==0 && !proc.active());
  }
  s.bus_attack = 0;
  const auto release = [&](int loud) {
    InsertProcessor proc; proc.adopt(prepare_insert(s), true);
    std::vector<float> a(size_t(loud)*2, 1.f);
    proc.process(a.data(), loud);
    a.assign(2*9600, 0); proc.process(a.data(), 9600);
    return proc.gain_reduction_db();
  };
  CHECK(release(240) < 1.f && release(96000) > 20.f);
  // Callback partitioning cannot change the feedback history.
  std::vector<float> a(10000);
  for (size_t i=0; i<a.size(); ++i) a[i] = .8f*std::sin(float(i)*.13f);
  auto b = a;
  InsertProcessor x,y; x.adopt(prepare_insert(s),true); y.adopt(prepare_insert(s),true);
  x.process(a.data(), 5000);
  for (int i=0; i<5000; i+=17) y.process(b.data()+2*i, std::min(17,5000-i));
  CHECK(a==b);
}

void test_bus_comp_model_ui() {
  using namespace twill;
  Project p=make_project(), loaded; EditHistory hist(p);
  auto old=save_project(p);
  InsertFxSettings fx; fx.type=InsertFxType::BusComp; fx.bus_comp=73; fx.bus_attack=5;
  CHECK(!hist.set_track_insert_fx(0,fx));
  CHECK(hist.set_group_insert_fx(1,fx) && hist.undo() && save_project(p)==old && hist.redo());
  auto dormant=fx; dormant.type=InsertFxType::EQ; dormant.bypass=true;
  CHECK(hist.set_master_insert_fx(dormant));
  auto bytes=save_project(p); std::string error;
  CHECK(load_project(bytes.data(),bytes.size(),loaded,error));
  CHECK(loaded.group_inserts[0]==fx && loaded.master_insert==dormant && save_project(loaded)==bytes);
  // A necessary v3 attachment cannot be truncated or silently read as an old v2 rack.
  constexpr char route_tag[] = "ROUT";
  const auto hdr=std::search(bytes.begin(),bytes.end(),route_tag,route_tag+4);
  CHECK(hdr!=bytes.end()); if(hdr==bytes.end()) return;
  const size_t pos=size_t(hdr-bytes.begin())+8;
  CHECK(bytes[pos]==3);
  auto broken=bytes; broken[pos]=2;
  CHECK(!load_project(broken.data(),broken.size(),loaded,error));
  broken=bytes; broken.back()=6;
  CHECK(!load_project(broken.data(),broken.size(),loaded,error));
  UiDriver ui; ui.audio=true;
  ui.tap(kLeft,kSelect); ui.tap(kX,kL);
  CHECK(ui.go_to_row("Bus insert")); ui.tap(kA);
  CHECK(ui.go_to_row("Type")); ui.tap(kRight,0,3);
  const auto& slot = ui.app.project().group_inserts[0];
  CHECK(slot.type==InsertFxType::BusComp && slot.bus_comp==0 && slot.bus_attack==kDefaultBusAttack);
  CHECK(ui.go_to_row("COMP")); ui.tap(kRight,kR); CHECK(slot.bus_comp==10);
  CHECK(ui.go_to_row("ATTACK")); ui.tap(kRight); CHECK(slot.bus_attack==5);
  CHECK(ui.app.history().undo() && slot.bus_attack==kDefaultBusAttack && slot.bus_comp==10);
  for (const auto& field : ui.app.inspector_fields())
    CHECK(field.label!="Threshold" && field.label!="Ratio" && field.label!="Release");
}

void test_s4_native_synths_warp_and_grain() {
  using namespace twill;

  // 1) Native synths (Hyper saw = 24, 4-op FM = 25)
  {
    CHECK(PlaitsVoice::kNumEngines == 26);
    CHECK(synth_engine_category(24) == SynthCategory::Analog);
    CHECK(synth_engine_category(25) == SynthCategory::FmHarmonic);

    auto analog = synth_category_engines(SynthCategory::Analog);
    auto fm = synth_category_engines(SynthCategory::FmHarmonic);
    CHECK(!analog.empty() && analog.front() == 24);
    CHECK(!fm.empty() && fm.front() == 25);

    // Hyper saw stereo width
    Project p = make_project(1, 4 * Q, 4 * Q);
    p.tracks[0].instrument = InstrumentType::Macro;
    p.tracks[0].macro.engine = 24;
    p.tracks[0].macro.output = MacroOutput::Stereo;
    p.tracks[0].macro.harmonics = 0.6f;
    p.tracks[0].macro.timbre = 0.7f;
    p.tracks[0].macro.morph = 0.5f;
    p.tracks[0].macro.decay = 0.8f;
    p.clips[0].notes = {note_at(0, 48, 2 * Q)};
    auto out = render(p, 0.5f);
    bool any_non_zero = false, any_stereo_diff = false, all_finite = true;
    for (size_t i = 0; i + 1 < out.size(); i += 2) {
      float l = out[i], r = out[i + 1];
      if (!std::isfinite(l) || !std::isfinite(r)) all_finite = false;
      if (std::fabs(l) > 1e-4f || std::fabs(r) > 1e-4f) any_non_zero = true;
      if (std::fabs(l - r) > 1e-4f) any_stereo_diff = true;
    }
    CHECK(all_finite);
    CHECK(any_non_zero);
    CHECK(any_stereo_diff);

    // 4-op FM algorithms
    const float algos[4] = {0.0f, 0.35f, 0.68f, 1.0f};
    std::vector<std::vector<float>> fm_outs(4);
    for (int a = 0; a < 4; ++a) {
      Project pf = make_project(1, 4 * Q, 4 * Q);
      pf.tracks[0].instrument = InstrumentType::Macro;
      pf.tracks[0].macro.engine = 25;
      pf.tracks[0].macro.harmonics = algos[a];
      pf.tracks[0].macro.timbre = 0.6f;
      pf.tracks[0].macro.morph = 0.4f;
      pf.tracks[0].macro.decay = 0.8f;
      pf.clips[0].notes = {note_at(0, 60, 2 * Q)};
      fm_outs[a] = render(pf, 0.25f);
      bool ok_fin = true, ok_sig = false;
      for (float v : fm_outs[a]) {
        if (!std::isfinite(v)) ok_fin = false;
        if (std::fabs(v) > 1e-4f) ok_sig = true;
      }
      CHECK(ok_fin);
      CHECK(ok_sig);
    }
    int distinct_pairs = 0;
    for (int a = 0; a < 4; ++a) {
      for (int b = a + 1; b < 4; ++b) {
        double diff = 0.0;
        for (size_t i = 0; i < fm_outs[a].size(); ++i)
          diff += std::fabs(fm_outs[a][i] - fm_outs[b][i]);
        if (diff > 1.0) ++distinct_pairs;
      }
    }
    CHECK(distinct_pairs >= 1);

    // App::sound_index / step_sound / set_sound / open_engine_picker
    NullPlatform plat;
    App app(plat);
    app.start();
    Track tr = app.project().tracks[0];
    tr.instrument = InstrumentType::Macro;
    tr.macro.engine = 21;  // Bass drum
    app.history().change_track(0, tr);
    app.step_sound(0, 1);
    app.step_sound(0, 1);
    app.step_sound(0, 1);
    CHECK(app.project().tracks[0].instrument == InstrumentType::Sampler &&
          app.project().tracks[0].sampler.mode == SamplerMode::Single);
    app.step_sound(0, 1);
    app.step_sound(0, 1);
    CHECK(app.project().tracks[0].instrument == InstrumentType::Sampler &&
          app.project().tracks[0].sampler.mode == SamplerMode::Kit);
    Track t24;
    t24.instrument = InstrumentType::Macro;
    t24.macro.engine = 24;
    app.set_sound(0, App::sound_index(t24));
    CHECK(app.project().tracks[0].instrument == InstrumentType::Macro &&
          app.project().tracks[0].macro.engine == 24);
    Track t25;
    t25.instrument = InstrumentType::Macro;
    t25.macro.engine = 25;
    app.set_sound(0, App::sound_index(t25));
    CHECK(app.project().tracks[0].instrument == InstrumentType::Macro &&
          app.project().tracks[0].macro.engine == 25);
    app.open_engine_picker(0);
  }

  // 2) SMFX serialization
  {
    auto has_smfx = [](const std::vector<uint8_t>& b) {
      const char tag[] = "SMFX";
      return std::search(b.begin(), b.end(), tag, tag + 4) != b.end();
    };
    Project def = make_project();
    auto def_bytes = save_project(def);
    CHECK(!def_bytes.empty());
    CHECK(!has_smfx(def_bytes));

    Project p = make_project();
    p.tracks[0].instrument = InstrumentType::Sampler;
    p.tracks[0].sampler.fit_bars = 2;
    p.tracks[0].sampler.grain_spray = 0.35f;
    p.tracks[0].sampler.grain_scatter = 0.25f;
    p.tracks[0].sampler.grain_spread = 0.7f;
    auto bytes = save_project(p);
    CHECK(!bytes.empty());
    CHECK(has_smfx(bytes));

    Project back;
    std::string err;
    CHECK(load_project(bytes.data(), bytes.size(), back, err));
    CHECK(back.tracks[0].sampler.fit_bars == 2);
    CHECK(std::fabs(back.tracks[0].sampler.grain_spray - 0.35f) < 1e-4f);
    CHECK(std::fabs(back.tracks[0].sampler.grain_scatter - 0.25f) < 1e-4f);
    CHECK(std::fabs(back.tracks[0].sampler.grain_spread - 0.7f) < 1e-4f);
  }

  // 3) fit_bars auto-repitch & offline WSOLA time_stretch_ola
  {
    const int kFrames = 48000;  // 1.0 s at 48 kHz
    std::vector<float> sine(size_t(kFrames) * 2);
    for (int i = 0; i < kFrames; ++i) {
      float v = 0.5f * std::sin(2.0f * 3.14159265f * 220.0f * float(i) / 48000.0f);
      sine[size_t(i) * 2] = v;
      sine[size_t(i) * 2 + 1] = v;
    }
    auto sample = std::make_shared<SampleData>();
    sample->name = "sine1s.wav";
    sample->set_from_float(sine, 2);

    auto stretched = Resampler{}.time_stretch_ola(*sample, 0, kFrames, 96000);
    CHECK(stretched.size() == 96000 * 2);
    double sum_sq = 0.0;
    bool all_fin = true;
    for (float v : stretched) {
      if (!std::isfinite(v)) all_fin = false;
      sum_sq += double(v) * double(v);
    }
    CHECK(all_fin);
    CHECK(std::sqrt(sum_sq / std::max<size_t>(1, stretched.size())) > 0.05);

    // fit_bars = 2 (1 bar at 120 BPM = 2.0s) scales playback of 1.0s sample by ~0.5x
    auto make_fit_proj = [&](int fit_bars) {
      Project p = make_project(1, 8 * Q, 8 * Q);
      p.tempo = 120.f;
      p.tracks[0].instrument = InstrumentType::Sampler;
      p.tracks[0].sampler.mode = SamplerMode::Single;
      p.tracks[0].sampler.sample = "samples/sine1s.wav";
      p.tracks[0].sampler.fit_bars = fit_bars;
      p.clips[0].notes = {note_at(0, 60, 8 * Q)};
      return p;
    };
    auto p0 = make_fit_proj(0);
    auto p2 = make_fit_proj(2);
    auto render_with_sample = [&](const Project& p, float secs) {
      Engine e(16);
      auto snap = build_snapshot(p, 16, 1);
      snap->tracks[0].sample = sample.get();
      e.submit(std::move(snap));
      e.play();
      std::vector<float> out(size_t(secs * kRate) * 2);
      for (size_t pos = 0; pos < out.size() / 2; pos += 256) {
        int n = int(std::min<size_t>(256, out.size() / 2 - pos));
        e.render(&out[pos * 2], n);
      }
      return out;
    };
    auto o0 = render_with_sample(p0, 1.5f);
    auto o2 = render_with_sample(p2, 1.5f);
    double tail2 = 0.0;
    for (size_t i = size_t(1.1 * kRate) * 2; i < o2.size(); ++i) tail2 += std::fabs(o2[i]);
    CHECK(tail2 > 1.0);
    double diff = 0.0;
    for (size_t i = 0; i < std::min(o0.size(), o2.size()); ++i) diff += std::fabs(o0[i] - o2[i]);
    CHECK(diff > 10.0);

    // App::warp_track_sample_to_bpm
    NullPlatform plat;
    auto wav = encode_wav16(sine.data(), kFrames, 48000);
    CHECK(plat.write_file("samples/sine1s.wav", wav));
    App app(plat);
    app.start();
    Track next = app.project().tracks[0];
    next.instrument = InstrumentType::Sampler;
    next.sampler.mode = SamplerMode::Single;
    next.sampler.sample = "samples/sine1s.wav";
    next.sampler.fit_bars = 2;
    app.history().change_track(0, next);
    CHECK(app.warp_track_sample_to_bpm(0));
    CHECK(app.project().tracks[0].sampler.fit_bars == 0);
    CHECK(app.project().tracks[0].sampler.sample.find("samples/Warped/") == 0);
    std::vector<uint8_t> orig_back;
    CHECK(plat.read_file("samples/sine1s.wav", orig_back) && orig_back.size() == wav.size());
    app.history().undo();
    CHECK(app.project().tracks[0].sampler.fit_bars == 2);
    CHECK(app.project().tracks[0].sampler.sample == "samples/sine1s.wav");
  }

  // 4) Grain Keep last & ARP parity
  {
    const int kFrames = 24000;
    std::vector<float> sine(size_t(kFrames) * 2);
    for (int i = 0; i < kFrames; ++i) {
      float v = 0.4f * std::sin(2.0f * 3.14159265f * 330.0f * float(i) / 48000.0f);
      sine[size_t(i) * 2] = v;
      sine[size_t(i) * 2 + 1] = v;
    }
    auto sample = std::make_shared<SampleData>();
    sample->name = "grain.wav";
    sample->set_from_float(sine, 2);

    Project p = make_project(1, 4 * Q, 4 * Q);
    p.tracks[0].instrument = InstrumentType::Sampler;
    p.tracks[0].sampler.mode = SamplerMode::Grain;
    p.tracks[0].sampler.sample = "samples/grain.wav";
    p.tracks[0].sampler.grain_spray = 0.2f;
    p.tracks[0].sampler.grain_scatter = 0.1f;
    p.tracks[0].sampler.grain_spread = 0.5f;
    p.clips[0].notes = {note_at(0, 60, 2 * Q)};

    Engine e(16);
    auto snap = build_snapshot(p, 16, 1);
    snap->tracks[0].sample = sample.get();
    e.submit(std::move(snap));
    e.play();
    std::vector<float> out(size_t(0.5 * kRate) * 2);
    for (size_t pos = 0; pos < out.size() / 2; pos += 256) {
      int n = int(std::min<size_t>(256, out.size() / 2 - pos));
      e.render(&out[pos * 2], n);
    }
    bool fin = true, sig = false;
    for (float v : out) {
      if (!std::isfinite(v)) fin = false;
      if (std::fabs(v) > 1e-4f) sig = true;
    }
    CHECK(fin);
    CHECK(sig);

    // AppRecall / AppArp accept SamplerMode::Grain with a loaded sample.
    UiDriver ui;
    ui.audio = true;
    ui.app.new_project();
    Track grain_track = ui.app.project().tracks[0];
    grain_track.instrument = InstrumentType::Sampler;
    grain_track.sampler.mode = SamplerMode::Grain;
    grain_track.sampler.sample = "samples/grain.wav";
    grain_track.mute = false;
    grain_track.solo = false;
    grain_track.swing = kSwingStraight;
    grain_track.timing_ms = 0;
    ui.app.history().change_track(0, grain_track);
    ui.step(0);
    CHECK(ui.app.project().tracks[0].sampler.mode == SamplerMode::Grain);
  }
}

void test_s5_punch_fx_voice_leading_and_action_record() {
  using namespace twill;
  constexpr int kRate = 48000;
  constexpr int kBlock = 64;

  // 1) Punch-in FX DSP (PerformanceMacroDsp): Stutter, TapeStop, HalfTime, Wash
  {
    auto make_sine = [](int frames, float freq) {
      std::vector<float> buf(size_t(frames) * 2);
      for (int i = 0; i < frames; ++i) {
        float v = 0.5f * std::sin(2.0f * 3.14159265f * freq * float(i) / float(kRate));
        buf[size_t(i) * 2] = v;
        buf[size_t(i) * 2 + 1] = -v;
      }
      return buf;
    };
    auto rms_of = [](const std::vector<float>& buf, int start_f, int end_f) {
      double sum = 0.0;
      int n = 0;
      for (int f = start_f; f < end_f; ++f) {
        float l = buf[size_t(f) * 2], r = buf[size_t(f) * 2 + 1];
        sum += double(l) * double(l) + double(r) * double(r);
        n += 2;
      }
      return n ? std::sqrt(sum / double(n)) : 0.0;
    };
    auto all_finite = [](const std::vector<float>& buf) {
      for (float v : buf) {
        if (!std::isfinite(v)) return false;
      }
      return true;
    };

    const auto dry = make_sine(kRate, 220.0f);  // 1.0s
    Project p = make_project(1, 4 * kTicksPerQuarter, 4 * kTicksPerQuarter);
    auto snap = build_snapshot(p, 16, 1);

    const std::array<PerformanceFilter, 4> fxs = {
        PerformanceFilter::Stutter,
        PerformanceFilter::TapeStop,
        PerformanceFilter::HalfTime,
        PerformanceFilter::Wash,
    };
    for (auto fx : fxs) {
      PerformanceMacroDsp<kBlock, kRate> dsp;
      std::vector<float> out(dry.size(), 0.f);
      // Warm up rolling buffer with 0.25s of dry audio
      for (int pos = 0; pos < kRate / 4; pos += kBlock) {
        int n = std::min(kBlock, kRate / 4 - pos);
        std::copy_n(&dry[size_t(pos) * 2], n * 2, &out[size_t(pos) * 2]);
        dsp.process_filter(&out[size_t(pos) * 2], n, 120.0);
      }
      // Engage FX for 0.5s (0.25s -> 0.75s)
      PerformanceMacroRequest req;
      req.project = snap->mix_project_generation;
      req.filter = fx;
      dsp.set(req, snap.get());
      for (int pos = kRate / 4; pos < (kRate * 3) / 4; pos += kBlock) {
        int n = std::min(kBlock, (kRate * 3) / 4 - pos);
        if (fx == PerformanceFilter::Wash && pos >= kRate / 2) {
          std::fill_n(&out[size_t(pos) * 2], n * 2, 0.f);  // drop dry to verify wet tail
        } else {
          std::copy_n(&dry[size_t(pos) * 2], n * 2, &out[size_t(pos) * 2]);
        }
        dsp.process_filter(&out[size_t(pos) * 2], n, 120.0);
      }
      // Release back to Off for 0.25s (0.75s -> 1.0s)
      req.filter = PerformanceFilter::Off;
      req.releasing = true;
      dsp.set(req, snap.get());
      for (int pos = (kRate * 3) / 4; pos < kRate; pos += kBlock) {
        int n = std::min(kBlock, kRate - pos);
        std::copy_n(&dry[size_t(pos) * 2], n * 2, &out[size_t(pos) * 2]);
        dsp.process_filter(&out[size_t(pos) * 2], n, 120.0);
      }

      CHECK(all_finite(out));
      double diff = 0.0;
      for (int f = kRate / 4; f < (kRate * 3) / 4; ++f) {
        diff += std::fabs(out[size_t(f) * 2] - dry[size_t(f) * 2]);
      }
      CHECK(diff > 10.0);
      if (fx == PerformanceFilter::TapeStop) {
        CHECK(rms_of(out, int(0.65 * kRate), int(0.75 * kRate)) < 0.05);
      }
      if (fx == PerformanceFilter::Wash) {
        CHECK(rms_of(out, int(0.55 * kRate), int(0.70 * kRate)) > 0.01);
      }
      // Release returns to dry cleanly
      double tail_diff = 0.0;
      for (int f = int(0.95 * kRate); f < kRate; ++f) {
        tail_diff += std::fabs(out[size_t(f) * 2] - dry[size_t(f) * 2]);
      }
      CHECK(tail_diff < 50.0);
    }
  }

  // 2) 8-Key Chord Voice Leading (PerformanceArp) & TRAK round-trip
  {
    const std::array<PerfArpChord, 4> lead_chords = {
        PerfArpChord::LeadMajor,
        PerfArpChord::LeadMinor,
        PerfArpChord::Maj7Lead,
        PerfArpChord::Min7Lead,
    };
    for (auto c : lead_chords) {
      PerfArpSettings s;
      s.chord = c;
      CHECK(perf_arp_valid(s));
      const char* nm = perf_arp_name(c);
      CHECK(nm && nm[0] != '\0');
    }

    Project p = make_project(1, 4 * kTicksPerQuarter, 4 * kTicksPerQuarter);
    p.tracks[0].performance_arp.chord = PerfArpChord::LeadMajor;
    p.tracks[0].performance_arp.rate = PerfArpRate::Sixteenth;
    auto bytes = save_project(p);
    Project loaded;
    std::string err;
    CHECK(load_project(bytes.data(), bytes.size(), loaded, err));
    CHECK(loaded.tracks[0].performance_arp.chord == PerfArpChord::LeadMajor);

    PerfArpSettings s;
    s.mode = PerfArpMode::Up;
    s.chord = PerfArpChord::LeadMajor;
    PerfArpHeld held;
    PerfArpCursor cur;

    // C4 (60)
    CHECK(held.set(0, 60, 100));
    auto c_pool = held.chord_pool(PerfArpChord::LeadMajor, -1);
    CHECK(c_pool.size() == 3);
    int c_sum = 0;
    for (int i = 0; i < c_pool.size(); ++i) c_sum += c_pool.at(i).pitch;
    const int c_centroid = c_sum / c_pool.size();
    // Holding same note across multiple steps produces stable voicing without drifting
    auto n0 = cur.next(s, held);
    auto n1 = cur.next(s, held);
    auto n2 = cur.next(s, held);
    CHECK(n0.velocity > 0 && n1.velocity > 0 && n2.velocity > 0);
    auto n3 = cur.next(s, held);
    CHECK(n3.pitch == n0.pitch);

    // Release -> F4 (65): should be smoothly voice-led around C4's centroid (contains C4=60)
    CHECK(held.release(0));
    CHECK(held.set(0, 65, 100));
    auto f_pool = held.chord_pool(PerfArpChord::LeadMajor, c_centroid);
    CHECK(f_pool.size() == 3);
    bool has_c4 = false;
    int f_min = 127, f_max = 0;
    for (int i = 0; i < f_pool.size(); ++i) {
      int pt = f_pool.at(i).pitch;
      if (pt == 60) has_c4 = true;
      f_min = std::min(f_min, pt);
      f_max = std::max(f_max, pt);
    }
    CHECK(has_c4);
    CHECK(f_max - f_min <= 12);

    // Release -> G4 (67): should also stay compact and voice-led
    CHECK(held.release(0));
    CHECK(held.set(0, 67, 100));
    auto g_pool = held.chord_pool(PerfArpChord::LeadMajor, c_centroid);
    CHECK(g_pool.size() == 3);
  }

  // 3) Perform Action Timeline Recording, EditHistory::set_actions, ACTN round-trip & Engine replay
  {
    Project p = make_project(1, 16 * kTicksPerQuarter, 16 * kTicksPerQuarter);
    const Tick Q = kTicksPerQuarter;
    p.clips[0].notes.push_back(note_at(0, 60, 4 * Q));
    std::vector<PerformanceAction> acts;
    PerformanceAction a0;
    a0.start = 0;
    a0.end = Q;
    a0.filter = PerformanceFilter::Stutter;
    acts.push_back(a0);
    PerformanceAction a1;
    a1.start = Q;
    a1.end = 2 * Q;
    a1.filter = PerformanceFilter::TapeStop;
    acts.push_back(a1);
    PerformanceAction a2;
    a2.start = 2 * Q;
    a2.end = 3 * Q;
    a2.filter = PerformanceFilter::HalfTime;
    acts.push_back(a2);
    PerformanceAction a3;
    a3.start = 3 * Q;
    a3.end = 4 * Q;
    a3.filter = PerformanceFilter::Wash;
    acts.push_back(a3);
    CHECK(valid_actions(acts));

    // Standalone EditHistory (session_ == nullptr) set_actions + undo/redo in 1 step
    EditHistory h(p);
    CHECK(h.set_actions(acts, "Test FX"));
    CHECK(p.actions.size() == 4);
    CHECK(h.undo());
    CHECK(p.actions.empty());
    CHECK(h.redo());
    CHECK(p.actions.size() == 4);

    // ACTN save/load round-trip
    auto bytes = save_project(p);
    Project loaded;
    std::string err;
    CHECK(load_project(bytes.data(), bytes.size(), loaded, err));
    CHECK(loaded.actions.size() == 4);
    CHECK(loaded.actions[0].filter == PerformanceFilter::Stutter);
    CHECK(loaded.actions[1].filter == PerformanceFilter::TapeStop);
    CHECK(loaded.actions[2].filter == PerformanceFilter::HalfTime);
    CHECK(loaded.actions[3].filter == PerformanceFilter::Wash);

    // Engine replay produces finite non-silent audio
    Placement pl;
    pl.start = 0;
    pl.length = 16 * Q;
    pl.clip_id = loaded.clips[0].id;
    pl.offset = 0;
    loaded.tracks[0].arrangement.push_back(pl);
    Engine eng(16);
    auto snap = build_snapshot(loaded, 16, 1);
    eng.submit(std::move(snap));
    eng.play();
    std::vector<float> buf(size_t(kRate / 2) * 2, 0.f);
    for (int pos = 0; pos < kRate / 2; pos += 256) {
      int n = std::min(256, kRate / 2 - pos);
      eng.render(&buf[size_t(pos) * 2], n);
    }
    bool fin = true;
    double energy = 0.0;
    for (float v : buf) {
      if (!std::isfinite(v)) fin = false;
      energy += double(v) * double(v);
    }
    CHECK(fin);
    CHECK(energy > 0.01);

    // App perform action recording + commit + 1-step undo
    NullPlatform plat;
    App app(plat);
    app.start();
    app.engine().play();
    app.set_perform_action_recording(true);
    std::vector<float> tmp(256 * 2, 0.f);
    for (int i = 0; i < 8; ++i) app.engine().render(tmp.data(), 256);
    app.commit_perform_action_recording();
    if (!app.project().actions.empty()) {
      const size_t n = app.project().actions.size();
      CHECK(app.history().undo());
      CHECK(app.project().actions.size() < n);
    }
  }
}

void test_ui_mixer() {
  UiDriver ui;
  ui.tap(twill::kLeft, twill::kSelect);  // arrangement -> mixer
  CHECK(ui.app.view() == twill::App::View::Mixer);
  for (int i = 0; i < 4; ++i) ui.tap(twill::kDown);  // Kick's reverb send
  ui.step(twill::kA);
  ui.step(twill::kA | twill::kUp);
  ui.step(twill::kA);
  ui.step(twill::kA | twill::kUp);
  ui.step(0);
  CHECK(ui.app.project().tracks[0].send_reverb > 0.03f);
  ui.tap(twill::kB);  // reset
  CHECK(ui.app.project().tracks[0].send_reverb == 0);
  ui.tap(twill::kDown);
  ui.tap(twill::kA);  // mute
  CHECK(ui.app.project().tracks[0].mute);
  // The actual left-hand Groups button precedes track 1; it isn't another mixer strip.
  auto& mixer = ui.app.mixer();
  CHECK(!mixer.groups_focused() && mixer.strip() == 0);
  ui.tap(twill::kLeft);
  CHECK(mixer.groups_focused() && mixer.strip() == 0);
  ui.tap(twill::kLeft);  // no wrap to Master at the new left edge
  CHECK(mixer.groups_focused());
  ui.tap(twill::kA);
  CHECK(mixer.routing_open() && ui.app.project().tracks[0].mute);
  ui.tap(twill::kB);
  CHECK(!ui.app.inspector_open() && mixer.groups_focused());
  ui.tap(twill::kRight);
  CHECK(!mixer.groups_focused() && mixer.strip() == 0);

  // The master strip's EQ, then the effects panel. Routing focus must not disturb ordinary editing.
  for (size_t i = 0; i < ui.app.project().tracks.size(); ++i) ui.tap(twill::kRight);
  CHECK(mixer.strip() == int(ui.app.project().tracks.size()));
  ui.tap(twill::kUp, twill::kA);  // EQ high is the last row on the Master strip
  CHECK(ui.app.project().mix.eq_high > 0);
  ui.tap(twill::kX);
  CHECK(ui.app.inspector_open());
}

// Project titles are suggestions, not ownership of the path guessed from the title.
void test_ui_save_ownership() {
  using namespace twill;
  using Bytes = std::vector<uint8_t>;
  struct Host : NullPlatform {
    bool full = false, offline = false, race = false;
    bool create_checkpoint(const char* path, const Bytes& data) override {
      if (race) write_file(path, {9, 8, 7});
      return !full && NullPlatform::create_checkpoint(path, data);
    }
    bool list_dir(const char* path, std::vector<DirEntry>& out) override {
      if (offline && std::string(path) == "projects") return false;
      return NullPlatform::list_dir(path, out);
    }
  } host;
  App app(host, true);
  CHECK(app.start());
  Canvas canvas;
  canvas.resize(1024, 768);
  auto frame = [&](uint32_t keys) {
    InputState in;
    in.held = keys;
    host.advance_ms(16);
    app.frame(in, canvas);
    canvas.take_dirty();
    std::array<float, 1536> pcm{};
    host.audio_cb(host.audio_user, pcm.data(), 768);
  };
  auto tap = [&](uint32_t keys) { frame(keys); frame(0); frame(0); };
  auto choose = [&](const std::string& label) {
    const auto& fields = app.inspector_fields();
    for (int i = 0; i < int(fields.size()); ++i) if (fields[i].label == label) {
      app.select_inspector_row(i);
      tap(kA);
      return;
    }
    CHECK_MSG(false, "No row %s in %s", label.c_str(), app.inspector_title().c_str());
  };
  frame(0);
#if !TWILL_PLUGINS
  const std::string names[] = {"Late Train", "Late Train 02", "Late Train 03"};
  const int pitches[] = {36, 37, 39};
  for (int i = 0; i < 3; ++i) {
    tap(kMenu);
    choose("New project");
    choose("Studio template");
    if (app.inspector_open()) tap(kA);  // discard the startup demo only
    CHECK(app.view() == App::View::Session && app.project().clips.empty());
    tap(kA);
    CHECK(app.project().clips.size() == 1);
    if (app.project().clips.empty()) { app.stop(); return; }
    CHECK(app.history().add_note(app.project().clips.front().id, note_at(0, uint8_t(pitches[i]))) != 0);
    if (i == 1) { host.advance_ms(4800); frame(0); }  // allow autosave before first Save
    tap(kMenu);
    choose("Save");
    CHECK(app.project().name == names[i] && !app.has_unsaved_changes());
    tap(kB);
  }
  for (int i = 0; i < 3; ++i) {
    CHECK(app.load_project_file(names[i]));
    const auto& clips = app.project().clips;
    CHECK(clips.size() == 1 && clips.front().notes.size() == 1 &&
          clips.front().notes.front().pitch == pitches[i]);
    app.history().set_tempo(117 + i);
    CHECK(app.save_project_file());
    app.history().undo();
    CHECK(app.save_project_file());
    CHECK(app.project().name == names[i] && !app.has_unsaved_changes());
  }
  const Bytes original = host.files.at("projects/Late Train.twill");
  host.files[App::kAutosaveName] = original;
  {
    Host restart;
    restart.files = host.files;
    App boot(restart, true);
    CHECK(boot.start());
    boot.history().set_tempo(137);
    CHECK(boot.save_project_file() && boot.project().name == "Late Train 04");
    CHECK(restart.files.at("projects/Late Train.twill") == original);
    boot.stop();
  }
#endif
  app.new_project();
  app.project().name = "Bass/A";
  host.write_file("projects/bass_a.TWILL", {1});
  CHECK(app.save_project_file() && app.project().name == "Bass/A 02");
  CHECK(host.files.at("projects/bass_a.TWILL") == Bytes{1});
  const char* path = "projects/Bass_A 02.twill";
  const auto saved = host.files.at(path);
  host.write_file("projects/Renamed.twill", saved);
  CHECK(app.load_project_file("Renamed"));
  app.history().set_tempo(143);
  CHECK(app.save_project_file() && host.files.at("projects/Renamed.twill") != saved && host.files.at(path) == saved);
  host.write_file("projects/Renamed.twill", saved);  // external replacement
  CHECK(!app.save_project_file() && app.has_unsaved_changes() && host.files.at("projects/Renamed.twill") == saved);
  app.new_project();
  app.project().name = "Full";
  host.full = true;
  CHECK(!app.save_project_file() && !host.files.count("projects/Full.twill"));
  host.full = false;
  host.offline = true;
  CHECK(!app.save_project_file() && !host.files.count("projects/Full.twill"));
  host.offline = false;
  host.race = true;
  CHECK(!app.save_project_file() && host.files.at("projects/Full.twill") == (Bytes{9, 8, 7}));
  host.race = false;
  CHECK(app.save_project_file() && app.project().name == "Full 02");
  app.stop();
}

void test_ui_project_files() {
  UiDriver ui;
  ui.tap(twill::kDown);  // Snare row, bar 1 empty
  ui.tap(twill::kX);     // settings panel
  CHECK(ui.go_to_row("Name"));
  // Rename: the first letter "D" of "Demo" up by one, to "E".
  ui.tap(twill::kA);
  for (int i = 0; i < 4; ++i) ui.tap(twill::kLeft);
  ui.tap(twill::kUp);
  ui.tap(twill::kA);
  CHECK(ui.app.project().name == "Eemo");
  // Save.
  ui.tap(twill::kX);
  CHECK(ui.go_to_row("Save"));
  ui.tap(twill::kA);
  CHECK(ui.platform.files.count("projects/Eemo.twill") == 1);
  CHECK(!ui.app.has_unsaved_changes());
  const twill::Project saved = ui.app.project();

  // Change something, then New: the first press only warns.
  ui.app.history().set_tempo(150);
  CHECK(ui.app.has_unsaved_changes());
  CHECK(ui.go_to_row("New project"));
  ui.tap(twill::kA);
  CHECK(ui.app.project().tempo == 150);
  ui.tap(twill::kA);  // second press: discard and start anew
  // A made-up two-word name.
  const std::string fresh = ui.app.project().name;
  CHECK_MSG(fresh.find(' ') != std::string::npos && fresh != "Untitled" && ui.app.project().clips.empty(),
            "new project \"%s\"", fresh.c_str());

  // Load the saved one back.
  CHECK(ui.app.load_project_file("Eemo"));
  CHECK(ui.app.project() == saved);
  CHECK(!ui.app.history().can_undo());

  // Render: the song (8 bars at 112 BPM) plus 3 s of tail.
  CHECK(ui.app.render_song_to_wav());
  auto it = ui.platform.files.find("renders/Eemo.wav");
  CHECK(it != ui.platform.files.end());
  if (it != ui.platform.files.end()) {
    const double seconds = (it->second.size() - 44) / 4.0 / 48000;
    CHECK_MSG(std::fabs(seconds - (32 * 60.0 / 112 + 3)) < 0.01, "render is %.2f s", seconds);
  }

  // Stems: one 32-bit float WAV per track that plays, all as long as the song's render. A muted
  // track has none.
  auto& tracks = ui.app.project().tracks;
  tracks[1].mute = true;
  int expected = 0;
  for (const twill::Track& t : tracks) expected += !t.mute && !t.arrangement.empty();
  CHECK(ui.app.render_stems() == expected);
  int found = 0;
  for (const auto& f : ui.platform.files) {
    if (f.first.rfind("renders/Eemo stems/", 0) != 0 || f.first == "renders/Eemo stems/manifest.txt") continue;
    ++found;
    const std::vector<uint8_t>& b = f.second;
    CHECK(b.size() > 58 && b[20] == 3 && b[34] == 32);  // IEEE float, 32 bits
    const double seconds = (b.size() - 58) / 8.0 / 48000;
    CHECK_MSG(std::fabs(seconds - (32 * 60.0 / 112 + 3)) < 0.01, "stem %s is %.2f s", f.first.c_str(), seconds);
  }
  CHECK(found == expected && expected > 0);
  CHECK(ui.platform.files.count("renders/Eemo stems/01 " + tracks[0].name + ".wav") == 1);
  CHECK(ui.platform.files.count("renders/Eemo stems/02 " + tracks[1].name + ".wav") == 0);
}

void test_ui_midi_record_and_clock() {
  UiDriver ui;
  ui.audio = true;
  ui.app.project().midi_clock = twill::MidiClock::Send;
  ui.tap(twill::kRight, twill::kSelect);  // roll: the Kick clip, one bar, placed for 8 bars
  ui.app.toggle_recording();              // arm recording (the settings panel's "Record from MIDI")
  ui.tap(twill::kStart);               // play (looping the clip's placement)
  // About half a second in (beat 2 at 112 BPM is 0.54 s), play a note for about a quarter second.
  for (int i = 0; i < 33; ++i) ui.step(0);
  ui.platform.fake_midi.in.push_back(twill::MidiMessage{0x90, 72, 100});
  for (int i = 0; i < 16; ++i) ui.step(0);
  ui.platform.fake_midi.in.push_back(twill::MidiMessage{0x80, 72, 0});
  ui.step(0);
  const twill::Note* rec = nullptr;
  for (const twill::Note& n : ui.clip().notes)
    if (n.pitch == 72) rec = &n;
  CHECK(rec != nullptr);
  if (rec) {
    CHECK_MSG(rec->start == Q, "recorded at %d (beat 2 is %d)", rec->start, Q);  // snapped to 1/16
    CHECK_MSG(rec->length >= Q / 4 && rec->length <= Q, "length %d", rec->length);
  }
  // Clock out: a start, then 24 clocks a beat.
  const auto& sent = ui.platform.fake_midi.sent;
  CHECK(!sent.empty() && sent[0].status == 0xFA);
  const long clocks = std::count_if(sent.begin(), sent.end(), [](const twill::MidiMessage& m) { return m.status == 0xF8; });
  const double beats = 50 * 0.016 * 112 / 60.0;
  CHECK_MSG(std::fabs(clocks - beats * 24) < 6, "%ld clocks for %.2f beats", clocks, beats);
}

// Following an external clock at 100 BPM (the demo song is at 112): start waits for the first
// pulse, the engine settles in step with the master, and stop stops it.
void test_ui_follow_midi_clock() {
  UiDriver ui;
  ui.audio = true;
  ui.app.project().midi_clock = twill::MidiClock::Follow;
  auto& in = ui.platform.fake_midi.in;
  const int64_t pulse_us = 25000;  // 100 BPM
  int64_t next = int64_t(ui.platform.micros()) + 100000;
  auto run_until = [&](int64_t t) {
    while (int64_t(ui.platform.micros()) < t) {
      while (next <= int64_t(ui.platform.micros())) {
        twill::MidiMessage clock{0xF8, 0, 0};
        clock.time_us = next;
        in.push_back(clock);
        next += pulse_us;
      }
      ui.step(0);
    }
  };
  run_until(next + 300000);  // clock while stopped: the tempo, but no playing
  CHECK(!ui.app.engine().playing());
  twill::MidiMessage start{0xFA, 0, 0};
  start.time_us = next - 1000;
  in.push_back(start);
  const int64_t first = next;  // the master's beat 0
  run_until(first + 4000000);  // four seconds
  CHECK(ui.app.engine().playing());
  // As heard (after the output latency), the engine's beats match the master's within ~10 ms.
  const double latency_beats = (2 * 256 + twill::Engine::kOutputDelay) / 48000.0 * 100 / 60;
  const double master = double(int64_t(ui.platform.micros()) - first) / pulse_us / 24;
  const double engine = ui.app.engine().elapsed_ticks() / Q - latency_beats;
  CHECK_MSG(std::fabs(engine - master) < 0.02, "engine at %.3f beats, master at %.3f", engine, master);
  twill::MidiMessage stop{0xFC, 0, 0};
  stop.time_us = int64_t(ui.platform.micros());
  in.push_back(stop);
  ui.step(0);
  ui.step(0);
  CHECK(!ui.app.engine().playing());
  // Off again: back to the project's tempo.
  ui.app.project().midi_clock = twill::MidiClock::Off;
  ui.step(0);
}

void test_ui_autosave_and_reload() {
  UiDriver ui;
  ui.tap(twill::kRight, twill::kSelect);
  ui.tap(twill::kRight);
  ui.tap(twill::kA);
  for (int i = 0; i < 200; ++i) ui.step(0);  // a few seconds pass
  CHECK(ui.platform.files.count(twill::App::kAutosaveName) == 1);

  twill::App second(ui.platform);  // a new launch, same files
  second.start();
  CHECK(second.project() == ui.app.project());
  second.stop();
}

// A screenshot on request: the request file is taken, and the frame saved as a BMP the canvas's
// size, the next one under a new number.
void test_ui_screenshot_on_request() {
  UiDriver ui;
  ui.platform.write_file(twill::App::kScreenshotRequest, {});
  for (int i = 0; i < 40; ++i) ui.step(0);  // over half a second
  std::vector<uint8_t> bmp;
  CHECK(ui.platform.read_file("screenshots/screen-1.bmp", bmp));
  std::vector<uint8_t> left;
  CHECK(!ui.platform.read_file(twill::App::kScreenshotRequest, left));
  CHECK(bmp.size() == 54 + size_t(1024 * 3) * 768 && bmp[0] == 'B' && bmp[1] == 'M');
  CHECK(bmp == twill::App::encode_bmp(ui.canvas));
  ui.platform.write_file(twill::App::kScreenshotRequest, {});
  for (int i = 0; i < 40; ++i) ui.step(0);
  CHECK(ui.platform.read_file("screenshots/screen-2.bmp", bmp));
}

// Where Menu is for quitting (sndstation), it opens the quit menu over any view, cursor on Back:
// Up/Down choose, A does it, B or Menu closes it; Select + X still opens the screen's settings.
void test_ui_quit_menu() {
  UiDriver ui;
  ui.platform.menu_is_for_quitting = true;
  ui.tap(twill::kMenu);
  CHECK(ui.app.quit_menu_open() && !ui.app.inspector_open());
  CHECK((ui.app.quit_menu_items() == std::vector<std::string>{"Back to Twill", "Sleep", "Quit Twill"}));
  ui.tap(twill::kA);  // Back to Twill: closed
  CHECK(!ui.app.quit_menu_open() && !ui.app.inspector_open());
  ui.tap(twill::kMenu);
  const size_t placed = ui.app.project().tracks[0].arrangement.size();
  ui.tap(twill::kB);  // closes it, and its release deletes nothing
  CHECK(!ui.app.quit_menu_open() && !ui.app.inspector_open());
  CHECK(ui.app.project().tracks[0].arrangement.size() == placed);
  ui.tap(twill::kMenu);
  ui.tap(twill::kMenu);
  CHECK(!ui.app.quit_menu_open() && !ui.app.inspector_open());
  // The arrangement's settings (the main menu) are on Select + X alone.
  ui.tap(twill::kX, twill::kSelect);
  CHECK(ui.app.inspector_title() == "Main menu");
  ui.tap(twill::kMenu);  // over a panel too
  CHECK(ui.app.quit_menu_open());
  ui.tap(twill::kDown);
  ui.tap(twill::kA);  // Sleep: the song is saved first
  CHECK(ui.platform.sleeps == 1 && !ui.app.quit_menu_open());
  ui.tap(twill::kMenu);
  ui.tap(twill::kUp);  // round to the last: Quit Twill
  ui.platform.set_held(twill::kA);
  ui.platform.advance_ms(16);
  twill::InputState in;
  ui.platform.poll_input(in);
  CHECK(!ui.app.frame(in, ui.canvas));  // Quit Twill
}

// The main menu's Quit Twill quits on a second press; Select + Start quits only where nothing
// outside the app watches for it, in whichever order they're pressed.
void test_ui_quitting() {
  auto frame = [](UiDriver& ui, uint32_t held) {
    ui.platform.set_held(held);
    ui.platform.advance_ms(16);
    twill::InputState in;
    ui.platform.poll_input(in);
    return ui.app.frame(in, ui.canvas);
  };
  {
    UiDriver ui;
    ui.tap(twill::kMenu);
    CHECK(ui.go_to_row("Quit Twill"));
    CHECK(frame(ui, twill::kA));  // asks
    CHECK(frame(ui, 0));
    CHECK(!frame(ui, twill::kA));
  }
  {
    UiDriver ui;
    CHECK(frame(ui, twill::kSelect));
    CHECK(frame(ui, twill::kSelect | twill::kStart));  // PortMaster's helper's, not the app's
  }
  for (uint32_t first : {twill::kSelect, twill::kStart}) {
    UiDriver ui;
    ui.platform.quits_on_select_start = true;
    CHECK(frame(ui, first));
    CHECK(!frame(ui, twill::kSelect | twill::kStart));
  }
}

#if TWILL_PLUGINS
// --- Plugin tracks (TWILL_PLUGINS: sndstation builds) --------------------------------------------

// A plugin that plays 0.5 while any note is held, and keeps every note it was given, by the sample
// it was meant for: process() call k plays the plugin block gathered before it, k - 1.
struct FakePlugin : twill::PluginInstance {
  struct Ev {
    uint64_t at;
    uint8_t pitch, velocity;
  };
  std::vector<Ev> evs;
  uint64_t calls = 0;
  int held = 0;
  std::vector<uint8_t> state = {1, 2, 3};
  std::string name() const override { return "fake"; }
  void process(const twill::PluginEvent* e, int n, float* l, float* r, int frames) override {
    for (int i = 0; i < n; ++i) {
      evs.push_back(Ev{(calls - 1) * uint64_t(frames) + e[i].time, e[i].pitch, e[i].velocity});
      held += e[i].velocity ? 1 : -1;
    }
    for (int i = 0; i < frames; ++i) l[i] = r[i] = held > 0 ? 0.5f : 0.0f;
    ++calls;
  }
  bool save_state(std::vector<uint8_t>& out) override { out = state; return true; }
  bool load_state(const std::vector<uint8_t>& in) override { state = in; return true; }
  std::vector<Param> params() override { return {}; }
  std::string param_text(uint32_t, double) override { return ""; }
  void set_param(uint32_t, double) override {}
};

twill::Project plugin_project() {
  twill::Project p = make_project(1);
  p.tracks[0].instrument = twill::InstrumentType::Plugin;
  p.tracks[0].plugin = twill::PluginSettings{"org.example.fake", "/x/fake.clap", "Fake", 1, {9}};
  twill::Clip& c = p.clips[0];
  c.notes.push_back(note_at(0, 60, Q / 2));
  c.notes.push_back(note_at(Q, 64, Q / 2));
  return p;
}

std::vector<float> render_plugin(const twill::Project& p, FakePlugin& fake, float seconds, twill::Engine& e) {
  e.set_master_bypass(true);  // the track's own output, to the sample
  e.submit(twill::build_snapshot(p, 16, 1, nullptr, nullptr, [&fake](const twill::Track&) { return &fake; }));
  e.play();
  std::vector<float> out(size_t(seconds * kRate) * 2);
  for (size_t pos = 0; pos < out.size() / 2; pos += 256) e.render(&out[pos * 2], int(std::min<size_t>(256, out.size() / 2 - pos)));
  return out;
}

// Each note reaches the plugin timed within its block, at the sample the scheduler starts it (a
// sub-block's precision, as every instrument), and its end the same; its sound comes out one plugin
// block later, at the track's level.
void test_plugin_track_plays() {
  FakePlugin fake;
  twill::Engine e(16);
  const std::vector<float> out = render_plugin(plugin_project(), fake, 1.0f, e);
  CHECK(fake.calls > 0);
  CHECK_MSG(fake.evs.size() == 4, "%zu events", fake.evs.size());
  if (fake.evs.size() == 4) {
    const double q = 0.5 * kRate;  // a quarter at 120
    CHECK(fake.evs[0].pitch == 60 && fake.evs[0].velocity > 0 && near_exact(fake.evs[0].at, 0));
    CHECK(fake.evs[1].pitch == 60 && fake.evs[1].velocity == 0 && fake.evs[1].at <= uint64_t(q / 2) + 1 &&
          fake.evs[1].at + twill::Engine::kSubBlock >= uint64_t(q / 2));
    CHECK(fake.evs[2].pitch == 64 && fake.evs[2].velocity > 0 && near_exact(fake.evs[2].at, q));
    CHECK(fake.evs[3].pitch == 64 && fake.evs[3].velocity == 0);
  }
  const int block = twill::Engine::kPluginBlock;
  CHECK(out[size_t(2 * (block / 2))] == 0.0f);                       // nothing before its first block
  CHECK(std::fabs(out[size_t(2 * (block + 10))] - 0.5f * 0.8f) < 1e-6f);  // then the plugin, at the level
  CHECK(std::fabs(out[size_t(2 * (block + 10)) + 1] - 0.5f * 0.8f) < 1e-6f);
}

// With helpers, plugins play on one of them alongside the voices, and so sound one plugin block
// later: the same notes, the same sound, kPluginBlock frames on.
void test_plugin_on_a_helper() {
  FakePlugin alone_fake, helped_fake;
  twill::Engine alone(16), helped(16);
  helped.start_workers(3);
  const std::vector<float> a = render_plugin(plugin_project(), alone_fake, 1.0f, alone);
  const std::vector<float> h = render_plugin(plugin_project(), helped_fake, 1.0f, helped);
  CHECK_MSG(helped_fake.evs.size() == alone_fake.evs.size(), "%zu events vs %zu", helped_fake.evs.size(),
            alone_fake.evs.size());
  for (size_t i = 0; i < std::min(helped_fake.evs.size(), alone_fake.evs.size()); ++i)
    CHECK(helped_fake.evs[i].at == alone_fake.evs[i].at && helped_fake.evs[i].pitch == alone_fake.evs[i].pitch);
  const size_t shift = 2 * size_t(twill::Engine::kPluginBlock);
  size_t diff = 0;
  for (size_t i = 0; i + shift < h.size(); ++i) diff += h[i + shift] != a[i];
  for (size_t i = 0; i < shift; ++i) diff += h[i] != 0.0f;
  CHECK_MSG(diff == 0, "%zu samples differ from playing on the audio thread, a block later", diff);
}

// A note played live reaches it; Stop lets go of every note it holds.
void test_plugin_live_and_stop() {
  FakePlugin fake;
  twill::Engine e(16);
  twill::Project p = plugin_project();
  p.clips[0].notes.clear();
  render_plugin(p, fake, 0.05f, e);
  e.live_note(0, 70, 100);
  std::vector<float> buf(512);
  for (int i = 0; i < 4; ++i) e.render(buf.data(), 256);
  CHECK(fake.held == 1);
  e.stop();
  for (int i = 0; i < 4; ++i) e.render(buf.data(), 256);
  CHECK(fake.held == 0);
  CHECK(!fake.evs.empty() && fake.evs.back().pitch == 70 && fake.evs.back().velocity == 0);
}

// The plugin, its slot and its state are kept in the file (a PLUG chunk), and read back.
void test_plugin_file_round_trip() {
  twill::Project p = plugin_project();
  p.tracks[0].plugin.state = {0, 255, 7, 42};
  twill::Project back;
  std::string err;
  const std::vector<uint8_t> bytes = twill::save_project(p);
  CHECK(twill::load_project(bytes.data(), bytes.size(), back, err));
  CHECK(back.tracks.size() == 1 && back.tracks[0].instrument == twill::InstrumentType::Plugin);
  CHECK(back.tracks[0].plugin == p.tracks[0].plugin);
  CHECK(back.tracks[0].plugin.state == p.tracks[0].plugin.state);
}

// A plugin track moved keeps its plugin, and what the plugin holds: nothing is cut off or repeated.
void test_plugin_moves_with_its_track() {
  FakePlugin fake;
  twill::Engine e(16);
  twill::Project p = plugin_project();
  p.clips[0].notes.clear();
  render_plugin(p, fake, 0.05f, e);
  e.live_note(0, 50, 100);
  std::vector<float> buf(512);
  for (int i = 0; i < 4; ++i) e.render(buf.data(), 256);
  twill::Project moved = p;  // the same plugin, now on track 2
  twill::Track other;
  moved.tracks.insert(moved.tracks.begin(), other);
  e.submit(twill::build_snapshot(moved, 16, 2, nullptr, nullptr,
                                 [&fake](const twill::Track& t) -> twill::PluginInstance* {
                                   return t.instrument == twill::InstrumentType::Plugin ? &fake : nullptr;
                                 }));
  for (int i = 0; i < 4; ++i) e.render(buf.data(), 256);
  CHECK(fake.held == 1);
  e.stop();
  for (int i = 0; i < 4; ++i) e.render(buf.data(), 256);
  CHECK(fake.held == 0);  // let go of on its new track
}

// A plugin with a screen of its own: it draws one colour, keeps the buttons it was given, and asks
// to close when told to.
struct ScreenPlugin : FakePlugin {
  bool open = false, want_quit = false;
  int opened = 0, closed = 0;
  uint32_t held = 0;
  std::vector<uint32_t> seen;  // each change of the buttons it was given
  bool has_screen() override { return true; }
  bool open_screen(int max_w, int max_h, int& w, int& h) override {
    w = std::min(max_w, 320);
    h = std::min(max_h, 200);
    open = true;
    ++opened;
    return true;
  }
  bool screen_frame(uint32_t b, uint32_t* px, int stride, bool& quit) override {
    quit = want_quit;
    if (b != held) seen.push_back(b);
    held = b;
    for (int y = 0; y < 200; ++y)
      for (int x = 0; x < 320; ++x) px[size_t(y) * size_t(stride) + size_t(x)] = 0x123456;
    return true;
  }
  void close_screen() override {
    held = 0;
    open = false;
    ++closed;
  }
};

struct ScreenPlatform : twill::NullPlatform {
  struct Host : twill::PluginHost {
    ScreenPlugin* last = nullptr;
    std::vector<twill::PluginInfo> list() override { return {}; }
    std::unique_ptr<twill::PluginInstance> load(const std::string&, const std::string&, int, std::string&) override {
      auto p = std::make_unique<ScreenPlugin>();
      last = p.get();
      return p;
    }
  } host;
  twill::PluginHost* plugins() override { return &host; }
};

// The plugin's screen covers the display with the buttons its: one held when it opened only once
// let go of, and never Menu, which closes it (its buttons let go of first) without opening a panel.
// It closes when the plugin asks, too.
void test_ui_plugin_screen() {
  ScreenPlatform platform;
  twill::App app{platform};
  twill::Canvas canvas;
  canvas.resize(1024, 768);
  platform.write_file(twill::App::kAutosaveName, twill::save_project(plugin_project()));
  app.start();
  auto step = [&](uint32_t held) {
    platform.set_held(held);
    platform.advance_ms(16);
    twill::InputState in;
    platform.poll_input(in);
    app.frame(in, canvas);
    canvas.take_dirty();
  };
  step(0);
  ScreenPlugin* fake = platform.host.last;
  CHECK(fake != nullptr);
  if (!fake) return app.stop();
  step(twill::kA);
  CHECK(app.open_plugin_screen(0));
  CHECK(app.plugin_screen_open() && fake->open);
  step(twill::kA);  // still held from opening it: not the plugin's
  CHECK(fake->held == 0);
  step(0);
  step(twill::kB);
  CHECK(fake->held == twill::kB);
  // Its frame, centred on black.
  CHECK((canvas.pixels()[size_t(384) * 1024 + 512] & 0xffffff) == 0x123456);
  CHECK((canvas.pixels()[size_t(10) * 1024 + 10] & 0xffffff) == 0);
  step(twill::kB | twill::kMenu);
  CHECK(!app.plugin_screen_open() && !fake->open && fake->closed == 1 && fake->held == 0);
  for (uint32_t b : fake->seen) CHECK(!(b & twill::kMenu));
  step(twill::kB);
  step(0);
  CHECK(!app.inspector_open());  // the Menu let go of after closing it opened nothing
  CHECK(app.open_plugin_screen(0));
  step(0);
  fake->want_quit = true;
  step(0);
  CHECK(!app.plugin_screen_open() && fake->closed == 2);
  fake->want_quit = false;
  // Where Menu is for quitting, it opens the quit menu over the plugin's screen, Back to Twill first;
  // the plugin's buttons are let go of while it shows.
  platform.menu_is_for_quitting = true;
  CHECK(app.open_plugin_screen(0));
  step(0);
  step(twill::kB);
  CHECK(fake->held == twill::kB);
  step(twill::kB | twill::kMenu);
  CHECK(app.quit_menu_open() && app.plugin_screen_open() && fake->held == 0);
  CHECK((app.quit_menu_items() == std::vector<std::string>{"Back to Twill", "Sleep", "Quit Twill"}));
  step(0);
  step(twill::kB);  // closed: back on the plugin's screen
  step(0);
  CHECK(!app.quit_menu_open() && app.plugin_screen_open() && fake->held == 0);
  step(twill::kMenu);
  step(0);
  step(twill::kA);  // Back to Twill
  step(0);
  CHECK(!app.quit_menu_open() && !app.plugin_screen_open() && fake->closed == 3);
  CHECK(!app.inspector_open());
  app.stop();
}
#endif

struct TestCase {
  const char* name;
  void (*fn)();
};

void test_stage1b_autosave_waits_while_playing() {
  UiDriver ui;
  ui.audio = true;
  ui.platform.files.erase(twill::App::kAutosaveName);
  // Open roll on a clip, start playback, make an edit while playing.
  ui.tap(twill::kRight, twill::kSelect);
  ui.tap(twill::kStart);
  for (int i = 0; i < 4; ++i) ui.step(0);
  CHECK(ui.app.engine().playing());
  ui.tap(twill::kRight);
  ui.tap(twill::kA);
  // More than 3 seconds pass while playing: autosave must stay quiet (Brick Pro SD noise fix).
  for (int i = 0; i < 250; ++i) ui.step(0);
  CHECK(ui.platform.files.count(twill::App::kAutosaveName) == 0);
  // Stop playback: pending edit autosaves once stopped.
  ui.tap(twill::kStart);
  for (int i = 0; i < 10; ++i) ui.step(0);
  CHECK(!ui.app.engine().playing());
  CHECK(ui.platform.files.count(twill::App::kAutosaveName) == 1);
}

void test_stage1b_plaits_stepped_params() {
  twill::Track chord;
  chord.instrument = twill::InstrumentType::Macro;
  chord.macro.engine = 14;  // Chords
  // Boundary-adjacent values that belong to the same named step must quantize to the same center.
  for (float v : {0.0f, 0.04f, 0.08f, 0.25f, 0.5f, 0.75f, 0.99f}) {
    const float q = twill::stepped_harmonics(14, v);
    CHECK(twill::format_track_param(chord, twill::kParamHarmonics, q) ==
          twill::format_track_param(chord, twill::kParamHarmonics, v));
    CHECK(std::fabs(twill::stepped_harmonics(14, q) - q) < 1e-6f);
  }
  twill::Track arp = chord;
  arp.macro.engine = 7;  // Chiptune Arp
  for (float v : {0.0f, 0.1f, 0.33f, 0.67f, 0.99f}) {
    const float qh = twill::stepped_harmonics(7, v);
    const float qt = twill::stepped_timbre(7, v);
    CHECK(twill::format_track_param(arp, twill::kParamHarmonics, qh) ==
          twill::format_track_param(arp, twill::kParamHarmonics, v));
    CHECK(twill::format_track_param(arp, twill::kParamTimbre, qt) ==
          twill::format_track_param(arp, twill::kParamTimbre, v));
  }
  // Non-stepped Plaits and TwillMove native engines (24, 25) pass through untouched.
  for (int eng : {0, 8, 12, 24, 25}) {
    CHECK(twill::stepped_harmonics(eng, 0.37f) == 0.37f);
    CHECK(twill::stepped_timbre(eng, 0.61f) == 0.61f);
  }
}

void test_stage1b_sampler_mod_start_finetune_and_live_lane() {
  using namespace twill;
  // Build a deterministic 4096-frame ramp sample so start offset is immediately measurable.
  SampleData ramp;
  ramp.channels = 1;
  ramp.frames = 4096;
  ramp.pcm.resize(size_t(ramp.frames));
  for (int i = 0; i < ramp.frames; ++i)
    ramp.pcm[size_t(i)] = int16_t(std::lround(30000.0 * double(i) / double(ramp.frames - 1)));

  // 1) Legacy Velocity modulator -> kParamSampleStart shifts read start midway into the sample.
  {
    Project p;
    Track t;
    t.instrument = InstrumentType::Sampler;
    t.sampler.mode = SamplerMode::Single;
    t.sampler.sample = "ramp.wav";
    t.sampler.root = 60;
    t.level = 1.0f;
    t.tone.attack = 0.0f;
    t.mods[0].type = ModType::Velocity;
    t.mods[0].dest = kParamSampleStart;
    t.mods[0].depth = 0.5f;
    p.tracks.push_back(t);

    Engine e(8);
    e.set_master_bypass(true);
    e.submit(build_snapshot(p, 8, 1, [&](const std::string&) { return &ramp; }));
    e.live_note(0, 60, 127);
    std::vector<float> buf(256 * 2, 0.0f);
    e.render(buf.data(), 256);
    // Past the 1 ms (48-frame) minimum ADSR attack: unshifted ramp at frame 64 is ~0.014,
    // shifted by +0.5 start modulation it must be ~0.46+.
    CHECK(buf[64 * 2] > 0.35f);
  }

  // 2) Legacy Velocity modulator -> kParamFineTune bends pitch in Single mode and stays finite in Grain.
  {
    SampleData sine;
    sine.channels = 1;
    sine.frames = 4800;
    sine.pcm.resize(size_t(sine.frames));
    for (int i = 0; i < sine.frames; ++i)
      sine.pcm[size_t(i)] = int16_t(std::lround(28000.0 * std::sin(2.0 * 3.14159265 * 440.0 * i / 48000.0)));

    auto render_one = [&](SamplerMode mode, float mod_depth) {
      Project p;
      Track t;
      t.instrument = InstrumentType::Sampler;
      t.sampler.mode = mode;
      t.sampler.sample = "sine.wav";
      t.sampler.root = 60;
      t.level = 1.0f;
      t.tone.attack = 0.0f;
      if (mod_depth != 0.0f) {
        t.mods[0].type = ModType::Velocity;
        t.mods[0].dest = kParamFineTune;
        t.mods[0].depth = mod_depth;
      }
      p.tracks.push_back(t);
      Engine e(8);
      e.set_master_bypass(true);
      e.submit(build_snapshot(p, 8, 1, [&](const std::string&) { return &sine; }));
      e.live_note(0, 60, 127);
      std::vector<float> buf(512 * 2, 0.0f);
      e.render(buf.data(), 512);
      return buf;
    };
    const auto dry = render_one(SamplerMode::Single, 0.0f);
    const auto bent = render_one(SamplerMode::Single, 1.0f);
    float diff = 0.0f;
    for (size_t i = 0; i < dry.size(); ++i) diff = std::max(diff, std::fabs(dry[i] - bent[i]));
    CHECK(diff > 0.1f);

    const auto grain_bent = render_one(SamplerMode::Grain, 1.0f);
    bool all_finite = true;
    for (float v : grain_bent) all_finite &= std::isfinite(v);
    CHECK(all_finite);
  }

  // 3) Live note during playback reads active kParamSampleStart automation lane.
  {
    Project p;
    Track t;
    t.instrument = InstrumentType::Sampler;
    t.sampler.mode = SamplerMode::Single;
    t.sampler.sample = "ramp.wav";
    t.sampler.root = 60;
    t.level = 1.0f;
    t.tone.attack = 0.0f;
    p.tracks.push_back(t);
    Clip& cl = p.add_clip(0, p.bar_ticks());
    Lane lane;
    lane.param = kParamSampleStart;
    lane.set_point(0, 0.6f);
    cl.lanes.push_back(lane);
    p.tracks[0].arrangement.push_back({0, cl.id, 0, cl.length});

    Engine e(8);
    e.set_master_bypass(true);
    e.submit(build_snapshot(p, 8, 1, [&](const std::string&) { return &ramp; }));
    e.play();
    std::vector<float> buf(256 * 2, 0.0f);
    e.render(buf.data(), 256);  // populates lane_values_[0] at song position
    e.live_note(0, 60, 127);
    e.render(buf.data(), 256);
    CHECK(buf[64 * 2] > 0.45f);
  }

  // 4) Stop + live note in the same callback must NOT read stale playing lane_values_.
  {
    Project p;
    Track t;
    t.instrument = InstrumentType::Sampler;
    t.sampler.mode = SamplerMode::Single;
    t.sampler.sample = "ramp.wav";
    t.sampler.root = 60;
    t.level = 1.0f;
    t.tone.attack = 0.0f;
    p.tracks.push_back(t);
    Clip& cl = p.add_clip(0, p.bar_ticks());
    Lane lane;
    lane.param = kParamSampleStart;
    lane.set_point(0, 0.6f);
    cl.lanes.push_back(lane);
    p.tracks[0].arrangement.push_back({0, cl.id, 0, cl.length});

    Engine e(8);
    e.set_master_bypass(true);
    e.submit(build_snapshot(p, 8, 1, [&](const std::string&) { return &ramp; }));
    e.play();
    std::vector<float> buf(256 * 2, 0.0f);
    e.render(buf.data(), 256);  // populates lane_values_[0] = 0.6f with no ringing voice
    e.stop();
    e.live_note(0, 60, 127);    // queued in the same callback right after Stop
    e.render(buf.data(), 256);
    // Unshifted ramp at frame 64 is ~0.014; stale 0.6f lane would be ~0.55.
    CHECK(buf[64 * 2] > 0.005f && buf[64 * 2] < 0.05f);
  }
}

void test_stage1b_kit_sounding_zones() {
  using namespace twill;
  SampleData hit;
  hit.channels = 1;
  hit.frames = 4096;
  hit.pcm.assign(size_t(hit.frames), 12000);

  Project p;
  Track t;
  t.instrument = InstrumentType::Sampler;
  t.sampler.mode = SamplerMode::Kit;
  t.sampler.kit[0].sample = "kick.wav";
  t.sampler.kit[2].sample = "snare.wav";
  p.tracks.push_back(t);

  Engine e(8);
  e.submit(build_snapshot(p, 8, 1, [&](const std::string&) { return &hit; }));
  e.live_note(0, kKitFirstNote + 0, 100);
  e.live_note(0, kKitFirstNote + 2, 100);
  std::vector<float> buf(256 * 2, 0.0f);
  e.render(buf.data(), 256);
  std::vector<int> pads;
  e.sounding_zones(0, pads);
  CHECK((pads == std::vector<int>{0, 2}));
}

void test_stage1b_roll_note_under_cursor_nearest_grid() {
  using namespace twill;
  UiDriver ui;
  // Open Track 0 (non-kit Macro synth) in Piano Roll.
  ui.app.set_track(0);
  ui.tap(kRight, kSelect);
  const Clip* cl = ui.app.open_clip();
  CHECK(cl != nullptr);
  if (!cl) return;
  const uint32_t cid = cl->id;
  const int pitch = ui.app.roll().cursor_pitch();
  const Tick s = ui.app.roll().grid_ticks();
  // Replace notes with note A on grid 0 and note B nudged 10 ticks early from grid s (inside [0, s)).
  Clip edited = *cl;
  edited.notes.clear();
  Note a;
  a.id = edited.next_note_id++;
  a.start = 0;
  a.length = s;
  a.pitch = uint8_t(pitch);
  Note b;
  b.id = edited.next_note_id++;
  b.start = s - 10;
  b.length = s;
  b.pitch = uint8_t(pitch);
  edited.notes.push_back(a);
  edited.notes.push_back(b);
  ui.app.history().change_clip(edited);
  ui.step(0);

  // Cursor at 0: pressing A must select note A (nearest grid 0), NOT nudged note B.
  while (ui.app.roll().cursor() > 0) ui.tap(kLeft);
  CHECK(ui.app.roll().cursor() == 0);
  ui.tap(kA);
  CHECK(ui.app.roll().selection().size() == 1 && ui.app.roll().selection()[0] == a.id);

  // Cursor at s: pressing A must select note B (nearest grid s).
  ui.tap(kRight);
  CHECK(ui.app.roll().cursor() == s);
  ui.tap(kA);
  CHECK(ui.app.roll().selection().size() == 1 && ui.app.roll().selection()[0] == b.id);
}

void test_stage1b_warp_short_time_sig() {
  using namespace twill;
  UiDriver ui;
  // 1/8 time signature => bar_ticks = 480 (0.5 quarter notes). At 120 BPM, 1 bar = 0.25 s = 12000 frames.
  ui.app.history().set_time_signature(1, 8);
  ui.app.history().set_tempo(120.0f);
  std::vector<float> src(48000 * 2, 0.25f);
  const std::vector<uint8_t> wav = encode_wav16(src.data(), 48000, 48000);
  CHECK(ui.platform.write_file("samples/test_warp.wav", wav));
  Track t = ui.app.project().tracks[0];
  t.instrument = InstrumentType::Sampler;
  t.sampler.mode = SamplerMode::Single;
  t.sampler.sample = "samples/test_warp.wav";
  t.sampler.fit_bars = 2;  // 1 bar
  ui.app.history().change_track(0, t);
  ui.step(0);

  CHECK(ui.app.warp_track_sample_to_bpm(0));
  const std::string warped = ui.app.project().tracks[0].sampler.sample;
  CHECK(warped != "samples/test_warp.wav");
  std::vector<uint8_t> out_wav;
  CHECK(ui.platform.read_file(warped.c_str(), out_wav));
  std::string err;
  auto decoded = decode_sample(out_wav.data(), out_wav.size(), warped, err);
  CHECK(decoded != nullptr);
  if (decoded) CHECK(decoded->frames == 12000);
}

void test_ui_kinetic_dual_stick_os() {
  using namespace twill;
  UiDriver ui;
  auto step_stick = [&](uint32_t buttons, float lx, float ly, float rx, float ry, uint64_t advance_ms = 17) {
    InputState in;
    in.held = buttons;
    in.stick_source = 1;
    in.stick_axis_mask = 0x0F;
    in.stick_axes = {{lx, ly, rx, ry}};
    ui.platform.advance_ms(advance_ms);
    ui.app.frame(in, ui.canvas);
  };

  // 1. ARRANGE: R1+LS diagonal zoom + L3 reset
  CHECK(ui.app.view() == App::View::Arrangement);
  const float ab0 = ui.app.arrangement().bar_zoom();
  const float ar0 = ui.app.arrangement().row_zoom();
  for (int i = 0; i < 10; ++i) step_stick(kR, 0.9f, -0.7f, 0.f, 0.f);
  CHECK(ui.app.arrangement().bar_zoom() > ab0 + 0.05f);
  CHECK(ui.app.arrangement().row_zoom() > ar0 + 0.02f);
  step_stick(kL3, 0.f, 0.f, 0.f, 0.f);
  step_stick(0, 0.f, 0.f, 0.f, 0.f);
  CHECK(std::fabs(ui.app.arrangement().bar_zoom() - 1.0f) < 0.01f);
  CHECK(std::fabs(ui.app.arrangement().row_zoom() - 1.0f) < 0.01f);

  // 2. ROLL: R1+LS zoom + L3 reset
  step_stick(kR2, 0.f, 0.f, 0.f, 0.f);
  step_stick(0, 0.f, 0.f, 0.f, 0.f);
  CHECK(ui.app.view() == App::View::PianoRoll);
  const float rz0 = ui.app.roll().step_zoom();
  for (int i = 0; i < 8; ++i) step_stick(kR, 0.9f, -0.5f, 0.f, 0.f);
  CHECK(ui.app.roll().step_zoom() > rz0 + 0.05f);
  step_stick(kL3, 0.f, 0.f, 0.f, 0.f);
  step_stick(0, 0.f, 0.f, 0.f, 0.f);
  CHECK(std::fabs(ui.app.roll().step_zoom() - 1.0f) < 0.01f);

  // 3. SOUND: R1+LS waveform zoom + L3 reset
  step_stick(kR2, 0.f, 0.f, 0.f, 0.f);
  step_stick(0, 0.f, 0.f, 0.f, 0.f);
  CHECK(ui.app.view() == App::View::Instrument);
  for (int i = 0; i < 8; ++i) step_stick(kR, 0.9f, 0.f, 0.f, 0.f);
  CHECK(ui.app.instrument().wave_zoom() > 1.05f);
  step_stick(kL3, 0.f, 0.f, 0.f, 0.f);
  step_stick(0, 0.f, 0.f, 0.f, 0.f);
  CHECK(std::fabs(ui.app.instrument().wave_zoom() - 1.0f) < 0.01f);

  // 4. MIX: RS/R1+RS sends + R3 reset + R1+B Undo
  step_stick(kR2, 0.f, 0.f, 0.f, 0.f);
  step_stick(0, 0.f, 0.f, 0.f, 0.f);
  CHECK(ui.app.view() == App::View::Mixer);
  const float del0 = ui.app.project().track_param(0, kParamSendDelay);
  for (int i = 0; i < 8; ++i) step_stick(kR, 0.f, 0.f, 0.85f, -0.7f);
  step_stick(0, 0.f, 0.f, 0.f, 0.f);
  const float del1 = ui.app.project().track_param(0, kParamSendDelay);
  CHECK(del1 > del0 + 0.01f);
  step_stick(kR | kB, 0.f, 0.f, 0.f, 0.f);
  step_stick(0, 0.f, 0.f, 0.f, 0.f);
  CHECK(ui.app.project().track_param(0, kParamSendDelay) < del1);
  step_stick(kR3, 0.f, 0.f, 0.f, 0.f);
  step_stick(0, 0.f, 0.f, 0.f, 0.f);
  CHECK(std::fabs(ui.app.project().track_param(0, kParamLevel) - 0.80f) < 0.02f);
}

}  // namespace

int main(int argc, char** argv) {
  const char* filter = nullptr;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--update-golden") == 0) g_update_golden = true;
    else if (std::strcmp(argv[i], "--golden-dir") == 0 && i + 1 < argc) g_golden_dir = argv[++i];
    else filter = argv[i];
  }
  const TestCase tests[] = {
      {"timing_at_120", test_timing_at_120},
      {"chiptune_arpeggio", test_chiptune_arpeggio},
      {"ui_settings_order", test_ui_settings_order},
      {"ui_arrange_stretch_extends", test_ui_arrange_stretch_extends},
      {"ui_arrange_repeat_preview", test_ui_arrange_repeat_preview},
      {"ui_arrange_edge_follows", test_ui_arrange_edge_follows},
      {"ui_arrange_no_repeat", test_ui_arrange_no_repeat},
      {"ui_output_boost", test_ui_output_boost},
      {"power_supply", test_power_supply},
      {"battery_hook", test_battery_hook},
      {"battery_label", test_battery_label},
      {"ui_battery", test_ui_battery},
      {"fit_text", test_fit_text},
      {"ui_pick_multisample", test_ui_pick_multisample},
      {"sfz_reader", test_sfz_reader},
      {"ui_browser_jumps", test_ui_browser_jumps},
      {"sfz_playing", test_sfz_playing},
      {"app_multisample", test_app_multisample},
      {"dspreset_reader", test_dspreset_reader},
      {"multisample_playing", test_multisample_playing},
      {"multisample_loop", test_multisample_loop},
      {"multisample_loop_crossfade", test_multisample_loop_crossfade},
      {"ui_browser_bundles", test_ui_browser_bundles},
      {"stepped_param_names", test_stepped_param_names},
      {"ui_undo_delete_select_first", test_ui_undo_delete_select_first},
      {"ui_arrangement_steps_over_clips", test_ui_arrangement_steps_over_clips},
      {"ui_chiptune_preview_ends", test_ui_chiptune_preview_ends},
      {"timing_at_odd_tempo", test_timing_at_odd_tempo},
      {"loop_region", test_loop_region},
      {"track_timing", test_track_timing},
      {"track_timing_in_loop", test_track_timing_in_loop},
      {"swing", test_swing},
      {"swing_ticks", test_swing_ticks},
      {"time_signature", test_time_signature},
      {"swing_odd_bars", test_swing_odd_bars},
      {"swing_in_loop", test_swing_in_loop},
      {"placement_loops_its_clip", test_placement_loops_its_clip},
      {"placement_offset", test_placement_offset},
      {"probability", test_probability},
      {"parameter_locks", test_parameter_locks},
      {"mute_and_solo", test_mute_and_solo},
      {"track_limit", test_track_limit},
      {"sound_is_produced", test_sound_is_produced},
      {"file_round_trip", test_file_round_trip},
      {"low_high_pass_filter", test_low_high_pass_filter},
      {"cut_notes_fade", test_cut_notes_fade},
      {"sound_preset_file", test_sound_preset_file},
      {"mod_matrix", test_mod_matrix},
      {"atlas_banks", test_atlas_banks},
      {"ui_sound_presets", test_ui_sound_presets},
      {"file_skips_unknown_data", test_file_skips_unknown_data},
      {"file_rejects_damage", test_file_rejects_damage},
      {"undo_redo", test_undo_redo},
      {"snapshot_handoff_under_load", test_snapshot_handoff_under_load},
      {"snapshot_retirement_backpressure", test_snapshot_retirement_backpressure},
      {"same_output_at_any_block_size", test_same_output_at_any_block_size},
      {"touching_notes_retrigger_unless_legato", test_touching_notes_retrigger_unless_legato},
      {"voices_stolen_counted", test_voices_stolen_counted},
      {"multisample_layers_count_once", test_multisample_layers_count_once},
      {"fast_tanh", test_fast_tanh},
      {"effects_sleep_and_wake", test_effects_sleep_and_wake},
      {"master_compressor", test_master_compressor},
      {"master_limiter", test_master_limiter},
      {"golden_render", test_golden_render},
      {"sample_decode_and_resample", test_sample_decode_and_resample},
      {"sampler_pitch_follows_note", test_sampler_pitch_follows_note},
      {"sampler_slices_and_kit", test_sampler_slices_and_kit},
      {"sampler_loop_sustains", test_sampler_loop_sustains},
      {"kit_voices_per_drum", test_kit_voices_per_drum},
      {"kit_one_shot", test_kit_one_shot},
      {"sampler_transient_slices", test_sampler_transient_slices},
      {"filter_darkens", test_filter_darkens},
      {"modulators", test_modulators},
      {"legato_keeps_modulators", test_legato_keeps_modulators},
      {"lfo_phase_modes", test_lfo_phase_modes},
      {"automation_lane", test_automation_lane},
      {"send_effects", test_send_effects},
      {"kit_slot_sends", test_kit_slot_sends},
      {"reverb_types", test_reverb_types},
      {"delay_width", test_delay_width},
      {"worker_threads_same_output", test_worker_threads_same_output},
      {"delay_divisions", test_delay_divisions},
      {"effect_automation", test_effect_automation},
      {"midi_parser", test_midi_parser},
      {"midi_out_track", test_midi_out_track},
      {"realtime_command_and_wire_ownership", test_realtime_command_and_wire_ownership},
      {"midi_sender_shares_wire_with_keyboard", test_midi_sender_shares_wire_with_keyboard},
      {"midi_clock_out", test_midi_clock_out},
      {"midi_out_cc", test_midi_out_cc},
      {"clock_follower", test_clock_follower},
      {"midi_sender_timing", test_midi_sender_timing},
      {"midi_sender_thread", test_midi_sender_thread},
      {"live_notes", test_live_notes},
      {"audio_load", test_audio_load},
      {"keep_awake", test_keep_awake},
      {"audio_buffer_setting", test_audio_buffer_setting},
      {"adsr_drives_modulation_amounts", test_adsr_drives_modulation_amounts},
      {"ui_roll_add_move_resize_delete_undo", test_ui_roll_add_move_resize_delete_undo},
      {"ui_roll_fine_nudge", test_ui_roll_fine_nudge},
      {"ui_copy_paste", test_ui_copy_paste},
      {"ui_undo_paste_alone", test_ui_undo_paste_alone},
      {"ui_note_panel_start_length_snap", test_ui_note_panel_start_length_snap},
      {"ui_rectangle_select_and_delete", test_ui_rectangle_select_and_delete},
      {"ui_arrangement_new_clip_and_undo", test_ui_arrangement_new_clip_and_undo},
      {"ui_time_signature", test_ui_time_signature},
      {"ui_sound_view_kit", test_ui_sound_view_kit},
      {"ui_unused_samples_freed", test_ui_unused_samples_freed},
      {"ui_browser_up_a_folder", test_ui_browser_up_a_folder},
      {"ui_track_settings_engine_to_sampler", test_ui_track_settings_engine_to_sampler},
      {"ui_lane_velocity_and_automation", test_ui_lane_velocity_and_automation},
      {"ui_quick_drum_steps", test_ui_quick_drum_steps},
      {"ui_project_tempo", test_ui_project_tempo},
      {"ui_shoulder_buttons", test_ui_shoulder_buttons},
      {"ui_play_from_cursor", test_ui_play_from_cursor},
      {"ui_playhead_redraws_cleanly", test_ui_playhead_redraws_cleanly},
      {"ui_x_and_y_in_sound_and_mixer", test_ui_x_and_y_in_sound_and_mixer},
      {"ui_select_all", test_ui_select_all},
      {"ui_song_names", test_ui_song_names},
      {"ui_menu_opens_project", test_ui_menu_opens_project},
      {"ui_dark_mode_setting", test_ui_dark_mode_setting},
      {"ui_move_and_clear_track", test_ui_move_and_clear_track},
      {"ui_track_names", test_ui_track_names},
      {"ui_add_note_on_midi_out_track", test_ui_add_note_on_midi_out_track},
      {"ui_keyboard_into_midi_out_track", test_ui_keyboard_into_midi_out_track},
      {"ui_midi_project_change_releases_old_route", test_ui_midi_project_change_releases_old_route},
      {"ui_inspector_scrolls", test_ui_inspector_scrolls},
      {"ui_menu_tabs", test_ui_menu_tabs},
      {"startup_hub", test_startup_hub},
      {"synth_categories_caps_and_macros", test_synth_categories_caps_and_macros},
      {"s1_four_macros_and_sound_tabs", test_s1_four_macros_and_sound_tabs},
      {"s2_stereo_lp24_kit_fx_and_collections", test_s2_stereo_lp24_kit_fx_and_collections},
      {"s3_duck_and_creative_insert_fx", test_s3_duck_and_creative_insert_fx},
      {"s4_native_synths_warp_and_grain", test_s4_native_synths_warp_and_grain},
      {"s5_punch_fx_voice_leading_and_action_record", test_s5_punch_fx_voice_leading_and_action_record},
      {"ui_mixer", test_ui_mixer},
      {"bus_comp_dsp", test_bus_comp_dsp},
      {"bus_comp_model_ui", test_bus_comp_model_ui},
      {"pointer_gestures", test_pointer_gestures},
      {"ui_pointer_panels", test_ui_pointer_panels},
      {"ui_pointer_double_click_opens_once", test_ui_pointer_double_click_opens_once},
      {"ui_pointer_roll", test_ui_pointer_roll},
      {"ui_touch_roll", test_ui_touch_roll},
      {"ui_pointer_arrangement", test_ui_pointer_arrangement},
      {"ui_touch_arrangement", test_ui_touch_arrangement},
      {"ui_pointer_mixer", test_ui_pointer_mixer},
      {"ui_pointer_sound", test_ui_pointer_sound},
      {"recorder", test_recorder},
      {"recorder_device_faults", test_recorder_device_faults},
      {"resampler", test_resampler},
      {"output_at_44k", test_output_at_44k},
      {"recorder_stereo", test_recorder_stereo},
      {"alsa_formats", test_alsa_formats},
      {"ui_recorder", test_ui_recorder},
      {"ui_no_sound_said", test_ui_no_sound_said},
      {"ui_recorder_pointer", test_ui_recorder_pointer},
      {"ui_recorder_bad_input", test_ui_recorder_bad_input},
      {"ui_recorder_default_only", test_ui_recorder_default_only},
      {"ui_recorder_default_fails", test_ui_recorder_default_fails},
      {"ui_recorder_midi_hushed", test_ui_recorder_midi_hushed},
      {"ui_recorder_speakers", test_ui_recorder_speakers},
      {"ui_save_ownership", test_ui_save_ownership},
      {"ui_project_files", test_ui_project_files},
      {"ui_midi_record_and_clock", test_ui_midi_record_and_clock},
      {"ui_follow_midi_clock", test_ui_follow_midi_clock},
      {"ui_autosave_and_reload", test_ui_autosave_and_reload},
      {"ui_screenshot_on_request", test_ui_screenshot_on_request},
      {"ui_quit_menu", test_ui_quit_menu},
      {"ui_quitting", test_ui_quitting},
#if TWILL_PLUGINS
      {"plugin_track_plays", test_plugin_track_plays},
      {"plugin_on_a_helper", test_plugin_on_a_helper},
      {"plugin_live_and_stop", test_plugin_live_and_stop},
      {"plugin_file_round_trip", test_plugin_file_round_trip},
      {"plugin_moves_with_its_track", test_plugin_moves_with_its_track},
      {"ui_plugin_screen", test_ui_plugin_screen},
#endif
      {"Bounce_ExactLengthAndDualMapping", test_bounce_exact_length_and_dual_mapping},
      {"Bounce_MenuRowSwitchesAndExecutes", test_bounce_menu_row_switches_and_executes},
      {"Tape_QuantizedArmAndOverdubUndo", test_tape_quantized_arm_and_overdub_undo},
      {"Tape_VarispeedAndReverse", test_tape_varispeed_and_reverse},
      {"Tape_BlockExitOnUncommittedBuffer", test_tape_block_exit_on_uncommitted_buffer},
      {"Tape_DropTargets", test_tape_drop_targets},
      {"Tape_DropFollowsReorderedTarget", test_tape_drop_follows_reordered_target},
      {"Tape_PanelAndScreen", test_tape_panel_and_screen},
      {"Tape_LateArmAndInputLifetime", test_tape_late_arm_and_input_lifetime},
      {"Tape_DropRefusalsPreserveTake", test_tape_drop_refusals_preserve_take},
      {"stage1b_autosave_waits_while_playing", test_stage1b_autosave_waits_while_playing},
      {"stage1b_plaits_stepped_params", test_stage1b_plaits_stepped_params},
      {"stage1b_sampler_mod_start_finetune_and_live_lane", test_stage1b_sampler_mod_start_finetune_and_live_lane},
      {"stage1b_kit_sounding_zones", test_stage1b_kit_sounding_zones},
      {"stage1b_roll_note_under_cursor_nearest_grid", test_stage1b_roll_note_under_cursor_nearest_grid},
      {"stage1b_warp_short_time_sig", test_stage1b_warp_short_time_sig},
      {"ui_kinetic_dual_stick_os", test_ui_kinetic_dual_stick_os},
  };
  int run = 0;
  for (const TestCase& t : tests) {
    if (filter && !std::strstr(t.name, filter)) continue;
    int before = g_failures;
    t.fn();
    std::printf("%s %s\n", g_failures == before ? "ok  " : "FAIL", t.name);
    ++run;
  }
  std::printf("%d tests, %d failed checks\n", run, g_failures);
  return g_failures ? 1 : 0;
}
