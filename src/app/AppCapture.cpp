#include "app/AppCapture.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string_view>
#include <utility>

#include "app/AppPortable.h"
#include "app/InstrumentView.h"
#include "app/Paper.h"
#include "model/PortableProject.h"
#include "platform/PortableStore.h"

namespace twill {
namespace {
using Phase = AppCaptureState::Phase;

constexpr const char* kMusicCaptureTitle = "Music capture";
constexpr const char* kSessionOutputTitle = "Export Session";

const char* capture_failure(MusicCaptureState state) {
  switch (state) {
    case MusicCaptureState::Cancelled: return "Take discarded";
    case MusicCaptureState::Overflow: return "Recorder buffer overflow; no WAV kept";
    case MusicCaptureState::InvalidSample: return "Invalid audio sample; no WAV kept";
    case MusicCaptureState::Discontinuity: return "Audio gap; no WAV kept";
    case MusicCaptureState::ProjectChanged: return "Project changed; no take kept";
    case MusicCaptureState::AuditionBusy: return "An audition is still in the mix. Let it finish and retry.";
    case MusicCaptureState::Empty: return "No frames recorded";
    case MusicCaptureState::LoopChanged: return "Playing clip changed or stopped; no loop saved";
    case MusicCaptureState::LoopTooLong: return "Loop exceeds the 30 s WAV limit";
    case MusicCaptureState::PerformanceBusy: return "Close the performance macro effects and retry";
    case MusicCaptureState::OutputBoost: return "Turn Output boost off. Restart if boost still affects the mix.";
    default: return "Capture did not finish";
  }
}

bool recorded_sample_path(const std::string& path) {
  constexpr std::string_view dir = "samples/Recorded/";
  return path.size() > dir.size() + 4 && path.compare(0, dir.size(), dir) == 0 &&
         path.find('/', dir.size()) == std::string::npos && path.compare(path.size() - 4, 4, ".wav") == 0;
}

std::string take_base(const App::CaptureTarget& target, bool device) {
  std::string name;
  for (const unsigned char ch : target.label) {
    if (name.size() >= 28) break;
    // A user track name is display text, never a path or format string.
    if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
        (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == ' ') name += char(ch);
  }
  while (!name.empty() && name.back() == ' ') name.pop_back();
  if (!name.empty()) name += " ";
  return name + (device ? "Input take" : "Music take");
}

bool loop_render_path(const std::string& path) {
  constexpr std::string_view dir = "renders/";
  return path.size() > dir.size() + 4 && path.compare(0, dir.size(), dir) == 0 &&
      path.find('/', dir.size()) == std::string::npos && path.compare(path.size() - 4, 4, ".wav") == 0;
}

std::string loop_basename(const std::string& project) {
  if (portable_leaf(project + " Loop")) return project + " Loop";
  std::string base;
  for (const unsigned char ch : project) {
    if (base.size() >= 28) break;
    const bool alnum = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9');
    if (alnum || (!base.empty() && (ch == ' ' || ch == '-' || ch == '_'))) base += char(ch);
  }
  while (!base.empty() && base.back() == ' ') base.pop_back();
  if (!base.empty() && portable_leaf(base + " Loop")) return base + " Loop";
  return "Session Loop";
}

std::string capture_duration(uint64_t frames, bool with_limit = false) {
  char text[40];
  std::snprintf(text, sizeof text, with_limit ? "%.1f / 30 s" : "%.2f s", double(frames) / MusicCapture::kSampleRate);
  return text;
}

uint64_t received_frames(const MusicCaptureInfo& i) { return i.end_frame >= i.first_frame ? i.end_frame - i.first_frame : 0; }

uint64_t decode_cost(const PortableAudioInfo& info, size_t wav_bytes) {
  // decode_sample holds the interleaved source and a float copy, and for non-48k
  // a resampled float buffer, at the same time as its final 16-bit SampleData.
  return uint64_t(wav_bytes) + info.frames * info.channels * sizeof(float) * 2 +
      info.pcm_bytes * (info.rate == MusicCapture::kSampleRate ? 1 : 3) + (1u << 20);
}
}  // namespace

void CaptureWork::drain(const std::shared_ptr<MusicCapture>& reader, int root, uint64_t take,
                        CaptureDestination destination) {
  if (file.begin(root, reason, nullptr, destination)) {
    std::array<float, 2 * 1024> buffer;
    while (!abandoned.load(std::memory_order_acquire)) {
      // Observe a terminal state before the final read: all prior committed samples
      // are then visible, including those published just before a limit or Stop ACK.
      const auto state = reader->info(take);
      if (state.terminal() && !state.successful()) { final = state; break; }
      uint64_t first = 0;
      const size_t n = reader->read(take, buffer.data(), buffer.size() / 2, first);
      if (n && !file.append(first, buffer.data(), n, reason)) break;
      if (!n && state.terminal()) {
        final = state;
        sealed = file.seal(state.first_frame, state.end_frame, reason);
        break;
      }
      if (!n) std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }
  }
  if (!sealed) file.discard();
  done.store(true, std::memory_order_release);
}

void CaptureWork::publish(int root, const std::string& base, const std::vector<uint8_t>& device_wav) {
  reason.clear();
  path.clear();
  published_bytes = device_wav.empty() ? kCaptureFloatHeaderBytes + size_t(file.overview().frames) * 2 * sizeof(float)
                                        : device_wav.size();
  published = device_wav.empty() ? file.publish(base, path, reason)
                                 : publish_recorded_wav(root, base, device_wav, path, reason);
  done.store(true, std::memory_order_release);
}

App::CaptureTarget App::capture_target(int index, int slot) const {
  CaptureTarget out;
  out.project = mix_project_generation_;
  out.scope = portable_->scope;
  if (index < 0 || index >= int(project_.tracks.size())) return out;
  const Track& t = project_.tracks[size_t(index)];
  if (t.instrument != InstrumentType::Sampler || slot < -1 || slot >= kKitSlots ||
      t.sampler.mode == SamplerMode::Multi || ((slot >= 0) != is_kit(t))) return out;
  out.track_id = t.mix_track_id;
  out.source_reset = t.mix_source_reset;
  out.mode = t.sampler.mode;
  out.slot = slot;
  out.label = t.name;
  out.previous = slot < 0 ? t.sampler.sample : t.sampler.kit[slot].sample;
  return out;
}

int App::capture_target_index(const CaptureTarget& target) const {
  if (!target.track_id || target.project != mix_project_generation_ || target.scope != portable_->scope ||
      target.slot < -1 || target.slot >= kKitSlots) return -1;
  int index = -1;
  for (size_t i = 0; i < project_.tracks.size(); ++i) {
    if (project_.tracks[i].mix_track_id != target.track_id) continue;
    if (index >= 0) return -1;  // ambiguous, never use a replacement at this index
    index = int(i);
  }
  if (index < 0) return -1;
  const Track& t = project_.tracks[size_t(index)];
  if (t.mix_source_reset != target.source_reset || t.instrument != InstrumentType::Sampler ||
      t.sampler.mode != target.mode || ((target.slot >= 0) != is_kit(t))) return -1;
  const auto& sample = target.slot < 0 ? t.sampler.sample : t.sampler.kit[target.slot].sample;
  return sample == target.previous ? index : -1;
}

bool App::capture_target_current(const CaptureTarget& target) const { return capture_target_index(target) >= 0; }

bool App::assign_capture(const CaptureTarget& target, const std::string& path, size_t bytes_expected, std::string& error) {
  int i = capture_target_index(target);
  if (i < 0) { error = "sample slot changed"; return false; }
  if (!recorded_sample_path(path)) { error = "unverified recording path"; return false; }
  if (song_busy()) { error = "stop Song before assigning samples"; return false; }
  if (!capture_has_memory(bytes_expected)) { error = "not enough memory for the WAV"; return false; }
  std::string logical = path;
  // Even for a legacy song, admission reads from the pinned data root, validates the WAV,
  // and budgets temporary decoder memory as well as the final PCM. No absolute paths.
  std::vector<uint8_t> bytes;
  PortableAudioInfo info;
  if (!portable_read_source(p_.portable_root_fd(), path, bytes, error)) return false;
  if (bytes.size() != bytes_expected) { error = "the saved WAV changed"; return false; }
  if (!portable_inspect_audio(bytes, info, error)) return false;
  if (!capture_has_memory(decode_cost(info, bytes.size()))) { error = "not enough sample memory"; return false; }
  if (!portable_->leaf.empty()) {
    std::vector<uint8_t>().swap(bytes);  // portable import binds and reads its own exact bytes
    if (!pick_sample_source(path, logical, error)) return false;  // pending portable import; Save commits it
  } else {
    auto sample = decode_sample(bytes.data(), bytes.size(), path, error);
    if (!sample || !sample->frames) { if (error.empty()) error = "empty sample"; return false; }
    samples_.emplace(sample_key(path), std::move(sample));
    sample_errors_.erase(path);
  }
  i = capture_target_index(target);
  if (i < 0) { error = "sample slot changed"; return false; }
  Track t = project_.tracks[size_t(i)];
  if (target.slot < 0) t.sampler.sample = logical;
  else t.sampler.kit[target.slot].sample = logical;
  history_.change_track(i, t);  // only this sample changed; one reversible edit
  return true;
}

bool App::music_capture_panel() const { return inspector_open() && inspector_title() == kMusicCaptureTitle; }

bool App::music_capture_claimed() const { return capture_ && capture_->work && !capture_->device; }

bool App::session_loop_exporting() const { return capture_ && capture_->work && capture_->loop; }

bool App::capture_saving() const { return capture_ && capture_->phase == Phase::Saving; }

bool App::session_output_panel() const {
  return inspector_open() && inspector_title() == kSessionOutputTitle;
}

void App::add_session_output_fields(std::vector<InspectorField>& items, SessionSlotKey key) {
  if (p_.portable_root_fd() < 0) return;
  items.push_back({"Export", [] { return std::string("Project / WAV"); }, nullptr,
                   [this, key] { open_session_outputs(key); }});
}

void App::open_session_outputs(SessionSlotKey key) {
  session_output_key_ = key;
  std::vector<InspectorField> fields;
  fields.push_back({"Save editable project", [] { return std::string("Portable copy"); }, nullptr,
                    [this] { name_portable_copy(true); }});
  const auto* state = capture_.get();
  if (state && state->loop && state->work) {
    fields.push_back({"Loop WAV", [this] {
      const auto& a = *capture_;
      switch (a.phase) {
        case Phase::Starting: return std::string("Waiting for next downbeat");
        case Phase::Recording: return capture_duration(received_frames(a.info));
        case Phase::Cancelling: return std::string("Cancelling");
        default: return std::string("Checking and saving");
      }
    }, nullptr});
    if (state->phase != Phase::Saving && state->phase != Phase::Cancelling)
      fields.push_back({"Cancel loop WAV", [] { return std::string(); }, nullptr,
                        [this] { discard_music_capture(); }});
  } else {
    fields.push_back({"Save next loop WAV", [] { return std::string("Master mix"); }, nullptr,
                      [this, key] { start_session_loop_export(key); }});
  }
  open_inspector(kSessionOutputTitle, std::move(fields),
                 "Selected clip: next full cycle, whole mix, 30s max. Release Perform FX first. Copy: editable + assets.");
  session_route_panel_ = true;  // both actions leave transport and project content untouched
}

void App::start_session_loop_export(SessionSlotKey key) {
  if (perf_macro_.active() || engine_->performance_macro_busy()) {
    message("Wait for performance macros to return to dry before exporting", 5);
    return;
  }
  if ((capture_ && capture_->work) || instrument_->recorder_open()) {
    message("Finish or cancel the other recording first", 4);
    return;
  }
  if (!audio_ok_ || !capture_file_supported(p_.portable_root_fd())) {
    message("No protected WAV export folder or audio output", 4);
    return;
  }
  if (boost_db_) { message("Turn Output boost off before exporting the exact mix", 5); return; }
  const auto slot = session_grid_.slot(key);
  const auto source = engine_->session_capture(session_grid_.column_for_track(key.track));
  if (!slot || !slot->clip || song_busy() || !source.run || source.epoch != key.epoch ||
      source.scene != key.scene || source.track != key.track || source.clip != slot->clip) {
    message("Launch this clip before exporting its next loop", 5);
    return;
  }
  if (!capture_) capture_ = std::make_unique<AppCaptureState>();
  const uint64_t take = engine_->start_session_loop_capture(mix_project_generation_, source);
  if (!take) { message("Previous recording is still closing", 3); return; }
  auto& a = *capture_;
  a.target = {};
  a.take = take;
  a.info = {};
  a.phase = Phase::Starting;
  a.device = a.assign = a.stop_posted = false;
  a.loop = true;
  a.notice.clear();
  a.loop_basename = loop_basename(project_.name);
  a.work = std::make_unique<CaptureWork>();
  auto* w = a.work.get();
  const auto reader = engine_->music_capture_reader();
  const int root = p_.portable_root_fd();
  w->thread = std::thread([w, reader, root, take] { w->drain(reader, root, take, CaptureDestination::LoopRender); });
  if (session_output_panel()) open_session_outputs(key);
  message("Waiting for the next full loop", 4);
}

void App::open_music_capture(int track, int slot) {
  if (capture_ && capture_->loop && capture_->work) {
    message("Finish or cancel the loop WAV export first", 4);
    return;
  }
  if (instrument_->recorder_open() || (capture_ && capture_->work && capture_->device)) {
    message("Close Device Input before recording Music", 3);
    return;
  }
  if (!capture_) capture_ = std::make_unique<AppCaptureState>();
  if (!capture_->work) capture_->target = capture_target(track, slot);
  refresh_music_capture_panel();
}

void App::refresh_music_capture_panel() {
  auto& a = *capture_;
  std::vector<InspectorField> fields;
  auto action = [&fields](const char* label, const char* value, std::function<void()> fn) {
    fields.push_back({label, [value] { return std::string(value); }, nullptr, std::move(fn)});
  };
  const bool available = audio_ok_ && capture_file_supported(p_.portable_root_fd());
  if (a.phase == Phase::Ready || a.phase == Phase::Error) {
    if (available) action("Start capture", "press A", [this] { start_music_capture(); });
    else fields.push_back({"Capture unavailable", [this] {
      return std::string(audio_ok_ ? "No protected recording folder" : "No audio callback");
    }, nullptr});
  } else if (a.phase == Phase::Starting) {
    action("Discard", "press A", [this] { discard_music_capture(); });
  } else if (a.phase == Phase::Recording) {
    action("Stop capture", "press A", [this] { stop_music_capture(); });
    action("Discard", "press A", [this] { discard_music_capture(); });
  } else if (a.phase == Phase::Review) {
    action("Keep WAV", "press A", [this] { publish_music_capture(false); });
    if (a.target.track_id) action("Keep + assign", "press A", [this] { publish_music_capture(true); });
    action("Preview", "press A", [this] { preview_music_capture(); });
    action("Discard", "press A", [this] { discard_music_capture(); });
  }
  fields.push_back({"State", [this] {
    auto& c = *capture_;
    switch (c.phase) {
      case Phase::Ready: return std::string("Ready");
      case Phase::Starting: return std::string("Waiting for audio");
      case Phase::Recording: return capture_duration(received_frames(c.info), true);
      case Phase::Stopping:
        return std::string(c.info.state == MusicCaptureState::Recording ? "Stopping audio" : "Checking WAV");
      case Phase::Review: return std::string(c.info.state == MusicCaptureState::Limit ? "30 s limit reached" : "Review");
      case Phase::Cancelling: return std::string("Discarding");
      case Phase::Error: return std::string("No recording saved");
      case Phase::Saving: return std::string("Publishing WAV");
    }
    return std::string();
  }, nullptr});
  fields.push_back({"Source", [] { return std::string("Pre-master Music"); }, nullptr});
  fields.push_back({"Format", [] { return std::string("48 kHz stereo float"); }, nullptr});
  fields.push_back({"Target", [this] {
    const auto& t = capture_->target;
    if (!t.track_id) return std::string("WAV only");
    const int i = capture_target_index(t);
    if (i < 0) return std::string("Changed: WAV only");
    std::string name = project_.tracks[size_t(i)].name;
    return t.slot < 0 ? name + " sample" : name + " pad " + std::to_string(t.slot + 1);
  }, nullptr});
  // Rebuild only on a state change, not each audio block; the first action is always safe.
  open_inspector(kMusicCaptureTitle, std::move(fields));
}

void App::start_music_capture() {
  auto& a = *capture_;
  if (a.work || instrument_->recorder_open()) { message("Another recording is in use"); return; }
  stop_capture_preview();
  if (!audio_ok_ || !capture_file_supported(p_.portable_root_fd())) { message("Music capture unavailable"); return; }
  const uint64_t take = engine_->start_music_capture(mix_project_generation_);
  if (!take) { message("Previous recording is still closing", 3); return; }
  a.take = take;
  a.info = {};
  a.phase = Phase::Starting;
  a.device = a.loop = a.assign = a.stop_posted = false;
  a.notice.clear();
  a.work = std::make_unique<CaptureWork>();
  auto* w = a.work.get();
  const auto reader = engine_->music_capture_reader();
  const int root = p_.portable_root_fd();
  w->thread = std::thread([w, reader, root, take] { w->drain(reader, root, take); });
  refresh_music_capture_panel();
}

void App::stop_music_capture() {
  auto& a = *capture_;
  if (a.phase != Phase::Recording || !engine_->stop_music_capture(a.take)) return;
  a.phase = Phase::Stopping;
  refresh_music_capture_panel();
}

void App::discard_music_capture(bool hide) {
  if (!capture_ || capture_->device) return;
  auto& a = *capture_;
  if (!a.loop) stop_capture_preview();
  if (a.phase == Phase::Saving) {  // a clicked Keep publishes separately, never into the next project
    if (hide) a.assign = false;
  } else if (a.take && a.work) {
    a.work->abandoned.store(true, std::memory_order_release);
    a.stop_posted = engine_->cancel_music_capture(a.take);
    a.phase = Phase::Cancelling;
    a.notice.clear();
  } else {
    a.work.reset();
    a.phase = Phase::Ready;
    a.notice.clear();
  }
  if (hide) {
    a.target = {};
    if (music_capture_panel() || session_output_panel()) close_inspector();
  } else if (a.loop && session_output_panel()) open_session_outputs(session_output_key_);
  else if (music_capture_panel()) refresh_music_capture_panel();
}

void App::publish_music_capture(bool assign) {
  auto& a = *capture_;
  if (a.phase != Phase::Review || !a.work || !a.work->sealed || (a.loop && assign)) return;
  if (assign && !capture_target_current(a.target)) {
    message("Sample slot changed. Use Keep WAV instead.", 4);
    return;
  }
  if (!a.loop) stop_capture_preview();
  a.assign = assign;
  a.phase = Phase::Saving;
  a.notice.clear();
  auto* w = a.work.get();  // the completed drain was joined before Review
  w->done.store(false, std::memory_order_relaxed);
  const auto base = a.loop ? a.loop_basename : take_base(a.target, false);
  w->thread = std::thread([w, base] { w->publish(-1, base, {}); });
  if (!a.loop) refresh_music_capture_panel();
}

bool App::save_device_capture(const CaptureTarget& target, std::vector<uint8_t> wav, bool assign) {
  if (wav.size() <= 44 || !capture_file_supported(p_.portable_root_fd())) {
    message(wav.size() <= 44 ? "Nothing to keep" : "No protected recording folder", 4);
    return false;
  }
  if (!capture_) capture_ = std::make_unique<AppCaptureState>();
  auto& a = *capture_;
  if (a.work) { message("Another recording is in use", 3); return false; }
  stop_capture_preview();
  if (assign && !capture_target_current(target)) {
    message("Sample slot changed. Use Keep WAV instead.", 4);
    return false;
  }
  a.phase = Phase::Saving;
  a.target = target;
  a.device = true;
  a.assign = assign;
  a.take = 0;
  a.work = std::make_unique<CaptureWork>();
  auto* w = a.work.get();
  const int root = p_.portable_root_fd();
  w->thread = std::thread([w, root, base = take_base(target, true), bytes = std::move(wav)] { w->publish(root, base, bytes); });
  message("Publishing Device Input WAV", 3);
  return true;
}

bool App::capture_has_memory(uint64_t bytes) const {
  const auto budget = p_.sample_budget();
  if (!budget) return true;
  size_t resident = loaded_sample_bytes() + MusicCapture::kRingFrames * 2 * sizeof(float);
  // A Device review still owns the original samples while the processed take is encoded.
  if (instrument_ && instrument_->recorder_open() && instrument_->recorder())
    resident += instrument_->recorder()->take().capacity() * sizeof(float);
  if (capture_) {
    if (capture_->preview) resident += capture_->preview->bytes();
    if (capture_->retired_preview) resident += capture_->retired_preview->bytes();
  }
  return resident <= budget && bytes <= budget - resident;
}

void App::play_capture_preview(const std::vector<uint8_t>& wav) {
  if (!audio_ok_) { message("No audio output for preview"); return; }
  if (!capture_) capture_ = std::make_unique<AppCaptureState>();
  pump_capture_preview();
  auto& a = *capture_;
  if (a.clear_preview || a.retired_preview) { message("Previous preview is closing"); return; }
  PortableAudioInfo info;
  std::string error;
  if (!portable_inspect_audio(wav, info, error)) { message(error, 4); return; }
  if (!capture_has_memory(decode_cost(info, wav.size()))) { message("Not enough memory to preview; Keep WAV still works", 4); return; }
  auto next = decode_sample(wav.data(), wav.size(), "Recording preview", error);
  if (!next) { message(error, 4); return; }
  if (!engine_->preview(next.get())) { message("Audio queue full; preview not started", 3); return; }
  a.retired_preview = std::move(a.preview);
  a.preview_safe_after = engine_->callbacks() + 2;
  a.preview = std::move(next);
}

void App::preview_music_capture() {
  auto& a = *capture_;
  if (a.phase != Phase::Review || !a.work || !a.work->sealed) return;
  const size_t bytes = kCaptureFloatHeaderBytes + size_t(a.work->file.overview().frames) * 2 * sizeof(float);
  // A 48 kHz float file, twice its PCM during decode and one 16-bit output.
  if (bytes > kPortableMaxAssetBytes || !capture_has_memory(uint64_t(bytes) * 4 + (1u << 20))) {
    message("Not enough memory to preview; Keep WAV still works", 4);
    return;
  }
  std::vector<uint8_t> wav;
  std::string error;
  if (!a.work->file.read_sealed(wav, bytes, error)) { message(error, 4); return; }
  play_capture_preview(wav);
}

void App::stop_capture_preview() {
  if (!capture_ || !capture_->preview) return;
  capture_->clear_preview = true;
  pump_capture_preview();
}

void App::pump_capture_preview() {
  if (!capture_) return;
  auto& a = *capture_;
  if (a.retired_preview && engine_->callbacks() >= a.preview_safe_after) a.retired_preview.reset();
  if (a.clear_preview && !a.retired_preview && engine_->preview(nullptr)) {
    a.retired_preview = std::move(a.preview);
    a.preview_safe_after = engine_->callbacks() + 2;
    a.clear_preview = false;
  }
}

void App::pump_capture() {
  pump_capture_preview();
  if (!capture_ || !capture_->work) return;
  auto& a = *capture_;
  auto& w = *a.work;
  const auto was = a.phase;
  if (a.phase == Phase::Saving && w.done.load(std::memory_order_acquire)) {
    w.join();
    const bool device = a.device, loop = a.loop;
    const bool saved = w.published == CapturePublish::Saved &&
        (loop ? loop_render_path(w.path) : recorded_sample_path(w.path));
    if (saved) {
      std::string error;
      const bool assigned = a.assign && assign_capture(a.target, w.path, w.published_bytes, error);
      std::string note = "Saved " + w.path;
      if (assigned) note += portable_->leaf.empty() ? "; assigned" : "; assigned. Save to embed.";
      else if (a.assign) note += "; not assigned: " + error;
      message(note, 6);
    } else if (w.published == CapturePublish::Uncertain) {
      show_notice(loop ? "Loop WAV not confirmed" : "WAV not assigned", w.path.empty() ? "WAV publication could not be confirmed."
                                                      : "Verify the file before using it: " + w.path);
    } else {
      const std::string error = w.reason.empty() ? "An unverified file was not assigned" : w.reason;
      show_notice("WAV not saved", error);
    }
    if (device && w.published != CapturePublish::Failed) instrument_->finish_device_capture();
    // A failed Device save leaves the original take available for retry. The Music writer
    // retains its verified review stage only when publish has not crossed the commit point.
    if (!device && !loop && w.published == CapturePublish::Failed) {
      a.phase = Phase::Review;
    } else {
      a.work.reset();
      a.phase = Phase::Ready;
      a.notice.clear();
    }
    a.device = a.loop = a.assign = false;
  } else if (a.take) {
    auto info = engine_->music_capture_info(a.take);
    a.info = info;
    if (a.phase == Phase::Starting && info.state == MusicCaptureState::Recording) a.phase = Phase::Recording;
    if (info.terminal() && info.successful() && a.phase != Phase::Cancelling) a.phase = Phase::Stopping;
    set_sampling(info.state == MusicCaptureState::Recording);
    if (w.done.load(std::memory_order_acquire)) {
      w.join();
      if (!info.terminal()) {
        if (!a.stop_posted) a.stop_posted = engine_->cancel_music_capture(a.take);
        if (a.phase != Phase::Cancelling) { a.phase = Phase::Stopping; a.notice = w.reason; }
      } else {
        const bool discard = a.phase == Phase::Cancelling;
        const bool ok = !discard && w.sealed && info.successful();
        if (engine_->release_music_capture(a.take, !ok)) {
          a.take = 0;
          if (ok) {
            a.phase = Phase::Review;
            if (a.loop) publish_music_capture(false);  // "Save next loop WAV" already chose publication
          } else {
            if (!discard) {
              a.notice = w.reason.empty() ? capture_failure(info.state) : w.reason;
              message(a.notice, 5);
            }
            a.work.reset();
            a.loop = false;
            a.phase = discard ? Phase::Ready : Phase::Error;
          }
        }
      }
    }
  }
  if (session_output_panel()) {
    if (was != a.phase) {
      const auto selected = inspector_fields_[size_t(inspector_sel_)].label;
      open_session_outputs(session_output_key_);
      const auto next = std::find_if(inspector_fields_.begin(), inspector_fields_.end(),
                                     [&selected](const InspectorField& f) { return f.label == selected; });
      if (next != inspector_fields_.end()) select_inspector_row(int(next - inspector_fields_.begin()));
      else if (input_.pressed(kA)) input_.consume_held();  // don't activate another row when Cancel disappears
    } else if (a.loop && p_.micros() - a.last_redraw >= 150000) {
      a.last_redraw = p_.micros();
      invalidate(inspector_rect_);
    }
  } else if (music_capture_panel()) {
    if (was != a.phase) refresh_music_capture_panel();
    const uint64_t now = p_.micros();
    if (now - a.last_redraw >= 150000) {
      a.last_redraw = now;
      invalidate(content_);
    }
  }
}

void App::cancel_capture_for_project() {
  if (instrument_) instrument_->leave();  // old Device lease and requested pad cease to exist
  if (capture_saving()) capture_->assign = false;
  discard_music_capture(true);
}

void App::shutdown_capture() {
  if (instrument_) instrument_->leave();
  if (!capture_ || !capture_->work) return;
  if (capture_saving()) {
    capture_->work->join();  // explicit Keep, never abandon a published-but-unreported write
    pump_capture();
  } else discard_music_capture(true);
  capture_->work.reset();  // wait for the sole reader before the Platform may close its pinned root
}

void App::draw_music_capture(Canvas& c) {
  const auto& a = *capture_;
  const int pad = int(u(14));
  const Rect area{content_.x + pad, content_.y + pad, inspector_rect_.x - content_.x - 2 * pad, content_.h - 2 * pad};
  if (area.w < int(u(55)) || area.h < int(u(85))) return;
  c.fill(area, theme_.panel);
  const Font& large = Font::get(FontFace::CondensedBold, u(21));
  const Font& small = Font::get(FontFace::CondensedSemiBold, u(13));
  const auto line = [&](const Font& font, int y, const std::string& text, Color col) {
    const std::string fit = fit_text(font, text, float(area.w - pad * 2));
    c.text(font, area.x + pad, area.y + int(u(float(y))), fit.c_str(), col);
  };
  line(large, 30, "PRE-MASTER MUSIC", theme_.text);
  line(small, 49, "Track and group FX + sends", theme_.text_secondary);
  line(small, 66, "No master FX, preview or input", theme_.text_secondary);
  if (!a.notice.empty()) line(small, 83, a.notice, theme_.cursor);
  if (a.phase != Phase::Review || !a.work || !a.work->sealed) return;
  const auto& m = a.work->file.overview();
  if (!m.buckets || area.h < int(u(142))) return;
  line(small, 89, capture_duration(m.frames) + "   /   Stereo WAV", theme_.text);
  const Rect wave{area.x + pad, area.y + int(u(101)), area.w - 2 * pad, area.h - int(u(133))};
  const auto accent = theme_.cursor;
  c.fill(wave, theme_.row_white);
  c.stroke_rect(wave, std::max(1, int(u(1))), theme_.divider);
  for (int channel = 0; channel < 2; ++channel) {
    const int mid = wave.y + wave.h * (1 + 2 * channel) / 4;
    c.hline(wave.x, wave.right(), mid, theme_.grid_beat);
    for (int ix = 0; ix < wave.w; ++ix) {
      const size_t from = size_t(ix) * m.buckets / size_t(wave.w);
      const size_t end = std::min(m.buckets, std::max(from + 1, size_t(ix + 1) * m.buckets / size_t(wave.w)));
      float v = 0;
      for (size_t j = from; j < end; ++j) v = std::max(v, m.waveform[j][size_t(channel)]);
      const int h = int(std::min(v, 1.f) * std::max(1, wave.h / 4 - 2));
      if (h > 0) c.vline(wave.x + ix, mid - h, mid + h + 1, accent);
    }
  }
  if (std::max(m.peak[0], m.peak[1]) > 1.f)
    line(small, int(area.h / u(1)) - 12, "Float WAV keeps peaks above 0 dBFS", theme_.cursor);
}

}  // namespace twill
