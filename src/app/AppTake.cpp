// Live Session -> independent, editable Arrangement placements. All cloning,
// validation and bounded excerpt audition happen on the main thread.
#include "app/App.h"
#include "app/CaptureFile.h"
#include "model/SongExport.h"

#include <algorithm>
#include <cmath>

namespace twill {
namespace {
std::string blank() { return {}; }
std::string take_label(const SessionTake& t) {
  using T = SessionTake;
  switch (t.status.load()) {
    case T::Idle: return "Arm";
    case T::Arm: return "Launch to start";
    case T::Waiting: return "Next bar";
    case T::Recording: return "REC " + std::to_string(t.bars.load()) + " / finish";
    case T::Ending: return "Ending at bar";
    case T::Ready: return "Review take";
    default: return "Incomplete";
  }
}
}

// The live render snapshot may legitimately change during a cancelled audition.
// Retain authored data and immutable PCM owners on the UI thread instead. Only
// the original epoch, slot bindings, source identities AND content may append.
struct App::TakeSource {
  uint64_t snapshot = 0, project_id = 0;
  Project project;
  SessionGrid grid;
  std::map<std::string, std::shared_ptr<const SampleData>> pcm;
  std::map<std::string, std::shared_ptr<const Multisample>> multi;
};

bool App::retain_take_source() {
  if (!capture_has_memory(16u << 20)) return false;
  size_t room = 8u << 20;
  auto reserve = [&](size_t count, size_t bytes = 1) {
    if (count > room / bytes) return false;
    room -= count * bytes;
    return true;
  };
  if (!reserve(project_.tracks.size(), sizeof(Track)) || !reserve(project_.clips.size(), sizeof(Clip)) ||
      !reserve(project_.actions.size(), sizeof(PerformanceAction)) || !reserve(project_.name.size())) return false;
  for (const auto& clip : project_.clips) {
    if (!reserve(clip.name.size()) || !reserve(clip.notes.size(), sizeof(Note)) ||
        !reserve(clip.lanes.size(), sizeof(Lane))) return false;
    for (const auto& lane : clip.lanes) if (!reserve(lane.points.size(), sizeof(LanePoint))) return false;
  }
  auto source = std::make_shared<TakeSource>();
  const auto pin = [&](const std::string& path) {
    if (path.empty() || source->pcm.count(path)) return true;
    if (!reserve(path.size() + 128)) return false;
    const auto i = samples_.find(sample_key(path));
    source->pcm[path] = i == samples_.end() ? nullptr : i->second;
    return true;
  };
  for (const auto& track : project_.tracks) {
#if TWILL_PLUGINS
    if (track.instrument == InstrumentType::Plugin || !track.plugin.state.empty()) return false;
#endif
    const auto& sm = track.sampler;
    if (!reserve(track.name.size() + sm.sample.size() + sm.preset.size()) ||
        !reserve(track.arrangement.size(), sizeof(Placement))) return false;
    for (const auto& pad : sm.kit) if (!reserve(pad.sample.size())) return false;
    if (track.instrument != InstrumentType::Sampler) continue;
    if (!pin(sm.sample)) return false;
    for (const auto& pad : sm.kit) if (!pin(pad.sample)) return false;
    if (sm.mode == SamplerMode::Multi && !sm.preset.empty()) {
      const auto it = multisamples_.find(sm.preset);
      if (it == multisamples_.end()) return false;
      source->multi[sm.preset] = it->second;
      for (const auto& zone : it->second->zones) if (!pin(zone.sample)) return false;
    }
  }
  source->snapshot = snapshot_counter_;
  source->project_id = mix_project_generation_;
  source->project = project_;
  // Never copy the grid's potentially long history of removed tracks.
  auto& g = source->grid;
  g.epoch = session_grid_.epoch;
  g.generation = session_grid_.generation;
  g.scenes = session_grid_.scenes;
  g.columns = session_grid_.columns;
  g.fill_bars = session_grid_.fill_bars;
  g.song = session_grid_.song;
  take_source_ = std::move(source);
  return true;
}

bool App::take_source_current() const {
  if (!take_source_ || take_source_->snapshot != engine_->session_take().snapshot ||
      take_source_->project_id != mix_project_generation_) return false;
  // An ordinary first Save may disambiguate the visible title. It is not a
  // source identity: compare every other field, retaining the project epoch.
  take_source_->project.name = project_.name;
  const auto& src = *take_source_;
  const auto& g = src.grid;
  if (g.epoch != session_grid_.epoch || g.generation != session_grid_.generation ||
      g.scenes != session_grid_.scenes || g.fill_bars != session_grid_.fill_bars ||
      g.song != session_grid_.song || !(src.project == project_)) return false;
  for (size_t i = 0; i < g.columns.size(); ++i) {
    const auto& a = g.columns[i];
    const auto& b = session_grid_.columns[i];
    if (a.track != b.track || a.reset != b.reset || a.clips != b.clips ||
        a.stops != b.stops || a.fills != b.fills) return false;
  }
  for (size_t i = 0; i < project_.tracks.size(); ++i) {
    const auto& a = src.project.tracks[i];
    const auto& b = project_.tracks[i];
    if (a.session_id != b.session_id || a.session_reset != b.session_reset ||
        a.mix_track_id != b.mix_track_id || a.mix_source_reset != b.mix_source_reset) return false;
  }
  for (size_t i = 0; i < project_.clips.size(); ++i)
    if (src.project.clips[i].session_only != project_.clips[i].session_only) return false;
  for (const auto& entry : src.pcm) {
    const auto i = samples_.find(sample_key(entry.first));
    if ((i == samples_.end() ? nullptr : i->second.get()) != entry.second.get()) return false;
  }
  for (const auto& entry : src.multi) {
    const auto i = multisamples_.find(entry.first);
    if (i == multisamples_.end() || i->second != entry.second) return false;
  }
  return true;
}

// Rebuild actual switches, not the authored Song chain. Each distinct simultaneous
// change is a temporary row; EMPTY keeps the previous owner, STOP releases it.
// Use the ordinary Song scheduler for true Kit handoffs and end-of-take releases.
// Do not approximate unsupported Fill, mix action or left-cropped run semantics.
std::unique_ptr<Snapshot> App::take_reconstruction(std::string& why) {
  const auto& t = engine_->session_take();
  auto fail = [&](const char* reason) -> std::unique_ptr<Snapshot> { why = reason; return {}; };
  if (t.status.load() != SessionTake::Ready || !take_source_ || t.snapshot != take_source_->snapshot ||
      t.epoch != take_source_->grid.epoch || t.layout != take_source_->grid.generation ||
      !t.count || t.count > t.events.size() || t.length < 1 || t.bar <= 0 || t.length % t.bar)
    return fail("No complete take");
  if (t.action_count) return fail("Use editable preview for recorded mix actions");
  if (!capture_has_memory(24u << 20)) return fail("Not enough memory for take replay");
  const auto& src = *take_source_;
  SessionGrid grid = src.grid;
  grid.song.clear();
  for (auto& col : grid.columns) { col.clips = {}; col.stops = {}; }
  using Row = std::array<SessionSlot, SessionGrid::kColumns>;
  std::vector<Row> rows;
  std::vector<Tick> starts;
  for (size_t i = 0; i < t.count;) {
    const Tick tick = t.events[i].tick;
    if (tick < 0 || tick >= t.length || (!starts.empty() && tick <= starts.back()) ||
        (starts.empty() && tick != 0) || starts.size() >= kMaxSongSections)
      return fail("Take needs a longer replay plan");
    Row row{};
    while (i < t.count && t.events[i].tick == tick) {
      const auto& e = t.events[i++];
      const int col = src.grid.column_for_track(e.track);
      if (col < 0 || row[col].clip || row[col].stop || e.offset || e.fill)
        return fail("Use editable preview for Fill or mid-clip starts");
      if (e.id && (!e.run || e.row < 0 || e.row >= SessionGrid::kScenes ||
                   src.grid.columns[col].clips[e.row] != e.id)) return fail("Invalid recorded source");
      row[col] = {e.id, !e.id};
    }
    const int index = int(std::find(rows.begin(), rows.end(), row) - rows.begin());
    if (index >= SessionGrid::kScenes) return fail("More than 8 distinct take switches");
    if (index == int(rows.size())) {
      rows.push_back(row);
      for (int col = 0; col < SessionGrid::kColumns; ++col) {
        grid.columns[col].clips[index] = row[col].clip;
        grid.columns[col].stops[index] = row[col].stop;
      }
    }
    starts.push_back(tick);
    grid.song.push_back({grid.scenes[index], 1, {}});
  }
  auto s = build_snapshot(src.project, p_.max_tracks(), 1,
    [&src](const std::string& path) -> const SampleData* {
      auto it = src.pcm.find(path); return it == src.pcm.end() ? nullptr : it->second.get();
    }, [&src](const std::string& path) -> const Multisample* {
      auto it = src.multi.find(path); return it == src.multi.end() ? nullptr : it->second.get();
    });
  for (auto& track : s->tracks) {
    track.placements.clear(); track.arrangement_clips.clear(); track.arrangement_cc = 0;
  }
  s->loop = s->midi_clock_out = false;
  s->actions.clear();
  project_session(*s, src.project, grid);
  auto& plan = s->song_plan;
  if (s->song_admission != SongAdmission::Ready || plan.count != int(starts.size()))
    return fail("Take cannot be replayed on this device");
  plan.total_ticks = t.length;
  for (size_t i = 0; i < starts.size(); ++i) {
    plan.entries[i].start = starts[i];
    plan.entries[i].duration = (i + 1 == starts.size() ? t.length : starts[i + 1]) - starts[i];
  }
  why = validate_take_audio(src.project, *s);
  if (!why.empty()) return {};
  return s;
}

void App::listen_to_take(bool save) {
  if (engine_->playing() || engine_->play_start_pending() || session_locked() || song_render_ ||
      portable_busy() || song_busy() || tape_main_ || music_capture_claimed() || recording_ || sampling_) {
    message("Stop playback and finish other recording or saving first", 4); return;
  }
  std::string why;
  auto s = take_reconstruction(why);
  if (!s) { message(why, 4); return; }
  if (save) {
    std::vector<std::shared_ptr<const SampleData>> pins;
    for (const auto& entry : take_source_->pcm) if (entry.second) pins.push_back(entry.second);
    close_inspector();
    render_take_wav(std::move(s), std::move(pins));
    return;
  }
  const int frames = bounce_frames(take_source_->project, std::min(s->song_plan.total_ticks, 4 * s->bar_ticks));
  if (frames < 1 || uint64_t(frames) > kCaptureFileMaxFrames ||
      !capture_has_memory(uint64_t(frames) * 20 + (24u << 20))) {
    message("Preview exceeds 30 s or available memory", 4); return;
  }
  auto offline = std::make_unique<Engine>(p_.max_voices(), p_.max_synth_voices());
  const Engine::SessionRequest start{Engine::SessionAction::StartSong, s->session.epoch,
                                     s->revision, s->session.generation};
  if (!offline->submit(std::move(s)) || !offline->request_session(start)) {
    message("Take preview unavailable", 4); return;
  }
  std::vector<float> pcm(size_t(frames) * 2);
  for (int i = 0; i < frames; i += 512) offline->render(pcm.data() + i * 2, std::min(frames - i, 512));
  const auto result = offline->song_state();
  if ((!result.active && result.result != Engine::SessionResult::Applied) ||
      !std::all_of(pcm.begin(), pcm.end(), [](float v) { return std::isfinite(v); })) {
    message("Take preview interrupted", 4); return;
  }
  play_capture_preview(encode_wav16(pcm.data(), frames));
  draft_preview_ = true;
}

InspectorField App::take_field() {
  return {"Record Arrangement", [this] { return take_label(engine_->session_take()); },
          nullptr, [this] { open_session_take(); }};
}

void App::update_take_notice() {
  auto& take = engine_->session_take();
  auto s = take.status.load();
  if (s == SessionTake::Idle) take_source_.reset();
  if (take_seen_ == s && take_seen_bar_ == take.bars.load()) return;
  take_seen_bar_ = take.bars.load();
  if (view_ == View::Session) invalidate(content_);
  if (take_seen_ == s) return;
  take_seen_ = s;
  if (s == SessionTake::Ready) message(engine_->playing() ? "Take ready: stop, then X > Record Arrangement" :
                                       "Take ready: X > Record Arrangement", 5);
  else if (s > SessionTake::Ready) message("Incomplete take: X > Record Arrangement for reason", 5);
}

bool App::build_session_take(SongExportBatch& batch, std::string& why) {
  if (engine_->playing() || session_locked() || engine_->play_start_pending() || song_busy() || tape_main_ ||
      music_capture_claimed() || recording_ || sampling_ || portable_busy() || song_render_) {
    why = "Stop playback and finish recording or saving first";
    return false;
  }
  auto& t = engine_->session_take();
  if (t.status.load(std::memory_order_acquire) != SessionTake::Ready || voices_.projection || recall_.ticket ||
      synced_voice_ticket_ != voice_ticket_ || synced_recall_ != recall_.ticket ||
      synced_session_ != session_grid_.generation || synced_revision_ != history_.revision() ||
      synced_loads_ != loads_done_ || synced_transport_ != transport_changes_ ||
      engine_->playing_revision() != snapshot_counter_) {
    why = "Finish audition and wait for audio, then review the take again.";
    return false;
  }
  if (!capture_has_memory(20u << 20)) { why = "Not enough memory to append"; return false; }
  if (!take_source_current()) {
    why = "Original sources changed. Undo the edit or save a rebuilt take WAV when available.";
    return false;
  }
  // The terminal journal is leased to this UI until explicit discard. Only
  // rebase the edit guard after exact equality; keep its recording snapshot ID.
  t.revision = history_.revision();
  return prepare_session_take(project_, session_grid_, history_, t, batch, why, [this](const std::string& path) {
    const auto found = samples_.find(sample_key(path));
    return found != samples_.end() && found->second ? found->second->frames : 0;
  });
}

void App::preview_session_take() {
  SongExportBatch batch;
  std::string why;
  if (!build_session_take(batch, why)) { message(why, 5); return; }
  const auto& take = engine_->session_take();
  const Tick at = take_preview_bar_ * take.bar;
  const Tick width = std::min(take.length - at, 4 * take.bar);
  const auto frames = bounce_frames(project_, width);
  if (frames < 1 || uint64_t(frames) > kCaptureFileMaxFrames ||
      !capture_has_memory(uint64_t(frames) * 20 + (12u << 20))) {
    message("Preview exceeds 30 s or available memory", 4); return;
  }
  Project trial = project_;
  for (auto& track : trial.tracks) track.arrangement.clear();
  trial.clips.clear();
  trial.actions.clear();
  for (auto a : batch.actions) {
    a.start = std::max(at, a.start - batch.append_start) - at;
    a.end = std::min(at + width, a.end - batch.append_start) - at;
    if (a.end > a.start) trial.actions.push_back(a);
  }
  for (auto& piece : batch.clips) {
    auto pl = piece.placements.front();
    const Tick begin = pl.start - batch.append_start, end = begin + pl.length;
    const Tick left = std::max(at, begin), right = std::min(at + width, end);
    if (right <= left) continue;
    pl.start = left - at;
    pl.length = right - left;
    pl.offset = Tick((int64_t(pl.offset) + left - begin) % piece.content.length);
    pl.clip_id = piece.content.id = ClipId(trial.clips.size() + 1);
    trial.tracks[piece.content.track].arrangement.push_back(pl);
    trial.clips.push_back(std::move(piece.content));
  }
  const auto pcm = render_offline_frames(trial, true, frames);
  if (pcm.size() != size_t(frames) * 2 ||
      !std::all_of(pcm.begin(), pcm.end(), [](float x) { return std::isfinite(x); })) {
    message("Could not render this excerpt", 4); return;
  }
  play_capture_preview(encode_wav16(pcm.data(), frames));
  draft_preview_ = true;
}

void App::open_session_take() {
  using T = SessionTake;
  auto& t = engine_->session_take();
  const auto state = t.status.load(std::memory_order_acquire);
  close_inspector();
  std::vector<InspectorField> items;
  const auto discard = [this] {
    close_inspector();
    engine_->session_take().discard();
    take_source_.reset();
    message("Take discarded. Session unchanged.", 3);
  };
  if (state == T::Idle) {
    const auto arm = [this](bool isolated) {
      close_inspector();
      if (const auto* why = save_exit_blocker()) { message(why, 4); return; }
      sync_engine();
      if (!audio_ok_ || project_.midi_clock == MidiClock::Follow || engine_->workers() ||
          recording_ || sampling_ || tape_main_ || arp_.listening || arp_.take || song_busy() ||
          music_capture_claimed() || (engine_->playing() && !engine_->session_mode()) ||
          engine_->performance_macro_busy()) {
        message("Use internal Session; finish other recording and release FX before arming", 5); return;
      }
      if (project_.bar_ticks() <= 0) { message("Check the project meter", 4); return; }
      if (isolated && (engine_->playing() || engine_->play_start_pending() || session_locked() ||
                       engine_->position() % project_.bar_ticks() != 0)) {
        message("Stop at a bar line before arming Session only", 5); return;
      }
      if (voices_.projection || voice_ticket_ != synced_voice_ticket_ || recall_.ticket || synced_recall_ ||
          synced_revision_ != history_.revision() || synced_session_ != session_grid_.generation ||
          synced_loads_ != loads_done_ || snapshot_counter_ != engine_->playing_revision()) {
        message("Waiting for audio. Try again", 3); return;
      }
      if (!retain_take_source()) {
        message("Cannot retain sources. Check available memory and loaded instruments.", 5); return;
      }
      if (!engine_->session_take().arm(session_grid_.epoch, session_grid_.generation, snapshot_counter_,
                                       history_.revision(), project_.bar_ticks(), isolated)) {
        take_source_.reset();
        message("Waiting for audio. Try again", 3); return;
      }
      message(engine_->playing() ? "Recording starts next bar" : "Armed. Launch a Scene or clip.", 4);
    };
    items.push_back({"Arm at bar", [] { return std::string("Internal"); }, nullptr, [arm] { arm(false); }});
    const auto states = engine_->session_states();
    std::string backing;
    for (int col = 0; col < SessionGrid::kColumns; ++col) {
      const int tr = session_grid_.track_index(project_, col);
      if (tr < 0 || states[col].active >= 0 || states[col].muted || project_.tracks[tr].mute ||
          project_.tracks[tr].arrangement.empty()) continue;
      if (!engine_->playing() && (session_grid_.columns[col].clips[session_row_] ||
                                 session_grid_.columns[col].stops[session_row_])) continue;
      if (!backing.empty()) backing += " ";
      backing += "T" + std::to_string(tr + 1);
    }
    if (!backing.empty()) {
      items.push_back({"Backing", [backing] { return backing; }, nullptr, nullptr, true});
      if (!engine_->playing())
        items.push_back({"Arm Session only", [] { return std::string("Mute gaps until Stop"); }, nullptr,
                         [arm] { arm(true); }});
      else items.push_back({"STOP backing tracks first", blank, nullptr, nullptr, true});
    }
    items.push_back({"Clips, Fill, HP/LP, Group mutes", blank, nullptr, nullptr, true});
    items.push_back({"Quantized only. No live input", blank, nullptr, nullptr, true});
    items.push_back({"No edits, Solo or external MIDI", blank, nullptr, nullptr, true});
    items.push_back({"Stop: recover complete bars", blank, nullptr, nullptr, true});
    items.push_back({"Cancel", blank, nullptr, [this] { close_inspector(); }});
  } else if (state < T::Ready) {
    items.push_back({"Finish at next bar", [this] { return take_label(engine_->session_take()); }, nullptr, [this] {
      close_inspector();
      auto& t = engine_->session_take();
      if (t.status.load() != SessionTake::Recording) { message("Wait for recording to start or finish", 3); return; }
      t.finish_requested.store(true, std::memory_order_release);
      message("Finish queued. Keep playing to next bar", 4);
    }});
    items.push_back({"Discard take", blank, nullptr, discard});
  } else if (state == T::Ready) {
    SongExportBatch batch;
    std::string why;
    if (build_session_take(batch, why)) {
      take_preview_bar_ = 0;
      const int bars = t.length / t.bar, first = batch.append_start / t.bar + 1;
      items.push_back({"Append bars " + std::to_string(first) + "-" + std::to_string(first + bars - 1),
        [n = t.count] { return std::to_string(n) + " events"; }, nullptr, nullptr, true});
      if (t.action_count) {
        auto cursor = std::make_shared<int>(0);
        items.push_back({"Action", [this,cursor] {
          const auto& take = engine_->session_take();
          const auto& a = take.actions[size_t(*cursor)];
          std::string name;
          switch (a.filter) {
            case PerformanceFilter::HighPass: name = "HP"; break;
            case PerformanceFilter::LowPass: name = "LP"; break;
            case PerformanceFilter::Stutter: name = "ST"; break;
            case PerformanceFilter::TapeStop: name = "TS"; break;
            case PerformanceFilter::HalfTime: name = "HT"; break;
            case PerformanceFilter::Wash: name = "WS"; break;
            default: break;
          }
          if (a.muted_groups & 1) name += " -A";
          if (a.muted_groups & 2) name += " -B";
          return std::to_string(*cursor + 1) + "/" + std::to_string(take.action_count) + " " + name +
              " " + std::to_string(a.start) + "-" + std::to_string(a.end);
        }, [cursor,n = int(t.action_count)](int step, bool coarse) {
          *cursor = std::clamp(*cursor + step * (coarse ? 8 : 1), 0, n - 1);
        }});
      }
      auto index = std::make_shared<int>(0);
      items.push_back({"Switch", [this,index] {
        const auto& take = engine_->session_take();
        const auto& e = take.events[size_t(*index)];
        const int col = session_grid_.column_for_track(e.track);
        return std::to_string(*index + 1) + ": " + std::to_string(e.tick / take.bar + 1) + "+" +
            std::to_string(e.tick % take.bar) + " T" + std::to_string(session_grid_.track_index(project_, col) + 1) +
            (e.id ? (e.fill ? " Fill " : " Clip ") + std::to_string(e.id) + " @" + std::to_string(e.offset) : " STOP");
      }, [index,n = int(t.count)](int step, bool coarse) {
        *index = std::clamp(*index + step * (coarse ? 8 : 1), 0, n - 1);
      }});
      items.push_back({"Preview up to 4 bars", [this] { return "From " + std::to_string(take_preview_bar_ + 1); },
        [this,bars](int step, bool coarse) {
          take_preview_bar_ = std::clamp(take_preview_bar_ + step * (coarse ? 4 : 1), 0, bars - 1);
        }, [this] { preview_session_take(); }});
      items.push_back({"Confirm append", [] { return std::string("One Undo"); }, nullptr, [this] {
        close_inspector();
        SongExportBatch batch;
        std::string why;
        if (!build_session_take(batch, why) || !history_.append_song_arrangement(batch, why)) {
          show_notice("Not appended", why); return;
        }
        engine_->session_take().discard();
        take_source_.reset();
        message("Take added. Select+B undoes. Save to keep.", 5);
      }});
    } else {
      // Never direct a Take to the unrelated, pre-authored Song chain.
      const auto suggestion = why.find("; render Song instead");
      if (suggestion != std::string::npos) why.erase(suggestion);
      items.push_back({"Why not ready?", blank, nullptr, [this,why] { close_inspector(); show_notice("Take", why); }});
      message(why, 5);
    }
    if (!engine_->playing() && !session_locked()) {
      std::string replay_error;
      if (take_reconstruction(replay_error)) {
        items.push_back({"Rebuilt take / fresh seed", blank, nullptr, nullptr, true});
        items.push_back({"Listen to take", [] { return std::string("First 4 bars"); }, nullptr,
                         [this] { listen_to_take(false); }});
        items.push_back({"Save take WAV", [] { return std::string("Full + 3s"); }, nullptr,
                         [this] { listen_to_take(true); }});
      } else if (!replay_error.empty()) {
        items.push_back({"Replay limits", blank, nullptr,
                         [this,replay_error] { show_notice("Take replay", replay_error); }});
      }
    }
    items.push_back({"Close / keep take", blank, nullptr, [this] { close_inspector(); }});
    items.push_back({"Discard take", blank, nullptr, discard});
  } else {
    const std::string why = state == T::Full ? "Take limit reached: no partial append" :
      state == T::Mixed ? (t.mixed_track >= 0 ? "T" + std::to_string(t.mixed_track + 1) +
          ": Arrangement backing. Use STOP or arm Session only." : "Track returned to Arrangement during capture") :
      state == T::Unsupported ? "Unsupported mix, clock, live action or source" :
      state == T::Changed ? "Project, tempo or audio snapshot changed" : "Stop or locate interrupted the take";
    items.push_back({"Incomplete take", blank, nullptr, [this,why] { close_inspector(); show_notice("Not appended", why); }});
    if (state == T::Interrupted && t.recoverable > 0 && t.count && t.events[0].tick < t.recoverable) {
      items.push_back({"Keep whole bars", [bars = t.recoverable / t.bar] { return std::to_string(bars); },
        nullptr, [this] {
          auto& take = engine_->session_take();
          if (take.status.load() != SessionTake::Interrupted || !take.recoverable || engine_->playing()) return;
          // Terminal UI lease: trim only after explicit approval. No cleanup in Stop.
          take.length = take.recoverable;
          while (take.count && take.events[take.count - 1].tick >= take.length) --take.count;
          while (take.action_count && take.actions[take.action_count - 1].start >= take.length) --take.action_count;
          take.close_action(take.length);
          if (take.action_count) {
            auto& end = take.actions[take.action_count - 1].end;
            end = std::min(end, take.length);
          }
          take.bars.store(take.length / take.bar);
          take.status.store(SessionTake::Ready, std::memory_order_release);
          open_session_take();
        }});
    }
    items.push_back({"Discard take", blank, nullptr, discard});
    message(why, 5);
  }
  open_inspector("Record Arrangement", std::move(items), "A: select    B: close    Session only");
  session_route_panel_ = true;
}
}  // namespace twill
