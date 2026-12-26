#include "app/App.h"
#include "app/AppPortable.h"
#include "app/AppCapture.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <iterator>
#include <set>

#include "app/ArrangementView.h"
#include "app/DemoSong.h"
#include "app/FactorySounds.h"
#include "app/FactoryCollections.h"
#include "app/InstrumentView.h"
#include "app/MixerView.h"
#include "app/Paper.h"
#include "app/PianoRollView.h"
#include "app/PresetLoader.h"
#include "app/SongNames.h"
#include "Version.h"
#include "engine/PlaitsVoice.h"
#include "model/ProjectFile.h"

namespace twill {

namespace {
// Sizes, in layout units (x2 on the Brick Pro); see the arrangement's for the reasoning.
constexpr float kTopBarH = 32, kHintBarH = 28, kTopText = 16, kHintText = 13;
constexpr float kPanelW = 250, kPanelTitle = 18, kPanelText = 13, kPanelRowH = 24;
constexpr uint64_t kAutosaveDelayUs = 3000000;  // save 3 s after the last edit
constexpr int kStrip = 32;                      // see App::draw
constexpr App::View kTabViews[] = {App::View::Arrangement, App::View::Session, App::View::PianoRoll,
                                   App::View::Instrument, App::View::Mixer};
constexpr App::View kLegacyTabViews[] = {App::View::Arrangement, App::View::PianoRoll,
                                         App::View::Instrument, App::View::Mixer};
bool exports_solo_tracks(const Project& project) {
  return has_mix_routing(project) || has_insert_fx_settings(project);
}

Tick recorded_clip_time(Tick position, const Placement& at, const Clip& clip) {
  if (clip.length <= 0 || position < at.start || position >= int64_t(at.start) + at.length) return -1;
  return Tick((int64_t(position) - at.start + at.offset) % clip.length);
}
}  // namespace

namespace {
#ifdef __EMSCRIPTEN__
constexpr bool kLoadInBackground = false;  // the web build has no threads
#else
constexpr bool kLoadInBackground = true;
#endif
}  // namespace

App::App(Platform& platform, bool session_prototype)
    : p_(platform), portable_(std::make_unique<AppPortableState>()), loader_(std::make_unique<PresetLoader>(platform, kLoadInBackground)),
#if TWILL_PLUGINS
      session_prototype_(false) {
  (void)session_prototype;
}
#else
      session_prototype_(session_prototype && platform.allows_serial_session()) {}
#endif
App::~App() = default;

bool App::start() {
  named_save_ = {};
  scale_ = p_.ui_scale();
  load_settings();
  read_drafts();
  if (int n = make_factory_sounds(p_)) p_.log("made %d factory sounds", n);
  std::vector<uint8_t> bytes;
  SessionFileLayout saved;
  std::string error;
  const bool had_autosave = p_.read_file(kAutosaveName, bytes);
  bool loaded = had_autosave && load_project(bytes.data(), bytes.size(), project_, error, &saved) &&
                !project_.tracks.empty() && !uses_portable_assets(project_);
  // A demo selected after a damaged/detached file is not its replacement. Explicit New/Load
  // or a successful named save re-enables normal autosave without destroying the original here.
  if (loaded) portable_source_supported(bytes, portable_->import_block);
  portable_->protect_autosave = had_autosave && (!loaded || !portable_->import_block.empty());
  if (!loaded) {
    if (!error.empty()) p_.log("autosave not loaded: %s", error.c_str());
    project_ = make_demo_song();
  }
  install_song_grid(loaded ? saved : SessionFileLayout{});
  open_.assign(project_.tracks.size(), Placement{});
  validate_open_clips();

  engine_ = std::make_unique<Engine>(p_.max_voices(), p_.max_synth_voices());
  if (const int helpers = p_.audio_helper_threads();
      helpers > 0 && (!session_prototype_ || p_.session_voice_workers())) {
    engine_->start_workers(helpers, p_.audio_helper_priority(), p_.audio_real_time());
    p_.log("voices render on %d threads", engine_->workers() + 1);
  }
  engine_->set_output_boost_db(float(boost_db_));
  arrangement_ = std::make_unique<ArrangementView>(*this);
  roll_ = std::make_unique<PianoRollView>(*this);
  instrument_ = std::make_unique<InstrumentView>(*this);
  mixer_ = std::make_unique<MixerView>(*this);
  sync_engine();

  midi_sender_ = std::make_unique<MidiSender>(*engine_, p_.midi());
  const bool ok = open_audio();
  if (p_.real_time() && p_.midi()) midi_sender_->start_thread();
  saved_revision_ = history_.revision();
  if (loaded) remember_draft('A', project_.name, portable_sha256(bytes.data(), bytes.size()), true);
  else if (had_autosave) show_notice("Restart file unavailable", "Original kept. Main menu > Drafts can open previous saves.");
  return ok;
}

bool App::open_audio() {
  // Low asks for 256 frames, which a handheld's platform raises to its 512 minimum.
  // Where the device runs at another rate (sndstation hands over the device's own), the engine's
  // 48 kHz is converted on the way out, so the music keeps its pitch. The rate is looked at each
  // block: a device can move to another (the platform pauses it for that).
  const bool ok = p_.audio_open(Engine::kSampleRate, safe_audio() ? 1024 : 256, [](void* user, float* out, int frames) {
    App* app = static_cast<App*>(user);
    const int rate = app->p_.audio_info().sample_rate;
    if (rate <= 0 || rate == Engine::kSampleRate) {
      app->engine_->render(out, frames);
      return;
    }
    if (app->out_rs_.out_rate() != rate) app->out_rs_.reset(Engine::kSampleRate, rate);
    app->out_rs_.process(out, frames, [](void* u, float* buf, int n) { static_cast<App*>(u)->engine_->render(buf, n); }, app);
  }, this);
  AudioInfo ai = p_.audio_info();
  if (p_.system_sets_audio_buffer())
    p_.log("audio %s: %d Hz, %d frames per block (the system's setting)", ok ? "open" : "FAILED", ai.sample_rate,
           ai.block_frames);
  else
    p_.log("audio %s: %d Hz, %d frames per block (%s buffer%s)", ok ? "open" : "FAILED", ai.sample_rate,
           ai.block_frames, safe_audio() ? "Safe" : "Low", audio_pref_ < 0 ? ", this system's default" : "");
  if (ok && ai.sample_rate > 0 && ai.sample_rate != Engine::kSampleRate)
    p_.log("audio: the device runs at %d Hz; the engine's %d Hz is converted to it", ai.sample_rate, Engine::kSampleRate);
  // Without an output nothing plays, and Start would seem broken: said on screen, not only in the log.
  audio_ok_ = ok;
  if (!ok) message(kNoSoundMessage, 8);
  // MIDI out leaves when the audio around it reaches the speaker: about two blocks after rendering
  // (plus the master limiter's look-ahead).
  output_latency_ = 2 * ai.block_frames + Engine::kOutputDelay;
  block_frames_ = std::max(1, ai.block_frames);
  midi_sender_->set_latency_us(int64_t(output_latency_) * 1000000 / std::max(1, ai.sample_rate));
  return ok;
}

void App::set_safe_audio(bool on) {
  if (on == safe_audio() && audio_pref_ >= 0) return;
  if (tape_main_) {
    message("Close the tape before changing the audio device", 4);
    return;
  }
  if ((capture_ && capture_->take) || (instrument_ && instrument_->recorder_open())) {
    message("Finish or discard recording before changing the audio device", 4);
    return;
  }
  const bool reopen = on != safe_audio();
  audio_pref_ = on ? 1 : 0;
  save_settings();
  if (!reopen) return;
  p_.audio_close();
  open_audio();
}

std::string App::audio_buffer_text() const {
  const AudioInfo ai = p_.audio_info();
  char b[32];
  std::snprintf(b, sizeof b, "%s, %d ms", safe_audio() ? "Safe" : "Low",
                ai.sample_rate > 0 ? int(ai.block_frames * 1000.0 / ai.sample_rate + 0.5) : 0);
  return b;
}

void App::stop() {
  song_render_.reset();  // joins the isolated writer before platform shutdown
  close_performance_macro();
  if (tape_input_open_) { p_.capture_close(); tape_input_open_ = false; }
  shutdown_capture();
  cancel_portable_open();
  finish_portable();  // a requested save isn't abandoned on shutdown
  clear_arp();
  leave_performance(true);
  release_midi_inputs();
  roll_->let_go();
  // For anyone reporting dropouts: the log says how close the audio came to its limit.
  p_.log("audio load: highest %.0f%%, %u blocks late", engine_->load_highest() * 100, unsigned(engine_->late_blocks()));
  autosave(true);
  if (awake_) p_.keep_awake(awake_ = false);
  p_.audio_close();
  midi_sender_.reset();
}

// --- State the views share ------------------------------------------------------------------

void App::set_track(int t) {
  t = std::max(0, std::min(t, int(project_.tracks.size()) - 1));
  if (t == track_) return;
  if (voices_.track >= 0) close_inspector();
  if (arp_.key.epoch && (t >= int(project_.tracks.size()) || project_.tracks[size_t(t)].session_id != arp_.key.track))
    clear_arp("ARP target changed; audition cleared");
  track_ = t;
  invalidate_all();
}

void App::validate_open_clips() {
  open_.resize(project_.tracks.size());
  if (session_roll()) {
    const int column = session_grid_.column_for_track(session_editor_.track);
    const int track = session_grid_.track_index(project_, column);
    const auto slot = session_grid_.slot(session_editor_);
    if (track < 0 || !slot || slot->stop || (session_editor_clip_ && slot->clip != session_editor_clip_)) {
      if (fill_roll()) return_fill_scenes();
      else show(View::Session);
    } else set_track(track);
  }
  for (size_t t = 0; t < project_.tracks.size(); ++t) {
    const auto& arr = project_.tracks[t].arrangement;
    bool still_there = std::find(arr.begin(), arr.end(), open_[t]) != arr.end();
    if (!still_there) {
      // Keep showing the same clip if it's still placed somewhere; else the track's first.
      auto same = std::find_if(arr.begin(), arr.end(),
                               [&](const Placement& p) { return p.clip_id == open_[t].clip_id; });
      open_[t] = same != arr.end() ? *same : arr.empty() ? Placement{} : arr.front();
    }
  }
}

const Placement* App::open_placement() const {
  if (session_roll()) return nullptr;
  if (track_ >= int(open_.size()) || open_[size_t(track_)].clip_id == 0) return nullptr;
  return &open_[size_t(track_)];
}

Clip* App::open_clip() {
  if (session_roll()) {
    const auto slot = session_grid_.slot(session_editor_);
    return slot && slot->clip && !slot->stop && (!session_editor_clip_ || slot->clip == session_editor_clip_)
        ? project_.find_clip(slot->clip) : nullptr;
  }
  const Placement* pl = open_placement();
  return pl ? project_.find_clip(pl->clip_id) : nullptr;
}

void App::open(int track, const Placement& pl) {
  if (track < 0 || track >= int(open_.size()) || track >= int(project_.tracks.size())) return;
  if (arp_.key.epoch && (arp_.key.scene || !arp_.placement || !(pl == *arp_.placement) ||
                         project_.tracks[size_t(track)].session_id != arp_.key.track))
    clear_arp("ARP placement changed; audition cleared");
  session_editor_ = {};
  session_editor_clip_ = 0;
  open_[size_t(track)] = pl;
  set_track(track);
  invalidate_all();
}

void App::toggle_recording() {
  recording_ = !recording_;
  message(recording_ ? "Recording from MIDI: play to record into the clip" : "Recording off");
  invalidate(top_bar_);
}

std::string App::build_id() { return std::string(TWILL_VERSION) + " " + TWILL_COMMIT; }

void App::open_main_menu() {
  arrangement_->open_main_menu();
  menu_panel_ = true;
}

void App::toggle_screen_menu() {
  if (inspector_open() && menu_panel_) {
    close_inspector();
    return;
  }
  // What the screen shows: the song in the arrangement (and the mixer), the open clip in the roll,
  // the track in the sound view.
  if (view_ == View::PianoRoll && (!session_locked() || session_roll())) {
    if (open_clip()) roll_->open_clip_settings();
    else roll_->open_scale_settings();  // harmonic context is available before the first note
  } else if (view_ == View::Session && song_open_) open_song_actions();
  else if (view_ == View::Instrument) open_track_settings(track_);
  else arrangement_->open_main_menu();
  menu_panel_ = true;
}

void App::step_view(int by) {
  const View* order = session_prototype_ ? kTabViews : kLegacyTabViews;
  const int count = session_prototype_ ? int(std::size(kTabViews)) : int(std::size(kLegacyTabViews));
  const int current = int(std::find(order, order + count, view_) - order);
  show(order[(current + by % count + count) % count]);
}

void App::show(View v) { switch_view(v, false); }

void App::switch_view(View v, bool transfer_arp) {
  if (v == view_ || (v == View::Session && !session_prototype_)) return;
  close_performance_macro();
  fill_edit_ = false;
  session_launch_press_ = {};
  // Leaving Song is navigation only: the callback owns its chain and continues playing.
  if (song_open_) {
    song_open_ = false;
    if (song_name_entry_ >= 0) { song_name_entry_ = -1; name_edit_ = false; }
  }
  if (view_ == View::PianoRoll) {
    roll_->finish_edit();
    session_editor_ = {};
    session_editor_clip_ = 0;
  }
  // Moving from the Arpeggiator directly to its own pads is an explicit handoff of the same
  // bound target (including an armed empty take). Ordinary tab navigation never holds its chord.
  if (!transfer_arp && !performance_open() && arp_.listening) engine_->reset_arp_input();
  leave_performance(true);  // a sounding pad belongs to the old overlay
  if (view_ == View::Instrument) instrument_->leave();  // the sample recorder closes
  view_ = v;
  if (v == View::Session) {
    session_grid_.refresh(project_, p_.max_tracks());
    restore_session_cursor();
  }
  close_inspector();
  invalidate_all();
}

std::shared_ptr<const SampleData> App::load_sample(const std::string& path, std::string* error) {
  // A browser preview can temporarily own PCM without authorizing that token for this project.
  if (reserved_asset(path) && !portable_->origins.count(path) && !portable_->imports.count(path)) {
    if (error) *error = "Asset is not in the active project";
    return {};
  }
  const auto key = sample_key(path);
  auto it = samples_.find(key);
  if (it != samples_.end()) return it->second;
  const auto alias = portable_->aliases.find(path);
  if (reserved_asset(path) || alias != portable_->aliases.end()) {
    std::string why;
    auto sample = rehydrate_portable(alias == portable_->aliases.end() ? path : alias->second, why);
    if (sample) samples_.emplace(key, sample);
    else if (error) *error = why;
    return sample;  // even a missing or malformed token is never opened as an ordinary path
  }
  auto failed = sample_errors_.find(path);
  if (failed != sample_errors_.end()) {
    if (error) *error = failed->second;
    return nullptr;
  }
  std::vector<uint8_t> bytes;
  std::string err;
  std::shared_ptr<const SampleData> s;
  if (!p_.read_file(path.c_str(), bytes)) err = "Can't read " + path;
  else s = decode_sample(bytes.data(), bytes.size(), path.substr(path.find_last_of('/') + 1), err);
  if (!s) {
    sample_errors_[path] = err;
    if (error) *error = err;
    return nullptr;
  }
  samples_[key] = s;
  return s;
}

size_t App::loaded_sample_bytes() const {
  size_t n = 0;
  for (const auto& s : samples_) n += s.second->bytes();
  return n;
}

const Multisample* App::load_multisample(const std::string& path, std::string* error) {
  auto it = multisamples_.find(path);
  if (it != multisamples_.end()) return it->second.get();
  auto failed = multisample_errors_.find(path);
  if (failed != multisample_errors_.end()) {
    if (error) *error = failed->second;
    return nullptr;
  }
  if (error) error->clear();
  if (!multisample_loading(path)) {
    load_queue_.push_back(path);
    pump_loads();
    // Without threads it has loaded already.
    it = multisamples_.find(path);
    if (it != multisamples_.end()) return it->second.get();
    failed = multisample_errors_.find(path);
    if (failed != multisample_errors_.end() && error) *error = failed->second;
  }
  return nullptr;
}

bool App::multisample_loading(const std::string& path) const {
  if (!loader_->idle() && portable_->loader_scope == portable_->scope && loader_->path() == path) return true;
  return std::find(load_queue_.begin(), load_queue_.end(), path) != load_queue_.end();
}

bool App::loading_status(std::string& name, int& done, int& total) const {
  if (loader_->idle() || portable_->loader_scope != portable_->scope) return false;
  const std::string& path = loader_->path();
  name = path.substr(path.find_last_of('/') + 1);
  name = name.substr(0, name.find_last_of('.'));
  done = loader_->done();
  total = loader_->total();
  return true;
}

void App::pump_loads() {
  for (;;) {
    PresetLoader::Result r;
    if (loader_->take(r)) {
      if (portable_->loader_scope != portable_->scope) continue;  // result belongs to a previous song
      for (auto& s : r.samples)
        if (!reserved_asset(s.first) && !portable_->aliases.count(s.first))
          samples_.emplace(sample_key(s.first), s.second);
      for (auto& e : r.sample_errors) sample_errors_[e.first] = e.second;
      if (r.preset) {
        multisamples_[r.path] = r.preset;
        multisample_missing_[r.path] = r.missing;
        if (r.missing) p_.log("multisample %s: %d of %zu samples missing", r.path.c_str(), r.missing, r.preset->zones.size());
      } else {
        multisample_errors_[r.path] = r.error;
        p_.log("multisample %s: %s", r.path.c_str(), r.error.c_str());
      }
      ++loads_done_;
      if (pick_.path == r.path) {
        const int track = pick_.track;
        pick_ = Pick();
        if (r.preset && track >= 0 && track < int(project_.tracks.size())) {
          apply_pick(track, r.path, *r.preset);
        } else if (!r.preset) {
          message(r.error);
        }
      }
      invalidate_all();
    }
    if (!loader_->idle() || load_queue_.empty()) return;
    PresetLoader::Job job;
    job.path = load_queue_.front();
    load_queue_.pop_front();
    portable_->loader_scope = portable_->scope;
    const auto prefix = scope_prefix();
    for (const auto& entry : samples_) {
      if (entry.first.compare(0, prefix.size(), prefix) != 0) continue;
      const auto logical = entry.first.substr(prefix.size());
      if (!reserved_asset(logical)) job.have.emplace(logical, entry.second);
    }
    if (const size_t budget = p_.sample_budget()) {
      const size_t used = loaded_sample_bytes();
      job.budget = used < budget ? budget - used : 1;
    }
    loader_->start(std::move(job));
    if (!kLoadInBackground) continue;  // finished already: take it
    return;
  }
}

void App::finish_loading() {
  while (!loader_->idle() || !load_queue_.empty()) {
    loader_->wait();
    pump_loads();
  }
}

void App::pick_multisample(int track, const std::string& path) {
  if (!portable_->leaf.empty()) { show_notice("Preset not loaded", "External Multi presets are not portable."); return; }
  retry_multisample(path);
  pick_ = Pick{track, path};
  if (const Multisample* m = load_multisample(path)) {
    pick_ = Pick();
    apply_pick(track, path, *m);
  }
}

void App::apply_pick(int track, const std::string& path, const Multisample& m) {
  Track t = project_.tracks[size_t(track)];
  t.sampler.preset = path;
  // The preset's amp envelope becomes the track's (a piano's release matters); it's the track's
  // to change after.
  if (m.has_envelope) {
    t.tone.attack = env_value(m.envelope.attack);
    t.tone.decay = env_value(m.envelope.decay);
    t.tone.sustain = m.envelope.sustain;
    t.tone.release = env_value(m.envelope.release);
  }
  history_.change_track(track, t);
  const int missing = multisample_missing(path);
  // A track playing one note at a time can't play chords on it: worth saying, though how the
  // preset will be played is the user's choice, so the voices are left alone.
  const bool one_voice = t.voices <= 1;
  if (m.unused.empty() && !missing && !one_voice) {
    message(m.name + " loaded");
    return;
  }
  // What it has that the app doesn't play, said once, when it's picked.
  std::string text;
  if (!m.unused.empty()) {
    text = "It plays, but not everything in it is played here: ";
    for (size_t i = 0; i < m.unused.size(); ++i)
      text += (i == 0 ? "" : i + 1 == m.unused.size() ? " and " : ", ") + m.unused[i];
    text += ". The track's filter, envelope and modulators can stand in for some of it.";
  }
  if (missing) {
    text += (text.empty() ? "" : " ") + std::to_string(missing) + (missing == 1 ? " zone's sample" : " zones' samples") +
            " couldn't be read, so " + (missing == 1 ? "it is" : "they are") + " silent.";
  }
  if (one_voice)
    text += std::string(text.empty() ? "" : " ") + "This track plays one note at a time (Voices: " + voices_label(t.voices) +
            "). To play chords on it, raise Voices in the sound view.";
  show_notice(m.name + " loaded", text);
}

void App::show_notice(std::string title, std::string text) {
  notice_title_ = std::move(title);
  notice_text_ = std::move(text);
  invalidate_all();
}

size_t App::multisample_bytes(const std::string& preset) const {
  auto m = multisamples_.find(preset);
  if (m == multisamples_.end()) return 0;
  std::set<std::string> seen;
  size_t n = 0;
  for (const Zone& z : m->second->zones) {
    if (!seen.insert(z.sample).second) continue;
    auto s = samples_.find(sample_key(z.sample));
    if (s != samples_.end()) n += s->second->bytes();
  }
  return n;
}

int App::multisample_missing(const std::string& path) const {
  auto it = multisample_missing_.find(path);
  return it == multisample_missing_.end() ? 0 : it->second;
}

void App::free_unused_samples() {
  // A rejected submit can leave the live snapshot borrowing the previous samples.
  if (voice_ticket_ != synced_voice_ticket_) return;
  if (history_.revision() != synced_revision_ || transport_changes_ != synced_transport_ ||
      loads_done_ != synced_loads_) return;
  const uint64_t now = p_.micros();
  if (now - unused_checked_us_ < 500000 && unused_checked_us_ != 0) return;
  unused_checked_us_ = now;
  // In use: anything a track names (whatever its instrument, so switching back doesn't reload).
  // The newest snapshot matches the project here (sync_engine() ran earlier in the frame).
  // A multisample's samples count as named by the tracks that use its preset.
  auto used = [&](const std::string& path) {
    if (voices_.projection) {
      const auto& s = voices_.projection->sampler;
      if (!s.sample.empty() && sample_key(s.sample) == path) return true;
      for (const auto& slot : s.kit)
        if (!slot.sample.empty() && sample_key(slot.sample) == path) return true;
    }
    for (const Track& t : project_.tracks) {
      if (!t.sampler.sample.empty() && sample_key(t.sampler.sample) == path) return true;
      for (const KitSlot& k : t.sampler.kit)
        if (!k.sample.empty() && sample_key(k.sample) == path) return true;
      if (!t.sampler.preset.empty()) {
        auto m = multisamples_.find(t.sampler.preset);
        if (m != multisamples_.end())
          for (const Zone& z : m->second->zones)
            if (sample_key(z.sample) == path) return true;
      }
    }
    return false;
  };
  // Presets no track names are forgotten (their samples go below); using one again loads it again.
  for (auto it = multisamples_.begin(); it != multisamples_.end();) {
    bool named = false;
    for (const Track& t : project_.tracks) named |= t.sampler.preset == it->first;
    if (named || pick_.path == it->first) {
      ++it;
    } else {
      multisample_missing_.erase(it->first);
      it = multisamples_.erase(it);
    }
  }
  const uint64_t callbacks = engine_->callbacks();
  for (auto it = samples_.begin(); it != samples_.end();) {
    if (used(it->first)) {
      unused_samples_.erase(it->first);
      ++it;
      continue;
    }
    auto u = unused_samples_.find(it->first);
    if (u == unused_samples_.end()) {
      unused_samples_[it->first] = UnusedSample{snapshot_counter_, callbacks};
      ++it;
    } else if (it->second.use_count() > 1) {  // held elsewhere (a preview, the waveform)
      u->second.callbacks = callbacks;
      ++it;
    } else if (engine_->playing_revision() >= u->second.snapshot && callbacks >= u->second.callbacks + 2) {
      unused_samples_.erase(u);
      it = samples_.erase(it);
    } else {
      ++it;
    }
  }
}

MixInputTarget App::mix_input_target(int track) const {
  if (track < 0 || track >= int(project_.tracks.size())) return {};
  const Track& t = project_.tracks[size_t(track)];
  return {mix_project_generation_, t.mix_track_id, t.mix_source_reset, t.mix_group, t.instrument,
          has_mix_routing(project_) || has_active_insert_fx(project_)};
}

void App::audition(int track, int pitch) {
  if (!engine_->playing())
    engine_->audition(track, uint8_t(std::clamp(pitch, 0, 127)), 0.3f, mix_input_target(track));
}

void App::listen(int track) {
  if (track < 0 || track >= int(project_.tracks.size())) return;
  const Track& t = project_.tracks[size_t(track)];
  int note = 60;
  if (t.instrument == InstrumentType::Sampler) note = t.sampler.mode == SamplerMode::Kit ? kKitFirstNote : t.sampler.root;
  audition(track, note);
}

void App::open_track_settings(int track) { arrangement_->open_track_settings(track); }

void App::message(const std::string& text, int seconds) {
  message_ = text;
  message_until_us_ = p_.micros() + uint64_t(std::max(1, seconds)) * 1000000;
  invalidate(hint_bar_);
}

namespace {
constexpr const char* kProjectsFolder = "projects";
const char kNameChars[] = " ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

std::string file_safe(const std::string& name) {
  std::string out;
  for (char c : name) out += (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == ' ') ? c : '_';
  while (!out.empty() && out.back() == ' ') out.pop_back();
  return out.empty() ? std::string("Untitled") : out;
}
}  // namespace

namespace {
// A track still has the name it was made with ("Track 5"), not one chosen for it.
bool default_track_name(const std::string& name) {
  if (name.empty()) return true;
  if (name.rfind("Track ", 0) != 0 || name.size() == 6) return false;
  for (size_t i = 6; i < name.size(); ++i)
    if (!std::isdigit(static_cast<unsigned char>(name[i]))) return false;
  return true;
}
}  // namespace

std::vector<std::string> App::atlas_banks(bool kit) {
  std::vector<std::string> names;
  std::vector<Platform::DirEntry> entries;
  const auto root = std::string(kit ? kKitsFolder : kSoundsFolder) + "/Atlas";
  p_.list_dir(root.c_str(), entries);
  for (const auto& e : entries) {
    if (e.is_dir && e.name.size() > 3 && e.name.size() <= 24 &&
        e.name.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ -") == std::string::npos)
      names.push_back(e.name);
  }
  std::sort(names.begin(), names.end());
  return names;
}

void App::open_sound_presets(int track, std::string bank) {
  if (track < 0 || track >= int(project_.tracks.size())) return;
  const bool kit = is_kit(project_.tracks[size_t(track)]);
  std::string folder = kit ? kKitsFolder : kSoundsFolder;
  if (!bank.empty()) folder += "/Atlas/" + bank;
  const std::string ext = kit ? ".twillkit" : ".twillsound";
  std::vector<InspectorField> list;
  auto none = [] { return std::string(""); };
  if (kit && bank.empty()) {
    list.push_back({"Factory kit", none, nullptr, [this, track] {
                      Track t = factory_kit_track();
                      load_sound_preset(track, t, "Factory kit");
                    }});
  }
  std::vector<Platform::DirEntry> entries;
  if (bank.empty()) {
    for (const auto& group : atlas_banks(kit))
      list.push_back({"Atlas " + group, none, nullptr, [this, track, group] {
                        open_sound_presets(track, group);
                      }});
  }
  p_.list_dir(folder.c_str(), entries);
  for (const auto& e : entries) {
    if (e.is_dir || e.name.size() <= ext.size() || e.name.compare(e.name.size() - ext.size(), ext.size(), ext) != 0) continue;
    const std::string name = e.name.substr(0, e.name.size() - ext.size());
    const std::string path = std::string(folder) + "/" + e.name;
    list.push_back({name, none, nullptr, [this, track, name, path] {
                      std::vector<uint8_t> bytes;
                      Track t;
                      std::string error;
                      if (!p_.read_file(path.c_str(), bytes) || !load_sound(bytes.data(), bytes.size(), t, error)) {
                        message(error.empty() ? "Couldn't read " + path : "Couldn't load: " + error);
                        return;
                      }
                      if (uses_portable_assets(t)) { message("This global preset contains detached project assets"); return; }
                      load_sound_preset(track, t, name);
                    }});
  }
  if (list.empty())
    list.push_back({kit ? "No saved kits yet" : "No saved sound presets yet", none, nullptr});
  open_inspector(bank.empty() ? (kit ? "Load a kit" : "Load a sound preset") : bank, std::move(list));
}

void App::load_sound_preset(int track, const Track& sound, const std::string& name) {
  if (track < 0 || track >= int(project_.tracks.size())) return;
  Track t = project_.tracks[size_t(track)];
  copy_sound(sound, t);
  if (!portable_->leaf.empty()) {
    if ((t.instrument == InstrumentType::Sampler && t.sampler.mode == SamplerMode::Multi) || !t.sampler.preset.empty()) {
      show_notice("Preset not loaded", "Multi presets with outside dependencies cannot be added to a portable project."); return;
    }
    // An explicitly picked global preset means its current files, not same-name aliases from
    // an earlier legacy conversion. Validate every slot (including inactive ones) before edit.
    std::map<std::string, std::string> bound;
    std::string error;
    auto take = [&](std::string& path) {
      if (path.empty()) return true;
      auto known = bound.find(path);
      if (known != bound.end()) { path = known->second; return true; }
      std::string token;
      if (!pick_sample_source(path, token, error)) return false;
      bound.emplace(path, token); path = std::move(token); return true;
    };
    if (!take(t.sampler.sample)) { show_notice("Preset not loaded", error); return; }
    for (auto& slot : t.sampler.kit) if (!take(slot.sample)) { show_notice("Preset not loaded", error); return; }
  }
  if (default_track_name(t.name)) t.name = name;  // a name chosen for the track stays
  if (!(t == project_.tracks[size_t(track)])) history_.change_track(track, t);
  message("Loaded \"" + name + "\"");
  multi_preview_track_ = -1;
  if (t.instrument == InstrumentType::Sampler && t.sampler.mode == SamplerMode::Multi) {
    if (audio_ok_ && !engine_->playing() && !engine_->play_start_pending()) {
      multi_preview_track_ = track;
      multi_preview_revision_ = history_.revision();
    }
  } else {
    listen(track);
  }
}

void App::update_multi_preview() {
  const int index = multi_preview_track_;
  if (index < 0) return;
  if (!audio_ok_ || !inspector_open() || index != track_ || index >= int(project_.tracks.size()) ||
      engine_->playing() || engine_->play_start_pending() || history_.revision() != multi_preview_revision_) {
    multi_preview_track_ = -1;
    return;
  }
  const auto& path = project_.tracks[size_t(index)].sampler.preset;
  if (multisample_loading(path) || synced_loads_ != loads_done_ || synced_revision_ != multi_preview_revision_ ||
      engine_->playing_revision() < snapshot_counter_) return;
  multi_preview_track_ = -1;
  if (multisamples_.count(path)) listen(index);
  else message("Could not load multisample", 3);
}

void App::save_sound_preset(int track) {
  if (track < 0 || track >= int(project_.tracks.size()) || !has_sound_preset(project_.tracks[size_t(track)])) return;
  close_inspector();
  name_edit_ = true;
  name_sound_ = true;
  name_track_ = track;
  name_draft_ = project_.tracks[size_t(track)].name;
  name_cursor_ = int(name_draft_.size());
  invalidate_all();
}

bool App::write_sound_preset(int track, const std::string& name) {
  const Track& t = project_.tracks[size_t(track)];
  // Global .twillsound/.twillkit files have no portable-root authority. An alias still
  // looks like a legacy path after Save as, but may now exist only in the portable container.
  auto bound = [&](const std::string& path) { return reserved_asset(path) || portable_->aliases.count(path); };
  bool attached = bound(t.sampler.sample) || bound(t.sampler.preset);
  for (const auto& k : t.sampler.kit) attached |= bound(k.sample);
  if (attached) { message("This sound uses project assets. Save it with the portable project.", 5); return false; }
  const bool kit = is_kit(t);
  const char* folder = kit ? kKitsFolder : kSoundsFolder;
  const std::string path = std::string(folder) + "/" + file_safe(name) + (kit ? ".twillkit" : ".twillsound");
  std::vector<uint8_t> existing;
  const std::vector<uint8_t> bytes = save_sound(t, name);
  if (p_.read_file(path.c_str(), existing) && existing != bytes &&
      !confirm_twice("overwrite preset", std::string("There's already a ") + (kit ? "kit" : "sound preset") + " called \"" + name +
                                             "\": press A again to replace it"))
    return false;
  p_.make_dir(folder);
  if (!p_.write_file(path.c_str(), bytes)) {
    message("Couldn't save " + path);
    return false;
  }
  message(std::string("Saved the ") + (kit ? "kit" : "sound preset") + " \"" + name + "\"");
  return true;
}

void App::open_about() {
  auto row = [](const char* label, std::string value) {
    return InspectorField{label, [value] { return value; }, nullptr};
  };
  std::vector<InspectorField> fields;
  fields.push_back(row("Version", TWILL_VERSION));
  fields.push_back(row("Build", TWILL_COMMIT));
  fields.push_back(row("Built", TWILL_BUILD_DATE));
  const AudioInfo ai = p_.audio_info();
  fields.push_back(row("Audio", std::to_string(ai.sample_rate) + " Hz, " + std::to_string(ai.block_frames) + " frames"));
  // Live: how long the audio takes to make, as a share of the time it has.
  fields.push_back({"Audio load", [this] { return load_text(); }, nullptr});
  fields.push_back({"Samples", [this] {
                      char b[64];
                      if (p_.sample_budget())
                        std::snprintf(b, sizeof b, "%zu of %zu MB", loaded_sample_bytes() >> 20, p_.sample_budget() >> 20);
                      else
                        std::snprintf(b, sizeof b, "%zu MB", loaded_sample_bytes() >> 20);
                      return std::string(b);
                    },
                    nullptr});
  fields.push_back({"Since start", [this] {
                      char b[48];
                      std::snprintf(b, sizeof b, "highest %.0f%%, %u late", engine_->load_highest() * 100,
                                    unsigned(engine_->late_blocks()));
                      return std::string(b);
                    }, nullptr});
  fields.push_back(row("Screen", std::to_string(size_.w) + " x " + std::to_string(size_.h)));
  // Free software: the GPL asks an interactive program to say so, and that there's no warranty.
  fields.push_back(row("License", "GPL-3.0, no warranty"));
  fields.push_back(row("Factory kit", "CC0, public domain"));
  fields.push_back(row("Based on", "Twill Studio (upstream)"));
  open_inspector("About Twill Move", std::move(fields));
  inspector_live_ = true;
}

std::string App::load_text() {
  float peak = 0;
  for (float p : load_peaks_) peak = std::max(peak, p);
  char b[40];
  std::snprintf(b, sizeof b, "%.0f%%, peaks %.0f%%", engine_->load_average() * 100, peak * 100);
  return b;
}

void App::open_controls(int page, int focus) {
  struct Row {
    const char* label;
    const char* value;
    bool keys = true;
    bool session_only = false;
  };
  struct Page {
    const char* title;
    std::initializer_list<Row> rows;
    bool session_only = false;
  };
  static const Page pages[] = {
    {"Global", {
      {"L2 / R2", "Previous / next page or menu tab"},
      {"Sel + Left / Right", "Previous / next page"},
      {"Sel + X, or Menu", "Page settings"},
      {"Sel + B / A", "Undo / redo"},
      {"Start", "Play / stop in Arrangement"},
      {"L1 or R1 + Start", "Play from cursor"},
      {"Menu + Start", "Save and exit"},
      {"Main menu > Drafts", "Resume / 4-bar preview", false},
      {"New project", "Continue / template / blank", false, true},
      {"Left stick", "D-pad incl. diagonals", false},
      {"Play / PERF MACRO", "Use physical D-pad", false, true},
      {"Up / Down", "Select a menu row"},
      {"Left / Right", "Change a value"},
      {"R1 + Left / Right", "Larger changes"},
      {"A", "Confirm / run action"},
      {"B or X", "Close panel"},
    }},
    {"Arrangement", {
      {"D-pad", "Bar / track"},
      {"A", "New clip / select"},
      {"X", "Clip, track or main menu"},
      {"A + Left / Right", "Playback length / engine"},
      {"A + Y + Left / Right", "Repeat original loop"},
      {"B (tap)", "Remove placement"},
      {"B + Left / Right", "Move placement"},
      {"Y", "Duplicate shared clip"},
      {"L1 + X", "Mark / edit section"},
      {"L1 or R1 + L / R", "Zoom timeline"},
      {"L1 or R1 + U / D", "Page through tracks"},
      {"L1 + Y", "Play pads on this track", true, true},
    }},
    {"Session", {
      {"D-pad", "Select cell / scene"},
      {"A", "Create clip or edit"},
      {"X", "Cell menu"},
      {"X > Launch & defaults", "Launch grid and new clip length", false},
      {"Y", "Preview first note (stopped)"},
      {"A + B", "Clear cell (stopped)"},
      {"L1 (tap)", "Queue clip / cancel cue"},
      {"R1 + R2", "Launch clip now"},
      {"Start", "Launch scene"},
      {"R1 + Start", "Stop all"},
      {"R1 + L1", "Mute track next bar"},
      {"X > Track tab", "Return to Arrangement next bar", false},
      {"X > Scenes tab", "Collect Scene / save active rows", false},
      {"L1 + Y", "Play pads"},
      {"R2 + Y", "PERF MACRO"},
    }, true},
    {"Sound", {
      {"Sel + Up / Down", "Select track"},
      {"L1 + X", "Audition sounds / roles"},
      {"L1 + Y", "Fix sound macros"},
      {"Browse: arrows", "U/D list, L/R sound", false},
      {"A / B", "Keep / cancel sound"},
      {"X / Y", "Favorite / replay"},
      {"PLAY R2 + arrows", "Macro 1 L/R, 2 D/U", false, true},
      {"Up / Down", "Select parameter"},
      {"Left / Right", "Adjust sound"},
      {"R1 + Left / Right", "Larger changes"},
      {"A", "Run action / browse"},
      {"B", "Reset selected value"},
      {"Y", "Preview (stopped)"},
      {"X", "Sound actions"},
      {"File browser", "", false},
      {"R1 + Up / Down", "Jump 10 entries"},
      {"Left / Right", "First / last sample"},
      {"Y", "Preview sample"},
      {"B", "Parent / close"},
      {"X", "Close browser"},
    }},
    {"Mixer", {
      {"D-pad", "Strip / parameter"},
      {"A", "Mute / Solo on their rows"},
      {"A + D-pad", "Adjust selected value"},
      {"A + R1 + D-pad", "Larger changes"},
      {"B", "Reset selected value"},
      {"Y", "Listen (stopped)"},
      {"X", "FX / selected insert"},
      {"L1 + X", "Group routing"},
      {"L1 + Y", "Music capture"},
      {"Insert effects", "", false},
      {"Up / Down", "Select parameter"},
      {"Left / Right", "Adjust"},
      {"R1 + Left / Right", "Larger changes"},
      {"A on Bypass", "Toggle bypass"},
      {"B / X", "Back / close"},
    }},
    {"SEQ", {
      {"D-pad", "Time / pitch"},
      {"A", "Add / select / enable note"},
      {"A + Left / Right", "Change length"},
      {"A + Up / Down", "Change pitch"},
      {"B (tap)", "Delete note(s)"},
      {"B + D-pad", "Move note(s)"},
      {"A/B + L1 + L / R", "Fine time / length"},
      {"A/B + R1 + U / D", "Pitch by octave"},
      {"Y (tap)", "Toggle note selection"},
      {"Y + D-pad", "Box select"},
      {"Y + A", "Select all notes"},
      {"X", "Note / clip settings"},
      {"L1 + Y", "Scale settings (pitched)"},
      {"L1 + X", "Toggle trigger on / off"},
      {"L1 or R1 + L / R", "Change snap grid"},
      {"L1 or R1 + U / D", "Page pitches"},
      {"Sel + Down / Up", "Lane / notes"},
      {"Start", "Play from open clip"},
      {"L2 (Session clip)", "Return to Session cell", true, true},
      {"R1 + Start (live)", "Stop Session transport", true, true},
      {"Automation / velocity", "", false},
      {"Left / Right", "Move in time"},
      {"Up / Down", "Set point / velocity"},
      {"R1 + Up / Down", "Larger changes"},
      {"B", "Remove point / reset vel."},
      {"Drum Kit", "", false},
      {"Y (tap)", "Next hit in cell"},
      {"Y + Left / Right", "Jump by a bar"},
      {"Y + Up / Down", "Velocity; release to set"},
      {"R1 + Y", "Next pinned pad"},
      {"L1 + Y + D-pad", "Box select drums"},
      {"X > Pin this pad", "Pin selected pad", false},
    }},
    {"Clip & note clipboard", {
      {"R1 + X (empty)", "Copy selected Clip"},
      {"R1 + X (full)", "Paste at selected cell/bar"},
      {"Paste", "Stop playback first", false},
      {"Paste succeeds", "Clipboard clears", false},
      {"Conflict menu", "", false},
      {"Overwrite", "Replace destination", false},
      {"Overdub", "Merge compatible content", false},
      {"Copy selected clip", "Replace clipboard", false},
      {"Cancel / B", "Keep clipboard", false},
      {"Arrangement", "", false},
      {"Sel + Y / R1", "Copy / paste whole Clip"},
      {"SEQ", "", false},
      {"Sel + Y / R1", "Copy / paste notes"},
    }},
    {"Perform - Play / Control", {
      {"L1 + Y", "Open / leave Play"},
      {"Select", "Leave Play"},
      {"Down B Left Right", "Pads 1-4"},
      {"Y A Up X", "Pads 5-8"},
      {"R1 + Up / Down", "Octave / kit / slice bank"},
      {"L2 tap", "Soft 56 / normal 100"},
      {"Hold L2 + pad", "Accent 127"},
      {"R1 + L2", "REC snap 0-100% (1/16)"},
      {"L1 (tap)", "Launch target / cancel cue"},
      {"L1 + A", "Arm / disarm recording"},
      {"L1 + Start", "Keep last PLAY phrase"},
      {"Keep last (temporary)", "", false},
      {"Up / Down", "1 / 2 / 4 / 8 bars"},
      {"Left / Right", "Nudge start (R1: beat)"},
      {"X", "Raw / snap 1/16"},
      {"R1 + L2", "Preview snap 0-100%"},
      {"L1 + Start", "Replay candidate"},
      {"A / B", "Add new Clip / cancel"},
      {"Arm + tap L1", "Create empty, stopped clip", false},
      {"REC", "Records into sounding clip", false},
      {"R1 + Start", "Stop all"},
      {"L1 + B", "Play / Control"},
      {"Control layer", "", false},
      {"D-pad, then A", "Choose and set target"},
      {"B", "Return to Play pads"},
      {"X", "Stick map"},
      {"Y (with ARP)", "Toggle Latch"},
      {"Stick map", "", false},
      {"Up / Down", "Select axis"},
      {"Left / Right or A", "Assign target"},
      {"LX / LY", "Macro 1 / Mod wheel"},
      {"RX / RY", "Macro 2 / Pitch bend"},
    }, true},
    {"PERF MACRO", {
      {"R2 + Y", "Open / close macros"},
      {"Up (hold)", "Solo target track"},
      {"Down (tap)", "Toggle Group A mute"},
      {"Left (tap)", "Toggle Group B mute"},
      {"Right (hold)", "Play armed Fill"},
      {"Y (hold)", "High-pass filter"},
      {"A (hold)", "Low-pass filter"},
      {"L1 (tap)", "Launch target clip"},
      {"Start", "Launch target scene"},
      {"R1 + Start", "Stop all and close"},
      {"L2 / tap R2", "Close and change page"},
    }, true},
    {"Fill Scenes", {
      {"Session X", "Edit Fill Scenes (stopped)", false},
      {"D-pad", "Choose Fill cell"},
      {"A", "Create / edit Fill clip"},
      {"X", "Arm row / set 1 or 2 bars"},
      {"B", "Back to Session"},
      {"L2 (Fill clip)", "Back to Fill grid"},
      {"During playback", "", false},
      {"R2 + Y", "Open PERF MACRO"},
      {"Right (hold)", "Play armed Fill"},
      {"Requirements", "Internal clock + synth/sample", false},
    }, true},
    {"Song & Arpeggiator", {
      {"Session X > Song", "", false},
      {"Session X", "Record Arrangement: arm / finish / review"},
      {"R2 + Y", "Take: Y HP, A LP, Down/Left mute A/B"},
      {"Up / Down", "Select section"},
      {"Y (stopped)", "Insert scene"},
      {"Y (playing)", "Go to playing section"},
      {"A (stopped)", "Section actions"},
      {"Left / Right", "Repeats (held R1: +/-4)"},
      {"X", "Song actions"},
      {"Start", "Play / stop Song"},
      {"R1 + Start", "Stop all"},
      {"B", "Back to Session"},
      {"Clip settings > Arpeggiator", "", false},
      {"Play pads", "Try current ARP settings", false},
      {"L1 + A (Play)", "Arm ARP take"},
      {"Y (Control)", "Toggle Latch"},
      {"Commit to Clip", "Write completed take", false},
    }, true},
    {"Tape, Capture & Bounce", {
      {"Sound (sampler) > Tape", "", false},
      {"Up / Down", "Choose tape row"},
      {"Left / Right", "Length / source / speed"},
      {"Reverse", "Left / Right to toggle", false},
      {"A", "Open / Arm / Overdub / Undo"},
      {"Drop: Left / Right", "Slicer / Sampler / Clip", false},
      {"A on Drop", "Commit selected Drop"},
      {"B / X", "Hide Tape panel"},
      {"Music capture", "", false},
      {"Mixer L1 + Y", "Open Music capture", false},
      {"Sound > Record music", "Open capture", false},
      {"A", "Run selected action"},
      {"B / X", "Hide; recording continues"},
      {"Start", "Transport only"},
      {"Sound > Device input", "", false},
      {"A", "Record / confirm action"},
      {"Y", "Preview take"},
      {"B / X", "Cancel / close"},
      {"Clip menu > Bounce", "", false, true},
      {"Left / Right", "Slicer / Sampler", true, true},
      {"A", "Bounce internal audio", true, true},
    }},
    {"Naming & PC keyboard", {
      {"Naming", "", false},
      {"Left / Right", "Move cursor"},
      {"Up / Down", "Change character"},
      {"R1 + Up / Down", "Skip characters"},
      {"Y", "Delete character"},
      {"X", "Suggest a name"},
      {"A / B", "Save / cancel"},
      {"PC keyboard", "", false},
      {"X / Z / S / A", "Pad A / B / X / Y"},
      {"Q / W", "Pad L1 / R1"},
      {"1 / 2", "Pad L2 / R2"},
      {"Enter / Space", "Start"},
      {"Tab / Right Shift", "Select"},
      {"Esc", "Menu"},
    }},
  };

  std::vector<InspectorField> fields;
  if (page < 0) {
    for (int i = 0; i < int(std::size(pages)); ++i) {
      if (pages[i].session_only && !session_prototype_) continue;
      const int index_row = int(fields.size());
      fields.push_back({pages[i].title, [] { return std::string(); }, nullptr,
                        [this, i, index_row] { open_controls(i, index_row); }});
    }
    open_inspector("Controls", std::move(fields), "A: open page");
    select_inspector_row(focus);
  } else {
    for (const Row& row : pages[page].rows) {
      if (row.session_only && !session_prototype_) continue;
      std::string label = row.label, value = row.value;
      if (!p_.can_quit() && label == "Menu + Start") continue;
      if (p_.menu_quits() && label == "Sel + X, or Menu") label = "Sel + X";
      if (p_.menu_quits() && label == "Menu + Start") label = "Menu", value = "Quit / sleep";
      else if (p_.select_start_quits() && label == "Menu + Start") label = "Sel or Menu + Start";
      InspectorField field{label, [value] { return value; }, nullptr};
      field.heading = value.empty();
      field.buttons = row.keys && !field.heading;
      fields.push_back(std::move(field));
    }
    open_inspector(pages[page].title, std::move(fields), "B: pages");
  }
  controls_back_row_ = page >= 0 ? focus : -1;
  menu_panel_ = true;  // this reference is usable during playback
}

// The song: its name, and saving, loading and starting one.
void App::add_song_fields(std::vector<InspectorField>& fields) {
  fields.push_back({"Name", [this] { return project_.name; }, nullptr, [this] {
                      close_inspector();
                      name_edit_ = true;
                      name_sound_ = false;
                      name_track_ = -1;
                      name_draft_ = project_.name;
                      name_cursor_ = int(name_draft_.size());
                      invalidate_all();
                    }});
  fields.push_back({"New project", [this] { return std::string(session_prototype_ ? "quick start" : "press A"); }, nullptr, [this] {
                      if (session_prototype_) { open_quick_start(); return; }
                      if (!confirm_discard("start a new project")) return;
                      new_project();
                      close_inspector();
                      message("New project");
                    }});
  fields.push_back({"Load", [] { return std::string("press A"); }, nullptr, [this] {
                      std::vector<Platform::DirEntry> entries;
                      p_.list_dir(kProjectsFolder, entries);
                      std::vector<InspectorField> list;
                      for (const auto& e : entries) {
                        if (e.is_dir || e.name.size() < 7 || e.name.compare(e.name.size() - 6, 6, ".twill") != 0) continue;
                        const std::string name = e.name.substr(0, e.name.size() - 6);
                        list.push_back({name, [] { return std::string(""); }, nullptr, [this, name] {
                                          if (!confirm_discard("load")) return;
                                          if (load_project_file(name)) {
                                            close_inspector();
                                            message("Loaded \"" + name + "\"");
                                          }
                                        }});
                      }
                      if (list.empty()) {
                        message("No saved projects yet");
                        return;
                      }
                      open_inspector("Load a project", std::move(list));
                    }});
  fields.push_back({"Save", [this] { return portable_->leaf.empty() ? std::string("press A") : portable_->leaf; }, nullptr, [this] {
                      if (!portable_->leaf.empty()) begin_portable_save(portable_->leaf, false);
                      else if (save_project_file()) message("Saved \"" + named_save_.leaf + "\"");
                    }});
  add_portable_fields(fields);
  fields.push_back({"Drafts", [this] { return draft_index_failed_ ? std::string("index error") :
      portable_busy() ? std::string("writing / checking") : std::to_string(drafts_.size()) + " recent"; },
      nullptr, [this] { open_drafts(); }});
}

// Getting the music out: the song, or each track, as WAV files.
void App::add_render_fields(std::vector<InspectorField>& fields) {
  fields.push_back({"Render to WAV", [this] { return arrangement_range(); }, nullptr, [this] {
                      if (!confirm_twice("Arrangement WAV", "New WAV: master FX, 3s tail, offline voices. A again.")) return;
                      message("Rendering...");
                      render_song_to_wav();
                    }});
  fields.push_back({exports_solo_tracks(project_) ? "Export solo tracks" : "Render stems",
                    [this] { return arrangement_range(); }, nullptr, [this] {
                      if (!confirm_twice("isolated tracks", "New folder: no master, 3s tail. FX may not sum. A again."))
                        return;
                      render_stems();
                    }});
}

// MIDI: recording from a keyboard, the clock, and the devices connected.
void App::add_output_boost_field(std::vector<InspectorField>& fields) {
  // Louder playback on a device that plays quietly; renders stay as mixed.
  fields.push_back({"Output boost",
                    [this] { return boost_db_ ? "+" + std::to_string(boost_db_) + " dB" : std::string("Off"); },
                    [this](int step, bool) { set_output_boost_db(boost_db_ + 3 * step); }});
}

void App::add_battery_field(std::vector<InspectorField>& fields) {
  // Only where the system has a battery to read: the readout is the charge, in the top bar. Once
  // it's on, the row stays, so it can be turned off even if the battery can't be read just now.
  if (!battery_shown_ && !p_.power_info().present) return;
  fields.push_back({"Battery", [this] { return std::string(battery_shown_ ? "Percent" : "Off"); },
                    [this](int, bool) { set_battery_shown(!battery_shown_); }});
}

void App::add_midi_fields(std::vector<InspectorField>& fields) {
  // While on and playing, notes from a MIDI keyboard are recorded into the open clip ("Rec" on top).
  fields.push_back({"Record from MIDI", [this] { return std::string(recording_ ? "On" : "Off"); },
                    [this](int, bool) { toggle_recording(); }, [this] { toggle_recording(); }});
  fields.push_back({"MIDI clock",
                    [this] {
                      static const char* const names[] = {"Off", "Send", "Follow"};
                      return std::string(names[int(project_.midi_clock)]);
                    },
                    [this](int step, bool) {
                      // A setting, not an undoable edit.
                      project_.midi_clock = MidiClock((int(project_.midi_clock) + step + 3) % 3);
                      ++transport_changes_;  // the engine sends clock or not
                      saved_revision_ = ~0ull;
                      last_edit_us_ = p_.micros();
                    }});
  fields.push_back({"MIDI devices", [this] { return p_.midi() ? p_.midi()->describe() : std::string("none"); }, nullptr});
}

bool App::has_unsaved_changes() {
  if (!portable_->leaf.empty()) return portable_->uncertain || song_bytes() != portable_->saved_song;
  if (named_save_.leaf.empty() || project_.name != named_save_.title) return true;
  std::vector<uint8_t> on_disk;
  const std::string path = std::string(kProjectsFolder) + "/" + named_save_.leaf + ".twill";
  if (!p_.read_file(path.c_str(), on_disk) ||
      portable_sha256(on_disk.data(), on_disk.size()) != named_save_.version) return true;
#if TWILL_PLUGINS
  capture_plugin_states();
#endif
  const auto bytes = song_bytes();
  return bytes.empty() || on_disk != bytes;
}

bool App::confirm_discard(const char* what) {
  if (!draft_can_switch()) return false;
  if (!has_unsaved_changes()) return true;
  return confirm_twice(what, std::string("Unsaved changes: press A again to ") + what);
}

void App::ask_quit() {
  if (tape_uncommitted() || tape_drop_pending()) {
    message("Drop or close the tape before exiting.", 5);
    return;
  }
  if (confirm_twice("quit", "Press A again to quit")) quit_ = true;
}

const char* App::save_exit_blocker() const {
  if (engine_ && engine_->session_take().status.load() != SessionTake::Idle)
    return "Session X > Record Arrangement: finish or discard the take first.";
  if (song_render_) return "Song WAV busy. B to cancel, then exit.";
  if (recall_.open) return "Temporary phrase: A to add or B to discard preview before exiting.";
  if (portable_busy()) return "Portable operation in progress. Press the shortcut again when it finishes.";
  if (capture_saving()) return "WAV still saving. Press the shortcut again when it finishes.";
  if (capture_ && capture_->work) return "Keep or discard the music take before exiting.";
  if (const Recorder* recorder = instrument_->recorder()) {
    const auto state = recorder->state();
    if (state == Recorder::State::Listening || state == Recorder::State::Recording || state == Recorder::State::Review)
      return "Keep or discard the input take before exiting.";
  }
  if (arp_.take) return "Commit or discard the ARP take before exiting.";
  if (tape_drop_pending()) return "Wait for the tape Drop before exiting.";
  if (tape_uncommitted()) return "Drop or close the tape before exiting.";
  if (name_edit_ && (name_portable_ || name_sound_ || draft_copy_name_)) return "Finish or cancel the named save before exiting.";
  return nullptr;
}

void App::save_and_exit() {
  if (const auto* reason = save_exit_blocker()) { message(reason, 5); return; }
  if (draft_recovered_ && portable_->leaf.empty()) {
    draft_save_failed("Recovered restart data is protected. Save a new copy before exiting.");
    return;
  }
  if (portable_->leaf.empty() && (portable_->protect_autosave || uses_portable_assets(project_))) {
    show_notice("Save and exit paused",
                "Restart data is protected. Save the project from the main menu before exiting.");
    return;
  }
  if (quit_menu_) close_quit_menu();
  if (portable_->quit_pending) {
    portable_->quit_pending = false;
    notice_title_.clear();
    notice_text_.clear();
    invalidate_all();
  }
  session_launch_press_ = {};
  leave_performance(true);  // complete held notes/automation against the still-current running clip
  history_.end_gesture();
  release_midi_inputs(true, true);
  if (name_edit_ && !finish_name_edit(true)) {
    show_notice("Save and exit paused", "Finish or cancel this edit, then press the shortcut again.");
    return;
  }
#if TWILL_PLUGINS
  close_plugin_screen();
  if (!capture_plugin_states()) {
    show_notice("Save and exit paused", "An instrument plug-in could not save its current state.");
    return;
  }
#endif
  close_inspector();
  if (!portable_->leaf.empty()) {
    if (!has_unsaved_changes()) {
      remember_departure();
      engine_->stop();
      portable_->allow_quit = quit_ = true;
      return;
    }
    if (portable_->read_only || portable_->uncertain) {
      draft_save_failed("Use Save a copy to preserve this portable version.");
      return;
    }
    begin_portable_save(portable_->leaf, false, true);
    return;  // pump_portable checks publication AND that no newer edits arrived
  }

  // Use only the restart checkpoint: a project name is not proof that an unrelated
  // file in projects/ belongs to this song. Validate with the same reader as startup.
  const auto bytes = song_bytes();
  Project checked;
  SessionFileLayout layout;
  std::string error;
  if (bytes.empty() || !load_project(bytes.data(), bytes.size(), checked, error, &layout) ||
      checked.tracks.empty()) {
    show_notice("Project not saved", error.empty() ? "Check the Song scenes and mixer settings, then retry." : error);
    return;
  }
  if (!checkpoint_song(kAutosaveName, bytes)) {
    draft_save_failed("Could not confirm the restart save. Check the storage.", true);
    return;
  }
  remember_draft('A', project_.name, portable_sha256(bytes.data(), bytes.size()));
  remember_departure();
  saved_revision_ = history_.revision();
#if TWILL_PLUGINS
  plugin_dirty_ = false;
#endif
  engine_->stop();
  quit_ = true;
}

bool App::confirm_twice(const char* what, const std::string& prompt) {
  const uint64_t now = p_.micros();
  if (confirm_what_ == what && now < confirm_until_us_) {
    confirm_what_.clear();
    return true;
  }
  confirm_what_ = what;
  confirm_until_us_ = now + 4000000;
  message(prompt);
  return false;
}

bool App::save_project_file() {
  if (portable_busy()) { message("A project operation is still running", 4); return false; }
  if (draft_recovered_) { draft_save_copy(); return false; }
  if (!portable_->leaf.empty()) {  // synchronous control API; the Project menu uses the async form
    if (!begin_portable_save(portable_->leaf, false)) return false;
    finish_portable();
    return portable_->last_saved;
  }
  if (uses_portable_assets(project_)) { message("Detached project assets cannot be written to a legacy file"); return false; }
  return save_named_project(project_.name, false);
}

bool App::write_named_copy(const std::string& name) {
  if (name.empty() || portable_busy() || uses_portable_assets(project_) || !portable_->leaf.empty()) {
    message("Choose a valid new project name", 4); return false;
  }
  return save_named_project(name, true);
}

bool App::save_named_project(const std::string& requested, bool copy) {
  const auto pause = [&](const std::string& reason) {
    if (copy) message(reason, 4);  // stay in the name editor
    else draft_save_failed(reason);
    return false;
  };
  // A title edited in the name dialog denotes a new work. An imported file may have a
  // title different from its actual filename, so update by its verified leaf, not title.
  const bool update = !copy && !named_save_.leaf.empty() && requested == named_save_.title;
  std::string title = requested;
  std::string leaf = update ? named_save_.leaf : file_safe(title);
  if (!update) {
    std::vector<Platform::DirEntry> files;
    if (!p_.make_dir(kProjectsFolder) || !p_.list_dir(kProjectsFolder, files))
      return pause("Cannot inspect projects folder.");
    auto lower = [](std::string s) {
      for (char& c : s) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
      return s;
    };
    std::set<std::string> used;
    for (const auto& f : files) used.insert(lower(f.name));
    for (size_t i = 2; used.count(lower(leaf + ".twill")); ++i) {
      if (copy) return pause("Name already taken. Choose a different name.");
      title = requested + (i < 10 ? " 0" : " ") + std::to_string(i);
      leaf = file_safe(title);
    }
    if (leaf.size() > 240) return pause("Choose a shorter project name.");
  }
#if TWILL_PLUGINS
  if (!capture_plugin_states()) return pause("Could not capture plug-in state.");
#endif
  // Do not rename the live project or advance its receipt until the write is verified.
  const auto grid = current_file_layout();
  std::vector<uint8_t> bytes;
  const auto* layout = session_prototype_ || file_had_session_ ? &grid : nullptr;
  if (title == project_.name) bytes = save_project(project_, layout);
  else {
    auto next = project_;
    next.name = title;
    bytes = save_project(next, layout);
  }
  if (bytes.empty()) return pause(valid_mix_routing(project_) && valid_insert_fx(project_)
      ? "Repair missing scenes in the Song chain before saving."
      : "Invalid group routing or insert settings.");
  const auto path = std::string(kProjectsFolder) + "/" + leaf + ".twill";
  const std::string expected = update ? named_save_.version : std::string{};
  if (!checkpoint_song(path, bytes, &expected))
    return pause(update ? "File changed or save failed. Check storage or save a copy." :
                          "New file not confirmed. Check storage or choose a different name.");
  if (copy || title != project_.name) {
    project_.name = title;
    ++transport_changes_;
    saved_revision_ = ~0ull;
    last_edit_us_ = p_.micros();
  }
  named_save_ = {leaf, title, portable_sha256(bytes.data(), bytes.size())};
  draft_recovered_ = portable_->protect_autosave = false;
  remember_draft('N', leaf, named_save_.version);
  if (copy) message("Saved a separate copy: " + leaf, 4);
  return true;
}

SessionFileLayout App::current_file_layout() {
  if (!session_prototype_ && !file_had_session_) return {};
  session_grid_.refresh(project_, p_.max_tracks());
  auto layout = session_grid_.file_layout(project_);
  layout.present |= file_had_session_;
  return layout;
}
std::vector<uint8_t> App::song_bytes() {
  const auto layout = current_file_layout();
  return save_project(project_, session_prototype_ || file_had_session_ ? &layout : nullptr);
}

void App::install_song_grid(const SessionFileLayout& saved) {
  file_had_session_ = saved.present;
  if (session_prototype_ || file_had_session_ || session_grid_.epoch) session_grid_.install(project_);
  if (session_prototype_ || file_had_session_) {
    session_note_edits_ = {};
    session_grid_.refresh(project_, p_.max_tracks());
    session_grid_.restore_layout(project_, saved);
    restore_session_cursor();
  }
}

void App::replace_project(Project p, const SessionFileLayout& saved, const AppPortableJob* verified) {
  if (voices_.track >= 0) close_inspector();
  remember_departure();
  named_save_ = {};
  draft_status_.clear();
  draft_open_status_.clear();
  draft_recovered_ = draft_copy_name_ = false;
  close_performance_macro();
  cancel_capture_for_project();
  if (mixer_) mixer_->forget_project();
  clear_arp();
  song_open_ = false;
  song_cursor_ = song_scroll_ = 0;
  song_name_entry_ = -1;
  name_portable_ = name_portable_export_ = name_edit_ = name_sound_ = false;
  song_start_request_ = 0;
  if (recall_.open) message("Project changed: unsaved PLAY preview cleared", 4);
  recall_takes_.clear();
  recall_held_ = {};
  leave_performance(false);  // never write a pending gesture into a replacement project
  if (session_roll()) show(View::Session);
  fill_edit_ = false;
  fill_row_ = fill_column_ = 0;
  armed_fill_ = -1;
  release_midi_inputs(true);
  roll_->let_go();
  engine_->stop();
#if TWILL_PLUGINS
  retire_plugins();  // its slots name other plugins in the new song
#endif
  reset_resource_scope();
  if (verified) install_portable_resources(*verified);
  if (++mix_project_generation_ == 0) ++mix_project_generation_;  // 0 is reserved for standalone snapshots
  project_ = std::move(p);
  clip_clipboard_.reset();
  install_song_grid(saved);
  history_.clear();
  open_.assign(project_.tracks.size(), Placement{});
  track_ = 0;
  validate_open_clips();
  sync_engine();
  invalidate_all();
}

bool App::load_project_file(const std::string& name) {
  if (name.empty() || name.find_first_of("/\\") != std::string::npos || name.find(char(0)) != std::string::npos)
    return false;
  return load_checkpoint(std::string(kProjectsFolder) + "/" + name + ".twill", name, false, false);
}

namespace {
constexpr const char* kQuickVoices[] = {"Drums", "Bass", "Chords", "Lead", "Pluck", "Pad", "Keys", "Synth"};

Project factory_template(int tracks, std::string name) {
  Project p;
  p.name = std::move(name);
  p.loop = false;
  p.mix.master = .88f;
  p.mix.reverb_size = .56f;
  p.mix.reverb_tone = .56f;
  p.mix.delay_time = .625f;
  p.mix.delay_feedback = .26f;
  // Start every new project with mix-ready, Macro-wired musical voices rather than bare defaults.
  for (int i = 0; i < kFactoryRoleCount && i < tracks; ++i) {
    Track t = factory_voice_track(0, i);
    t.name = kQuickVoices[i];
    t.colour = uint32_t(i);
    p.tracks.push_back(std::move(t));
  }
  return p;
}
}  // namespace

void App::new_project() {
  if (!tape_close_for_project()) return;
  replace_project(factory_template(p_.max_tracks(), auto_names_ ? fresh_song_name() : "Untitled"));
}

void App::open_quick_start() {
  const int count = std::clamp(p_.max_tracks(), 1, int(std::size(kQuickVoices)));
  quick_voice_ = 0;
  confirm_what_.clear();
  std::vector<InspectorField> fields;
  // Freeze the displayed draft. An autosave while this menu is open must not retarget A.
  const bool recent = !drafts_.empty();
  const Draft d = recent ? drafts_.front() : Draft{};
  fields.push_back({"Continue", [d, recent] { return recent ? d.name : std::string("current"); },
      nullptr, [this, d, recent] {
        if (!recent) { close_inspector(); return; }
        draft_resume(d, false);
      }});
  fields.push_back({"Play from template", [this] { return std::string(kQuickVoices[quick_voice_]); },
      [this, count](int dir, bool) {
        quick_voice_ = (quick_voice_ + count + dir) % count;
        confirm_what_.clear();
      }, [this] { start_quick_project(true); }});
  fields.push_back({"Blank", [] { return std::string("empty grid"); }, nullptr,
                    [this] { start_quick_project(false); }});
  collection_index_ = 0;
  for (bool demo : {false, true}) {
    fields.push_back({demo ? "Open demo" : "Studio template",
      [this] { return std::string(factory_collection_name(collection_index_)); },
      [this](int dir, bool) {
        collection_index_ = (collection_index_ + dir + kFactoryCollectionCount) % kFactoryCollectionCount;
        confirm_what_.clear();
      }, [this, demo] { open_collection_project(demo); }});
  }
  open_inspector("Quick start", std::move(fields), "L/R: voice   A: open   B: back");
  select_inspector_row(1);
}

void App::start_quick_project(bool from_template) {
  if (session_locked() || engine_->playing() || engine_->play_start_pending()) {
    message("Stop playback before starting a new project", 3);
    return;
  }
  if (!confirm_discard(from_template ? "play from template" : "start blank") || !tape_close_for_project()) return;
  Project p;
  if (from_template) {
    p = factory_template(p_.max_tracks(), auto_names_ ? fresh_song_name() : "Untitled");
  } else {
    p.name = auto_names_ ? fresh_song_name() : "Untitled";
    p.loop = false;
    for (int i = 0; i < std::clamp(p_.max_tracks(), 1, SessionGrid::kColumns); ++i) {
      Track t;
      t.name = "Track " + std::to_string(i + 1);
      t.colour = uint32_t(i);
      p.tracks.push_back(std::move(t));
    }
  }
  close_inspector();
  replace_project(std::move(p));
  show(View::Session);
  set_track(from_template ? quick_voice_ : 0);
  const int col = session_grid_.column_for_track(project_.tracks[size_t(track_)].session_id);
  if (col < 0) { message("No Session column for this track", 3); return; }
  const auto key = session_grid_.slot_key(0, col);
  focus_session_slot(key);
  if (from_template) {
    performance_.kit_bank = 0;
    performance_.octave_reference = quick_voice_ == 1 ? 36 : 60;
    open_performance(key);
  }
}

std::vector<float> App::render_offline(const Project& song, bool master) {
  // Offline, on a separate engine: the whole song once, plus a few seconds for tails.
  const Tick end = std::max<Tick>(song.bar_ticks(), song.song_end());
  const double seconds = end / double(kTicksPerQuarter) * 60.0 / song.tempo + 3.0;
  return render_offline_frames(song, master, int(seconds * Engine::kSampleRate));
}

std::vector<float> App::render_offline_frames(const Project& song, bool master, int frames, int bounce_source) {
  if (!valid_actions(song.actions)) { message("Render rejected: invalid Arrangement actions"); return {}; }
  if (!valid_mix_routing(song) || !valid_insert_fx(song)) { message("Render rejected: invalid mixer settings"); return {}; }
  if (frames <= 0) return {};
  Project p = song;
  p.loop = false;
  // Its presets loaded first: the render doesn't wait for the background.
  for (const Track& t : p.tracks)
    if (t.instrument == InstrumentType::Sampler && t.sampler.mode == SamplerMode::Multi && !t.sampler.preset.empty())
      load_multisample(t.sampler.preset);
  finish_loading();
#if TWILL_PLUGINS
  // Plugins of its own: the live ones play on the audio thread. Each starts from the live one's
  // state now (else the song's), by slot.
  std::map<uint32_t, std::unique_ptr<PluginInstance>> offline;
  if (PluginHost* host = p_.plugins())
    for (const Track& t : p.tracks) {
      if (t.instrument != InstrumentType::Plugin || t.plugin.id.empty() || offline.count(t.plugin.slot)) continue;
      std::string err;
      std::unique_ptr<PluginInstance> inst = host->load(t.plugin.id, t.plugin.path, Engine::kSampleRate, err);
      if (!inst) {
        p_.log("render: %s: %s", t.plugin.name.c_str(), err.c_str());
        continue;
      }
      std::vector<uint8_t> state = t.plugin.state;
      auto live = plugins_.find(t.plugin.slot);
      if (live != plugins_.end() && live->second.id == t.plugin.id) live->second.inst->save_state(state);
      if (!state.empty()) inst->load_state(state);
      offline[t.plugin.slot] = std::move(inst);
    }
#endif
  auto e = std::make_unique<Engine>(std::max(16, p_.max_voices()));
  e->set_master_bypass(!master);
  auto snapshot = build_snapshot(p, p_.max_tracks(), 1, [this](const std::string& path) { return load_sample(path).get(); },
                                 [this](const std::string& path) { return load_multisample(path); }
#if TWILL_PLUGINS
                                 , [&offline](const Track& t) -> PluginInstance* {
                                   auto it = offline.find(t.plugin.slot);
                                   return it == offline.end() ? nullptr : it->second.get();
                                 }
#endif
                                 );
  if (bounce_source >= 0)
    if (const char* why = bounce_render_problem(*snapshot, bounce_source)) { message(why, 4); return {}; }
  if (!e->submit(std::move(snapshot))) {
    message("Render rejected: mix snapshot not accepted");
    return {};
  }
  e->locate(0);
  e->play();
  std::vector<float> out(size_t(frames) * 2);
  for (int pos = 0; pos < frames; pos += 256) e->render(&out[size_t(pos) * 2], std::min(256, frames - pos));
  return out;
}

int App::render_stems(bool* complete) {
  if (complete) *complete = false;
  if (!valid_mix_routing(project_) || !valid_insert_fx(project_)) {
    message("Export rejected: invalid mixer settings");
    return 0;
  }
  if (!arrangement_export_ready(false)) return 0;
  const bool isolated = exports_solo_tracks(project_);
  const int n = std::min(int(project_.tracks.size()), p_.max_tracks());
  bool any_solo = false;
  for (int i = 0; i < n; ++i) any_solo |= project_.tracks[size_t(i)].solo;
  for (const auto& bus : project_.mix_groups) any_solo |= bus.solo;
  const auto base = file_safe(project_.name);
  StemSet files;
  std::string error, path;
  std::string manifest = "Arrangement: " + base + "\n48 kHz float32 stereo, 3s tail, no master; isolated FX may not sum.\n";
  manifest += any_solo ? "Selection: solo tracks/groups\n" : "Selection: unmuted tracks\n";
  int written = 0, silent = 0;
  for (int k = 0; k < n; ++k) {
    const Track& t = project_.tracks[size_t(k)];
    // Only what the mix plays: not muted (or left out by a solo), with clips, and making sound.
    const auto* bus = t.mix_group ? &project_.mix_groups[size_t(t.mix_group - 1)] : nullptr;
    if (t.mute || (bus && (bus->mute || bus->level == 0)) ||
        (any_solo && !(t.solo || (bus && bus->solo))) || t.arrangement.empty() ||
        t.instrument == InstrumentType::MidiOut) continue;
    Project p = project_;
    // Audibility was resolved in the original graph above. Isolate one selected track, without
    // letting another solo gate close it, but retain its own bus gain, balance, inserts and sends.
    for (auto& b : p.mix_groups) b.solo = false;
    for (int i = 0; i < int(p.tracks.size()); ++i) {
      p.tracks[size_t(i)].solo = false;
      p.tracks[size_t(i)].mute = i != k;
    }
    const std::vector<float> out = render_offline(p, false);
    if (out.empty()) return 0;
    bool signal = false;
    for (float v : out) {
      if (!std::isfinite(v)) { message("Invalid audio. Stems not published.", 4); return 0; }
      signal |= v != 0;
    }
    if (written == 0 && !files.begin(p_, base + (isolated ? " solo tracks" : " stems"), error)) {
      message(error, 5); return 0;
    }
    char num[8];
    std::snprintf(num, sizeof num, "%02d ", k + 1);
    const std::string leaf = num + file_safe(t.name) + ".wav";
    if (!files.write(leaf, encode_wav_float(out.data(), int(out.size() / 2)), error)) {
      message(error, 5); return 0;
    }
    manifest += leaf + " | frames=" + std::to_string(out.size() / 2) + " | " +
                (t.mix_group ? std::string("Group ") + char('A' + t.mix_group - 1) : "Direct") +
                (t.solo ? " | solo" : "") + (bus && bus->solo ? " | group solo" : "") +
                (signal ? "" : " | SILENT") + "\n";
    ++written;
    if (!signal) ++silent;
  }
  if (written == 0 || written == silent) {
    message("No signal in stems. Check automation, levels and probability.", 5); return 0;
  }
  if (files.publish(manifest, path, error) != CapturePublish::Saved) {
    message(error, 5); return 0;
  }
  message(std::to_string(written) + " WAVs" + (silent ? " (" + std::to_string(silent) + " silent)" : "") +
          ": " + path, 5);
  if (complete) *complete = true;
  return written;
}

bool App::render_song_to_wav() {
  if (!arrangement_export_ready(true)) return false;
  const std::vector<float> out = render_offline(project_, true);
  if (out.empty()) return false;
  if (std::any_of(out.begin(), out.end(), [](float v) { return !std::isfinite(v); })) {
    message("Invalid audio. WAV not published.", 5); return false;
  }
  const auto wav = encode_wav16(out.data(), int(out.size() / 2));
  // Check the actual quantized payload, not a dB threshold or just the first block.
  if (wav.size() <= 44 || std::none_of(wav.begin() + 44, wav.end(), [](uint8_t v) { return v != 0; })) {
    message("Silent PCM16 mix. Check automation, levels and probability.", 5); return false;
  }
  std::string path, error;
  const auto result = publish_arrangement_wav(p_, file_safe(project_.name), wav, path, error);
  if (result != CapturePublish::Saved) {
    message(result == CapturePublish::Uncertain ? "Check renders before retrying" : error, 5);
    return false;
  }
  message("Saved " + path, 5);
  return true;
}

void App::release_midi_input(size_t slot) {
  LiveInput& held = live_inputs_[slot];
  if (held.input_channel < 0) return;
  if (!held.until_physical_off) {
    if (held.output_channel < 0) {
      engine_->live_input(slot, 0, held.pitch, 0);
    } else {
      midi_sender_->send_live(MidiMessage{uint8_t(0x80 | held.output_channel), held.pitch, 0}, held.source);
    }
  }
  held = {};
}

void App::finish_recorded_midi_note(const LiveInput& held, Tick at) {
  if (!held.note_id || song_busy()) return;  // never start an edit against the active chain
  const Clip* clip = project_.find_clip(held.recorded_at.clip_id);
  const Note* note = clip ? clip->find(held.note_id) : nullptr;
  const Tick ct = clip ? recorded_clip_time(at, held.recorded_at, *clip) : -1;
  if (!note || ct < 0) return;
  constexpr Tick q = kTicksPerQuarter / 4;
  const Tick length = ct >= held.note_start ? ct - held.note_start : clip->length - held.note_start;
  Note updated = *note;
  updated.length = std::max(q, std::min(clip->length - held.note_start, (length + q / 2) / q * q));
  history_.change_note(clip->id, updated);
}

void App::release_midi_inputs(bool wait_for_physical_off, bool finish_notes) {
  const Tick now = finish_notes ? engine_->position() : 0;
  for (size_t slot = 0; slot < live_inputs_.size(); ++slot) {
    const LiveInput held = live_inputs_[slot];
    release_midi_input(slot);
    if (finish_notes) finish_recorded_midi_note(held, now);
    if (wait_for_physical_off && held.input_channel >= 0) {
      live_inputs_[slot] = LiveInput{held.input_channel, held.source, held.pitch};
      live_inputs_[slot].until_physical_off = true;
    }
  }
}

void App::handle_midi(bool interrupt_arp_input, bool suspend_input) {
  MidiPort* port = p_.midi();
  if (!port) {
    if (had_midi_port_) {
      release_midi_inputs();
      if (arp_.listening) engine_->reset_arp_input();
    }
    had_midi_port_ = false;
    return;
  }
  had_midi_port_ = true;
  // Notes from the keyboard: play the current track, and record them if armed and playing.
  std::vector<MidiMessage> in;
  std::vector<int32_t> lost_sources;
  if (port->poll_with_input_loss(in, lost_sources)) {
    // The port presents this loss boundary before any surviving fresh events. Unplugging
    // one keyboard must not release another device's ordinary live, MIDI Thru or drum notes.
    for (size_t i = 0; i < live_inputs_.size(); ++i) {
      const auto& owner = live_inputs_[i];
      if (owner.input_channel >= 0 && (lost_sources.empty() ||
          std::find(lost_sources.begin(), lost_sources.end(), owner.source) != lost_sources.end()))
        release_midi_input(i);
    }
    // A latched chord can be entirely released on the physical keyboard already.
    if (arp_.listening) engine_->reset_arp_input();
  }
  if (!in.empty()) last_midi_in_us_ = p_.micros();
  const Placement* pl = open_placement();
  const Tick q = kTicksPerQuarter / 4;  // recorded notes snap to 1/16
  const Track* cur = track_ < int(project_.tracks.size()) ? &project_.tracks[size_t(track_)] : nullptr;
  const bool to_midi_out = cur && cur->instrument == InstrumentType::MidiOut;
  // While a sample is being recorded, the keys are for the instrument being sampled (a USB synth is
  // often its MIDI input too): not played on the track, nor recorded into its clip.
  const bool sampling = view_ == View::Instrument && instrument_->recorder_open();
  for (MidiMessage m : in) {
    // Clock, start, continue, stop and song position: followed if the project says so.
    if (m.status >= 0xF8 || m.status == 0xF2) {
      if (suspend_input || session_locked()) continue;
      if (project_.midi_clock != MidiClock::Follow) continue;
      if (m.time_us == 0) m.time_us = midi_now_us();
      const ClockFollower::Action a = clock_in_.feed(m);
      if (a.kind == ClockFollower::Action::Play) {
        if (a.from_start) play_from(view_ == View::PianoRoll && pl ? pl->start : 0);
        else engine_->play();
      } else if (a.kind == ClockFollower::Action::Stop) {
        engine_->stop();
      } else if (a.kind == ClockFollower::Action::Locate) {
        engine_->locate(a.position);
      }
      if (a.kind != ClockFollower::Action::None) invalidate(top_bar_);
      continue;
    }
    if ((!m.is_note_on() && !m.is_note_off()) || m.data1 >= 128) continue;
    auto held = std::find_if(live_inputs_.begin(), live_inputs_.end(), [&](const LiveInput& key) {
      return key.input_channel == m.channel() && key.source == m.source && key.pitch == m.data1;
    });
    if (m.is_note_on()) {
      if (sampling || held != live_inputs_.end()) continue;
      if (suspend_input) {
        held = std::find_if(live_inputs_.begin(), live_inputs_.end(),
                            [](const LiveInput& key) { return key.input_channel < 0; });
        if (held != live_inputs_.end()) {
          *held = LiveInput{m.channel(), m.source, m.data1};
          held->until_physical_off = true;
        }
        continue;
      }
      SessionSlotKey input_target{};
      if (!to_midi_out && cur) {
        if (performance_open()) input_target = performance_.focus;
        else if (view_ == View::Session) input_target = session_grid_.slot_key(session_row_, session_column_);
        else if (arp_editor_matches()) input_target = arp_.key;
      }
      const bool arp_input = cur && input_target.track == cur->session_id && arp_matches_input(input_target);
      held = std::find_if(live_inputs_.begin(), live_inputs_.end(),
                          [](const LiveInput& key) { return key.input_channel < 0; });
      if (held == live_inputs_.end()) {
        if (arp_input) engine_->reset_arp_input();  // an incomplete chord is not a valid latched gesture
        continue;
      }
      *held = LiveInput{m.channel(), m.source, m.data1, to_midi_out ? cur->midi_channel & 15 : -1};
      if (arp_input && interrupt_arp_input) {
        held->until_physical_off = true;  // Notes already delivered at a focus boundary are not a fresh chord.
        continue;
      }
      if (to_midi_out) {
        const auto ch = uint8_t(held->output_channel);
        midi_sender_->send_live(MidiMessage{uint8_t(0x90 | ch), m.data1, m.data2}, m.source);
      } else if (!engine_->live_input(size_t(held - live_inputs_.begin()), track_, m.data1, m.data2,
                                       arp_input ? input_target : SessionSlotKey{}, arp_input ? arp_.clip : 0,
                                       mix_input_target(track_))) {
        *held = {};
        continue;  // no On accepted: neither a note to record nor an unpaid physical Off
      }

      const Clip* clip = pl ? project_.find_clip(pl->clip_id) : nullptr;
      const Tick ct = clip ? recorded_clip_time(engine_->position(), *pl, *clip) : -1;
      if (!arp_input && !session_locked() && recording_ && engine_->playing() && ct >= 0) {
        Note n;
        n.start = std::min(clip->length - q, (ct + q / 2) / q * q);
        n.length = q;
        n.pitch = m.data1;
        n.velocity = m.data2;
        held->note_id = history_.add_note(clip->id, n);
        held->recorded_at = *pl;
        held->note_start = n.start;
      }
    } else if (held != live_inputs_.end()) {
      const LiveInput ended = *held;
      release_midi_input(size_t(held - live_inputs_.begin()));
      finish_recorded_midi_note(ended, engine_->position());
    }
  }
  if (!suspend_input && !session_locked()) follow_clock();
  // MIDI out (notes on MIDI Out tracks, and clock) comes from the engine, stamped to the sample.
  // With simulated time (tests) it goes straight out here; otherwise MidiSender's thread sends it.
  if (!p_.real_time() && midi_sender_) midi_sender_->pump(INT64_MAX);
}

int64_t App::midi_now_us() const {
  return p_.real_time() ? MidiSender::now_us() : int64_t(p_.micros());
}

void App::follow_clock() {
  if (project_.midi_clock != MidiClock::Follow) {
    if (tempo_override_ != 0) engine_->set_tempo_override(0);
    tempo_override_ = 0;
    clock_in_.reset();
    return;
  }
  if (!clock_in_.has_tempo()) return;
  double bpm = clock_in_.bpm();
  if (clock_in_.running() && engine_->playing()) {
    // Where the engine is, as heard (its count is from the latest callback, on average half a
    // block old, and reaches the speaker after the output latency), against the master.
    const double beats_per_frame = bpm / 60.0 / Engine::kSampleRate;
    const double engine_beats = engine_->elapsed_ticks() / kTicksPerQuarter +
                                (0.5 * block_frames_ - output_latency_) * beats_per_frame;
    const double error = engine_beats - clock_in_.beats_at(midi_now_us());
    phase_error_ += (error - phase_error_) * 0.2;
    // Ahead: a little slower; behind: a little faster (at most 3%), closing the gap in about a second.
    bpm *= 1 - std::max(-0.03, std::min(0.03, phase_error_ * 0.5));
  } else {
    phase_error_ = 0;
  }
  if (std::fabs(bpm - tempo_override_) > 1e-4 * bpm) {
    tempo_override_ = bpm;
    engine_->set_tempo_override(bpm);
    invalidate(top_bar_);
  }
}

void App::handle_name_edit() {
  const InputTracker& in = input_;
  const int n = int(sizeof kNameChars) - 1;
  if (name_cursor_ >= int(name_draft_.size())) name_draft_.resize(size_t(name_cursor_) + 1, ' ');
  char& ch = name_draft_[size_t(name_cursor_)];
  int idx = 0;
  while (idx < n && kNameChars[idx] != ch) ++idx;
  const int step = in.pressed_or_repeat(kUp) ? 1 : in.pressed_or_repeat(kDown) ? -1 : 0;
  if (step) ch = kNameChars[(idx + step * (in.held(kR) ? 10 : 1) + 10 * n) % n];
  if (in.pressed_or_repeat(kRight) && name_cursor_ < (song_name_entry_ >= 0 ? kMaxSongCaptionBytes - 1 : 31)) ++name_cursor_;
  if (in.pressed_or_repeat(kLeft) && name_cursor_ > 0) --name_cursor_;
  if (in.pressed(kY)) name_draft_.erase(size_t(name_cursor_), 1);  // delete the character
  const bool track = name_track_ >= 0 && name_track_ < int(project_.tracks.size());
  if (in.pressed(kX)) {  // a song: a made-up name; a track: the next part name
    std::string draft = name_draft_;
    while (!draft.empty() && draft.back() == ' ') draft.pop_back();
    if (song_name_entry_ >= 0) {
      static const std::vector<std::string> parts{"Intro", "Verse", "Chorus", "Break", "Bridge", "Outro"};
      const auto found = std::find(parts.begin(), parts.end(), draft);
      name_draft_ = found == parts.end() || std::next(found) == parts.end() ? parts.front() : *std::next(found);
    } else name_draft_ = track ? next_role_name(draft, 1) : fresh_song_name();
    name_cursor_ = int(name_draft_.size());
  }
  if (in.pressed(kA) || in.pressed(kB)) finish_name_edit(in.pressed(kA));
  invalidate_all();
}

bool App::finish_name_edit(bool accept) {
  const bool track = name_track_ >= 0 && name_track_ < int(project_.tracks.size());
  if (accept) {
    std::string name = name_draft_;
    while (!name.empty() && name.back() == ' ') name.pop_back();
    while (!name.empty() && name.front() == ' ') name.erase(name.begin());
    if (draft_copy_name_) {
      if (!write_named_copy(name)) return false;
    } else if (name_portable_) {
      if (name_portable_export_) {
        if (!begin_portable_save(name, true, false, true)) return false;
      } else if (!save_portable_copy(name)) return false;
    } else if (song_name_entry_ >= 0) {
      if (!song_selection_current(song_name_revision_, song_name_epoch_) ||
          song_name_entry_ >= int(session_grid_.song.size())) return false;
      auto sections = session_grid_.song;
      sections[size_t(song_name_entry_)].caption = std::move(name);
      if (!commit_song_sections(sections, song_name_entry_)) return false;
    } else if (!name.empty() && track && name_sound_) {
      if (!write_sound_preset(name_track_, name)) return false;  // awaiting overwrite confirmation
    } else if (!name.empty() && track) {
      Track t = project_.tracks[size_t(name_track_)];
      if (t.name != name) {
        t.name = name;
        history_.change_track(name_track_, t);
      }
    } else if (!name.empty()) {
      if (name_track_ >= 0) return false;  // a stale track's draft must never rename the project
      project_.name = name;  // a song's name isn't an undoable edit
      ++transport_changes_;
      last_edit_us_ = p_.micros();
      saved_revision_ = ~0ull;  // autosave the new name
    }
  }
  name_edit_ = draft_copy_name_ = false;
  name_portable_ = name_portable_export_ = false;
  song_name_entry_ = -1;
  if (track && !name_sound_) {
    arrangement_->open_track_settings(name_track_, 0);  // back to the Name row
    set_inspector_back(std::move(track_name_back_));
  }
  track_name_back_ = {};
  name_sound_ = false;
  return true;
}

const std::vector<std::string>& App::role_names() {
  static const std::vector<std::string> names = {
      "Drums", "Kick",  "Snare", "Hats",    "Perc",  "Bass",  "Sub",   "Chords", "Keys", "Piano",
      "Organ", "Pad",   "Strings", "Lead",  "Pluck", "Arp",   "Rep",   "Bells",  "Brass", "Vox",
      "Choir",
      "Synth", "Drone", "Noise", "FX",
  };
  return names;
}

std::string App::next_role_name(const std::string& name, int step) {
  const auto& names = role_names();
  const int n = int(names.size());
  int at = -1;
  for (int i = 0; i < n; ++i)
    if (caps(names[size_t(i)]) == caps(name)) at = i;
  // A name not in the list starts the list from its beginning (or, going back, its end).
  const int next = at < 0 ? (step > 0 ? 0 : n - 1) : (at + step + n) % n;
  return names[size_t(next)];
}

void App::step_track_name(int track, int step) {
  if (track < 0 || track >= int(project_.tracks.size())) return;
  Track t = project_.tracks[size_t(track)];
  t.name = next_role_name(t.name, step);
  history_.change_track(track, t);
}

void App::edit_track_name(int track) {
  if (track < 0 || track >= int(project_.tracks.size())) return;
  track_name_back_ = std::move(inspector_back_);
  close_inspector();
  name_edit_ = true;
  name_sound_ = false;
  name_track_ = track;
  name_draft_ = project_.tracks[size_t(track)].name;
  name_cursor_ = int(name_draft_.size());
  invalidate_all();
}

void App::draw_name_edit(Canvas& c) {
  const Rect r = inspector_rect_;
  const bool track = name_track_ >= 0;
  const bool kit = name_sound_ && name_track_ < int(project_.tracks.size()) && is_kit(project_.tracks[size_t(name_track_)]);
  draw_panel_frame(c, draft_copy_name_ ? "SAVE DRAFT COPY AS" : name_portable_ ? "SAVE PORTABLE COPY AS" : song_name_entry_ >= 0 ? "SECTION NAME" : name_sound_ ? (kit ? "SAVE THE KIT AS" : "SAVE THE SOUND PRESET AS") : track ? "TRACK NAME" : "PROJECT NAME");
  const Font& f = Font::get(FontFace::Regular, u(kPanelText));
  const Font& big = Font::get(FontFace::SemiBold, u(20));
  const Font& faint = Font::get(FontFace::Regular, u(14));
  // The name as ordinary text. The letter being changed is in the cursor's colour on a tint,
  // with the letters Up and Down would give shown faintly above and below it, like a wheel.
  const int y = r.y + int(u(84));
  const int n = int(sizeof kNameChars) - 1;
  auto glyph = [&](int i) { return std::string(1, i < int(name_draft_.size()) ? name_draft_[size_t(i)] : ' '); };
  // A space (or the end of the name) still needs room to show where the cursor is.
  const float slot_min = big.measure("n");
  auto width = [&](int i) {
    const float w = big.measure(glyph(i).c_str());
    return i == name_cursor_ ? std::max(w, slot_min) : w;
  };
  const int count = std::max(int(name_draft_.size()), name_cursor_ + 1);
  float cursor_x = 0;
  for (int i = 0; i < name_cursor_; ++i) cursor_x += width(i);
  const float avail = float(r.w) - u(24);
  const float shift = std::max(0.0f, cursor_x + width(name_cursor_) - avail);  // long names scroll
  const Rect saved = c.clip();
  c.set_clip(saved.intersect(Rect{r.x + int(u(12)), r.y, int(avail), r.h}));
  float x = r.x + u(12) - shift;
  for (int i = 0; i < count; ++i) {
    const std::string g = glyph(i);
    const float w = width(i);
    if (i == name_cursor_) {
      // Tinted like a text selection, so even a space shows as a slot.
      c.fill(Rect{int(x), y - int(big.ascent()) - int(u(2)), std::max(2, int(w + 0.5f)), int(big.ascent()) + int(u(7))},
             theme_.selection_fill);
      const float gx = x + (w - big.measure(g.c_str())) / 2;
      c.text(big, gx, y, g.c_str(), theme_.cursor);
      // The wheel: what Up (above) and Down (below) would make it.
      int idx = 0;
      while (idx < n && kNameChars[idx] != g[0]) ++idx;
      for (int dir : {1, -1}) {
        const char ch = kNameChars[(idx + dir + n) % n];
        const char one[2] = {ch, 0};
        const char* str = ch == ' ' ? "space" : one;
        const float fx = x + (w - faint.measure(str)) / 2;
        c.text(faint, fx, dir > 0 ? y - int(u(26)) : y + int(u(26)), str, theme_.text_secondary);
      }
    } else {
      c.text(big, x, y, g.c_str(), theme_.text);
    }
    x += w;
  }
  c.set_clip(saved);
  int ty = y + int(u(56));
  for (const char* line : {"Up/Down: change letter", "Left/Right: move", "Y: delete letter",
                           song_name_entry_ >= 0 ? "X: next section name" : track ? "X: next part name" : "X: make up a name", "A: done   B: cancel"}) {
    c.text(f, r.x + u(12), ty, line, theme_.text_secondary);
    ty += int(u(20));
  }
}

// --- Settings --------------------------------------------------------------------------------

namespace {
constexpr const char* kSettingsName = "settings.txt";  // "key=value" lines
}  // namespace

void App::load_settings() {
  std::vector<uint8_t> bytes;
  if (!p_.read_file(kSettingsName, bytes)) return;
  const std::string text(bytes.begin(), bytes.end());
  size_t at = 0;
  while (at < text.size()) {
    size_t end = text.find('\n', at);
    if (end == std::string::npos) end = text.size();
    const std::string line = text.substr(at, end - at);
    if (line == "theme=dark") theme_ = Theme::dark_theme();
    if (line == "theme=light") theme_ = Theme::light();
    if (line == "names=auto") auto_names_ = true;
    if (line == "names=untitled") auto_names_ = false;
    if (line == "battery=on") battery_shown_ = true;
    if (line == "audio=safe") audio_pref_ = 1;
    if (line == "audio=low") audio_pref_ = 0;
    if (line.rfind("boost=", 0) == 0) boost_db_ = std::max(0, std::min(12, std::atoi(line.c_str() + 6) / 3 * 3));
    const size_t eq = line.find('=');
    if (eq != std::string::npos && (line.rfind("rec.", 0) == 0 || line.rfind("voices.", 0) == 0 || line.rfind("session.launch_bars=", 0) == 0 ||
                                   line.rfind("session.new_clip_bars=", 0) == 0 || line.rfind("steps.pins.", 0) == 0))
      settings_more_[line.substr(0, eq)] = line.substr(eq + 1);
    at = end + 1;
  }
}

void App::save_settings() {
  const std::string text = std::string("theme=") + (theme_.dark ? "dark" : "light") + "\n" +
                           "names=" + (auto_names_ ? "auto" : "untitled") + "\n" +
                           (audio_pref_ < 0 ? "" : audio_pref_ ? "audio=safe\n" : "audio=low\n") +
                           (boost_db_ ? "boost=" + std::to_string(boost_db_) + "\n" : std::string()) +
                           (battery_shown_ ? "battery=on\n" : "");
  std::string more;
  for (const auto& kv : settings_more_) more += kv.first + "=" + kv.second + "\n";
  const std::string all = text + more;
  p_.write_file(kSettingsName, std::vector<uint8_t>(all.begin(), all.end()));
}

std::string App::setting(const std::string& key) const {
  auto it = settings_more_.find(key);
  return it == settings_more_.end() ? std::string() : it->second;
}

void App::set_setting(const std::string& key, const std::string& value) {
  if (setting(key) == value) return;
  // One line each: no line breaks in a value.
  std::string v = value;
  for (char& c : v)
    if (c == '\n' || c == '\r') c = ' ';
  settings_more_[key] = v;
  save_settings();
}

void App::set_sampling(bool on) {
  if (on == sampling_) return;
  sampling_ = on;
  invalidate(top_bar_);
}

void App::set_output_boost_db(int db) {
  boost_db_ = std::max(0, std::min(12, db / 3 * 3));
  engine_->set_output_boost_db(float(boost_db_));
  save_settings();
}

void App::set_battery_shown(bool on) {
  if (on == battery_shown_) return;
  battery_shown_ = on;
  battery_ = PowerInfo{};
  battery_poll_us_ = ~0ull;
  if (on) poll_battery(p_.micros());
  invalidate(top_bar_);
  save_settings();
}

std::string App::battery_label(const PowerInfo& info) {
  if (!info.present || info.percent < 0 || info.percent > 100) return std::string();
  return std::to_string(info.percent) + "%";
}

// The charge moves slowly, but a charger plugged in or out should show soon: asking every few
// seconds is cheap (a few reads of the kernel's files), and the top bar is redrawn only when what
// it shows has changed.
void App::poll_battery(uint64_t now) {
  if (!battery_shown_) return;
  if (battery_poll_us_ != ~0ull && now - battery_poll_us_ < kBatteryPollUs) return;
  battery_poll_us_ = now;
  const PowerInfo next = p_.power_info();
  if (next == battery_) return;
  battery_ = next;
  invalidate(top_bar_);
}

void App::set_auto_names(bool on) {
  auto_names_ = on;
  save_settings();
}

std::string App::fresh_song_name() {
  std::vector<Platform::DirEntry> saved;
  p_.list_dir(kProjectsFolder, saved);
  std::string name;
  for (int tries = 0; tries < 50; ++tries) {
    name = song_name(uint32_t(p_.micros()) ^ (++names_made_ * 0x632BE5ABu));
    bool taken = name == project_.name;
    for (const auto& e : saved) taken = taken || e.name == file_safe(name) + ".twill";
    if (!taken) break;
  }
  return name;
}

void App::set_dark_mode(bool on) {
  if (on == theme_.dark) return;
  theme_ = on ? Theme::dark_theme() : Theme::light();
  save_settings();
  invalidate_all();
}

// --- Sounds ---------------------------------------------------------------------------------

// The Engine row's list: the 24 Plaits engines (0..23), then the sampler's 5 modes (24..28),
// then MIDI out (29), then the 2 native synth engines (30..31: Hyper saw, 4-op FM), and where the
// platform hosts any, Plugin (32). Keeping the native synths after MIDI out preserves the existing
// 21 -> 22 -> 23 -> Sampler (24) -> Slicer (25) -> Drum kit (26) stepping order.
namespace {
constexpr int kPlaitsCount = 24;
constexpr int kFirstSampler = kPlaitsCount;
constexpr int kMidiOutSound = kFirstSampler + 5;
constexpr int kFirstNativeSynth = kMidiOutSound + 1;
constexpr int kNativeSynthCount = PlaitsVoice::kNumEngines - kPlaitsCount;
constexpr int kPluginSound = kFirstNativeSynth + kNativeSynthCount;
}  // namespace

int App::sound_index(const Track& t) {
  switch (t.instrument) {
    case InstrumentType::Macro:
      return t.macro.engine < kPlaitsCount ? t.macro.engine : kFirstNativeSynth + (t.macro.engine - kPlaitsCount);
    case InstrumentType::Sampler: return kFirstSampler + std::min(4, int(t.sampler.mode));
    case InstrumentType::MidiOut: return kMidiOutSound;
#if TWILL_PLUGINS
    case InstrumentType::Plugin: return kPluginSound;
#endif
  }
  return 0;
}

const char* App::sound_name(const Track& t) {
  switch (t.instrument) {
    case InstrumentType::Macro: return PlaitsVoice::engine_name(t.macro.engine);
    case InstrumentType::Sampler:
      switch (t.sampler.mode) {
        case SamplerMode::Single: return "Sampler";
        case SamplerMode::Slice: return "Slicer";
        case SamplerMode::Kit: return "Drum kit";
        case SamplerMode::Multi: return "Multisampler";
        case SamplerMode::Grain: return "Grain sampler";
      }
      return "Sampler";
    case InstrumentType::MidiOut: return "MIDI out";
#if TWILL_PLUGINS
    case InstrumentType::Plugin: return "Plugin";
#endif
  }
  return "?";
}

const char* App::sound_category_name(const Track& t) {
  switch (t.instrument) {
    case InstrumentType::Macro: return synth_category_name(synth_engine_category(t.macro.engine));
    case InstrumentType::Sampler: return "Sampler";
    case InstrumentType::MidiOut: return "External";
#if TWILL_PLUGINS
    case InstrumentType::Plugin: return "External";
#endif
  }
  return "Analog";
}

void App::set_sound(int track, int i) {
  if (track < 0 || track >= int(project_.tracks.size())) return;
  i = (i % kNumSounds + kNumSounds) % kNumSounds;
  Track t = project_.tracks[size_t(track)];
  if (i < kPlaitsCount) {
    t.instrument = InstrumentType::Macro;
    t.macro.engine = i;
  } else if (i >= kFirstNativeSynth && i < kPluginSound) {
    t.instrument = InstrumentType::Macro;
    t.macro.engine = kPlaitsCount + (i - kFirstNativeSynth);
  } else if (i >= kFirstSampler && i < kMidiOutSound) {
    t.instrument = InstrumentType::Sampler;
    t.sampler.mode = SamplerMode(i - kFirstSampler);
    // A drum kit with no drums yet starts as the factory kit: sixteen silent pads say nothing.
    if (t.sampler.mode == SamplerMode::Kit &&
        std::all_of(std::begin(t.sampler.kit), std::end(t.sampler.kit), [](const KitSlot& k) { return k.sample.empty(); }))
      load_factory_kit(t.sampler);
  } else {
    t.instrument = InstrumentType::MidiOut;
#if TWILL_PLUGINS
    if (i == kPluginSound) t.instrument = InstrumentType::Plugin;
#endif
  }
  if (t.mix_group && !track_supports_mix_group(t)) {
    message("Set the track output to Direct before choosing MIDI or a plugin", 4);
    return;
  }
  if (has_insert_fx_settings(t.insert_fx) && !track_supports_insert_fx(t)) {
    message("Set the track insert to Empty before choosing MIDI or a plugin", 4);
    return;
  }
  history_.change_track(track, t);
  if (t.instrument == InstrumentType::MidiOut) return;
  // A kit's first drum (the kick), else middle C.
  audition(track, t.instrument == InstrumentType::Sampler && t.sampler.mode == SamplerMode::Kit ? kKitFirstNote : 60);
}

void App::step_sound(int track, int step) {
  if (track < 0 || track >= int(project_.tracks.size())) return;
  const Track& t = project_.tracks[size_t(track)];
  int i = (sound_index(t) + step + kNumSounds) % kNumSounds;
#if TWILL_PLUGINS
  // Plugin only where the platform hosts any: passed over otherwise.
  if (i == kPluginSound && !p_.plugins()) i = (i + (step < 0 ? -1 : 1) + kNumSounds) % kNumSounds;
#endif
  set_sound(track, i);
}

void App::open_engine_picker(int track) {
  if (track < 0 || track >= int(project_.tracks.size())) return;
  const int current = sound_index(project_.tracks[size_t(track)]);
  std::vector<InspectorField> fields;
  int selected = -1;
  auto add_heading = [&](const char* title) {
    fields.push_back({title, [] { return std::string(); }, nullptr, nullptr, true});
  };
  auto add_entry = [&](const char* name, int idx, std::string hint) {
    if (idx == current) selected = int(fields.size());
    fields.push_back({name,
      [this, track, idx, hint] {
        if (track >= 0 && track < int(project_.tracks.size()) && sound_index(project_.tracks[size_t(track)]) == idx)
          return std::string("Active");
        return hint;
      },
      nullptr,
      [this, track, idx] {
        set_sound(track, idx);
        close_inspector();
      }});
  };
  for (int c = 0; c < kSynthCategoryCount; ++c) {
    const auto cat = SynthCategory(c);
    add_heading(synth_category_name(cat));
    for (int eng : synth_category_engines(cat)) {
      const int idx = eng < kPlaitsCount ? eng : kFirstNativeSynth + (eng - kPlaitsCount);
      std::string hint = std::string(synth_param_label(eng, kParamHarmonics)) + " / " +
                         synth_param_label(eng, kParamTimbre);
      add_entry(PlaitsVoice::engine_name(eng), idx, std::move(hint));
    }
  }
  add_heading("Sampler");
  add_entry("Sampler", kFirstSampler + int(SamplerMode::Single), "Single shot / loop");
  add_entry("Slicer", kFirstSampler + int(SamplerMode::Slice), "Transient / grid");
  add_entry("Drum kit", kFirstSampler + int(SamplerMode::Kit), "16 drum pads");
  add_entry("Multisampler", kFirstSampler + int(SamplerMode::Multi), "SFZ / DS zones");
  add_entry("Grain sampler", kFirstSampler + int(SamplerMode::Grain), "Granular cloud");
  add_heading("External");
  add_entry("MIDI out", kMidiOutSound, "External synth");
#if TWILL_PLUGINS
  if (p_.plugins()) add_entry("Plugin", kPluginSound, "Hosted plugin");
#endif
  open_inspector("Engine", std::move(fields), "L1/R1: category  A: choose");
  if (selected >= 0) select_inspector_row(selected);
}

bool App::warp_track_sample_to_bpm(int track) {
  if (track < 0 || track >= int(project_.tracks.size())) {
    message("Warp: invalid track");
    return false;
  }
  const Track& t = project_.tracks[size_t(track)];
  if (t.instrument != InstrumentType::Sampler ||
      (t.sampler.mode != SamplerMode::Single && t.sampler.mode != SamplerMode::Slice)) {
    message("Warp: requires Sampler or Slicer");
    return false;
  }
  if (t.sampler.fit_bars == 0) {
    message("Warp: set Fit bars first");
    return false;
  }
  if (t.sampler.sample.empty()) {
    message("Warp: no sample loaded");
    return false;
  }
  std::string err;
  auto s = load_sample(t.sampler.sample, &err);
  if (!s || s->frames < 2) {
    message("Warp: sample not loaded");
    return false;
  }
  const int begin = std::max(0, std::min(s->frames - 1, int(t.sampler.start * s->frames)));
  const int end = std::max(begin + 1, std::min(s->frames, int(t.sampler.end * s->frames)));
  const double target_bars = (t.sampler.fit_bars == 1 ? 0.5 : double(1 << (t.sampler.fit_bars - 2)));
  const double bar_beats = std::max(0.25, double(project().bar_ticks()) / double(kTicksPerQuarter));
  const double bpm = std::max(20.0, double(project().tempo));
  int target_frames = int(std::llround(target_bars * bar_beats * (60.0 / bpm) * Engine::kSampleRate));
  target_frames = std::max(64, std::min(target_frames, std::max(64, Engine::kSampleRate * 30)));

  auto stretched = Resampler{}.time_stretch_ola(*s, begin, end, target_frames);
  if (stretched.empty() || int(stretched.size()) != target_frames * 2) {
    message("Warp: stretch failed");
    return false;
  }
  auto wav = encode_wav16(stretched.data(), target_frames, Engine::kSampleRate);

  std::string stem = t.sampler.sample;
  if (auto slash = stem.find_last_of("/\\"); slash != std::string::npos) stem = stem.substr(slash + 1);
  if (auto dot = stem.find_last_of('.'); dot != std::string::npos) stem = stem.substr(0, dot);
  stem = file_safe(stem);
  if (stem.empty()) stem = "sample";

  const std::string dir = "samples/Warped";
  std::vector<Platform::DirEntry> entries;
  p_.list_dir(dir.c_str(), entries);
  auto exists_in_dir = [&entries](const std::string& name) {
    return std::any_of(entries.begin(), entries.end(),
                       [&name](const Platform::DirEntry& e) { return e.name == name; });
  };
  const std::string stem_bpm = stem + "_" + std::to_string(int(std::llround(bpm))) + "bpm";
  std::string filename = stem_bpm + ".wav";
  for (int suffix = 2; exists_in_dir(filename); ++suffix) {
    filename = stem_bpm + "_" + std::to_string(suffix) + ".wav";
  }
  std::string out_path = dir + "/" + filename;
  if (!p_.write_file(out_path.c_str(), wav)) {
    message("Warp: write failed");
    return false;
  }

  Track next = t;
  next.sampler.sample = out_path;
  next.sampler.start = 0.f;
  next.sampler.end = 1.f;
  next.sampler.fit_bars = 0;
  history_.change_track(track, next);
  sync_engine();

  message("Warped copy: " + filename);
  return true;
}

// --- Inspector ------------------------------------------------------------------------------

void App::open_inspector(std::string title, std::vector<InspectorField> fields, std::string note) {
  multi_preview_track_ = -1;
  if (voices_.track >= 0) cancel_voice();
  if (draft_preview_) { stop_capture_preview(); draft_preview_ = false; }
  if (music_capture_panel() && title != inspector_title_) stop_capture_preview();
  session_launch_press_ = {};
  session_route_panel_ = false;
  session_edit_panel_ = false;
  inspector_title_ = std::move(title);
  inspector_note_ = std::move(note);
  inspector_fields_ = std::move(fields);
  inspector_tabs_.clear();
  inspector_tab_rects_.clear();
  inspector_tab_ = 0;
  inspector_shoulder_ = 0;
  inspector_shoulder_chord_ = false;
  inspector_back_ = {};
  inspector_list_ = {};
  panel_drag_ = PanelDrag::Off;
  panel_drag_row_ = -1;
  panel_drag_acc_ = 0;
  press_was_selected_ = false;
  // Only real menu entries count toward the limit. Read-only document/preset browsers
  // have no groups and keep their normal scrolling behavior however long their lists get.
  const auto count = std::count_if(inspector_fields_.begin(), inspector_fields_.end(),
      [](const InspectorField& field) { return !field.heading; });
  const bool groups = std::any_of(inspector_fields_.begin(), inspector_fields_.end(),
      [](const InspectorField& field) { return field.heading || !field.menu_group.empty(); });
  const bool menu = std::any_of(inspector_fields_.begin(), inspector_fields_.end(),
      [](const InspectorField& field) { return field.adjust || field.press; });
  if (count > 10 && groups && menu) {
    std::string group = "General";
    for (int i = 0; i < int(inspector_fields_.size()); ++i) {
      const auto& field = inspector_fields_[size_t(i)];
      if (field.heading) { group = field.label; continue; }
      const std::string& label = field.menu_group.empty() ? group : field.menu_group;
      auto tab = std::find_if(inspector_tabs_.begin(), inspector_tabs_.end(),
          [&label](const InspectorTab& item) { return item.label == label; });
      if (tab == inspector_tabs_.end()) inspector_tabs_.push_back({label, {i}, i, 0});
      else tab->rows.push_back(i);
    }
    if (inspector_tabs_.size() <= 1) inspector_tabs_.clear();
  }
  pad_adjust_ = {};
  drag_adjust_token_ = 0;
  inspector_live_ = false;
  inspector_sel_ = 0;
  inspector_scroll_ = 0;
  controls_back_row_ = -1;
  if (!inspector_tabs_.empty()) inspector_sel_ = inspector_tabs_.front().selected;
  else while (inspector_sel_ + 1 < int(inspector_fields_.size()) && inspector_fields_[size_t(inspector_sel_)].heading)
    ++inspector_sel_;
  invalidate_all();
}

int App::inspector_page_size() const {
  return inspector_tabs_.empty() ? int(inspector_fields_.size()) : int(inspector_tabs_[size_t(inspector_tab_)].rows.size());
}

int App::inspector_page_row(int row) const {
  return inspector_tabs_.empty() ? row : inspector_tabs_[size_t(inspector_tab_)].rows[size_t(row)];
}

int App::inspector_local_row(int row) const {
  if (inspector_tabs_.empty()) return row;
  const auto& rows = inspector_tabs_[size_t(inspector_tab_)].rows;
  auto it = std::find(rows.begin(), rows.end(), row);
  return it == rows.end() ? -1 : int(it - rows.begin());
}

void App::switch_inspector_tab(int next) {
  if (next == inspector_tab_ || next < 0 || next >= inspector_tab_count()) return;
  auto& old = inspector_tabs_[size_t(inspector_tab_)];
  old.selected = inspector_sel_;
  old.scroll = inspector_scroll_;
  inspector_tab_ = next;
  inspector_sel_ = inspector_tabs_[size_t(next)].selected;
  inspector_scroll_ = inspector_tabs_[size_t(next)].scroll;
  pad_adjust_ = {};
  drag_adjust_token_ = 0;
  panel_drag_ = PanelDrag::Off;
  panel_drag_row_ = -1;
  panel_drag_acc_ = 0;
  press_was_selected_ = false;
  inspector_list_ = {};
  invalidate_all();
}

void App::select_inspector_row(int row) {
  if (inspector_fields_.empty()) return;
  row = std::max(0, std::min(row, int(inspector_fields_.size()) - 1));
  for (int i = 0; i < inspector_tab_count(); ++i) {
    const auto& rows = inspector_tabs_[size_t(i)].rows;
    if (std::find(rows.begin(), rows.end(), row) != rows.end()) {
      switch_inspector_tab(i);
      break;
    }
  }
  if (inspector_tabs_.empty() || inspector_local_row(row) >= 0) inspector_sel_ = row;
  invalidate_all();  // the panel's own drawing scrolls the row into view
}

void App::close_inspector() {
  multi_preview_track_ = -1;
  if (voices_.track >= 0) cancel_voice();
  if (draft_preview_) { stop_capture_preview(); draft_preview_ = false; }
  if (music_capture_panel()) stop_capture_preview();
  if (!inspector_fields_.empty() && inspector_title_ == "Checking portable project") cancel_portable_open();
  session_route_panel_ = false;
  session_edit_panel_ = false;
  menu_panel_ = false;
  controls_back_row_ = -1;
  pad_adjust_ = {};
  drag_adjust_token_ = 0;
  if (inspector_fields_.empty()) return;
  inspector_fields_.clear();
  inspector_tabs_.clear();
  inspector_tab_rects_.clear();
  inspector_tab_ = 0;
  inspector_shoulder_ = 0;
  inspector_shoulder_chord_ = false;
  inspector_back_ = {};
  input_.consume_held();
  invalidate_all();
}

bool App::adjust_inspector(int row, int step, bool coarse, AdjustSource source) {
  if (row < 0 || row >= int(inspector_fields_.size())) return false;
  auto adjust = inspector_fields_[size_t(row)].adjust;  // an adjustment may replace this panel
  if (!adjust) return false;
  if (view_ == View::Mixer && mixer_->insert_open()) {
    if (source == AdjustSource::Pad) {
      if (pad_adjust_.row != row || pad_adjust_.step != step || input_.pressed(step > 0 ? kRight : kLeft))
        pad_adjust_ = {row, step, ++next_adjust_token_};
      insert_adjustment_token_ = pad_adjust_.token;
    } else if (source == AdjustSource::Drag) {
      if (!drag_adjust_token_) drag_adjust_token_ = ++next_adjust_token_;
      insert_adjustment_token_ = drag_adjust_token_;
    }
  }
  adjust(step, coarse);
  insert_adjustment_token_ = 0;
  invalidate_all();
  return true;
}

void App::handle_inspector() {
  if (voices_.track >= 0) { voice_input(); return; }
  const InputTracker& in = input_;
  if (controls_back_row_ >= 0 && in.pressed(kB) && !in.pressed(kX)) {
    open_controls(-1, controls_back_row_);
    return;
  }
  if (in.pressed(kX) || in.pressed(kB)) {
    if (!in.pressed(kX) && inspector_back_) {
      auto back = std::move(inspector_back_);
      back();
      input_.consume_held();
    } else if (!in.pressed(kX) && view_ == View::Mixer && mixer_->insert_open()) mixer_->back_from_insert(session_locked());
    else close_inspector();
    return;
  }
  const int dir = in.pressed_or_repeat(kUp) ? -1 : in.pressed_or_repeat(kDown) ? 1 : 0;
  if (dir) step_inspector(dir);
  const int step = in.pressed_or_repeat(kRight) ? 1 : in.pressed_or_repeat(kLeft) ? -1 : 0;
  if (step && adjust_inspector(inspector_sel_, step, in.held(kR), AdjustSource::Pad)) return;
  const auto& field = inspector_fields_[size_t(inspector_sel_)];
  if (in.pressed(kA) && field.press) {
    auto press = field.press;  // may close or replace the panel
    press();
    invalidate_all();
    return;
  }
  if (in.pressed_or_repeat(kUp | kDown | kLeft | kRight)) invalidate_all();
}

void App::step_inspector(int dir) {
  pad_adjust_ = {};
  // Headings are passed over (a panel of nothing but headings would stop after one lap).
  const int n = inspector_page_size();
  int local = inspector_local_row(inspector_sel_);
  for (int i = 0; i < n; ++i) {
    local = (local + dir + n) % n;
    inspector_sel_ = inspector_page_row(local);
    if (!inspector_fields_[size_t(inspector_sel_)].heading) break;
  }
  invalidate_all();
}

// --- Frame ----------------------------------------------------------------------------------

uint32_t App::navigation_buttons(const InputState& state, bool suspended) {
  if (state.stick_source != navigation_stick_source_ || suspended || state.input_discontinuity) {
    navigation_stick_source_ = state.stick_source;
    navigation_stick_centered_ = false;
    navigation_stick_directions_ = 0;
  }
  if (!navigation_stick_source_ || suspended || state.input_discontinuity) return state.held;

  const auto axis = [&](StickAxis id) {
    const float value = state.stick_axes[id];
    return (state.stick_axis_mask & (1u << id)) && std::isfinite(value) ? value : 0.f;
  };
  const float x = axis(kStickLX), y = axis(kStickLY);
  constexpr float engage = 0.45f, release = 0.32f;
  if (!navigation_stick_centered_) {
    // A stick held out of center at plug-in or while leaving Play must not start navigation.
    navigation_stick_centered_ = std::abs(x) <= release && std::abs(y) <= release;
    return state.held;
  }

  const auto direction = [&](float value, uint32_t negative, uint32_t positive) {
    if (value <= -engage || (value < -release && (navigation_stick_directions_ & negative))) return negative;
    if (value >= engage || (value > release && (navigation_stick_directions_ & positive))) return positive;
    return uint32_t(0);
  };
  // Resolve the axes independently so an angled stick produces both D-pad directions.
  const uint32_t horizontal = direction(x, kLeft, kRight);
  const uint32_t vertical = direction(y, kUp, kDown);
  navigation_stick_directions_ = horizontal | vertical;
  // A physical direction wins on its own axis. The other axis can still complete a diagonal.
  return state.held | (state.held & (kLeft | kRight) ? 0 : horizontal) |
      (state.held & (kUp | kDown) ? 0 : vertical);
}

void App::handle_global() {
  const InputTracker& in = input_;
  // A held-button edit is over once neither A nor B is held, whether or not the view saw the
  // release (on its release frame, the view ends it itself, after acting on it).
  if (!in.held(kA) && !in.held(kB) && !in.released(kA) && !in.released(kB)) history_.end_gesture();
  // Menu on its own: the settings of what the screen shows (toggle_screen_menu()), but where Menu
  // is for quitting (the quit menu, in frame()).
  if (p_.menu_quits()) menu_used_ = true;
  else if (in.pressed(kMenu)) menu_used_ = false;
  if (in.held(kMenu) && in.pressed(~uint32_t(kMenu))) menu_used_ = true;
  const bool settings = (in.released(kMenu) && !menu_used_ && !fill_edit_) ||
                        (in.held(kSelect) && in.pressed(kX));
  if (settings && !name_edit_ && !notice_open()) {
    toggle_screen_menu();  // a second tap puts it away, even during Session playback
    return;
  }
  if (!fill_edit_ && !song_open_ && !in.held(kSelect) && !in.held(kMenu) && in.held(kR) && in.pressed(kX) &&
      !name_edit_ && !notice_open() && !inspector_open()) {
    session_launch_press_ = {};
    input_.consume_held();
    use_clip_clipboard();
    return;
  }
  // Tabbed X menus: L2/R2 switch immediately; bare L1/R1 taps switch on release so chords
  // like R1+Left/Right (bigger steps) and R1+Start (stop) keep working cleanly.
  if (inspector_tab_count() > 1 && !name_edit_ && !notice_open() &&
      !in.held(kSelect) && !in.held(kMenu)) {
    if (in.pressed(kL2 | kR2)) {
      if (in.raw() == kL2 || in.raw() == kR2) {
        const int n = inspector_tab_count();
        switch_inspector_tab((inspector_tab_ + (in.pressed(kR2) ? 1 : -1) + n) % n);
      }
      inspector_shoulder_ = 0;
      inspector_shoulder_chord_ = false;
      session_launch_press_ = {};
      input_.consume_held();
      return;
    }
    const bool l_down = in.pressed(kL), r_down = in.pressed(kR);
    if (l_down || r_down) {
      const uint32_t sh_down = (l_down && r_down) ? uint32_t(kL | kR) : (l_down ? uint32_t(kL) : uint32_t(kR));
      if (!inspector_shoulder_) {
        inspector_shoulder_ = sh_down;
        inspector_shoulder_chord_ = (in.raw() != kL && in.raw() != kR);
      } else {
        inspector_shoulder_chord_ = true;
      }
    }
    if (inspector_shoulder_ && in.pressed(~inspector_shoulder_)) inspector_shoulder_chord_ = true;
    if (inspector_shoulder_ && in.released(inspector_shoulder_)) {
      const uint32_t released = inspector_shoulder_;
      const bool bare = !inspector_shoulder_chord_;
      inspector_shoulder_ = 0;
      inspector_shoulder_chord_ = false;
      if (bare && (released == kL || released == kR)) {
        const int n = inspector_tab_count();
        switch_inspector_tab((inspector_tab_ + (released == kR ? 1 : -1) + n) % n);
        invalidate_all();
        return;
      }
    }
  } else if (inspector_shoulder_) {
    inspector_shoulder_ = 0;
    inspector_shoulder_chord_ = false;
  }
  if (in.held(kR) && in.pressed(kB) && !in.held(kSelect) && !in.held(kMenu) &&
      !startup_.open && !name_edit_ && !notice_open() && !inspector_open() &&
      !perf_macro_.open && !performance_open()) {
    if (session_roll_live()) {
      roll_->finish_edit();
      undo_editor_notes(false);
    } else if (!history_.can_undo()) {
      message("Nothing to undo");
    } else if (mix_transport_busy() && history_.mix_destination_pending(false)) {
      message("Stop and disarm before undoing mixer setup", 4);
    } else {
      message(history_.undo() ? "Undone" : "Undo blocked by a clip reference", 3);
    }
    input_.consume_held();
    return;
  }
  const bool live_now = view_ == View::Session && !song_open_ && in.held(kR) && in.pressed(kR2) && !in.pressed(kL2);
  if (!startup_.open && !name_edit_ && !live_now && (in.pressed(kL2) || in.pressed(kR2))) {
    if (session_roll() && in.pressed(kL2) && !in.pressed(kR2)) {
      if (fill_roll()) return_fill_scenes();
      else show(View::Session);      // return to the original focused cell, not the previous top tab
      input_.wait_for_neutral();
    } else if (in.pressed(kR2) && !in.pressed(kL2)) {
      step_view(1);
    } else if (in.pressed(kL2) && !in.pressed(kR2)) {
      if (session_prototype_ && in.raw() == kL2 && !inspector_open() && !perf_macro_.open &&
          !performance_open() && !fill_edit_ && !song_open_) {
        // Track bare L2 press; tap (<220ms) pages on release, hold (>=220ms) opens Quick-Jump.
        l2_tracking_ = true;
        l2_down_us_ = p_.micros();
      } else {
        step_view(-1);
      }
    } else {
      step_view(in.pressed(kR2) ? 1 : -1);
    }
    return;
  }
  if (startup_.open && !in.held(kSelect)) return;
  if (view_ == View::Session && !in.held(kSelect)) return;
  // Do not retarget an open Song rename or fire edits through the detached-copy name panel.
  if (song_name_entry_ >= 0 || (name_edit_ && name_portable_export_)) return;
  if (session_roll_live()) {
    if (in.held(kSelect)) {
      if (in.pressed(kLeft) || in.pressed(kRight)) step_view(in.pressed(kRight) ? 1 : -1);
      else if (in.pressed(kB | kA)) {
        roll_->finish_edit();
        undo_editor_notes(in.pressed(kA));
      } else if (in.pressed(kY)) roll_->copy();
      else if (in.pressed(kR)) roll_->paste();
    } else if (in.pressed(kStart)) {
      if (in.held(kR)) { engine_->stop(); input_.consume_held(); }
      else if (!inspector_open() && engine_->playing() && !fill_roll() && !editor_session_capture().run)
        play_session_editor(false);
      else message("R1+Start stops. L2 returns to Session.", 2);
    }
    return;
  }
  if (session_locked()) {
    if (in.held(kSelect) && (in.pressed(kLeft) || in.pressed(kRight)))
      step_view(in.pressed(kRight) ? 1 : -1);
    if (view_ == View::Instrument && in.held(kSelect) && in.pressed(kUp | kDown)) {
      close_inspector();
      set_track(track_ + (in.pressed(kDown) ? 1 : -1));
    }
    if (!in.held(kSelect) && in.pressed(kStart)) engine_->stop();
    return;
  }
  if (in.held(kSelect)) {
    // Select's shortcuts (undo, copy, paste, another view) end a held-button edit: what they do
    // is never part of it, and the view won't see that button's release while Select is down.
    if (in.pressed(~uint32_t(kSelect))) history_.end_gesture();
    if (view_ == View::PianoRoll && in.pressed(kA | kB)) roll_->finish_edit();
    if (in.pressed(kB)) {
      if (!history_.can_undo()) message("Nothing to undo");
      else if (mix_transport_busy() && history_.mix_destination_pending(false))
        message("Stop and disarm before undoing mixer setup", 4);
      else message(history_.undo() ? "Undone" : "Undo blocked by a clip reference", 3);
    }
    if (in.pressed(kA)) {
      if (!history_.can_redo()) message("Nothing to redo");
      else if (mix_transport_busy() && history_.mix_destination_pending(true))
        message("Stop and disarm before redoing mixer setup", 4);
      else message(history_.redo() ? "Redone" : "Redo blocked by a clip reference", 3);
    }
    if (in.pressed(kLeft) || in.pressed(kRight)) step_view(in.pressed(kRight) ? 1 : -1);
    if (view_ == View::PianoRoll && (in.pressed(kUp) || in.pressed(kDown))) roll_->set_lane_focus(in.pressed(kDown));
    // In the sound view, Up / Down choose the track (elsewhere the arrangement is where to pick one).
    if (view_ == View::Instrument && (in.pressed(kUp) || in.pressed(kDown))) set_track(track_ + (in.pressed(kDown) ? 1 : -1));
    // Copy and paste: Y copies, R pastes at the cursor.
    if (in.pressed(kY) || in.pressed(kR)) {
      if (view_ == View::PianoRoll) in.pressed(kY) ? roll_->copy() : roll_->paste();
      else if (view_ == View::Arrangement) in.pressed(kY) ? arrangement_->copy() : arrangement_->paste();
    }
    return;
  }
  if (fill_edit_ && in.pressed(kStart)) return;  // an authoring screen never launches transport
  // L or R + Start plays from the cursor. Any app-owned save-and-exit chord was handled first.
  if (view_ != View::Session && in.pressed(kStart) && (in.held(kL) || in.held(kR))) {
    play_from(view_ == View::PianoRoll ? roll_->cursor_song_position() : arrangement_->cursor_song_position());
    invalidate(top_bar_);
    return;
  }
  if (in.pressed(kStart)) start_or_stop();
}

void App::start_or_stop() {
  if (performance_open()) {
    if (engine_->playing() || session_locked()) stop_performance_transport();
    else launch_performance_target();
  } else if (view_ == View::Session && song_open_) {
    toggle_song_transport();
  } else if (view_ == View::Session) {
    send_session(Engine::SessionAction::LaunchScene);
  } else if (engine_->playing() || session_locked()) {
    engine_->stop();
  } else if (!audio_ok_) {
    message(kNoSoundMessage, 4);
  } else if (session_roll()) {
    play_session_editor();
  } else {
    // From the arrangement: the whole song. From the roll: the clip being edited.
    const Placement* pl = open_placement();
    play_from(view_ == View::PianoRoll && pl ? pl->start : project_.loop_start);
  }
  invalidate(top_bar_);
}

void App::play_from(Tick position) {
  if (session_roll()) {
    if (!engine_->playing()) play_session_editor();
    return;
  }
  if (session_locked()) {
    message("Stop and return to Arrangement to locate", 3);
    return;
  }
  // The loop follows the view: the edited clip's placement in the roll, the song in the
  // arrangement. Transport settings aren't edits, so they bypass the undo history.
  const Placement* pl = open_placement();
  if (view_ == View::PianoRoll && pl) {
    project_.loop_start = pl->start;
    project_.loop_end = pl->start + pl->length;
  } else {
    project_.loop_start = 0;
    project_.loop_end = std::max(project_.bar_ticks(), project_.round_up_to_bar(project_.song_end()));
  }
  project_.loop = true;
  if (position < project_.loop_start || position >= project_.loop_end) position = project_.loop_start;
  ++transport_changes_;
  sync_engine();
  // Explicit playback/seek from a stopped transport preserves track ownership (including STOP mutes).
  engine_->locate(position);
  engine_->play();
  invalidate(top_bar_);
}

const char* App::mix_snapshot_status() const {
  if (!valid_mix_routing(project_) || !valid_insert_fx(project_)) return "Invalid; not applied";
  if (!audio_ok_) return "Audio unavailable";
  if (history_.revision() != synced_revision_) return "Pending queue";
  if (engine_->playing_revision() < snapshot_counter_) return "Awaiting audio";
  return "Applied";
}

void App::sync_engine() {
  if (session_prototype_) session_grid_.refresh(project_, p_.max_tracks());
  if (voices_.track >= 0 && !voice_current()) close_inspector();
  if (voice_ticket_ == synced_voice_ticket_ && history_.revision() == synced_revision_ && transport_changes_ == synced_transport_ &&
      loads_done_ == synced_loads_ && session_grid_.generation == synced_session_ &&
      synced_recall_ == recall_.ticket) return;
  if (!valid_mix_routing(project_) || !valid_insert_fx(project_)) return;  // keep the complete active snapshot
  const uint64_t next = snapshot_counter_ + 1;
  // A browsed sound is a UI-only snapshot projection. The authored project, clips and
  // autosave are never changed to audition it, even while the callback is running.
  std::unique_ptr<Project> trial;
  if (voices_.projection) {
    trial = std::make_unique<Project>(project_);
    trial->tracks[size_t(voices_.track)] = *voices_.projection;
  }
  const Project& audible = trial ? *trial : project_;
  auto snapshot = build_snapshot(audible, p_.max_tracks(), next,
                                 [this](const std::string& path) {
                                   unused_samples_.erase(sample_key(path));
                                   if (voices_.pending_assets.count(path)) {
                                     auto sample = samples_.find(sample_key(path));
                                     return sample == samples_.end() ? static_cast<const SampleData*>(nullptr) : sample->second.get();
                                   }
                                   return load_sample(path).get();
                                 },
                                 [this](const std::string& path) { return load_multisample(path); }
#if TWILL_PLUGINS
                                 , [this](const Track& t) { return plugin_instance(t); }
#endif
                                 );
  snapshot->mix_project_generation = mix_project_generation_;
  if (session_prototype_) {
    project_session(*snapshot, audible, session_grid_);
    for (const auto& edit : session_note_edits_) {
      if (!edit.run || edit.key.epoch != session_grid_.epoch) continue;
      const int col = session_grid_.column_for_track(edit.key.track);
      const auto slot = session_grid_.slot(edit.key);
      if (col >= 0 && slot && !slot->stop && slot->clip == edit.clip &&
          edit.revision > snapshot->session.columns[col].note_edit.revision)
        snapshot->session.columns[col].note_edit = edit;
    }
  }
  if (recall_.ticket && recall_.open) {
    const int tr = performance_track();
    if (tr >= 0 && recall_take(tr)) {
      auto& r = snapshot->recall;
      r.ticket = recall_.ticket;
      r.track = tr;
      r.clock_generation = recall_.clock;
      r.clip.length = recall_.clip.length;
      r.clip.notes = recall_.clip.notes;
    }
  }
  if (!engine_->submit(std::move(snapshot))) return;
  synced_voice_ticket_ = voice_ticket_;
  synced_recall_ = recall_.ticket;
  if (synced_session_ != session_grid_.generation) session_layout_snapshot_ = next;
  synced_session_ = session_grid_.generation;
  snapshot_counter_ = next;
  synced_revision_ = history_.revision();
  synced_transport_ = transport_changes_;
  synced_loads_ = loads_done_;
}

// Not while the song plays: on the Brick Pro any use of the SD card puts static on the headphone
// output, so edits made during playback are saved when it stops.
void App::autosave(bool force) {
  // Portable edits are manual. Do not race a conversion or write tokenized data to a global file.
  if (!portable_->leaf.empty() || portable_->protect_autosave || portable_busy() || uses_portable_assets(project_)) return;
#if TWILL_PLUGINS
  if (history_.revision() == saved_revision_ && !plugin_dirty_) return;
#else
  if (history_.revision() == saved_revision_) return;
#endif
  if (!force && (engine_->playing() || p_.micros() - last_edit_us_ < kAutosaveDelayUs)) return;
#if TWILL_PLUGINS
  capture_plugin_states();
#endif
  const auto bytes = song_bytes();
  if (bytes.empty()) {
    // In particular: a stale Scene cannot be serialized as the new occupant of its row.
    // Keep the most recent playable autosave intact and back off; the user's next edit retries.
    last_edit_us_ = p_.micros();
    message(valid_mix_routing(project_) && valid_insert_fx(project_)
        ? "Autosave paused: repair missing Song scenes" : "Autosave paused: invalid mixer settings", 3);
    return;
  }
  if (!checkpoint_song(kAutosaveName, bytes)) {
    p_.log("autosave failed");
    message("Autosave failed; still in memory. Check storage and save again.", 4);
    last_edit_us_ = p_.micros();
    return;
  }
  remember_draft('A', project_.name, portable_sha256(bytes.data(), bytes.size()));
  saved_revision_ = history_.revision();
#if TWILL_PLUGINS
  plugin_dirty_ = false;
#endif
}

bool App::frame(const InputState& state, Canvas& canvas) {
  const uint64_t now = p_.micros();
  // The tape's device input and its buffers are the frame's own housekeeping: neither waits on,
  // nor is waited for by, anything below.
  pump_tape_input();
  tape_reclaim();
  // Detect the complete raw chord above every input owner. A Performance Select
  // press alone may already have requested neutral, suppressing InputTracker edges.
  const bool saving_for_exit = portable_->job && portable_->job->exit_after_save;
  const bool exit_chord = p_.can_quit() && (state.held & kStart) &&
      ((p_.select_start_quits() && (state.held & kSelect)) || (!p_.menu_quits() && (state.held & kMenu)));
  if (!state.held) save_exit_wait_neutral_ = false;
  const bool exit_pressed = exit_chord && !saving_for_exit && !save_exit_wait_neutral_ && !state.input_discontinuity;
  if (exit_chord || (saving_for_exit && state.held)) save_exit_wait_neutral_ = true;
  const bool exit_owns_input = save_exit_wait_neutral_ || saving_for_exit;
  const char* const exit_blocker = exit_pressed ? save_exit_blocker() : nullptr;
  const bool stick_zoom_pan_owns_ls = !exit_owns_input && !state.quit_requested && !startup_.open &&
      !name_edit_ && !notice_open() && !inspector_open() && !perf_macro_.open && !performance_open() &&
      !quit_menu_ && state.stick_source && (
          ((state.held & kR) && (state.stick_axis_mask & ((1u << kStickLX) | (1u << kStickLY)))) ||
          view_ == View::Arrangement || view_ == View::PianoRoll || quick_jump_open_);
  const uint32_t navigation = navigation_buttons(state, exit_owns_input || state.quit_requested ||
                                                  performance_open() || perf_macro_.open || stick_zoom_pan_owns_ls);
  input_.update(exit_owns_input ? 0 : navigation, now);
  // Quick velocity commits only on a real Y release inside the same unobstructed Steps view.
  if (view_ == View::PianoRoll && (state.input_discontinuity || state.quit_requested || exit_owns_input ||
      (state.held & (kSelect | kMenu | kStart)) || inspector_open() || notice_open() || quit_menu_))
    roll_->cancel_drum_quick();
  if (state.input_discontinuity) {
    if (arp_.listening) engine_->reset_arp_input();
    if (view_ == View::Session) session_launch_press_ = {};
    if (view_ == View::Session || arp_.listening) input_.wait_for_neutral();
  }
  if (state.quit_requested && !exit_owns_input) {
    if (recall_.open) message("Temporary phrase: A to add or B to cancel before exiting.", 4);
    else quit_ = true;
  }
  if (canvas.width() != size_.w || canvas.height() != size_.h) layout(canvas);
  // Twice a second: the audio load's peak into the last 3 s, and a live panel redrawn to show it.
  if (now - live_redraw_us_ >= 500000) {
    live_redraw_us_ = now;
    load_slot_ = (load_slot_ + 1) % 6;
    load_peaks_[load_slot_] = engine_->take_load_peak();
    if (inspector_open() && inspector_live_) invalidate(inspector_rect_);
  }

  pump_portable();
  pump_capture();
  pump_loads();
  draft_report_open();
  if (fill_edit_ && engine_->playing()) {
    if (fill_roll()) show(View::Session);
    fill_edit_ = false;  // e.g. an external start can never leave this editor live
    input_.wait_for_neutral();
    invalidate_all();
  }
  if (exit_pressed) {
    if (voices_.track >= 0) close_inspector();
    close_performance_macro();
    menu_used_ = true;
    session_launch_press_ = {};
    roll_->finish_edit();
    arrangement_->pointer({Gesture::Cancel});  // finish a drag at its last applied position
    pointer_.cancel();
    if (exit_blocker) {
      message(exit_blocker, 5);  // an in-flight save may have just completed; still require a fresh chord
    } else {
      save_and_exit();
    }
  }
  if (exit_owns_input && quit_) return false;
  // While a preset loads: its progress in the hint bar, a few times a second.
  if (!loader_->idle() && now - load_redraw_us_ >= 150000) {
    load_redraw_us_ = now;
    invalidate(hint_bar_);
    if (view_ == View::Instrument) invalidate(content_);
  }
  // Who has the buttons this frame: the quit menu (where Menu is for quitting), a plugin's screen,
  // or the app. The rest of the frame goes on as ever.
  bool app_has_buttons = false;
  if (exit_owns_input) {
    if (performance_open()) {  // a blocked exit must still honor physical Note Offs
      if (state.input_discontinuity) release_performance(true);
      else finish_released_performance_pads(state.held,
          engine_->session_capture(session_grid_.column_for_track(performance_.focus.track)));
    }
  } else if (song_render_) {
    pump_song_render();  // modal: only cancel, never send Start into the live transport
    pointer_.cancel();
  } else if (portable_->quit_pending) {
    quit_ = false;  // repeated OS quit events must not select "discard"
    const bool discard = input_.pressed(kX);
    const bool save = input_.pressed(kA), cancel = input_.pressed(kB);
    if (discard || save || cancel) {
      portable_->quit_pending = false;
      notice_title_.clear(); notice_text_.clear(); input_.consume_held(); invalidate_all();
      if (const auto* reason = save_exit_blocker()) message(reason, 5);
      else if (discard) portable_->allow_quit = quit_ = true;
      else if (save) save_and_exit();
    }
  } else if (recall_.open && (state.quit_requested || input_.pressed(kMenu))) {
    message("Temporary phrase: A to add or B to cancel before exiting.", 4);
    app_has_buttons = true;
  } else if (p_.menu_quits() && input_.pressed(kMenu)) {
    if (quit_menu_) close_quit_menu();
    else open_quit_menu();
  } else if (quit_menu_) {
    handle_quit_menu();
  }
#if TWILL_PLUGINS
  else if (screen_.inst) {
    run_plugin_screen(canvas);
  }
#endif
  else {
    app_has_buttons = true;
  }
  const bool was_performing = performance_open();
  const bool recall_owned_input = recall_.open;
  const bool qj_owns_input = handle_quick_jump(state, now);
  const bool macro_owns_input = !qj_owns_input &&
      handle_performance_macro_input(state, app_has_buttons && !exit_owns_input && !recall_owned_input);
  if (!app_has_buttons || inspector_open() || notice_open() || input_.held(kSelect) || input_.held(kMenu) || qj_owns_input)
    session_launch_press_ = {};
  if (recall_owned_input) {
    if (!exit_owns_input && !state.quit_requested && app_has_buttons) handle_recall(state);
  } else if (qj_owns_input || macro_owns_input) {
    // Overlay has already handled this frame; no track editor may consume its buttons.
  } else if (!exit_owns_input && was_performing && (state.quit_requested || !app_has_buttons)) {
    leave_performance(true);  // system panels/quit must not strand a pad or lose a recorded note
  } else if (app_has_buttons && was_performing) {
    handle_performance(state, now);
  } else if (app_has_buttons) {
    // Cancel the candidate before play_from() publishes its snapshot, but let global
    // transport/paging see this edge before close_inspector() consumes held buttons.
    const bool leave_sound = voices_.track >= 0 && !(input_.raw() & (kSelect | kMenu)) &&
        input_.pressed(kStart | kL2 | kR2) && !state.quit_requested && !state.input_discontinuity;
    if (leave_sound) {
      cancel_voice();
      input_.mask_edges(~uint32_t(kStart | kL2 | kR2));
    } else if (voices_.track >= 0 && ((input_.raw() & (kSelect | kMenu)) ||
               state.quit_requested || state.input_discontinuity)) close_inspector();
    const View before_shortcuts = view_;
    handle_global();
    if (leave_sound && inspector_open()) close_inspector();  // paging already closed it
    // A tab change must not turn its last button into a command in the incoming Session view.
    // In particular R1 held while paging with R2 is not an immediate launch.
    const bool entered_session = before_shortcuts != View::Session && view_ == View::Session;
    // While Select or Menu is held, buttons belong to the global chords above, not the view.
    if (notice_open()) {
      if (input_.pressed(kA) || input_.pressed(kB) || input_.pressed(kX)) {
        notice_title_.clear();
        notice_text_.clear();
        input_.consume_held();
        invalidate_all();
      }
    } else if (!entered_session && !input_.held(kSelect) && !input_.held(kMenu)) {
      // The tape panel owns the buttons in every view: the deck records and plays while the song
      // runs, so a view's "close a stopped-only panel once playback starts" rule must not reach it.
      if (tape_panel()) handle_inspector();
      else if (name_edit_) handle_name_edit();
      else if (startup_.open) {
        if (inspector_open()) handle_inspector();
        else handle_startup();
      }
      else if (view_ == View::Session && inspector_open() && input_.held(kR) && input_.pressed(kStart)) {
        close_inspector();
        engine_->stop();
      } else if (menu_panel_ && inspector_open()) handle_inspector();
      else if (view_ == View::Arrangement && session_prototype_ && !inspector_open() &&
          input_.raw() == (kL | kY) && input_.pressed(kY)) {
        open_arrangement_performance();
      } else if (view_ == View::Session) {
        if (inspector_open()) {
          // Do not dispatch edit rows after playback starts. The routing panel has only commands.
          if (!session_route_panel_ && (engine_->playing() || session_locked())) close_inspector();
          else handle_inspector();
        } else if (song_open_) handle_song();
        else handle_session();
      } else if (music_capture_panel()) handle_inspector();
      else if (session_roll_live()) {
        if (!inspector_open()) roll_->handle_input();
        else if (session_edit_panel_) handle_inspector();
        else close_inspector();  // a stopped-only panel can never write through into playback
      }
      else if (!session_locked() || view_ == View::Instrument) {
        if (inspector_open()) handle_inspector();
        else if (view_ == View::Arrangement) arrangement_->handle_input();
        else if (view_ == View::PianoRoll) roll_->handle_input();
        else if (view_ == View::Instrument) instrument_->handle_input();
        else mixer_->handle_input();
      } else if (view_ == View::Mixer && !name_edit_) {
        // Only these mixer panels stay usable during Session/Song. No clip edits, auditions
        // or transport ownership changes; routing, insert type and bypass remain stopped edits.
        if (mixer_->routing_open() || mixer_->insert_open()) handle_inspector();
        else if (!inspector_open() && input_.held(kL) && input_.pressed(kY)) open_music_capture();
        else if (!inspector_open() && input_.pressed(kX)) {
          if (input_.held(kL)) mixer_->open_routing();
          else mixer_->open_strip_insert();
        } else if (!inspector_open()) mixer_->handle_group_focus(false);
      }
    }
  }

  // The pointer, where there is one: the quit menu's, or the app's (a plugin's screen takes none).
  pointer_.update(state.pointer, now, u(4));  // consume physical releases even while input is reserved
  if (exit_owns_input || macro_owns_input || recall_owned_input || recall_.open) pointer_.cancel();
  if (!exit_owns_input && quit_menu_) {
    for (const Gesture& g : pointer_.gestures()) pointer_quit_menu(g);
  } else if (!macro_owns_input && app_has_buttons && (was_performing || performance_open())) {
    // Desktop tabs and transport remain reachable. Only Control's visible grid gets cell taps.
    for (const auto& g : pointer_.gestures()) {
      if (!performance_open()) break;
      if (pointer_top_bar(g) || !performance_.control) continue;
      if (inspector_open()) pointer_inspector(g);
      else pointer_session(g);
    }
  } else if (!macro_owns_input && app_has_buttons) {
    handle_pointer();
  }

  if (history_.revision() != last_revision_seen_) {
    last_revision_seen_ = history_.revision();
    last_edit_us_ = now;
    if (session_prototype_) {
      session_grid_.refresh(project_, p_.max_tracks());
      if (view_ == View::Session && !performance_open() && session_cursor_.track)
        restore_session_cursor();
    }
    if (inspector_open() && inspector_title_ == kMainMenuTitle) {
      for (auto& row : inspector_fields_)
        if (row.label == "Render stems" || row.label == "Export solo tracks")
          row.label = exports_solo_tracks(project_) ? "Export solo tracks" : "Render stems";
    }
    validate_open_clips();
    invalidate_all();
  }
  update_arp();
  handle_midi(state.input_discontinuity || state.quit_requested, exit_owns_input);
  // Menu and platform requests use the same blockers and verified checkpoint as
  // Select+Start. Only an explicit discard or a matching completed save may bypass it.
  if (quit_ && !portable_->allow_quit) {
    quit_ = false;
    if (const auto* reason = save_exit_blocker()) {
      message(reason, 5);
    } else {
      roll_->finish_edit();
      arrangement_->pointer({Gesture::Cancel});
      pointer_.cancel();
      leave_performance(true);
      if (!portable_->leaf.empty() && has_unsaved_changes()) {
        if (quit_menu_) close_quit_menu();
        portable_->quit_pending = true;
        show_notice("Unsaved portable project", "A: Save then quit. B: Keep editing. X: Discard changes and quit.");
        input_.consume_held();
      } else save_and_exit();
    }
  }
  // Playing music, or played on a MIDI keyboard in the last five minutes: no dimming or sleeping.
  const bool awake = song_render_ || engine_->playing() || sampling_ || (capture_ && capture_->take) ||
                     (last_midi_in_us_ && p_.micros() - last_midi_in_us_ < 300000000ull);
  if (awake != awake_) {
    awake_ = awake;
    p_.keep_awake(awake);
  }
  sync_engine();
  update_voice_browser();
  update_multi_preview();
  engine_->collect_garbage();
  free_unused_samples();
#if TWILL_PLUGINS
  tend_plugins();
#endif
  if (!exit_owns_input && voices_.track < 0) autosave(false);
#if TWILL_PLUGINS
  if (screen_.inst) {  // drawn by run_plugin_screen, and the quit menu over it
    if (quit_menu_) draw_quit_menu(canvas);
    screenshot_if_asked(canvas);
    return !quit_;
  }
#endif

  if (session_prototype_) update_session_notice();
  const bool dual_sticks_eligible = app_has_buttons && !exit_owns_input && !qj_owns_input &&
      !macro_owns_input && !recall_owned_input && !startup_.open && !name_edit_ &&
      !notice_open() && !inspector_open() && !performance_open() && !quit_menu_;
  update_dual_sticks(state, now, dual_sticks_eligible);
  if (view_ == View::Arrangement) {
    if (!performance_open()) arrangement_->tick();
  } else if (view_ == View::PianoRoll) roll_->tick();
  else if (view_ == View::Instrument) instrument_->tick();
  else mixer_->tick();
  if (!message_.empty() && now > message_until_us_) {
    message_.clear();
    invalidate(hint_bar_);
  }
  if (input_.pressed(~0u) || input_.released(~0u)) invalidate(hint_bar_);  // hints follow held buttons
  if (engine_->playing()) invalidate(top_bar_);  // the position readout
  poll_battery(now);
  // Out of voices: say so for a moment, rather than notes just dropping out.
  const uint32_t stolen = engine_->voices_stolen();
  if (stolen != voices_stolen_seen_) {
    voices_stolen_seen_ = stolen;
    voices_full_until_us_ = now + 1500000;
    invalidate(top_bar_);
  } else if (voices_full_until_us_ && now > voices_full_until_us_) {
    voices_full_until_us_ = 0;
    invalidate(top_bar_);
  }

  draw(canvas);
  if (quit_menu_) draw_quit_menu(canvas);
  screenshot_if_asked(canvas);
  return !quit_;
}

// --- The quit menu (Platform::menu_quits) -------------------------------------------------------

std::vector<std::string> App::quit_menu_items() const {
  std::vector<std::string> v;
  for (const QuitItem& i : quit_items_) v.push_back(i.label);
  return v;
}

void App::open_quit_menu() {
  quit_items_.clear();
#if TWILL_PLUGINS
  if (screen_.inst) {
    bool quit = false;  // its buttons let go of while the menu has them
    screen_.inst->screen_frame(0, screen_.pixels.data(), screen_.w, quit);
  }
#endif
  // The cursor starts on the first, the harmless one, so a stray A never quits: Back to Twill
  // closes the menu, or over a plugin's screen leaves it for the Sound page, as the launcher's
  // Close does.
  quit_items_.push_back({"Back to Twill", QuitItem::Back});
  quit_items_.push_back({"Sleep", QuitItem::Sleep});
  quit_items_.push_back({"Quit Twill", QuitItem::Quit});
  quit_sel_ = 0;
  quit_menu_ = true;
}

void App::close_quit_menu() {
  if (!quit_menu_) return;
  quit_menu_ = false;
  input_.consume_all();  // the button that closed it does nothing more when let go of
  menu_used_ = true;
#if TWILL_PLUGINS
  if (screen_.inst) {
    screen_.cleared = false;  // its frame again, whole
    screen_.ignored = input_.raw();
    return;
  }
#endif
  invalidate_all();
}

void App::handle_quit_menu() {
  const InputTracker& in = input_;
  const int n = int(quit_items_.size());
  if (in.pressed(kB)) return close_quit_menu();
  if (in.pressed_or_repeat(kUp)) quit_sel_ = (quit_sel_ + n - 1) % n;
  if (in.pressed_or_repeat(kDown)) quit_sel_ = (quit_sel_ + 1) % n;
  if (in.pressed(kA)) do_quit_item();
}

void App::do_quit_item() {
  const QuitItem::Action what = quit_items_[size_t(quit_sel_)].action;
  close_quit_menu();
  if (what == QuitItem::Back) {
#if TWILL_PLUGINS
    close_plugin_screen();
#endif
  } else if (what == QuitItem::Quit) {
    quit_ = true;
  } else {
    if ((capture_ && capture_->take) || capture_saving() || instrument_->recorder_open() ||
        tape_uncommitted() || tape_drop_pending()) {
      message("Finish or discard the recording before sleeping", 4);
      return;
    }
    // Saved first, in case the battery runs out while it sleeps; the song stops.
    if (engine_->playing()) engine_->stop();
    autosave(true);
    std::string why;
    if (!p_.sleep(why)) message(why.empty() ? std::string("It wouldn't sleep") : why);
    invalidate_all();
  }
}

Rect App::quit_menu_rect() const {
  const int row_h = int(u(kPanelRowH + 4));
  const int w = std::min(size_.w - int(u(32)), int(u(260)));
  const int h = int(u(44)) + int(quit_items_.size()) * row_h + int(u(30));
  return Rect{(size_.w - w) / 2, (size_.h - h) / 2, w, h};
}

Rect App::quit_item_rect(int item) const {
  if (!quit_menu_ || item < 0 || item >= int(quit_items_.size())) return Rect{};
  const Rect r = quit_menu_rect();
  const int row_h = int(u(kPanelRowH + 4));
  return Rect{r.x + int(u(8)), r.y + int(u(42)) + item * row_h, r.w - int(u(16)), row_h};
}

void App::draw_quit_menu(Canvas& c) {
  // A card in the middle of the display: the app's name, a rule, the items, the selected one an ink
  // block, and the keys.
  const Font& tf = Font::get(FontFace::CondensedBold, u(kPanelTitle));
  const Font& f = Font::get(FontFace::CondensedSemiBold, u(kPanelText + 2));
  const Font& kf = Font::get(FontFace::CondensedSemiBold, u(kPanelText - 1));
  const int pad = int(u(16)), row_h = int(u(kPanelRowH + 4));
  const Rect r = quit_menu_rect();
  c.reset_clip();
  c.fill(Rect{r.x + int(u(4)), r.y + int(u(4)), r.w, r.h}, Color::rgb(0).with_alpha(60));
  c.fill(r, theme_.panel);
  c.stroke_rect(r, std::max(1, int(u(1))), theme_.text);
  c.text(tf, r.x + pad, r.y + int(u(26)), "TWILL MOVE", theme_.text, u(kCapsSpacing));
  c.fill(Rect{r.x + pad, r.y + int(u(34)), r.w - 2 * pad, std::max(1, int(u(1)))}, theme_.text);
  int y = r.y + int(u(42));
  for (size_t i = 0; i < quit_items_.size(); ++i) {
    const bool sel = int(i) == quit_sel_;
    if (sel) c.fill(Rect{r.x + int(u(8)), y + 1, r.w - int(u(16)), row_h - 2}, theme_.chip_active);
    c.text(f, r.x + pad, f.baseline_in(y, row_h), quit_items_[i].label.c_str(), sel ? theme_.chip_active_text : theme_.text);
    y += row_h;
  }
  c.text(kf, r.x + pad, r.bottom() - int(u(10)), "A: DO    B OR MENU: CLOSE", theme_.text_secondary, u(kCapsSpacing));
}

std::vector<uint8_t> App::encode_bmp(const Canvas& c) {
  const int w = c.width(), h = c.height();
  const uint32_t row = uint32_t(w * 3 + 3) & ~3u, size = 54 + row * uint32_t(h);
  std::vector<uint8_t> out(size, 0);
  auto put = [&out](size_t at, uint32_t v, int bytes) {
    for (int i = 0; i < bytes; ++i) out[at + size_t(i)] = uint8_t(v >> (8 * i));
  };
  out[0] = 'B';
  out[1] = 'M';
  put(2, size, 4);
  put(10, 54, 4);  // where the pixels start
  put(14, 40, 4);  // BITMAPINFOHEADER
  put(18, uint32_t(w), 4);
  put(22, uint32_t(h), 4);  // bottom row first
  put(26, 1, 2);
  put(28, 24, 2);
  put(34, row * uint32_t(h), 4);
  for (int y = 0; y < h; ++y) {
    const uint32_t* src = c.pixels() + size_t(h - 1 - y) * size_t(c.stride());
    uint8_t* dst = &out[54 + size_t(y) * row];
    for (int x = 0; x < w; ++x) {
      dst[3 * x] = uint8_t(src[x]);
      dst[3 * x + 1] = uint8_t(src[x] >> 8);
      dst[3 * x + 2] = uint8_t(src[x] >> 16);
    }
  }
  return out;
}

void App::screenshot_if_asked(const Canvas& c) {
  const uint64_t now = p_.micros();
  if (now - screenshot_checked_us_ < 500000) return;
  screenshot_checked_us_ = now;
  std::vector<uint8_t> request;
  if (!p_.read_file(kScreenshotRequest, request)) return;
  p_.remove_file(kScreenshotRequest);
  p_.make_dir("screenshots");
  std::vector<Platform::DirEntry> taken;
  p_.list_dir("screenshots", taken);
  std::string name;
  for (int n = 1; name.empty(); ++n) {
    const std::string candidate = "screen-" + std::to_string(n) + ".bmp";
    bool used = false;
    for (const Platform::DirEntry& e : taken) used = used || e.name == candidate;
    if (!used) name = candidate;
  }
  if (p_.write_file(("screenshots/" + name).c_str(), encode_bmp(c))) p_.log("screenshot: screenshots/%s", name.c_str());
  else p_.log("screenshot: couldn't write screenshots/%s", name.c_str());
}

// --- Drawing --------------------------------------------------------------------------------

void App::invalidate(const Rect& r) {
  if (!r.empty()) dirty_.push_back(r);
}

void App::invalidate_all() { invalidate(Rect{0, 0, size_.w, size_.h}); }

void App::layout(const Canvas& c) {
  size_ = Size{c.width(), c.height()};
  int top = int(u(kTopBarH)), hints = int(u(kHintBarH));
  top_bar_ = Rect{0, 0, size_.w, top};
  hint_bar_ = Rect{0, size_.h - hints, size_.w, hints};
  content_ = Rect{0, top, size_.w, size_.h - top - hints};
  int iw = int(u(kPanelW));
  inspector_rect_ = Rect{content_.right() - iw, content_.y, iw, content_.h};
  invalidate_all();
}

void App::draw(Canvas& c) {
  if (dirty_.empty()) return;
  // Merge into a few rectangles, then draw each in horizontal strips: a strip stays in the CPU
  // cache while every layer is drawn over it (design §7, measured in M0).
  Rect all;
  for (const Rect& r : dirty_) all = all.unite(r);
  std::vector<Rect> regions = dirty_.size() > 8 ? std::vector<Rect>{all} : dirty_;
  dirty_.clear();
  for (const Rect& region : regions) {
    for (int y = region.y - region.y % kStrip; y < region.bottom(); y += kStrip) {
      Rect strip = Rect{0, y, size_.w, kStrip}.intersect(region);
      if (strip.empty()) continue;
      c.set_clip(strip);
      if (!strip.intersect(top_bar_).empty()) draw_top_bar(c);
      if (!strip.intersect(content_).empty()) {
        if (startup_.open) draw_startup(c);
        else if (recall_.open) draw_recall(c);
        else if (perf_macro_.open) draw_performance_macro(c);
        else if (performance_open()) {
          if (performance_.control) draw_session(c);
          else draw_performance(c);
        } else if (view_ == View::Arrangement) arrangement_->draw(c);
        else if (view_ == View::PianoRoll) roll_->draw(c);
        else if (view_ == View::Instrument) instrument_->draw(c);
        else if (view_ == View::Session) {
          if (song_open_) draw_song(c);
          else if (fill_edit_) draw_fill_scenes(c);
          else draw_session(c);
        }
        else mixer_->draw(c);
        if (music_capture_panel()) draw_music_capture(c);
        if (tape_panel()) draw_tape(c);
        if (inspector_open()) draw_inspector(c);
        if (name_edit_) draw_name_edit(c);
        if (notice_open()) draw_notice(c);
        if (quick_jump_open_) draw_quick_jump(c);
        else draw_analog_hud(c);
      }
      if (!strip.intersect(hint_bar_).empty()) draw_hint_bar(c);
    }
  }
  c.reset_clip();
}

namespace {
using View = App::View;

const char* tab_name(View v) {
  return v == View::Arrangement ? "ARRANGE" : v == View::PianoRoll ? "ROLL" : v == View::Instrument ? "SOUND" : v == View::Session ? "SESSION" : "MIX";
}

// A lightning bolt filling `w` x `h` pixels from (x, y), antialiased: the fonts are ASCII only.
void draw_bolt(Canvas& c, int x, int y, int w, int h, Color colour) {
  constexpr float px[] = {0.45f, 0.00f, 0.40f, 0.20f, 1.00f, 0.60f, 0.90f};
  constexpr float py[] = {0.00f, 0.58f, 0.58f, 1.00f, 0.40f, 0.40f, 0.00f};
  constexpr int n = 7, s = 4;  // s x s samples a pixel
  for (int j = 0; j < h; ++j)
    for (int i = 0; i < w; ++i) {
      int hits = 0;
      for (int sy = 0; sy < s; ++sy)
        for (int sx = 0; sx < s; ++sx) {
          const float u = (i + (sx + 0.5f) / s) / w, v = (j + (sy + 0.5f) / s) / h;
          bool in = false;
          for (int k = 0, m = n - 1; k < n; m = k++)
            if ((py[k] > v) != (py[m] > v) && u < (px[m] - px[k]) * (v - py[k]) / (py[m] - py[k]) + px[k]) in = !in;
          hits += in;
        }
      if (hits) c.fill(Rect{x + i, y + j, 1, 1}, colour.with_alpha(uint8_t(hits * 255 / (s * s))));
    }
}
}  // namespace

void App::draw_top_bar(Canvas& c) {
  // Kinetic Jacquard 32u Architectural Top Rail: L2 | 5 Tabs | R2 | Transport | Status Badge.
  const Rect& r = top_bar_;
  const bool shift = input_.held(kR) && !input_.held(kSelect) && !input_.held(kMenu);
  c.fill(r, theme_.background);
  c.fill(Rect{r.x, r.bottom() - std::max(1, int(u(1))), r.w, std::max(1, int(u(1)))},
         shift ? theme_.tertiary : theme_.divider);

  const Font& fb = Font::get(FontFace::CondensedBold, u(kTopText - 2));
  const Font& fm = Font::get(FontFace::CondensedBold, u(10));
  const int py = r.y + int(u(5));
  const int ph = std::max(1, r.h - int(u(10)));
  const int base = fb.baseline_in(py, ph);

  // L2 badge
  const Rect l2r{r.x + int(u(4)), py, int(u(18)), ph};
  c.fill(l2r, theme_.surface_high);
  c.stroke_rect(l2r, 1, theme_.divider);
  c.text(fm, l2r.x + (l2r.w - fm.measure("L2")) * 0.5f, fm.baseline_in(l2r.y, l2r.h), "L2", theme_.text_secondary);

  // 5 crisp rectangular tabs
  float x = float(l2r.right() + int(u(3)));
  const auto draw_tab = [&](View v) {
    const char* name = tab_name(v);
    const float w = std::max(u(44), fb.measure(name) + u(12));
    const Rect tr{int(x), py, int(w), ph};
    tab_rects_[int(v)] = Rect{tr.x, r.y, tr.w + int(u(2)), r.h};
    const bool active = v == view_;
    const bool ovr = perf_macro_.open || performance_open() || fill_edit_;
    if (active && !ovr) {
      c.fill(tr, theme_.text);
      c.text(fb, x + (w - fb.measure(name)) * 0.5f, base, name, theme_.background);
    } else if (active && ovr) {
      c.fill(tr, theme_.surface_highest);
      c.stroke_rect(tr, 1, theme_.text);
      c.text(fb, x + (w - fb.measure(name)) * 0.5f, base, name, theme_.text);
    } else {
      c.text(fb, x + (w - fb.measure(name)) * 0.5f, base, name, theme_.text_secondary);
    }
    x += w + u(2);
  };
  if (session_prototype_) {
    for (View v : kTabViews) draw_tab(v);
  } else {
    for (View v : kLegacyTabViews) draw_tab(v);
  }

  // R2 badge
  const Rect r2r{int(x + u(1)), py, int(u(18)), ph};
  c.fill(r2r, theme_.surface_high);
  c.stroke_rect(r2r, 1, theme_.divider);
  c.text(fm, r2r.x + (r2r.w - fm.measure("R2")) * 0.5f, fm.baseline_in(r2r.y, r2r.h), "R2", theme_.text_secondary);

  // Right status badge (SHF / REC / MAC / FIL / PAD / SES / ARR)
  const bool record_light = recording_ || sampling_ || performance_.armed;
  const char* b_txt = shift ? "SHF" : record_light ? "REC" : perf_macro_.open ? "MAC"
                    : fill_edit_ ? "FIL" : performance_open() ? "PAD"
                    : view_ == View::Session ? "SES" : view_ == View::Arrangement ? "ARR"
                    : view_ == View::PianoRoll ? "ROL" : view_ == View::Instrument ? "SND" : "MIX";
  const Color b_bg = shift ? theme_.tertiary : record_light ? theme_.error : perf_macro_.open ? theme_.secondary
                   : fill_edit_ ? theme_.tertiary : performance_open() ? theme_.text : theme_.surface_highest;
  const Color b_fg = (record_light) ? theme_.text : (shift || perf_macro_.open || fill_edit_ || performance_open()) ? theme_.background : theme_.primary;
  const int bw = int(u(32));
  const Rect br{r.right() - bw - int(u(4)), py, bw, ph};
  c.fill(br, b_bg);
  c.text(fm, br.x + (br.w - fm.measure(b_txt)) * 0.5f, fm.baseline_in(br.y, br.h), b_txt, b_fg);

  // BPM + bar.beat + RUN/STP block
  char pos_text[16], tempo_text[24];
  const Tick pos = engine_->position();
  const Tick bar = std::max<Tick>(1, project_.bar_ticks());
  const int bar_num = int(pos / bar) + 1;
  const int beat_num = int((pos % bar) / std::max<Tick>(1, project_.beat_ticks())) + 1;
  std::snprintf(pos_text, sizeof pos_text, "%d.%d", bar_num, beat_num);
  if (tempo_override_ > 0) std::snprintf(tempo_text, sizeof tempo_text, "E%.0f", clock_in_.bpm());
  else std::snprintf(tempo_text, sizeof tempo_text, "%.0f", project_.tempo);

  float rx = float(br.x - int(u(6)));
  const float bpm_lbl_w = fm.measure("BPM");
  rx -= bpm_lbl_w;
  c.text(fm, rx, fm.baseline_in(py, ph), "BPM", theme_.text_secondary);
  rx -= fb.measure(tempo_text) + u(2);
  c.text(fb, rx, base, tempo_text, theme_.text);
  rx -= u(6);

  // 4-beat step pips
  const int pip_w = std::max(2, int(u(4)));
  for (int b = 3; b >= 0; --b) {
    rx -= pip_w + u(2);
    const int pip_h = b == 0 ? ph - int(u(6)) : ph - int(u(10));
    const bool cur = engine_->playing() && ((beat_num - 1) % 4 == b);
    c.fill(Rect{int(rx), py + (ph - pip_h) / 2, pip_w, pip_h},
           cur ? (b == 0 ? theme_.primary : theme_.text) : theme_.outline_var);
  }
  rx -= u(5);

  const int pos_w = int(u(34));
  rx -= pos_w;
  const Rect pos_r{int(rx), py, pos_w, ph};
  c.fill(pos_r, theme_.surface_high);
  c.text(fm, pos_r.x + (pos_r.w - fm.measure(pos_text)) * 0.5f, fm.baseline_in(pos_r.y, pos_r.h), pos_text, theme_.text);
  rx -= u(3);

  const bool full = voices_full_until_us_ != 0;
  const char* run_txt = full ? "FULL" : engine_->playing() ? ">RUN" : "STOP";
  const int run_w = int(u(36));
  rx -= run_w;
  const Rect run_r{int(rx), py, run_w, ph};
  c.fill(run_r, full ? theme_.error : engine_->playing() ? theme_.primary : theme_.surface_highest);
  c.text(fm, run_r.x + (run_r.w - fm.measure(run_txt)) * 0.5f, fm.baseline_in(run_r.y, run_r.h), run_txt,
         full ? theme_.text : engine_->playing() ? theme_.background : theme_.text_secondary);
  transport_rect_ = Rect{run_r.x - int(u(2)), r.y, r.right() - (run_r.x - int(u(2))), r.h};

  // Optional battery readout (left of RUN/STP block when enabled and room permits).
  const std::string battery = record_light ? std::string() : battery_text();
  if (!battery.empty()) {
    const int bolt_h = fm.cap_height(), bolt_w = int(bolt_h * 0.65f + 0.5f);
    const float bolt = battery_.charging ? bolt_w + u(2) : 0;
    const float bw_txt = bolt + fm.measure(battery.c_str());
    const float bx = float(run_r.x) - u(6) - bw_txt;
    if (bx > float(r2r.right() + int(u(4)))) {
      const bool low = !battery_.charging && battery_.percent <= kBatteryLow;
      const Color ink = low ? theme_.warning : battery_.charging ? theme_.success : theme_.text_secondary;
      const int bbase = fm.baseline_in(py, ph);
      if (battery_.charging) draw_bolt(c, int(bx), bbase - bolt_h, bolt_w, bolt_h, ink);
      c.text(fm, bx + bolt, bbase, battery.c_str(), ink);
    }
  }
}

void App::draw_hint_bar(Canvas& c) {
  const Rect& r = hint_bar_;
  const bool shift = input_.held(kR) && !input_.held(kSelect) && !input_.held(kMenu) &&
                     !startup_.open && !name_edit_ && !notice_open() && !inspector_open();
  const Color dock_bg = shift ? Color::rgb(0x1B1408) : theme_.background;
  const Color border = shift ? theme_.tertiary : theme_.divider;
  const Color cap_bg = shift ? theme_.tertiary : theme_.keycap;
  const Color cap_fg = theme_.background;
  const Color txt_col = shift ? theme_.tertiary : theme_.hint_text;

  c.fill(r, dock_bg);
  c.fill(Rect{r.x, r.y, r.w, std::max(1, int(u(shift ? 2 : 1)))}, border);
  const Font& fb = Font::get(FontFace::CondensedBold, u(kHintText - 1));
  const Font& fs = Font::get(FontFace::CondensedSemiBold, u(kHintText - 1));
  const Font& fm = Font::get(FontFace::CondensedBold, u(10));
  const int base = fs.baseline_in(r.y, r.h);
  const float sp = u(0.3f);

  // Left BASE / SHIFT mechanical indicator badge
  const char* mode_lbl = shift ? "SHIFT" : "BASE";
  const int mw = int(u(shift ? 38 : 32));
  const Rect mr{r.x + int(u(6)), r.y + int(u(5)), mw, r.h - int(u(10))};
  c.fill(mr, shift ? theme_.tertiary : theme_.surface_highest);
  c.text(fm, mr.x + (mr.w - fm.measure(mode_lbl)) * 0.5f, fm.baseline_in(mr.y, mr.h), mode_lbl,
         shift ? theme_.background : theme_.text_secondary);

  std::vector<Hint> hints;
  const char* stick_hint = "";
  if (shift) {
    if (view_ == View::Arrangement) {
      hints = {{"B", "undo"}, {"X", "paste"}, {"Start", "play cur"}};
      stick_hint = "LS:ZOOM RS:FILT";
    } else if (view_ == View::Session) {
      hints = {{"B", "undo"}, {"L1", "mute bar"}, {"R2", "now"}, {"Start", "stop"}};
      stick_hint = "LS:NAV RS:FILT";
    } else if (view_ == View::PianoRoll) {
      hints = {{"B", "undo"}, {"X", "paste"}, {"Start", "play cur"}};
      stick_hint = "LS:ZOOM RS:VEL";
    } else if (view_ == View::Instrument) {
      hints = {{"B", "undo"}, {"L/R", "coarse"}};
      stick_hint = "LS:WAVE ZOOM";
    } else {
      hints = {{"B", "undo"}, {"L/R", "coarse"}};
      stick_hint = "RS:DEL/REV SEND";
    }
  } else if (portable_->quit_pending) {
    hints = {{"A", "save and quit"}, {"B", "keep editing"}, {"X", "discard and quit"}};
  } else if (song_render_) {
    hints = {{"B", "cancel WAV"}};
  } else if (notice_open()) {
    hints = {{"A", "OK"}};
  } else if (song_open_ && name_edit_) {
    hints = {{"A", "save name"}, {"B", "cancel"}, {"X", "part names"}};
  } else if (name_edit_ && name_portable_) {
    hints = {{"A", "save copy"}, {"B", "cancel"}, {"Up/Down", "character"}, {"Y", "delete"}};
  } else if (recall_.open) {
    hints = {{"A", "add clip"}, {"B", "cancel"}, {"X", "snap"}, {"L1+Start", "replay"}};
  } else if (startup_.open && !inspector_open()) {
    hints = {{"L1/R1", "tabs"}, {"A", "open"}, {"Y", startup_.tab == 2 ? "demo/starter" : "duplicate"}, {"X", "actions"}, {"B", "resume"}};
  } else if (quick_jump_open_) {
    hints = {{"L/R", "select"}, {"A", "jump"}, {"B", "cancel"}};
    stick_hint = "REL L2:JUMP";
  } else if (perf_macro_.open) {
    hints = {{"R2+Y", "exit"}, {"L1", "launch"}, {"Start", "scene"}, {"R1+Start", "stop"}};
    stick_hint = "LS:BEND RS:FILT";
  } else if (performance_open()) {
    const char* back = view_ == View::Arrangement ? "arrange" : "browse";
    if (performance_.control && inspector_open())
      hints = {{"Up/Down", "axis"}, {"Left/Right", "assign"}, {"B", "back"}};
    else if (performance_.control) {
      hints = {{"L1+Start", "keep last"}, {"A", "target"}, {"L1", "launch"}, {"X", "stick map"}};
      if (arp_matches_input(performance_.focus)) hints.push_back({"Y", arp_.latch ? "latch off" : "latch on"});
      hints.push_back({"B", "pads"});
      hints.push_back({"L1+Y", back});
    } else
      hints = {{"R2+Y", "macros"}, {"L1", "launch"}, {"L1+A", "rec"}, {"L1+B", "ctrl"}, {"L1+Y", back}};
  } else if (input_.held(kSelect)) {
    hints = {{"L/R", "view"}, {"X", "settings"}, {"B", "undo"}, {"A", "redo"}};
    if (p_.select_start_quits() && p_.can_quit()) hints.insert(hints.begin(), {"Start", "exit"});
    if (view_ == View::Instrument) hints.push_back({"U/D", "track"});
    if (view_ == View::PianoRoll || view_ == View::Arrangement) {
      hints.push_back({"Y", "copy"});
      hints.push_back({"R", "paste"});
    }
    if (view_ == View::PianoRoll) hints.push_back({"U/D", "lane"});
  } else if (input_.held(kMenu)) {
    hints = {{"release", "settings: theme, tempo, save..."}};
    if (p_.can_quit() && !p_.menu_quits()) hints.insert(hints.begin(), {"Start", "save and exit"});
  } else if (music_capture_panel()) {
    hints = {{"U/D", "choose"}, {"A", "action"}, {"B/X", "hide"}, {"Start", "play"}};
  } else if (view_ == View::Mixer && mixer_->insert_open()) {
    hints = mixer_->insert_hints();
  } else if (voices_.track >= 0) {
    hints = {{"A", "keep"}, {"B", "cancel"}, {"X", "fav"}, {"L/R", "sound"}, {"U/D", "role"}};
  } else if (controls_back_row_ >= 0) {
    hints = {{"U/D", "scroll"}, {"B", "pages"}, {"X", "close"}};
  } else if (inspector_open()) {
    bool adjusts = false, presses = false;
    for (const InspectorField& field : inspector_fields_) adjusts |= bool(field.adjust), presses |= bool(field.press);
    hints = {{"U/D", adjusts || presses ? "choose" : "scroll"}};
    if (adjusts) hints.push_back({"L/R", "change"});
    if (presses) hints.push_back({"A", "do"});
    if (adjusts) hints.push_back({"R+", "coarse"});
    if (inspector_tab_count() > 1) hints.push_back({"L1/R1", "tabs"});
    hints.push_back(inspector_back_ ? Hint{"B", "back"} : Hint{"X/B", "close"});
  } else if (view_ == View::Session && fill_edit_) {
    hints = {{"A", "new/edit"}, {"X", "arm/len"}, {"B", "Session"}};
  } else if (view_ == View::Session && song_open_) {
    hints = {{"Start", song_busy() ? "stop" : "play"}, {"X", "actions"}, {"B", "session"}};
  } else if (view_ == View::Session) {
    hints = {{"A", "edit"}, {"L1", "launch"}, {"R2+Y", "macro"}, {"L1+Y", "pads"}, {"X", "menu"}};
    stick_hint = "LS:NAV R1+B:UNDO";
  } else if (session_locked() && view_ != View::Instrument) {
    hints = {{"Start", "stop"}, {"Sel+X", "menu"}, {"Sel+L/R", "view"}};
    if (view_ == View::Arrangement) hints.insert(hints.begin(), {"L1+Y", "pads"});
    if (view_ == View::Mixer) {
      hints.insert(hints.begin(), {"X", "insert"});
      hints.insert(hints.begin(), {"L1+X", "groups"});
    }
  } else {
    hints = view_ == View::Arrangement ? arrangement_->hints()
            : view_ == View::PianoRoll ? roll_->hints()
            : view_ == View::Instrument ? instrument_->hints()
                                        : mixer_->hints();
    if (view_ == View::Arrangement) stick_hint = "LS:PAN R1+LS:ZM";
    else if (view_ == View::PianoRoll) stick_hint = "RS:VEL/GATE";
    else if (view_ == View::Instrument) stick_hint = "RS:CUT/TMB";
    else stick_hint = "RS:LVL/PAN";
  }

  float limit = r.right() - u(8);
  std::string loading_name;
  int done = 0, total = 0;
  std::string shown = message_;
  if (shown.empty() && loading_status(loading_name, done, total))
    shown = "Loading " + loading_name + (total ? ": " + std::to_string(done) + " of " + std::to_string(total) : std::string("..."));
  if (!shown.empty()) {
    const std::string m = caps(shown);
    const float w = fs.measure(m.c_str(), sp);
    const Rect mp{int(limit - w - u(12)), r.y + int(u(5)), int(w + u(12)), r.h - int(u(10))};
    c.fill(mp, shift ? theme_.tertiary : theme_.primary);
    c.text(fs, mp.x + u(6), base, m.c_str(), theme_.background, sp);
    limit = float(mp.x) - u(10);
  } else if (stick_hint[0]) {
    const float w = fm.measure(stick_hint);
    const Rect hp{int(limit - w - u(10)), r.y + int(u(5)), int(w + u(10)), r.h - int(u(10))};
    c.fill(hp, shift ? theme_.tertiary_container : theme_.surface_high);
    c.stroke_rect(hp, 1, shift ? theme_.tertiary : theme_.divider);
    c.text(fm, hp.x + u(5), fm.baseline_in(hp.y, hp.h), stick_hint, shift ? theme_.tertiary : theme_.secondary);
    limit = float(hp.x) - u(8);
  }

  float x = float(mr.right() + int(u(8)));
  const int cap_y = r.y + int(u(6)), cap_h = r.h - int(u(12));
  for (const Hint& h : hints) {
    const std::string keys = caps(h.keys), action = caps(h.action);
    const int kw = keycap_width(fb, keys.c_str(), u(1));
    const float w = kw + u(4) + fs.measure(action.c_str(), sp);
    if (x + w > limit) break;
    c.fill(Rect{int(x), cap_y, kw, cap_h}, cap_bg);
    c.text(fb, x + (kw - fb.measure(keys.c_str())) * 0.5f, fb.baseline_in(cap_y, cap_h), keys.c_str(), cap_fg);
    x = c.text(fs, x + kw + u(4), base, action.c_str(), txt_col, sp) + u(9);
  }
}

namespace {
float shape_hall_axis(float raw) {
  constexpr float kDz = 0.18f;
  const float mag = std::fabs(raw);
  if (mag < kDz) return 0.0f;
  const float norm = std::min(1.0f, (mag - kDz) / (1.0f - kDz));
  return std::copysign(std::pow(norm, 1.6f), raw);
}
}  // namespace

Rect App::hud_rect() const {
  const int hw = int(u(148)), hh = int(u(56));
  return Rect{content_.right() - hw - int(u(8)), content_.bottom() - hh - int(u(8)), hw, hh};
}

void App::set_hud(bool is_left, float x, float y, const char* title,
                  std::string x_lbl, std::string x_val,
                  std::string y_lbl, std::string y_val, Color accent, uint64_t now) {
  hud_.is_left = is_left;
  hud_.x = x;
  hud_.y = y;
  hud_.title = title;
  hud_.x_lbl = std::move(x_lbl);
  hud_.x_val = std::move(x_val);
  hud_.y_lbl = std::move(y_lbl);
  hud_.y_val = std::move(y_val);
  hud_.accent = accent;
  hud_.until_us = now + 500000;
  hud_was_visible_ = true;
  invalidate(hud_rect());
}

bool App::handle_quick_jump(const InputState& state, uint64_t now) {
  if (!l2_tracking_ && !quick_jump_open_) return false;
  if (state.input_discontinuity || state.quit_requested || !session_prototype_) {
    l2_tracking_ = false;
    quick_jump_open_ = false;
    invalidate_all();
    return false;
  }
  const bool l2_down = (state.held & kL2) != 0;
  if (l2_tracking_ && !quick_jump_open_) {
    if (!l2_down) {
      l2_tracking_ = false;
      step_view(-1);  // short tap < 220ms: previous tab
      return true;
    }
    if (now >= l2_down_us_ + 220000) {
      quick_jump_open_ = true;
      quick_jump_idx_ = view_ == View::Arrangement ? 0 : view_ == View::Session ? 1 :
                        view_ == View::PianoRoll ? 2 : view_ == View::Instrument ? 3 : 4;
      invalidate_all();
      return true;
    }
    return false;
  }
  // Quick-Jump strip is open
  if (input_.pressed(kLeft) || input_.pressed(kRight)) {
    quick_jump_idx_ = (quick_jump_idx_ + (input_.pressed(kRight) ? 1 : 4)) % 5;
    invalidate(content_);
    return true;
  }
  if (state.stick_source && (state.stick_axis_mask & (1u << kStickLX))) {
    const float lx = shape_hall_axis(state.stick_axes[kStickLX]);
    if (std::fabs(lx) > 0.25f && now >= quick_jump_ls_cd_us_) {
      quick_jump_idx_ = (quick_jump_idx_ + (lx > 0 ? 1 : 4)) % 5;
      quick_jump_ls_cd_us_ = now + 160000;
      invalidate(content_);
    }
  }
  if (input_.pressed(kB)) {
    quick_jump_open_ = false;
    l2_tracking_ = false;
    input_.wait_for_neutral();
    invalidate_all();
    return true;
  }
  if (input_.pressed(kA) || !l2_down) {
    const int target = quick_jump_idx_;
    quick_jump_open_ = false;
    l2_tracking_ = false;
    static constexpr View kOrder[5] = {View::Arrangement, View::Session, View::PianoRoll, View::Instrument, View::Mixer};
    show(kOrder[std::clamp(target, 0, 4)]);
    input_.wait_for_neutral();
    invalidate_all();
    return true;
  }
  return true;
}

void App::update_dual_sticks(const InputState& state, uint64_t now, bool eligible) {
  if (hud_was_visible_ && now >= hud_.until_us) {
    hud_was_visible_ = false;
    invalidate(hud_rect());
  }
  const float dt = stick_last_us_ && now >= stick_last_us_
      ? std::min(0.05f, float(now - stick_last_us_) / 1000000.0f) : (1.0f / 60.0f);
  stick_last_us_ = now;
  if (!eligible) {
    if (stick_gesture_open_) { history_.end_gesture(); stick_gesture_open_ = false; }
    return;
  }
  const bool shift = input_.held(kR);
  // L3 click: Reset Zoom / Follow Live Scene
  if (input_.pressed(kL3)) {
    if (view_ == View::Arrangement) {
      arrangement_->reset_zoom();
      set_hud(true, 0, 0, "L3 / ZOOM RESET", "BAR", "1.0x", "ROW", "1.0x", theme_.primary, now);
    } else if (view_ == View::PianoRoll) {
      roll_->reset_zoom();
      set_hud(true, 0, 0, "L3 / ZOOM RESET", "STEP", "1.0x", "ROW", "1.0x", theme_.primary, now);
    } else if (view_ == View::Instrument) {
      instrument_->reset_waveform_zoom();
      set_hud(true, 0, 0, "L3 / WAVE RESET", "ZOOM", "1.0x", "VIEW", "FULL", theme_.primary, now);
    }
    return;
  }
  // R3 click: Reset focused value
  if (input_.pressed(kR3)) {
    if (view_ == View::PianoRoll) {
      int v = 0, g = 0;
      if (roll_->sculpt_note_stick(0, 0, true, v, g))
        set_hud(false, 0, 0, "R3 / NOTE RESET", "GATE", std::to_string(g) + "/16", "VEL", std::to_string(v), theme_.secondary, now);
    } else if (view_ == View::Instrument) {
      std::string xl, xv, yl, yv;
      if (instrument_->sculpt_stick(0, 0, true, xl, xv, yl, yv))
        set_hud(false, 0, 0, "R3 / PARAM RESET", xl, xv, yl, yv, theme_.secondary, now);
    } else if (view_ == View::Mixer) {
      std::string xl, xv, yl, yv;
      if (mixer_->sculpt_stick(0, 0, false, true, xl, xv, yl, yv))
        set_hud(false, 0, 0, "R3 / STRIP RESET", xl, xv, yl, yv, theme_.secondary, now);
    }
    return;
  }

  if (!state.stick_source) {
    if (stick_gesture_open_) { history_.end_gesture(); stick_gesture_open_ = false; }
    return;
  }
  const auto read_ax = [&](StickAxis a) {
    if (!(state.stick_axis_mask & (1u << a)) || !std::isfinite(state.stick_axes[a])) return 0.0f;
    return shape_hall_axis(state.stick_axes[a]);
  };
  const float lx = read_ax(kStickLX), ly = read_ax(kStickLY);
  const float rx = read_ax(kStickRX), ry = read_ax(kStickRY);
  const bool ls_active = std::fabs(lx) > 0.0f || std::fabs(ly) > 0.0f;
  const bool rs_active = std::fabs(rx) > 0.0f || std::fabs(ry) > 0.0f;

  if (ls_active) {
    char b1[20], b2[20];
    if (view_ == View::Arrangement) {
      if (shift) {
        arrangement_->zoom_by(lx * dt * 1.45f, ly * dt * 1.45f);
        std::snprintf(b1, sizeof b1, "%.2fx", arrangement_->bar_zoom());
        std::snprintf(b2, sizeof b2, "%.2fx", arrangement_->row_zoom());
        set_hud(true, lx, ly, "SHIFT+LS / ZOOM", "BAR", b1, "ROW", b2, theme_.tertiary, now);
      } else {
        arrangement_->pan_by(lx * dt * 8.0f, ly * dt * 4.0f);
        std::snprintf(b1, sizeof b1, "B%d", arrangement_->scroll_bar() + 1);
        std::snprintf(b2, sizeof b2, "T%d", arrangement_->top_track() + 1);
        set_hud(true, lx, ly, "LS / PAN TIMELINE", "BAR", b1, "TRK", b2, theme_.text, now);
      }
    } else if (view_ == View::PianoRoll) {
      if (shift) {
        roll_->zoom_by(lx * dt * 1.45f, ly * dt * 1.45f);
        std::snprintf(b1, sizeof b1, "%.2fx", roll_->step_zoom());
        std::snprintf(b2, sizeof b2, "%.2fx", roll_->row_zoom());
        set_hud(true, lx, ly, "SHIFT+LS / ZOOM", "STEP", b1, "ROW", b2, theme_.tertiary, now);
      } else {
        roll_->pan_by(lx * dt * 12.0f, ly * dt * 6.0f);
        set_hud(true, lx, ly, "LS / PAN ROLL", "ROW", std::to_string(roll_->top_row() + 1),
                "MODE", "ROLL", theme_.text, now);
      }
    } else if (view_ == View::Instrument) {
      if (shift) {
        instrument_->zoom_waveform(lx * dt * 2.2f);
        std::snprintf(b1, sizeof b1, "%.1fx", instrument_->wave_zoom());
        set_hud(true, lx, ly, "SHIFT+LS / ZOOM", "WAVE", b1, "VIEW", "SMP", theme_.tertiary, now);
      } else if (instrument_->wave_zoom() > 1.02f) {
        instrument_->pan_waveform(lx * dt * 1.2f);
        std::snprintf(b1, sizeof b1, "%.1fx", instrument_->wave_zoom());
        set_hud(true, lx, ly, "LS / PAN WAVE", "ZOOM", b1, "PAN", "ON", theme_.secondary, now);
      }
    }
  }

  if (rs_active) {
    if (!stick_gesture_open_) {
      history_.begin_group();
      stick_gesture_open_ = true;
    }
    if (view_ == View::PianoRoll) {
      int v = 0, g = 0;
      if (roll_->sculpt_note_stick(rx * dt, ry * dt, false, v, g))
        set_hud(false, rx, ry, "RS / NOTE SCULPT", "GATE", std::to_string(g) + "/16", "VEL", std::to_string(v), theme_.secondary, now);
      else
        set_hud(false, rx, ry, "RS / NO NOTE", "TIP", "PRESS A", "VEL", "---", theme_.text_secondary, now);
    } else if (view_ == View::Instrument) {
      std::string xl, xv, yl, yv;
      if (instrument_->sculpt_stick(rx * dt, ry * dt, false, xl, xv, yl, yv))
        set_hud(false, rx, ry, "RS / TONE SCULPT", xl, xv, yl, yv, theme_.secondary, now);
    } else if (view_ == View::Mixer) {
      std::string xl, xv, yl, yv;
      if (mixer_->sculpt_stick(rx * dt, ry * dt, shift, false, xl, xv, yl, yv))
        set_hud(false, rx, ry, shift ? "SHIFT+RS / SENDS" : "RS / MIX STRIP", xl, xv, yl, yv,
                shift ? theme_.tertiary : theme_.secondary, now);
    }
  } else if (stick_gesture_open_) {
    history_.end_gesture();
    stick_gesture_open_ = false;
  }
}

void App::draw_analog_hud(Canvas& c) {
  if (!hud_was_visible_) return;
  const Rect r = hud_rect();
  c.fill(Rect{r.x - int(u(2)), r.y - int(u(2)), r.w + int(u(4)), r.h + int(u(4))}, theme_.background);
  c.fill(r, Color::rgb(0x0C0D0B));
  c.stroke_rect(r, std::max(1, int(u(1))), hud_.accent);
  // 2D reticle box
  const int rad = int(u(20));
  const int cx = r.x + int(u(28)), cy = r.y + int(u(28));
  c.stroke_rect(Rect{cx - rad, cy - rad, rad * 2, rad * 2}, 1, theme_.outline_var);
  c.fill(Rect{cx - rad, cy, rad * 2, 1}, theme_.outline_var);
  c.fill(Rect{cx, cy - rad, 1, rad * 2}, theme_.outline_var);
  const int dot = std::max(4, int(u(6)));
  const int dx = cx + int(hud_.x * (rad - 3)), dy = cy + int(hud_.y * (rad - 3));
  c.fill(Rect{dx - dot / 2, dy - dot / 2, dot, dot}, hud_.accent);
  // Telemetry readout
  const Font& fh = Font::get(FontFace::CondensedBold, u(10));
  const Font& fv = Font::get(FontFace::CondensedBold, u(11));
  const int tx = r.x + int(u(56));
  c.text(fh, tx, r.y + int(u(15)), hud_.title.c_str(), hud_.accent);
  c.text(fh, tx, r.y + int(u(31)), (hud_.x_lbl + ":").c_str(), theme_.text_secondary);
  c.text(fv, tx + int(u(34)), r.y + int(u(31)), hud_.x_val.c_str(), theme_.text);
  c.text(fh, tx, r.y + int(u(46)), (hud_.y_lbl + ":").c_str(), theme_.text_secondary);
  c.text(fv, tx + int(u(34)), r.y + int(u(46)), hud_.y_val.c_str(), theme_.text);
}

void App::draw_quick_jump(Canvas& c) {
  if (!quick_jump_open_) return;
  const int ow = int(u(440)), oh = int(u(92));
  const int ox = content_.x + (content_.w - ow) / 2;
  const int oy = content_.y + (content_.h - oh) / 2;
  c.fill(content_, Color::rgb(0x0A0B09).with_alpha(150));
  const Rect box{ox, oy, ow, oh};
  c.fill(box, theme_.background);
  c.stroke_rect(box, std::max(1, int(u(2))), theme_.text);
  c.fill(Rect{ox + 1, oy + 1, ow - 2, int(u(22))}, theme_.surface_highest);
  const Font& fh = Font::get(FontFace::CondensedBold, u(11));
  const char* title = "L2 QUICK-JUMP // RELEASE L2 TO TELEPORT (L/R SELECT)";
  c.text(fh, ox + (ow - fh.measure(title)) * 0.5f, fh.baseline_in(oy + 1, int(u(22))), title, theme_.text);
  static constexpr const char* kNames[5] = {"ARRANGE", "SESSION", "ROLL", "SOUND", "MIX"};
  const Font& fn = Font::get(FontFace::CondensedBold, u(14));
  const int bw = int(u(78)), gap = int(u(8)), sx = ox + int(u(10));
  for (int i = 0; i < 5; ++i) {
    const bool sel = i == quick_jump_idx_;
    const Rect br{sx + i * (bw + gap), oy + int(u(32)), bw, int(u(46))};
    c.fill(br, sel ? theme_.text : theme_.surface_high);
    c.stroke_rect(br, sel ? 2 : 1, sel ? theme_.text : theme_.divider);
    c.text(fn, br.x + (br.w - fn.measure(kNames[i])) * 0.5f, fn.baseline_in(br.y, int(u(30))),
           kNames[i], sel ? theme_.background : theme_.text_secondary);
    char ttag[8];
    std::snprintf(ttag, sizeof ttag, "T%d", i + 1);
    c.text(fh, br.x + (br.w - fh.measure(ttag)) * 0.5f, fh.baseline_in(br.y + int(u(26)), int(u(16))),
           ttag, sel ? theme_.background : theme_.text_secondary);
  }
}

int App::draw_panel_frame(Canvas& c, const char* title) {
  const Rect& r = inspector_rect_;
  const Rect card{r.x + int(u(4)), r.y + int(u(4)), r.w - int(u(8)), r.h - int(u(8))};
  c.fill_rounded(Rect{card.x + int(u(2)), card.y + int(u(3)), card.w, card.h}, u(18),
                 Color::rgb(0).with_alpha(uint8_t(theme_.shadow_strength)));
  c.fill_rounded(card, u(18), theme_.surface_low);
  c.stroke_rounded(card, u(18), std::max(1, int(u(1))), theme_.outline_var);
  const Font& tf = Font::get(FontFace::CondensedBold, u(kPanelTitle));
  c.text(tf, card.x + u(14), card.y + int(u(24)), title, theme_.text);
  const int rule_y = card.y + int(u(32));
  c.fill(Rect{card.x + int(u(12)), rule_y, card.w - int(u(24)), std::max(1, int(u(1)))}, theme_.outline_var);
  return rule_y + int(u(6));
}

void App::draw_notice(Canvas& c) {
  // A card in the middle of the view: the title, a rule, the text wrapped to fit, and the key.
  const Font& tf = Font::get(FontFace::CondensedBold, u(kPanelTitle));
  const Font& f = Font::get(FontFace::Regular, u(kPanelText));
  const int w = std::min(content_.w - int(u(40)), int(u(420)));
  const int pad = int(u(16)), line_h = int(u(kPanelText + 6));
  std::vector<std::string> lines;
  std::string line, word;
  auto flush_word = [&] {
    if (word.empty()) return;
    const std::string tried = line.empty() ? word : line + " " + word;
    if (!line.empty() && f.measure(tried.c_str()) > w - 2 * pad) {
      lines.push_back(line);
      line = word;
    } else {
      line = tried;
    }
    word.clear();
  };
  for (char ch : notice_text_) {
    if (ch == ' ') flush_word();
    else word += ch;
  }
  flush_word();
  if (!line.empty()) lines.push_back(line);
  const int h = int(u(44)) + int(lines.size()) * line_h + pad;
  const Rect r{content_.x + (content_.w - w) / 2, content_.y + std::max(int(u(8)), (content_.h - h) / 2), w, h};
  c.fill_rounded(Rect{r.x + int(u(3)), r.y + int(u(5)), r.w, r.h}, u(22), Color::rgb(0).with_alpha(90));
  c.fill_rounded(r, u(22), theme_.surface_high);
  c.stroke_rounded(r, u(22), std::max(1, int(u(1))), theme_.outline_var);
  const std::string title = caps(notice_title_);
  c.text(tf, r.x + pad, r.y + int(u(26)), title.c_str(), theme_.primary);
  c.fill(Rect{r.x + pad, r.y + int(u(34)), r.w - 2 * pad, std::max(1, int(u(1)))}, theme_.outline_var);
  int y = r.y + int(u(44)) + int(u(kPanelText));
  for (const std::string& l : lines) {
    c.text(f, r.x + pad, y, l.c_str(), theme_.text);
    y += line_h;
  }
}

void App::draw_inspector(Canvas& c) {
  const Rect& r = inspector_rect_;
  const std::string title_caps = caps(inspector_title_);
  int y = draw_panel_frame(c, title_caps.c_str());
  if (!inspector_note_.empty()) {  // just after the title, small and quiet (the right end has the scroll arrows)
    const Font& tf = Font::get(FontFace::CondensedBold, u(kPanelTitle));
    const Font& nf = Font::get(FontFace::CondensedSemiBold, u(kPanelText - 2));
    c.text(nf, r.x + u(12) + tf.measure(title_caps.c_str()) + u(10), r.y + int(u(24)), inspector_note_.c_str(),
           theme_.text_secondary);
  }
  const Font& label_f = Font::get(FontFace::CondensedSemiBold, u(kPanelText));
  const Font& value_f = Font::get(FontFace::CondensedBold, u(kPanelText + 2));
  const Font& action_f = Font::get(FontFace::CondensedSemiBold, u(kPanelText + 1));
  const Font& key_f = Font::get(FontFace::CondensedBold, u(kPanelText - 1));
  const float sp = u(kCapsSpacing);
  const int row_h = int(u(kPanelRowH));

  // Rows that don't fit scroll, keeping the selection in view. The last row shown may be cut off
  // at the bottom, which hints at more; arrows beside the title say which way there's more.
  if (!inspector_tabs_.empty()) {
    inspector_tab_rects_.clear();
    const int left = r.x + int(u(5)), width = r.w - int(u(10));
    const int h = std::max(1, int(u(kPanelRowH)));
    const int n = inspector_tab_count();
    for (int i = 0; i < n; ++i) {
      const Rect tab{left + width * i / n + int(u(2)), y, width * (i + 1) / n - width * i / n - int(u(4)), h};
      inspector_tab_rects_.push_back(tab);
      const bool active = i == inspector_tab_;
      c.fill_rounded(tab, tab.h * 0.5f, active ? theme_.primary : theme_.surface_high);
      const auto label = fit_text(key_f, inspector_tabs_[size_t(i)].label, tab.w - u(6));
      c.text(key_f, tab.x + (tab.w - key_f.measure(label.c_str())) / 2, key_f.baseline_in(y, h),
             label.c_str(), active ? theme_.on_primary : theme_.text_secondary);
    }
    y += h + int(u(3));
  }
  const int n = inspector_page_size();
  const Rect list{r.x, y, r.w, r.bottom() - int(u(4)) - y};
  inspector_list_ = list;
  inspector_row_h_ = std::max(1, row_h);
  const int visible = std::max(1, list.h / row_h);
  // A heading just above the selection comes into view with it.
  const int selected = std::max(0, inspector_local_row(inspector_sel_));
  int top = selected;
  if (top > 0 && inspector_fields_[size_t(inspector_page_row(top - 1))].heading) --top;
  if (top < inspector_scroll_) inspector_scroll_ = top;
  if (selected >= inspector_scroll_ + visible) inspector_scroll_ = selected - visible + 1;
  inspector_scroll_ = std::max(0, std::min(inspector_scroll_, n - visible));
  const bool more_above = inspector_scroll_ > 0, more_below = inspector_scroll_ + visible < n;
  const int ah = int(u(5));  // arrow height
  auto arrow = [&](int cx, int tip_y, bool up) {
    for (int i = 0; i < ah; ++i) {
      const int row = up ? tip_y + i : tip_y - i;
      c.fill(Rect{cx - i, row, 2 * i + 1, 1}, theme_.text_secondary);
    }
  };
  const int ax = r.right() - int(u(18)), amid = r.y + int(u(17));
  if (more_above) arrow(ax, amid - ah - int(u(1)), true);
  if (more_below) arrow(ax, amid + ah + int(u(1)), false);

  const Rect saved = c.clip();
  c.set_clip(saved.intersect(list));
  for (int i = inspector_scroll_; i < n && y < list.bottom(); ++i) {
    const InspectorField& field = inspector_fields_[size_t(inspector_page_row(i))];
    const bool sel = i == selected;
    if (field.heading) {
      const int base = value_f.baseline_in(y, row_h) + int(u(2));
      const float end = c.text(key_f, r.x + u(16), base, field.label.c_str(), theme_.primary, u(1));
      c.fill(Rect{int(end + u(8)), base - key_f.cap_height() / 2, int(r.right() - u(16) - end - u(8)),
                  std::max(1, int(u(1)))}, theme_.outline_var);
      y += row_h;
      continue;
    }
    if (sel) {
      const Rect sr{r.x + int(u(10)), y + int(u(1)), r.w - int(u(20)), row_h - int(u(2))};
      c.fill_rounded(sr, sr.h * 0.5f, theme_.primary_container);
    }
    const Color ink = sel ? theme_.on_primary_container : theme_.text;
    const Color quiet = sel ? theme_.on_primary_container : theme_.text_secondary;
    const int base = label_f.baseline_in(y, row_h);
    std::string v = field.value();
    if (field.buttons) {
      // "Sel + X, or Menu": each button a keycap, joined by "+" and "or".
      std::string label = field.label;
      for (size_t at; (at = label.find(", or ")) != std::string::npos;) label.replace(at, 5, " or ");
      float x = r.x + u(12);
      const int cap_y = y + int(u(4)), cap_h = row_h - int(u(8));
      size_t start = 0;
      bool first = true;
      while (start <= label.size()) {
        size_t plus = label.find(" + ", start);
        const std::string part = label.substr(start, plus == std::string::npos ? std::string::npos : plus - start);
        if (!first) x = c.text(key_f, x + u(3), base, "+", quiet) + u(3);
        first = false;
        size_t s2 = 0;
        bool first_alt = true;
        while (s2 <= part.size()) {
          size_t orr = part.find(" or ", s2);
          const std::string key = caps(part.substr(s2, orr == std::string::npos ? std::string::npos : orr - s2));
          if (!first_alt) x = c.text(label_f, x + u(3), base, "or", quiet) + u(3);
          first_alt = false;
          x += draw_keycap(c, key_f, int(x), cap_y, cap_h, key.c_str(), ink, ink, true, u(1));
          if (orr == std::string::npos) break;
          s2 = orr + 4;
        }
        if (plus == std::string::npos) break;
        start = plus + 3;
      }
      v = fit_text(action_f, v, r.right() - u(12) - (x + u(12)));
      c.text(action_f, r.right() - u(12) - action_f.measure(v.c_str()), base, v.c_str(), quiet);
    } else {
      const std::string label = caps(field.label);
      const float label_end = c.text(label_f, r.x + u(12), base, label.c_str(), quiet, sp);
      // A long value (the MIDI devices, a file name) is cut short rather than run into the label.
      v = fit_text(value_f, v, r.right() - u(12) - (label_end + u(12)));
      c.text(value_f, r.right() - u(12) - value_f.measure(v.c_str()), base, v.c_str(), ink);
    }
    y += row_h;
  }
  c.set_clip(saved);
}

#if TWILL_PLUGINS
// --- Plugin tracks ----------------------------------------------------------------------------

PluginInstance* App::plugin_instance(const Track& t) {
  PluginHost* host = p_.plugins();
  if (!host || t.instrument != InstrumentType::Plugin || t.plugin.id.empty() || t.plugin.slot == 0) return nullptr;
  auto it = plugins_.find(t.plugin.slot);
  if (it != plugins_.end()) {
    if (it->second.id == t.plugin.id) return it->second.inst.get();
    forget_plugin_screen(it->second.inst.get());
    retired_plugins_.push_back(std::move(it->second));  // the slot plays another plugin now
    retired_plugins_.back().idle = false;
    plugins_.erase(it);
  }
  auto failed = plugin_errors_.find(t.plugin.slot);
  if (failed != plugin_errors_.end()) return nullptr;
  std::string err;
  std::unique_ptr<PluginInstance> inst = host->load(t.plugin.id, t.plugin.path, Engine::kSampleRate, err);
  if (!inst) {
    p_.log("plugin %s: %s", t.plugin.name.c_str(), err.c_str());
    plugin_errors_[t.plugin.slot] = err.empty() ? "it would not load" : err;
    return nullptr;
  }
  if (!t.plugin.state.empty() && !inst->load_state(t.plugin.state))
    p_.log("plugin %s: its saved state was refused", t.plugin.name.c_str());
  p_.log("plugin %s loaded (slot %u)", t.plugin.name.c_str(), unsigned(t.plugin.slot));
  LoadedPlugin lp;
  lp.inst = std::move(inst);
  lp.id = t.plugin.id;
  PluginInstance* raw = lp.inst.get();
  plugins_[t.plugin.slot] = std::move(lp);
  return raw;
}

std::string App::plugin_error(const Track& t) const {
  if (t.plugin.id.empty()) return "";
  auto it = plugin_errors_.find(t.plugin.slot);
  return it == plugin_errors_.end() ? std::string() : it->second;
}

uint32_t App::next_plugin_slot() const {
  uint32_t most = 0;
  for (const Track& t : project_.tracks) most = std::max(most, t.plugin.slot);
  for (const auto& kv : plugins_) most = std::max(most, kv.first);
  for (const auto& kv : plugin_errors_) most = std::max(most, kv.first);
  return most + 1;
}

void App::choose_plugin(int track, const PluginInfo& info) {
  if (track < 0 || track >= int(project_.tracks.size())) return;
  if (project_.tracks[size_t(track)].mix_group) { message("Set the track output to Direct before choosing a plugin", 4); return; }
  if (has_insert_fx_settings(project_.tracks[size_t(track)].insert_fx)) {
    message("Set the track insert to Empty before choosing a plugin", 4);
    return;
  }
  capture_plugin_states();  // the one it played keeps its sound, for an undo
  Track t = project_.tracks[size_t(track)];
  t.instrument = InstrumentType::Plugin;
  t.plugin = PluginSettings{info.id, info.path, info.name, next_plugin_slot(), {}};
  history_.change_track(track, t);
}

void App::plugin_changed() {
  plugin_dirty_ = true;
  last_edit_us_ = p_.micros();
}

bool App::open_plugin_screen(int track) {
  if (screen_.inst || track < 0 || track >= int(project_.tracks.size())) return false;
  PluginInstance* inst = plugin_instance(project_.tracks[size_t(track)]);
  if (!inst || !inst->has_screen()) return false;
  int w = 0, h = 0;
  if (!inst->open_screen(size_.w, size_.h, w, h) || w <= 0 || h <= 0 || w > size_.w || h > size_.h) {
    if (w > 0 && h > 0) inst->close_screen();  // opened at a size that doesn't fit
    message("Its screen wouldn't open");
    return false;
  }
  screen_.inst = inst;
  screen_.w = w;
  screen_.h = h;
  screen_.pixels.assign(size_t(w) * size_t(h), 0);
  screen_.ignored = input_.raw();
  screen_.cleared = false;
  p_.log("plugin screen open: %dx%d", w, h);
  return true;
}

void App::close_plugin_screen() {
  if (!screen_.inst) return;
  screen_.inst->close_screen();
  screen_ = PluginScreen{};
  plugin_changed();  // what was changed on it is saved with the song
  input_.consume_all();  // the buttons it had do nothing here when let go of
  menu_used_ = true;     // nor does the Menu that closed it
  invalidate_all();
}

void App::forget_plugin_screen(const PluginInstance* inst) {
  if (inst && screen_.inst == inst) close_plugin_screen();
}

void App::run_plugin_screen(Canvas& c) {
  if (input_.pressed(kMenu)) {
    close_plugin_screen();
    return;
  }
  screen_.ignored &= input_.raw();  // a button held when it opened is its once let go of
  const uint32_t held = input_.raw() & ~screen_.ignored & ~uint32_t(kMenu);
  bool quit = false;
  const bool drew = screen_.inst->screen_frame(held, screen_.pixels.data(), screen_.w, quit);
  if (quit) {
    close_plugin_screen();
    return;
  }
  // Centred, on black where it draws less than the whole display.
  const int x = (size_.w - screen_.w) / 2, y = (size_.h - screen_.h) / 2;
  c.reset_clip();
  if (!screen_.cleared) {
    screen_.cleared = true;
    c.fill(Rect{0, 0, size_.w, size_.h}, Color::rgb(0));
    c.blit(screen_.pixels.data(), screen_.w, screen_.h, screen_.w, x, y);
  } else if (drew) {
    c.blit(screen_.pixels.data(), screen_.w, screen_.h, screen_.w, x, y);
  }
}

bool App::capture_plugin_states() {
  bool complete = true;
  for (Track& t : project_.tracks) {
    if (t.plugin.id.empty()) continue;
    auto it = plugins_.find(t.plugin.slot);
    if (it == plugins_.end() || it->second.id != t.plugin.id) continue;
    std::vector<uint8_t> state;
    if (it->second.inst->save_state(state)) t.plugin.state = std::move(state);
    else complete = false;
  }
  return complete;
}

void App::retire_plugins() {
  close_plugin_screen();
  for (auto& kv : plugins_) {
    kv.second.idle = false;
    retired_plugins_.push_back(std::move(kv.second));
  }
  plugins_.clear();
  plugin_errors_.clear();
}

// Every frame. Each instance does what it asked to on this thread. One no snapshot plays any more
// is let go of once the engine has (the snapshot after it playing, two callbacks on): told so,
// so it lets go of its notes, and freed when no track names its slot (or it was another song's).
void App::tend_plugins() {
  // Even while a submit is backpressured, give plugin UI callbacks their turn.
  // Resource retirement requires a revision that actually entered the queue.
  const bool submitted = history_.revision() == synced_revision_ &&
      transport_changes_ == synced_transport_ && loads_done_ == synced_loads_;
  const uint64_t callbacks = engine_->callbacks();
  auto engine_done = [&](const LoadedPlugin& lp) {
    return submitted && lp.idle && engine_->playing_revision() >= lp.idle_snapshot && callbacks >= lp.idle_callbacks + 2;
  };
  // The SDK keeps one set of requests for every instance (a plugin's call on this thread, a new
  // routing of its buttons), taken by the first idle(): the plugin whose screen is open goes first.
  if (screen_.inst) screen_.inst->idle();
  for (auto it = plugins_.begin(); it != plugins_.end();) {
    LoadedPlugin& lp = it->second;
    if (lp.inst.get() != screen_.inst) lp.inst->idle();
    bool played = false, named = false;
    for (const Track& t : project_.tracks)
      if (t.plugin.slot == it->first && t.plugin.id == lp.id) {
        named = true;
        played = played || t.instrument == InstrumentType::Plugin;
      }
    if (played) {
      lp.idle = lp.released = false;
      ++it;
      continue;
    }
    if (submitted && !lp.idle) {
      lp.idle = true;
      lp.idle_snapshot = snapshot_counter_;
      lp.idle_callbacks = callbacks;
    }
    if (engine_done(lp) && !named) {
      forget_plugin_screen(lp.inst.get());
      it = plugins_.erase(it);
      continue;
    }
    if (engine_done(lp) && !lp.released) {
      lp.inst->released();
      lp.released = true;
    }
    ++it;
  }
  for (auto it = retired_plugins_.begin(); it != retired_plugins_.end();) {
    if (submitted && !it->idle) {
      it->idle = true;
      it->idle_snapshot = snapshot_counter_;
      it->idle_callbacks = callbacks;
    }
    if (engine_done(*it)) it = retired_plugins_.erase(it);
    else ++it;
  }
}
#endif

}  // namespace twill
