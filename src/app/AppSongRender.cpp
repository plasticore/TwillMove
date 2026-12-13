// Full-chain WAVs use the same Song scheduler as live playback, not the editable
// Arrangement conversion. Only a frozen snapshot and pinned samples enter the writer.
#include "app/App.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <thread>

#include "app/CaptureFile.h"
#include "engine/Sample.h"
#include "model/InsertFx.h"
#include "model/MixRouting.h"

namespace twill {
namespace {
constexpr int kTail = 3 * Engine::kSampleRate;
static_assert(kCaptureFileRate == Engine::kSampleRate);

bool route_open(const Snapshot& s, const SnapTrack& t) {
  // Track and master faders can be raised by any later automation point.
  // Reject closed routes, not initial fader positions. Check the whole rendered PCM.
  if (!t.audible || !t.mix_open) return false;
  if (!t.mix_group) return true;
  const auto gain = s.group_gains[t.mix_group - 1];
  return gain.left > 0 || gain.right > 0;
}

// Check the actual pitched assets, not output energy: rests and probability
// misses are legal, whereas a broken referenced sample must not pass as silence.
const char* inspect_clip(const SnapTrack& t, const Track& src, const SnapClip& clip, bool& playable,
                         const SnapPlacement* at = nullptr) {
  for (const auto& n : clip.notes) {
    if (!n.velocity || !n.probability) continue;
    if (at && ((int64_t(n.start) - at->offset % clip.length + clip.length) % clip.length) >= at->length)
      continue;
    if (t.instrument == InstrumentType::MidiOut) return "external MIDI needs an audio return";
    if (t.instrument == InstrumentType::Sampler) {
      const auto loaded = [](const SampleData* d) { return d && d->frames >= 2; };
      if (t.sampler.mode == SamplerMode::Kit) {
        const int pad = n.pitch - kKitFirstNote;
        if (pad < 0 || pad >= kKitSlots || src.sampler.kit[pad].sample.empty()) continue;
        if (!loaded(t.kit[pad])) return "missing kit sample";
        if (t.sampler.kit[pad].level <= 0) continue;
      } else if (t.sampler.mode == SamplerMode::Multi) {
        if (t.zones.empty()) return "missing Multi preset";
        if (std::none_of(t.zones.begin(), t.zones.end(), [&](const SnapZone& z) {
               return loaded(z.sample) && n.pitch >= z.lo_key && n.pitch <= z.hi_key &&
                      n.velocity >= z.lo_vel && n.velocity <= z.hi_vel;
             })) return "no loaded Multi zone for this note";
      } else {
        if (!loaded(t.sample)) return "missing sample";
        if (t.sampler.mode == SamplerMode::Slice) {
          SnapSampler settings = t.sampler;
          for (size_t i = 0; i < std::min<size_t>(kMaxLanesPerClip, clip.lanes.size()); ++i)
            settings.set(clip.lanes[i].param, clip.lanes[i].value_at(n.start));
          for (int i = 0; i < n.num_locks; ++i) settings.set(n.locks[i].id, n.locks[i].value);
          const int index = n.pitch - settings.root;
          if (index < 0 || index >= (settings.slice_transients ? int(t.slice_points.size()) - 1 : settings.slices))
            continue;
        }
      }
    }
    playable = true;
  }
  return nullptr;
}

std::string track_issue(int i, const char* reason) {
  return "Track " + std::to_string(i + 1) + ": " + reason;
}

std::string inspect_chain(const Project& p, const Snapshot& s) {
  if (s.song_admission != SongAdmission::Ready) return "Song unavailable. Check scenes, MIDI routing and device limits.";
  if (!s.mix_routing_valid || !s.insert_fx_plan_valid) return "Check routing and inserts.";
  bool playable = false;
  for (int i = 0; i < int(s.tracks.size()); ++i) {
    const auto& t = s.tracks[i];
    if (!route_open(s, t)) continue;
    Tick claim = s.song_plan.total_ticks;
    if (t.session_column >= 0) {
      const auto& column = s.session.columns[t.session_column];
      for (int j = 0; j < s.song_plan.count; ++j) {
        const auto& entry = s.song_plan.entries[j];
        const auto& slot = column.slots[entry.row];
        if (slot.clip || slot.stop) claim = std::min(claim, entry.start);
        if (!slot.clip) continue;
        if (const char* reason = inspect_clip(t, p.tracks[i], *slot.clip, playable))
          return track_issue(i, reason);
      }
    }
    // An empty cell keeps Arrangement until the first launch or STOP. This
    // export intentionally has no backing; never silently omit that interval.
    for (const auto& at : t.placements)
      if (claim > 0 && (p.loop || at.start < claim) &&
          (!at.clip->notes.empty() || !at.clip->lanes.empty()))
        return track_issue(i, "Arrangement backing. Add a first-scene STOP or Clip before export.");
  }
  return playable ? "" : "No playable internal source in this Song. Check notes, mute and solo.";
}
}  // namespace

std::string App::arrangement_range() const {
  const auto end = project_.song_end();
  if (end <= 0) return "Arrange empty";
  const auto bars = (int64_t(end) + project_.bar_ticks() - 1) / project_.bar_ticks();
  return "Arr 1-" + std::to_string(bars) + " +3s";
}

bool App::arrangement_export_ready(bool /*master*/) {
  if (project_.song_end() <= 0) {
    message("Arrangement empty. Use Session Export or Song > Render Song WAV.", 5);
    return false;
  }
  if (!valid_mix_routing(project_) || !valid_insert_fx(project_)) {
    message("Check mixer routing and inserts", 4);
    return false;
  }
  const double frames = std::max(project_.bar_ticks(), project_.song_end()) *
      (60.0 * Engine::kSampleRate / kTicksPerQuarter) / project_.tempo + kTail;
  if (!(frames > 0 && frames < 0x7fffffff / 8) || !capture_has_memory(uint64_t(frames) * 16 + (2u << 20))) {
    message("Not enough memory for this Arrangement. Use Song for streaming.", 5);
    return false;
  }
  for (const auto& t : project_.tracks)
    if (!t.arrangement.empty() && t.instrument == InstrumentType::Sampler &&
        t.sampler.mode == SamplerMode::Multi && !t.sampler.preset.empty()) load_multisample(t.sampler.preset);
  finish_loading();
  auto s = build_snapshot(project_, p_.max_tracks(), 1,
      [this](const std::string& path) { return load_sample(path).get(); },
      [this](const std::string& path) { return load_multisample(path); });
  bool playable = false;
  for (int i = 0; i < int(s->tracks.size()); ++i) {
    const auto& t = s->tracks[i];
    if (!route_open(*s, t)) continue;
    if (t.placements.size() != project_.tracks[i].arrangement.size()) {
      message(track_issue(i, "invalid Arrangement placement"), 4); return false;
    }
    for (const auto& at : t.placements)
      if (const char* why = inspect_clip(t, project_.tracks[i], *at.clip, playable, &at)) {
        message(track_issue(i, why), 5); return false;
      }
  }
  if (!playable) message("No audible internal Arrangement notes. Check mute, solo and clips.", 5);
  return playable;
}

struct App::SongRenderWork {
  enum Phase { Rendering, Cancelled, Publishing, Finished };
  std::atomic<int> phase{Rendering}, percent{0};
  int displayed = -1;
  std::string name, path, error;
  bool take = false;
  CapturePublish result = CapturePublish::Failed;
  CaptureFile file;
  std::vector<std::shared_ptr<const SampleData>> pins;
  std::unique_ptr<Snapshot> snapshot;
  uint64_t frames = 0;
  std::thread writer;
  ~SongRenderWork() {
    cancel();
    if (writer.joinable()) writer.join();
  }
  void cancel() {
    int expected = Rendering;
    phase.compare_exchange_strong(expected, Cancelled);
  }
  void render(int voices, int synths) {
    auto engine = std::make_unique<Engine>(voices, synths);
    const Engine::SessionRequest start{Engine::SessionAction::StartSong, snapshot->session.epoch,
                                       snapshot->revision, snapshot->session.generation};
    if (!engine->submit(std::move(snapshot)) || !engine->request_session(start)) {
      error = "Could not queue the offline Song"; return;
    }
    std::array<float, 2 * 1024> pcm;
    for (uint64_t pos = 0; pos < frames;) {
      if (phase.load() == Cancelled) return;
      const int n = int(std::min<uint64_t>(pcm.size() / 2, frames - pos));
      engine->render(pcm.data(), n);
      const auto state = engine->song_state();
      if (!state.active && (state.result != Engine::SessionResult::Applied || pos + n + 1 < frames - kTail)) {
        error = "Offline Song stopped before the final section"; return;
      }
      if (!file.append(pos, pcm.data(), n, error)) return;
      pos += n;
      percent.store(int(100 * pos / frames));
    }
    if (engine->song_state().active || engine->song_state().result != Engine::SessionResult::Applied) {
      error = "Song did not reach its final boundary"; return;
    }
    if (phase.load() == Cancelled) return;
    const auto& peak = file.overview().peak;
    if (peak[0] == 0 && peak[1] == 0) {
      error = "Silent render. Check automation, levels and probability. No WAV saved."; return;
    }
    if (!file.seal(0, frames, error)) return;
    int expected = Rendering;
    if (phase.compare_exchange_strong(expected, Publishing)) result = file.publish(name, path, error);
  }
};

void App::review_song_render() {
  if (!song_editable()) return;
  refresh_song_view();
  if (!song_plan_error_.empty()) { show_notice("Song WAV", song_plan_error_); return; }
  if (!capture_file_supported(p_.portable_root_fd())) { message("No protected renders folder", 4); return; }
  const auto revision = history_.revision(), epoch = session_grid_.epoch, generation = session_grid_.generation;
  const auto blank = [] { return std::string(); };
  open_inspector("Render Song WAV", {
    {"Song 1-" + std::to_string(song_total_bars_) + " bars + 3s tail", blank, nullptr, nullptr, true},
    {"Master FX / 48k stereo float", blank, nullptr, nullptr, true},
    {"Fresh seed, not live takes", blank, nullptr, nullptr, true},
    {"Cancel", blank, nullptr, [this] { close_inspector(); }},
    {"Render to WAV", [] { return std::string("Song only"); }, nullptr, [this, revision, epoch, generation] {
      if (!song_selection_current(revision, epoch) || generation != session_grid_.generation) {
        message("Song changed; review again", 4); return;
      }
      close_inspector();
      start_song_render();
    }}
  }, "No Arrangement, Tape, boost or Perform gestures. B cancels before publish.");
}

void App::start_song_render() {
  if (!song_editable() || song_render_) return;
  if (project_.midi_clock == MidiClock::Follow) { message("Use internal clock for Song WAV", 4); return; }
  if (const char* reason = save_exit_blocker()) { message(reason, 4); return; }
  if (pick_.track >= 0 || perf_macro_.active() || engine_->performance_macro_busy() || voices_.track >= 0) {
    message("Finish live edits and audition before rendering", 4); return;
  }
  if (!capture_has_memory(8u << 20)) { message("Not enough memory for offline Song", 4); return; }
  auto job = std::make_shared<SongRenderWork>();
  // Snapshot the already-loaded PCM only. No worker reads a live App cache or
  // shares a mutable plugin with the callback.
  job->snapshot = build_snapshot(project_, p_.max_tracks(), 1,
    [this, &job](const std::string& path) -> const SampleData* {
      auto i = samples_.find(sample_key(path));
      if (i == samples_.end() || !load_sample(path)) return nullptr;
      job->pins.push_back(i->second);
      return i->second.get();
    }, [this](const std::string& path) -> const Multisample* {
      auto i = multisamples_.find(path);
      return i == multisamples_.end() || multisample_missing(path) ? nullptr : i->second.get();
    });
  auto& s = *job->snapshot;
  project_session(s, project_, session_grid_);
  const std::string why = inspect_chain(project_, s);
  if (!why.empty()) { show_notice("Song not rendered", why); return; }
  s.loop = false;
  s.midi_clock_out = false;
  for (auto& t : s.tracks) { t.placements.clear(); t.arrangement_clips.clear(); t.arrangement_cc = 0; }
  // One conversion for the entire chain; individual edges belong to Engine.
  const double frames = double(s.song_plan.total_ticks) * 60 * Engine::kSampleRate / (kTicksPerQuarter * double(s.tempo));
  if (!(frames > 0 && frames <= kSongFileMaxFrames - kTail)) { message("Song plus tail exceeds one hour", 4); return; }
  job->frames = uint64_t(std::llround(frames)) + kTail;
  job->name = "Song";
  for (const unsigned char ch : project_.name) {
    if (job->name.size() >= 42) break;
    if (std::isalnum(ch) || ch == '-' || ch == '_' || ch == ' ') {
      if (job->name.size() == 4) job->name += " ";
      job->name += char(ch);
    }
  }
  while (job->name.back() == ' ') job->name.pop_back();
  launch_song_render(std::move(job));
}

std::string App::validate_take_audio(const Project& source, const Snapshot& snapshot) {
  return inspect_chain(source, snapshot);
}

void App::render_take_wav(std::unique_ptr<Snapshot> snapshot, std::vector<std::shared_ptr<const SampleData>> pins) {
  const double n = double(snapshot->song_plan.total_ticks) * 60 * Engine::kSampleRate /
                   (kTicksPerQuarter * double(snapshot->tempo));
  if (!(n > 0 && n <= kSongFileMaxFrames - kTail)) { message("Take plus tail exceeds one hour", 4); return; }
  auto job = std::make_shared<SongRenderWork>();
  job->snapshot = std::move(snapshot);
  job->pins = std::move(pins);
  job->frames = uint64_t(std::llround(n)) + kTail;
  job->take = true;
  job->name = "Take rebuilt";
  launch_song_render(std::move(job));
}

void App::launch_song_render(std::shared_ptr<SongRenderWork> job) {
  if (!job->file.begin(p_.portable_root_fd(), job->error, nullptr, CaptureDestination::SongRender)) {
    show_notice(job->take ? "Take not rendered" : "Song not rendered", job->error); return;
  }
  song_render_ = job;
  auto* w = job.get();  // App owns the job; its destructor always signals and joins this thread.
  w->writer = std::thread([w, voices = p_.max_voices(), synths = p_.max_synth_voices()] {
    w->render(voices, synths);
    if (w->phase.load() == SongRenderWork::Cancelled) w->error = "Cancelled. No WAV published.";
    w->phase.store(SongRenderWork::Finished);
  });
  input_.wait_for_neutral();
  show_notice(job->take ? "Rendering take" : "Rendering Song", "0%   B: cancel");
}

void App::pump_song_render() {
  auto& w = *song_render_;
  if (input_.pressed(kB)) w.cancel();
  const int phase = w.phase.load();
  if (phase == SongRenderWork::Finished) {
    const bool ok = w.result == CapturePublish::Saved;
    const bool uncertain = w.result == CapturePublish::Uncertain;
    show_notice(ok ? (w.take ? "Take WAV saved" : "Song WAV saved") : uncertain ? "Check renders folder" :
                (w.take ? "Take not rendered" : "Song not rendered"),
                ok ? w.path : w.error + (uncertain ? " Check before retrying." : ""));
    song_render_.reset();
    input_.wait_for_neutral();
    return;
  }
  const int progress = phase == SongRenderWork::Cancelled ? 102 : phase == SongRenderWork::Publishing ? 101 : w.percent.load();
  if (progress == w.displayed) return;
  w.displayed = progress;
  show_notice(w.take ? "Rendering take" : "Rendering Song", progress == 102 ? "Cancelling..." : progress == 101 ? "Publishing..." :
              progress == 100 ? "Checking WAV...   B: cancel" : std::to_string(progress) + "%   B: cancel");
}
}  // namespace twill
