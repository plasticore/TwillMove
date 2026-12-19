// Factory starters and non-destructive, control-thread sound comparison.
#include "app/App.h"
#include "app/AppCapture.h"
#include "app/AppPortable.h"
#include "app/FactoryCollections.h"
#include "model/ProjectFile.h"
#include "model/PortableProject.h"

#include <algorithm>
#include <cmath>
#include <set>

namespace twill {
namespace {
constexpr int kRecent = kFactoryRoleCount, kStars = kRecent + 1, kLocal = kStars + 1;
constexpr int kFirstBank = kLocal + 1;
constexpr char kFavorites[] = "voices.favorites", kRecently[] = "voices.recent";

std::string filter_name(int f) {
  if (f == kRecent) return "Recent";
  if (f == kStars) return "Favorites";
  if (f == kLocal) return "My presets";
  return factory_voice(0, f).role;
}

std::vector<std::string> keys(const std::string& s) {
  std::vector<std::string> out;
  for (size_t pos = 0; pos < s.size() && out.size() < 64;) {
    auto end = s.find('|', pos);
    out.push_back(s.substr(pos, end - pos));
    if (end == std::string::npos) break;
    pos = end + 1;
  }
  return out;
}

std::string update_list(const std::string& previous, const std::string& key, bool toggle) {
  auto list = keys(previous);
  auto it = std::find(list.begin(), list.end(), key);
  const bool found = it != list.end();
  if (found) list.erase(it);
  if (!toggle || !found) list.insert(list.begin(), key);
  std::string out;
  for (size_t i = 0; i < std::min<size_t>(list.size(), toggle ? 64 : 12); ++i)
    out += (i ? "|" : "") + list[i];
  return out;
}

std::string conflict(const Project& p, int index, const Track& to) {
  const auto params = automatable_params(to.instrument, to.sampler.mode == SamplerMode::Grain);
  const auto locks = lockable_params(to);
  const auto& mix = mix_automatable_params();
  auto has = [](const auto& v, ParamId id) { return std::find(v.begin(), v.end(), id) != v.end(); };
  std::set<std::string> reasons;
  for (const auto& clip : p.clips) if (clip.track == index) {
    for (const auto& lane : clip.lanes) if (!has(params, lane.param) && !has(mix, lane.param))
      reasons.insert("Lane: " + param_name(p.tracks[size_t(index)], lane.param));
    for (const auto& n : clip.notes)
      for (int i = 0; i < n.num_locks; ++i)
        if (!has(locks, n.locks[i].id)) reasons.insert("Lock: " + param_name(p.tracks[size_t(index)], n.locks[i].id));
  }
  std::string result;
  for (auto& r : reasons) result += (result.empty() ? "" : "; ") + r;
  return result;
}

int inferred_role(const Track& t) {
  const int found = factory_voice_index(t);
  if (found >= 0) return found % kFactoryRoleCount;
  if (is_kit(t)) return 0;
  for (int i = 1; i < kFactoryRoleCount; ++i) if (t.name == factory_voice(0,i).role) return i;
  return t.voices == 1 ? 1 : 2;
}
} // namespace

void App::open_collection_project(bool demo) {
  if (!session_prototype_ || p_.max_tracks() < kFactoryRoleCount) { message("Requires eight playable tracks", 3); return; }
  if (session_locked() || engine_->playing() || engine_->play_start_pending()) {
    message("Stop before opening a collection", 3); return;
  }
  if (!confirm_discard(demo ? "open the demo" : "start from this collection")) return;
  SessionFileLayout layout;
  Project next = factory_collection(collection_index_, demo, layout);
  if (next.tracks.size() != kFactoryRoleCount) { message("Collection unavailable"); return; }
  // Validate factory material before retiring the old project. No implicit fall-through to silence.
  std::set<std::string> seen;
  std::vector<uint8_t> data;
  size_t room = p_.sample_budget() ? p_.sample_budget() : kPortableMaxDecodedTotal;
  for (const auto& t : next.tracks) for (const auto& pad : t.sampler.kit) {
    if (pad.sample.empty() || !seen.insert(pad.sample).second) continue;
    PortableAudioInfo info;
    std::string why;
    if (!p_.read_file(pad.sample.c_str(), data) || !portable_inspect_audio(data, info, why) || info.pcm_bytes > room) {
      message("Unavailable collection sample: " + pad.sample, 4); return;
    }
    room -= size_t(info.pcm_bytes);
  }
  if (!tape_close_for_project()) return;
  close_inspector();
  replace_project(std::move(next), layout);
  show(demo ? View::Arrangement : View::Session);
  set_track(0);
  if (!demo) focus_session_slot(session_grid_.slot_key(0, 0));
  message(std::string(factory_collection_name(collection_index_)) + (demo ? " / demo: Start to play" : " / empty template"));
}

bool App::voice_current() const {
  const auto& v = voices_;
  if (v.track < 0 || track_ != v.track || track_ >= int(project_.tracks.size()) ||
      v.epoch != mix_project_generation_ || v.revision != history_.revision() ||
      view_ != View::Instrument || !inspector_open()) return false;
  const auto& t = project_.tracks[size_t(track_)];
  return t.mix_track_id == v.identity && t.mix_source_reset == v.reset;
}

void App::cancel_voice() {
  if (voices_.track < 0) return;
  voices_ = {};
  ++voice_ticket_;  // retry snapshot publication until the original or confirmed model wins
}

void App::open_collection_browser() {
  if (track_ < 0 || track_ >= int(project_.tracks.size()) || !has_sound_preset(project_.tracks[size_t(track_)])) {
    message("Choose a synth or sampler track"); return;
  }
  const auto take = engine_->session_take().status.load(std::memory_order_acquire);
  if (take > SessionTake::Idle && take < SessionTake::Ready) {
    message("Finish the Arrangement take before comparing sounds", 4); return;
  }
  if (portable_busy() || capture_saving() || (capture_ && capture_->take) || tape_drop_pending() ||
      tape_arm_pending_ || sampling_ || recording_ || !pick_.path.empty() || session_loop_exporting()) {
    message("Finish recording, loading or saving before comparing sounds", 4); return;
  }
  const Track& t = project_.tracks[size_t(track_)];
  auto choice = [this]() -> const VoiceChoice* {
    const auto& v = voices_;
    return v.visible.empty() ? nullptr : &v.choices[size_t(v.visible[size_t(v.cursor)])];
  };
  auto blank = [] { return std::string(); };
  std::vector<InspectorField> f;
  f.push_back({"Group", [this] { return voices_.filter >= kFirstBank
        ? voices_.banks[size_t(voices_.filter - kFirstBank)] : filter_name(voices_.filter); },
    [this](int dir, bool) { filter_voices(dir); }});
  f.push_back({"Try", [this, choice] {
    auto* q = choice();
    if (!q) return std::string("Empty");
    const auto stars = keys(setting(kFavorites));
    return (std::find(stars.begin(), stars.end(), q->key) == stars.end() ? "" : "* ") + q->name;
  }, [this](int dir, bool) { preview_voice(dir); }, [this] { accept_voice(); }});
  f.push_back({"Set", [choice] {
    auto* q = choice(); return std::string(!q ? "-" : q->bank >= 0 ? "Atlas" : q->id < 0 ? "User" : factory_collection_name(q->id / kFactoryRoleCount));
  }, nullptr});
  // The Session cursor and the edited track intentionally need not follow one another.
  const auto route = [this] {
    const int col = session_grid_.column_for_track(project_.tracks[size_t(track_)].session_id);
    return col >= 0 && engine_->session_mode() ? engine_->session_state(col) : Engine::SessionState{};
  };
  f.push_back({"Source", [this, route] {
    if (!engine_->playing()) return std::string("Y: preview note");
    const auto state = route();
    if (state.muted) return std::string("Session STOP");
    if (state.active >= 0) return std::string("Scene ") + std::to_string(state.active + 1);
    return std::string(project_.tracks[size_t(track_)].arrangement.empty() ? "No backing clip" : "Arrangement");
  }, nullptr});
  f.push_back({"Kept", [this] { return voices_.confirmed; }, nullptr});
  f.push_back({"Timing", [this] {
    if (!voices_.projection) return std::string("-");
    return std::to_string(project_.tracks[size_t(track_)].timing_ms) + " -> " +
           std::to_string(voices_.projection->timing_ms) + " ms";
  }, nullptr});
  f.push_back({"State", [this, route] {
    if (!voices_.error.empty()) return voices_.error;
    if (!voices_.projection) return std::string("-");
    if (!audio_ok_) return std::string("No audio");
    if (voice_ticket_ != synced_voice_ticket_ || engine_->playing_revision() < snapshot_counter_) return std::string("Pending");
    if (!engine_->playing()) return std::string("Preview only");
    const auto state = route();
    if (state.muted) return std::string("Track stopped");
    if (state.active < 0 && project_.tracks[size_t(track_)].arrangement.empty()) return std::string("Stop for Y note");
    return std::string("Live preview");
  }, nullptr});
  f.push_back({"Up / Down: group", blank, nullptr});
  f.push_back({"Left / Right: sound", blank, nullptr});
  f.push_back({"X: favorite    Y: note when stopped", blank, nullptr, [this] { toggle_voice_favorite(); }});
  f.push_back({"A: keep    B: cancel", blank, nullptr, [this] { accept_voice(); }});
  open_inspector("Sounds", std::move(f), "T" + std::to_string(track_ + 1) + " / " + filter_name(inferred_role(t)));
  select_inspector_row(1);
  auto& v = voices_;
  v.track = track_; v.epoch = mix_project_generation_; v.revision = history_.revision();
  v.identity = t.mix_track_id; v.reset = t.mix_source_reset;
  const int current = factory_voice_index(t);
  v.confirmed = current < 0 ? sound_name(t) : factory_voice(current / kFactoryRoleCount, current % kFactoryRoleCount).name;
  v.filter = inferred_role(t);
  for (int set = 0; set < kFactoryCollectionCount; ++set) for (int role = 0; role < kFactoryRoleCount; ++role) {
    if ((role == 0) != is_kit(t)) continue;
    const auto& voice = factory_voice(set, role);
    v.choices.push_back({set * kFactoryRoleCount + role, voice.id, voice.name, {}});
  }
  const std::string dir = is_kit(t) ? kKitsFolder : kSoundsFolder;
  const std::string ext = is_kit(t) ? ".twillkit" : ".twillsound";
  std::vector<Platform::DirEntry> files;
  p_.list_dir(dir.c_str(), files);
  for (const auto& file : files) {
    if (v.choices.size() >= 128) break;
    const auto& n = file.name;
    if (file.is_dir || n.size() <= ext.size() || n.compare(n.size()-ext.size(), ext.size(), ext) ||
        n.find_first_of("|/\\\r\n") != std::string::npos) continue;
    const auto path = dir + "/" + n;
    v.choices.push_back({-1, "user:" + path, n.substr(0, n.size()-ext.size()), path});
  }
  // Keep expansion banks separate from the capped user list. Multi requires
  // asynchronous loading, so it remains in the regular instrument menu.
  for (const auto& group : atlas_banks(is_kit(t))) {
    if (group == "27 Multi") continue;
    const auto folder = dir + "/Atlas/" + group;
    files.clear();
    if (!p_.list_dir(folder.c_str(), files)) continue;
    const int bank = int(v.banks.size());
    const auto before = v.choices.size();
    for (const auto& file : files) {
      const auto& n = file.name;
      if (file.is_dir || n.size() <= ext.size() || n.compare(n.size()-ext.size(), ext.size(), ext) ||
          n.find_first_of("|/\\\r\n") != std::string::npos) continue;
      const auto path = folder + "/" + n;
      v.choices.push_back({-1, "user:" + path, n.substr(0, n.size()-ext.size()), path, bank});
    }
    if (v.choices.size() > before) v.banks.push_back(group);
  }
  filter_voices(0);
  input_.consume_held();
}

void App::filter_voices(int dir) {
  auto& v = voices_;
  if (!voice_current()) { close_inspector(); return; }
  do {
    const int count = kFirstBank + int(v.banks.size());
    v.filter = (v.filter + count + dir) % count;
  } while (dir && v.filter < kFactoryRoleCount && (v.filter == 0) != is_kit(project_.tracks[size_t(track_)]));
  v.visible.clear(); v.cursor = 0;
  if (v.filter == kStars || v.filter == kRecent) {
    for (const auto& key : keys(setting(v.filter == kStars ? kFavorites : kRecently)))
      for (int i = 0; i < int(v.choices.size()); ++i)
        if (v.choices[size_t(i)].key == key) v.visible.push_back(i);
  } else {
    for (int i = 0; i < int(v.choices.size()); ++i) {
      const int id = v.choices[size_t(i)].id;
      const int bank = v.choices[size_t(i)].bank;
      const int group = bank >= 0 ? kFirstBank + bank : id < 0 ? kLocal : id % kFactoryRoleCount;
      if (group == v.filter) v.visible.push_back(i);
    }
  }
  preview_voice(0);
}

void App::preview_voice(int dir) {
  if (!voice_current()) { close_inspector(); return; }
  auto& v = voices_;
  ++voice_ticket_;
  v.pending_assets.clear(); v.projection.reset(); v.ping = false; v.error.clear();
  invalidate_all();
  const int n = int(v.visible.size());
  if (!n) return;
  v.cursor = (v.cursor + dir + n) % n;
  const auto& choice = v.choices[size_t(v.visible[size_t(v.cursor)])];
  Track source;
  // One complete selection at a time, on the UI thread. No detached loader or stale result.
  if (choice.id >= 0) source = factory_voice_track(choice.id / kFactoryRoleCount, choice.id % kFactoryRoleCount);
  else {
    std::vector<uint8_t> bytes;
    if (!p_.read_file(choice.path.c_str(), bytes) || bytes.size() > 1024 * 1024 ||
        !load_sound(bytes.data(), bytes.size(), source, v.error)) {
      v.error = "Unreadable preset"; return;
    }
  }
  const Track& old = project_.tracks[size_t(track_)];
  if (!has_sound_preset(source) || is_kit(source) != is_kit(old) || uses_portable_assets(source) ||
      !source.sampler.preset.empty() || source.sampler.mode == SamplerMode::Multi) {
    v.error = "Use original loader"; return;
  }
  Track next = old;
  copy_sound(source, next);
  v.error = conflict(project_, track_, next);
  if (!v.error.empty()) { message(v.error, 4); return; }
  std::map<std::string, std::string> resolved;
  auto bind = [&](std::string& path) {
    if (path.empty()) return true;
    if (path.front() == '/' || path.find("..") != std::string::npos) { v.error = "External sample"; return false; }
    const auto existing = resolved.find(path);
    if (existing != resolved.end()) { path = existing->second; return true; }
    if (portable_->leaf.empty() && !samples_.count(sample_key(path))) {
      PortableAudioInfo info;
      std::vector<uint8_t> bytes;
      const size_t room = p_.sample_budget() ? p_.sample_budget() : kPortableMaxDecodedTotal;
      if (!p_.read_file(path.c_str(), bytes) || !portable_inspect_audio(bytes, info, v.error) ||
          info.pcm_bytes > room - std::min(room, loaded_sample_bytes())) {
        v.error = "Missing, invalid or large sample"; return false;
      }
    }
    std::string logical;
    auto data = pick_sample_source(path, logical, v.error, false);
    if (!data) return false;
    resolved[path] = logical;
    if (reserved_asset(logical)) v.pending_assets[logical] = path;
    path = logical;
    return true;
  };
  if (!bind(next.sampler.sample)) return;
  for (auto& pad : next.sampler.kit) if (!bind(pad.sample)) return;
  if (next.instrument == InstrumentType::Sampler && !is_kit(next) && next.sampler.sample.empty()) {
    v.error = "No sample"; return;
  }
  v.projection = std::move(next);
  v.waiting = true;
  v.ping = !engine_->playing();
}

void App::toggle_voice_favorite() {
  const auto& v = voices_;
  if (v.visible.empty()) return;
  const auto& key = v.choices[size_t(v.visible[size_t(v.cursor)])].key;
  set_setting(kFavorites, update_list(setting(kFavorites), key, true));
  invalidate_all();
}

void App::accept_voice() {
  if (!voice_current()) { close_inspector(); return; }
  const auto& v = voices_;
  if (!v.projection || v.visible.empty()) { message(v.error.empty() ? "No candidate" : v.error, 4); return; }
  if (portable_busy() || !pick_.path.empty() || recording_ || sampling_ || session_loop_exporting()) {
    message("Finish the current operation first"); return;
  }
  if (voice_ticket_ != synced_voice_ticket_ || (audio_ok_ && engine_->playing_revision() < snapshot_counter_)) { message("Waiting for preview"); return; }
  const auto& choice = v.choices[size_t(v.visible[size_t(v.cursor)])];
  if (!(*v.projection == project_.tracks[size_t(track_)])) {
    history_.change_track(track_, *v.projection);
    if (!(*v.projection == project_.tracks[size_t(track_)])) { message("Sound edit rejected"); return; }
    for (const auto& asset : v.pending_assets)
      if (!portable_->origins.count(asset.first)) portable_->imports.emplace(asset.first, asset.second);
  }
  set_setting(kRecently, update_list(setting(kRecently), choice.key, false));
  message("Kept " + choice.name);
  close_inspector();
}

void App::voice_input() {
  auto& in = input_;
  if (!voice_current() || in.pressed(kB)) { close_inspector(); return; }
  if (in.pressed(kX)) { toggle_voice_favorite(); return; }
  if (in.pressed(kA)) { accept_voice(); return; }
  if (in.pressed(kY)) { audition_voice(); return; }
  if (in.pressed_or_repeat(kUp | kDown)) filter_voices(in.pressed_or_repeat(kUp) ? -1 : 1);
  else if (in.pressed_or_repeat(kLeft | kRight)) preview_voice(in.pressed_or_repeat(kLeft) ? -1 : 1);
}

void App::audition_voice() {
  auto& v = voices_;
  if (!v.projection || !audio_ok_) return;
  if (engine_->playing()) { message("Stop playback to preview a single note", 3); return; }
  v.ping = true;
}

void App::update_voice_browser() {
  auto& v = voices_;
  if (!v.projection || (!v.waiting && !v.ping) || synced_voice_ticket_ != voice_ticket_ ||
      engine_->playing_revision() < snapshot_counter_) return;
  v.waiting = false;
  invalidate_all();
  if (!v.ping) return;
  v.ping = false;
  if (engine_->playing() || !audio_ok_) return;
  auto mix = mix_input_target(track_);
  // The preview has this track's routing and identity, but not necessarily its old instrument.
  const Track& next = *v.projection;
  mix.instrument = next.instrument;
  int pitch = is_kit(next) ? kKitFirstNote : next.instrument == InstrumentType::Sampler ? next.sampler.root : 60;
  for (const auto& clip : project_.clips) if (clip.track == track_) {
    auto it = std::find_if(clip.notes.begin(), clip.notes.end(), [](const Note& n) { return n.enabled && n.velocity; });
    if (it != clip.notes.end()) { pitch = it->pitch; break; }
  }
  if (is_kit(next) && (pitch < kKitFirstNote || pitch >= kKitFirstNote + kKitSlots)) pitch = kKitFirstNote;
  if (next.instrument == InstrumentType::Sampler && next.sampler.mode == SamplerMode::Slice &&
      (pitch < next.sampler.root || pitch >= next.sampler.root + next.sampler.slices)) pitch = next.sampler.root;
  engine_->audition(track_, uint8_t(std::clamp(pitch, 0, 127)), .36f, mix);
}

int App::play_voice_index(const Track& t) {
  if (voice_preset_track_ != t.mix_track_id || voice_preset_revision_ != history_.revision()) {
    voice_preset_track_ = t.mix_track_id;
    voice_preset_revision_ = history_.revision();
    voice_preset_for_play_ = factory_voice_index(t);
  }
  return voice_preset_for_play_;
}

// These controls edit the existing native parameter, not a second set of stored macro values.
// A sound without collection metadata keeps its own native parameter labels and ranges.
void App::open_voice_macros() {
  if (track_ < 0 || track_ >= int(project_.tracks.size())) return;
  const Track& t = project_.tracks[size_t(track_)];
  if (t.instrument != InstrumentType::Macro && t.instrument != InstrumentType::Sampler) {
    message("Choose a synth or sampler"); return;
  }
  const int id = factory_voice_index(t);
  const auto* voice = id < 0 ? nullptr : &factory_voice(id / kFactoryRoleCount, id % kFactoryRoleCount);
  const auto identity = t.mix_track_id;
  const int index = track_;
  std::vector<InspectorField> fields;
  for (int i = 0; i < kMatrixMacros; ++i) {
    if (t.matrix.mask() & (1u << (MMacro1 + i))) {
      auto set = [this, index, identity, i](int dir, bool coarse) {
        if (track_ != index || index >= int(project_.tracks.size()) ||
            project_.tracks[index].mix_track_id != identity) {
          close_inspector();
          return;
        }
        auto tr = project_.tracks[index];
        auto& v = tr.matrix.macro[size_t(i)];
        v = dir ? std::clamp(v + dir * (coarse ? .2f : .05f), -1.f, 1.f) : 0;
        history_.change_track(index, tr);
        if (!engine_->playing()) {
          sync_engine();
          listen(index);
        }
      };
      fields.push_back({"M" + std::to_string(i + 1) + " " + t.matrix.names[size_t(i)],
                        [this, index, i] {
                          if (index < 0 || index >= int(project_.tracks.size())) return std::string("-");
                          return std::to_string(int(std::round(project_.tracks[size_t(index)].matrix.macro[size_t(i)] * 100))) +
                                 "%";
                        },
                        set, [set] { set(0, false); }});
      std::string targets;
      for (const auto& r : t.matrix.routes) {
        if (r.source != MMacro1 + i || r.bypass) continue;
        std::string dn = r.dest == MXMix ? "Main/Aux"
                       : r.dest == MXRate ? "LFO1 rate"
                       : r.dest == MXDepth ? "LFO1 depth"
                       : r.dest == MXSpray ? "Spray"
                       : r.dest == MXScatter ? "Scatter"
                       : r.dest == MXSpread ? "Spread"
                       : param_name(t, ParamId(r.dest));
        if (!targets.empty()) targets += ", ";
        targets += dn;
      }
      if (!targets.empty())
        fields.push_back({"Drives: " + targets, [] { return std::string(); }, nullptr, nullptr, true});
      continue;
    }
    if (i >= 2) continue;
    const auto target = i ? PerformanceTarget::Macro2 : PerformanceTarget::Macro1;
    const auto param = performance_macro_param(t.instrument, target);
    const std::string label = voice ? (i ? voice->macro2 : voice->macro1) : param_name(t, param);
    const float range = voice ? (i ? voice->range2 : voice->range1) : .25f;
    float center = project_.track_param(index, param);
    if (voice) {
      const Track original = factory_voice_track(id / kFactoryRoleCount, id % kFactoryRoleCount);
      center = original.instrument == InstrumentType::Macro ? original.macro.get(param) : original.tone.get(param);
    }
    auto change = [this, identity, index, param, center, range](int dir, bool coarse) {
      if (track_ != index || index >= int(project_.tracks.size()) ||
          project_.tracks[size_t(index)].mix_track_id != identity) { close_inspector(); return; }
      const float value = project_.track_param(index, param);
      float x = std::clamp((value - center) / range, -1.f, 1.f);
      x = std::copysign(std::sqrt(std::abs(x)), x);
      x = dir ? std::clamp(x + dir * (coarse ? .25f : .05f), -1.f, 1.f) : 0.f;
      const float next = std::clamp(center + range * x * std::abs(x), 0.f, 1.f);
      if (value != next) history_.set_track_param(index, param, next);
      if (!engine_->playing()) { sync_engine(); listen(index); }
    };
    fields.push_back({"M" + std::to_string(i+1) + " " + label,
      [this, index, param] {
        if (index >= int(project_.tracks.size())) return std::string("-");
        return format_track_param(project_.tracks[size_t(index)], param, project_.track_param(index, param));
      }, change, [change] { change(0, false); }});
    fields.push_back({"Lane: " + param_name(t, performance_param(target)), [] { return std::string(); }, nullptr, nullptr, true});
  }
  fields.push_back({"L/R: set    A: center", [] { return std::string(); }, nullptr, nullptr, true});
  fields.push_back({"PLAY: sticks  L1+R1: lock macros", [] { return std::string(); }, nullptr, nullptr, true});
  fields.push_back({"REC: Macro 1 / Macro 2 lanes", [] { return std::string(); }, nullptr, nullptr, true});
  open_inspector("Sound macros", std::move(fields), "B: close");
}
}  // namespace twill
