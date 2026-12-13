// Portable project operations use a single non-audio worker, immutable resources and explicit
// activation on the control thread. Normal projects still use their original save/load path.
#include "app/App.h"
#include "app/AppPortable.h"
#include "app/CaptureFile.h"
#include "model/ProjectFile.h"

#include <algorithm>
#include <set>

namespace twill {
namespace {

using Audio = std::shared_ptr<const SampleData>;
bool fail(std::string& error, const std::string& reason) { error = reason; return false; }
size_t pcm_room(size_t budget, size_t used) {
  return budget ? (used < budget ? std::min(kPortableMaxDecodedTotal, budget - used) : 0) : kPortableMaxDecodedTotal;
}
std::string token_for(const std::vector<uint8_t>& data, const PortableAudioInfo& info) {
  return "assets/" + portable_sha256(data.data(), data.size()) + "." + info.extension;
}
// Store independently verifies physical integrity. Verify the *actual* playback representation,
// not just whether the old permissive decoder produced some nonempty audio.
Audio decode_checked(const std::vector<uint8_t>& data, const std::string& token,
                     const PortableAudioInfo& info, std::string& error) {
  Audio audio = decode_sample(data.data(), data.size(), token.substr(7), error);
  if (!audio || audio->frames <= 0 || audio->bytes() != info.pcm_bytes ||
      audio->source_rate != int(info.rate) || audio->source_channels != int(std::min(info.channels, 2u)) ||
      uint64_t(audio->frames) * uint64_t(audio->channels) * 2 != info.pcm_bytes) {
    if (error.empty()) error = "Incomplete decoded audio: " + token;
    return {};
  }
  return audio;
}
bool admit(AppPortableJob& j, const std::string& token, const std::vector<uint8_t>& data,
           const PortableAudioInfo& info, size_t& total, std::string& error) {
  if (j.cancelled.load()) return fail(error, "Open cancelled");
  if (j.decoded.count(token)) return true;
  if (info.pcm_bytes > kPortableMaxDecodedTotal - total) return fail(error, "Decoded project exceeds the portable limit");
  total += size_t(info.pcm_bytes);
  // An editable project's known SHA can reuse its already verified PCM after a manual save.
  // A different project is always decoded and validated in its own context.
  auto existing = j.verified.find(token);
  if (existing != j.verified.end()) { j.decoded.emplace(token, existing->second); return true; }
  if (info.pcm_bytes > j.pcm_room - j.new_pcm) return fail(error, "Not enough sample memory to keep the active song safe");
  auto sample = decode_checked(data, token, info, error);
  if (!sample) return false;
  j.new_pcm += size_t(info.pcm_bytes);
  j.decoded.emplace(token, std::move(sample));
  return true;
}
std::string initial_leaf(std::string s) {
  for (char& c : s)
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
          c == '_' || c == '-' || c == ' ')) c = '_';
  if (s.size() > 26) s.resize(26);
  while (!s.empty() && s.back() == ' ') s.pop_back();
  return portable_leaf(s) ? s : "Untitled";
}

}  // namespace

bool reserved_asset(const std::string& path) { return path == "assets" || path.rfind("assets/", 0) == 0; }

bool uses_portable_assets(const Track& t) {
  if (reserved_asset(t.sampler.sample) || reserved_asset(t.sampler.preset)) return true;
  for (const auto& slot : t.sampler.kit) if (reserved_asset(slot.sample)) return true;
  return false;
}
bool uses_portable_assets(const Project& p) {
  return std::any_of(p.tracks.begin(), p.tracks.end(), [](const Track& t) { return uses_portable_assets(t); });
}

void AppPortableJob::launch() {
  thread = std::thread([this] {
    if (kind == Save) save();
    else if (read(previous, error)) ok = true;
    else if (!previous && !cancelled.load()) {
      head_error = error;
      error.clear();
      if (read(true, error)) { ok = true; recovery_offer = true; previous = true; }
      else error = "Current: " + head_error + ". Previous: " + error;
    }
    done.store(true);
  });
}

bool AppPortableJob::read(bool last, std::string& why) {
  if (cancelled.load()) return fail(why, "Open cancelled");
  // Even if HEAD failed after decoding one asset, never inherit its PCM/metadata into LAST_GOOD.
  decoded.clear(); new_pcm = 0;
  PortableBundle b;
  if (!portable_open(root, leaf, last, b, why)) return false;
  Project parsed;
  SessionFileLayout session;
  if (!portable_check_song(b.song, b.manifest, parsed, session, why) || parsed.tracks.empty()) return false;
  size_t total = 0;
  for (const auto& blob : b.blobs) {
    PortableAudioInfo info;
    if (!portable_inspect_audio(blob.bytes, info, why) || !admit(*this, blob.token, blob.bytes, info, total, why)) return false;
  }
  project = std::move(parsed); layout = std::move(session); generation = b.manifest.generation;
  return !cancelled.load();
}

void AppPortableJob::save() {
  std::vector<PortableReference> refs;
  if (!portable_references(project, refs, error)) return;
  PortableBundle b;
  size_t raw = 0, pcm = 0;
  std::set<std::string> added;
  for (const auto& ref : refs) {
    if (rewrites.count(ref.path)) continue;
    std::string bound;
    if (reserved_asset(ref.path)) bound = ref.path;
    else if (auto old = aliases.find(ref.path); old != aliases.end()) bound = old->second;
    std::vector<uint8_t> data;
    if (!bound.empty()) {
      const auto origin = origins.find(bound);
      const auto imported = imports.find(bound);
      if (origin == origins.end() && imported == imports.end()) { error = "Unresolved project asset: " + bound; return; }
      if (added.count(bound)) { rewrites.emplace(ref.path, bound); continue; }
      if (origin != origins.end()) {
        if (!portable_read_asset(root, origin->second, bound, data, error)) return;  // never try a source on failure
      } else if (!portable_read_source(root, imported->second, data, error)) return;
    } else {
      std::string relative = ref.path;
      // Some explicit browser selections store an absolute path. Strip only this platform's
      // own data prefix; the fd walker still validates each resulting component under samples/.
      if (!data_dir.empty() && data_dir.back() == '/' && relative.compare(0, data_dir.size(), data_dir) == 0)
        relative.erase(0, data_dir.size());
      if (!portable_read_source(root, relative, data, error)) {
        error = "Track " + std::to_string(ref.track + 1) + ": " + error; return;
      }
    }
    PortableAudioInfo info;
    if (!portable_inspect_audio(data, info, error)) return;
    const std::string token = token_for(data, info);
    if (!bound.empty() && bound != token) { error = "Project asset changed: " + bound; return; }
    rewrites.emplace(ref.path, token);
    if (!added.insert(token).second) continue;
    if (data.size() > kPortableMaxAssetTotal - raw) { error = "Project exceeds the portable asset limit"; return; }
    raw += data.size();
    if (!admit(*this, token, data, info, pcm, error)) return;
    b.manifest.assets.push_back({token, static_cast<uint64_t>(data.size())});
    b.blobs.push_back({token, std::move(data)});
  }
  Project exported;
  if (!portable_rewrite(project, rewrites, exported, error)) return;
  b.song = save_project(exported, with_layout ? &layout : nullptr);
  if (b.song.empty() || b.song.size() > kPortableMaxSongBytes) { error = "Invalid or oversized song; check its scenes"; return; }
  b.manifest.song_bytes = b.song.size(); b.manifest.song_sha256 = portable_sha256(b.song.data(), b.song.size());
  std::vector<uint8_t> manifest;
  if (!portable_encode_manifest(b.manifest, manifest, error)) return;
  Project check; SessionFileLayout check_layout;
  if (!portable_check_song(b.song, b.manifest, check, check_layout, error)) return;
  generation = b.manifest.generation;
  commit_result = portable_commit(root, leaf, expected_head, b, error);
  ok = commit_result == PortableCommit::Saved;
}

std::string App::scope_prefix() const { return std::to_string(portable_->scope) + ":"; }
std::string App::sample_key(const std::string& logical) const {
  const auto it = portable_->aliases.find(logical);
  return scope_prefix() + (it == portable_->aliases.end() ? logical : it->second);
}

void App::reset_resource_scope() {
  auto& p = *portable_;
  ++p.scope; p.leaf.clear(); p.generation.clear(); p.import_block.clear(); p.aliases.clear(); p.origins.clear(); p.imports.clear();
  p.saved_song.clear(); p.read_only = p.uncertain = p.protect_autosave = false;
  load_queue_.clear(); pick_ = {};
  multisamples_.clear(); multisample_errors_.clear(); multisample_missing_.clear(); sample_errors_.clear();
  // Old raw SampleData pointers may still be in a submitted snapshot. Keep their scoped owners
  // in samples_ until the existing playing_revision/callback grace period retires them.
  ++loads_done_;
}

std::shared_ptr<const SampleData> App::rehydrate_portable(const std::string& token, std::string& error) {
  auto origin = portable_->origins.find(token);
  // A deep Undo can bring an evicted sample back. A committed object is EXCLUSIVELY
  // resolved in its container. Only pre-commit explicit imports may use their chosen source
  // with a matching digest; no arbitrary path or alternative source is tried on failure.
  std::vector<uint8_t> bytes;
  PortableAudioInfo info;
  if (origin != portable_->origins.end()) {
    if (!portable_read_asset(p_.portable_root_fd(), origin->second, token, bytes, error)) return {};
  } else {
    const auto imported = portable_->imports.find(token);
    if (imported == portable_->imports.end()) { error = "Asset is not in the active project: " + token; return {}; }
    if (!portable_read_source(p_.portable_root_fd(), imported->second, bytes, error)) return {};
  }
  if (!portable_inspect_audio(bytes, info, error)) return {};
  if (token_for(bytes, info) != token) { error = "Chosen source changed before it was saved"; return {}; }
  if (info.pcm_bytes > pcm_room(p_.sample_budget(), loaded_sample_bytes())) {
    error = "Not enough memory for this project asset"; return {};
  }
  return decode_checked(bytes, token, info, error);
}

std::shared_ptr<const SampleData> App::pick_sample_source(const std::string& path, std::string& logical, std::string& error, bool keep) {
  if (portable_->leaf.empty()) { logical = path; return load_sample(path, &error); }
  std::string relative = path;
  const std::string root = p_.data_dir();
  if (!root.empty() && root.back() == '/' && relative.compare(0, root.size(), root) == 0) relative.erase(0, root.size());
  PortableAudioInfo info;
  std::vector<uint8_t> bytes;
  if (!portable_read_source(p_.portable_root_fd(), relative, bytes, error) ||
      !portable_inspect_audio(bytes, info, error)) return {};
  const auto token = token_for(bytes, info);
  const auto key = scope_prefix() + token;
  auto found = samples_.find(key);
  if (found == samples_.end()) {
    if (info.pcm_bytes > pcm_room(p_.sample_budget(), loaded_sample_bytes())) { error = "Not enough memory for this sample"; return {}; }
    auto decoded = decode_checked(bytes, token, info, error);
    if (!decoded) return {};
    found = samples_.emplace(key, std::move(decoded)).first;
  }
  logical = token;
  if (keep && !portable_->origins.count(token)) portable_->imports[token] = std::move(relative);
  return found->second;
}

bool App::publish_rendered_sample(const std::vector<uint8_t>& wav, const std::string& base,
                                  std::string& logical, std::string& path, std::string& error,
                                  uint64_t extra_resident_bytes) {
  // Prepare the exact bytes and PCM before making the WAV visible. Ordinary refusal leaves no
  // orphan export, cache entry or portable import, even when decoding or budgeting fails.
  const bool portable = !portable_->leaf.empty();
  PortableAudioInfo info;
  if (!portable_inspect_audio(wav, info, error)) return false;
  if (info.rate != kCaptureFileRate || info.channels != 2 || info.frames > kCaptureFileMaxFrames)
    return fail(error, "Rendered sample must be stereo at 48 kHz and no longer than 30 seconds");
  const auto token = token_for(wav, info);
  Audio sample;
  if (portable) {
    const auto known = samples_.find(scope_prefix() + token);
    if (known != samples_.end()) sample = known->second;
  }
  if (!sample) {
    // The source WAV, both float buffers in decode_sample, then its retained 16-bit PCM.
    const auto bytes = wav.size() + info.frames * info.channels * sizeof(float) * 2 + info.pcm_bytes + (1u << 20);
    if (!capture_has_memory(bytes + extra_resident_bytes) ||
        (portable && info.pcm_bytes > pcm_room(p_.sample_budget(), loaded_sample_bytes())))
      return fail(error, "Not enough sample memory for this take");
    sample = decode_checked(wav, token, info, error);
    if (!sample) return false;
  }
  // A digest suffix prevents a different take from reusing a missing old path (or its cached PCM).
  // Like ordinary recordings, repeated names still use the writer's create-only increment.
  const auto result = publish_recorded_wav(p_.portable_root_fd(), base.substr(0, 31) + " " + token.substr(7, 16),
                                           wav, path, error);
  if (result != CapturePublish::Saved) {
    if (result == CapturePublish::Uncertain && !path.empty()) error += " (" + path + ")";
    return false;
  }
  logical = portable ? token : path;
  samples_.emplace(sample_key(logical), std::move(sample));
  sample_errors_.erase(logical);
  if (portable && !portable_->origins.count(logical)) portable_->imports[logical] = path;
  return true;
}

std::string App::portable_project_name() const { return portable_->leaf; }
bool App::portable_busy() const { return bool(portable_->job); }

bool App::begin_portable_save(const std::string& leaf, bool copy, bool exit_after_save, bool detached) {
  auto& p = *portable_;
  if (portable_busy()) { message("A portable operation is still running"); return false; }
  if (p_.portable_root_fd() < 0) { message("Portable storage is unavailable here"); return false; }
  if (!p.import_block.empty()) { show_notice("Source cannot be made portable", p.import_block); return false; }
  if (!portable_leaf(leaf)) { message("Use a different portable name (letters, digits, spaces, - or _)"); return false; }
  if (!copy && (p.read_only || p.uncertain || p.leaf != leaf || p.generation.empty())) {
    show_notice("Cannot replace current version", "Use Save portable copy, or reopen the verified current version."); return false;
  }
  // Reject unsupported Multi or plug-in references before any background write.
  std::vector<PortableReference> refs;
  std::string why;
  if (!portable_references(project_, refs, why)) {
    show_notice("Not portable", why + ". Original retained. Use Drafts > Save a copy for a local project.");
    return false;
  }
  auto j = std::make_shared<AppPortableJob>();
  j->scope = p.scope; j->root = p_.portable_root_fd(); j->data_dir = p_.data_dir(); j->leaf = leaf;
  j->exit_after_save = exit_after_save;
  j->edit_revision = history_.revision();
  j->session_generation = session_grid_.generation;
  j->detached_copy = copy && detached && !exit_after_save;
  j->layout = current_file_layout(); j->with_layout = session_prototype_ || file_had_session_;
  Draft cursor;
  remember_position(cursor);
  j->cursor_track = cursor.track;
  j->cursor_row = cursor.row;
  j->cursor_session = cursor.session;
  j->captured_song = save_project(project_, j->with_layout ? &j->layout : nullptr);
  if (j->captured_song.empty() || j->captured_song.size() > kPortableMaxSongBytes) {
    show_notice("Portable copy not saved", valid_mix_routing(project_) && valid_insert_fx(project_)
        ? "Invalid or oversized song. Check that every Song scene exists."
        : "Invalid group routing or insert settings. The previous version was kept."); return false;
  }
  j->project = project_; j->aliases = p.aliases; j->origins = p.origins; j->imports = p.imports;
  auto remember = [&](const auto& sources) {
    for (const auto& entry : sources) {
      auto sample = samples_.find(scope_prefix() + entry.first);
      if (sample != samples_.end()) j->verified.emplace(entry.first, sample->second);
    }
  };
  remember(p.origins); remember(p.imports);
  if (!copy) j->expected_head = p.generation;
  j->pcm_room = pcm_room(p_.sample_budget(), loaded_sample_bytes());
  if (!j->detached_copy) p.last_saved = false;
  p.job = j;
  message(exit_after_save ? "Saving before exit..." :
          j->detached_copy ? "Exporting an editable copy..." : "Saving portable project...");
  j->launch(); return true;
}
bool App::save_portable_copy(const std::string& leaf) { return begin_portable_save(leaf, true); }

bool App::open_portable_project(const std::string& leaf, bool previous) {
  if (!draft_can_switch()) return false;
  if (p_.portable_root_fd() < 0 || !portable_leaf(leaf)) { message("Portable project unavailable"); return false; }
  auto j = std::make_shared<AppPortableJob>();
  j->kind = AppPortableJob::Open; j->scope = portable_->scope; j->leaf = leaf; j->previous = previous;
  j->root = p_.portable_root_fd(); j->captured_song = song_bytes();
  j->edit_revision = history_.revision(); j->transport = transport_changes_; j->session_generation = session_grid_.generation;
  j->pcm_room = pcm_room(p_.sample_budget(), loaded_sample_bytes()); portable_->job = j;
  message("Checking portable project...");
  j->launch(); return true;
}
void App::cancel_portable_open() {
  if (portable_->job && portable_->job->kind == AppPortableJob::Open) {
    portable_->job->cancelled.store(true); message("Open cancelled; current project kept");
  }
}
void App::install_portable_resources(const AppPortableJob& j) {
  auto& p = *portable_;
  if (p.leaf != j.leaf) {
    // A delayed legacy preset picker cannot publish into a newly associated container.
    p.loader_scope = 0; load_queue_.clear(); pick_ = {};
  }
  p.leaf = j.leaf; p.generation = j.generation; p.read_only = j.previous; p.uncertain = false;
  for (const auto& item : j.rewrites) if (item.first != item.second) p.aliases[item.first] = item.second;
  for (const auto& item : j.decoded) {
    p.origins[item.first] = j.leaf; p.imports.erase(item.first);
    // Same digest, same logical project: keep the original pointer if a voice is using it.
    samples_.emplace(scope_prefix() + item.first, item.second);
  }
  sample_errors_.clear(); ++loads_done_;
}

void App::accept_portable_open(const std::shared_ptr<AppPortableJob>& j) {
  if (!draft_can_switch()) return;
  if (!j->previous && !j->draft_version.empty() && j->draft_version != j->generation) {
    show_notice("Draft has changed", "Use Open portable to review the latest version. Current project kept.");
    return;
  }
  if (portable_->scope != j->scope || j->edit_revision != history_.revision() ||
      j->transport != transport_changes_ || j->session_generation != session_grid_.generation ||
      j->captured_song != song_bytes() || j->new_pcm > pcm_room(p_.sample_budget(), loaded_sample_bytes())) {
    show_notice("Open cancelled", "The active project or available memory changed. Your current song was kept."); return;
  }
  if (!tape_close_for_project()) return;
  close_inspector();
  replace_project(std::move(j->project), j->layout, j.get());
  portable_->saved_song = song_bytes();
  Draft selected;
  selected.track = j->cursor_track;
  selected.row = j->cursor_row;
  selected.session = j->cursor_session;
  // LAST_GOOD may have different tracks from the requested HEAD.
  const bool matched = !j->previous && j->resume_draft && j->draft_version == j->generation;
  remember_draft('P', j->leaf, j->generation, true, j->previous, j->resume_draft, matched ? &selected : nullptr);
  message(j->previous ? "Previous version opened. Save portable copy to keep edits." :
                        "Portable project opened. Use Save; no global autosave.", 5);
}
void App::pump_portable() {
  if (!portable_->job || !portable_->job->done.load()) return;
  auto j = std::move(portable_->job);
  if (j->thread.joinable()) j->thread.join();
  if (j->kind == AppPortableJob::Open && inspector_open() && inspector_title_ == "Checking portable project")
    close_inspector();
  if (j->cancelled.load()) return;
  if (j->scope != portable_->scope) {
    if (j->kind == AppPortableJob::Save && j->ok) message("Portable copy saved. Current song unchanged.", 4);
    else if (j->kind == AppPortableJob::Save && j->commit_result == PortableCommit::Uncertain)
      show_notice("Commit result uncertain", j->leaf + ": reopen it to verify the current version. " + j->error);
    return;
  }
  if (!j->ok) {
    if (j->commit_result == PortableCommit::Uncertain) {
      if (!j->detached_copy && j->leaf == portable_->leaf) portable_->uncertain = true;
      show_notice("Commit result uncertain", "Reopen to verify before saving again. " + j->error);
    } else if (j->kind == AppPortableJob::Save && !j->detached_copy && !j->expected_head.empty()) {
      draft_save_failed(j->error, j->exit_after_save);
    } else show_notice(j->kind == AppPortableJob::Save ? "Portable project not saved" : "Portable project not opened", j->error);
    return;
  }
  if (j->kind == AppPortableJob::Open) {
    if (!j->recovery_offer) { accept_portable_open(j); return; }
    // A healthy private/staged generation is never a recovery candidate. Only LAST_GOOD, already
    // verified and decoded in isolation, can be chosen, and cancellation is the default choice.
    open_inspector("Current version damaged",
      {{"Keep current song", [] { return std::string("cancel"); }, nullptr, [this] { close_inspector(); }},
       {"Open last verified version", [] { return std::string("read only"); }, nullptr,
        [this,j] { accept_portable_open(j); }}});
    show_notice("Current version unavailable", j->head_error + ". An earlier version was verified. Choose whether to open it.");
    return;
  }
  if (j->detached_copy) {
    message("Saved editable copy: " + j->leaf + ". Current project unchanged.", 5);
    return;
  }
  install_portable_resources(*j);
  portable_->saved_song = std::move(j->captured_song);
  // Do not replace the live Project or its history/transport. Aliases bind its captured source
  // names to verified objects; future edits are not marked saved by this older capture.
  const bool dirty = portable_->saved_song != song_bytes();
  const bool moved = j->edit_revision != history_.revision() || j->session_generation != session_grid_.generation;
  portable_->last_saved = !dirty;
  draft_recovered_ = false;
  // A stale asynchronous write may be a valid version, but its cursor cannot be
  // taken from a later edit with a different track order.
  Draft cursor;
  cursor.track = j->cursor_track;
  cursor.row = j->cursor_row;
  cursor.session = j->cursor_session;
  remember_draft('P', j->leaf, j->generation, false, false, false, dirty || moved ? &cursor : nullptr);
  if (dirty) draft_status_ = "Earlier save #" + j->generation.substr(0, 8);
  if (j->exit_after_save) {
    if (const auto* reason = save_exit_blocker()) {
      show_notice("Still editing", std::string("The earlier version was saved. ") + reason);
    } else if (dirty || moved) {
      show_notice("Still editing", "The earlier version was saved. Retry save and exit to keep the newer edits.");
    } else {
      engine_->stop();
      portable_->allow_quit = quit_ = true;
    }
    return;
  }
  message(dirty ? "Portable version saved. Newer edits still need Save." :
                  "Portable project saved. Use Save; no global autosave.", 5);
}
void App::finish_portable() {
  if (portable_->job && portable_->job->thread.joinable()) portable_->job->thread.join();
  pump_portable();
}

void App::open_portable_list() {
  std::vector<std::string> leaves;
  std::string error;
  if (!portable_list(p_.portable_root_fd(), leaves, error)) { show_notice("Portable projects", error); return; }
  if (leaves.empty()) { message("No projects in this data folder's portable directory"); return; }
  std::vector<InspectorField> list;
  for (const auto& leaf : leaves) list.push_back({leaf, [] { return std::string(""); }, nullptr, [this,leaf] {
    const std::string action = "open " + leaf;
    if (!confirm_discard(action.c_str())) return;
    if (open_portable_project(leaf)) {
      open_inspector("Checking portable project",
        {{"Cancel open", [] { return std::string("press A"); }, nullptr, [this] { cancel_portable_open(); close_inspector(); }}},
        "B: cancel. Your active song keeps playing.");
    }
  }});
  open_inspector("Open portable", std::move(list), "Only folders in portable/ are listed.");
}
void App::name_portable_copy(bool detached) {
  std::vector<PortableReference> refs;
  std::string why;
  if (!portable_references(project_, refs, why)) {
    show_notice("Not portable", why + ". Keep external samples with the local .twill copy.");
    return;
  }
  if (portable_busy()) { message("A portable operation is still running"); return; }
  close_inspector(); name_edit_ = name_portable_ = true; name_sound_ = false; name_track_ = -1;
  name_portable_export_ = detached;
  name_draft_ = initial_leaf(project_.name) + (detached || !portable_->leaf.empty() ? " Copy" : "");
  name_cursor_ = int(name_draft_.size()); invalidate_all();
}
void App::add_portable_fields(std::vector<InspectorField>& fields) {
  if (p_.portable_root_fd() < 0) return;  // not an assertion of atomic storage on web/SDK
  fields.push_back({"Save portable copy", [] { return std::string("name..."); }, nullptr, [this] { name_portable_copy(); }});
  fields.push_back({"Open portable", [] { return std::string("choose..."); }, nullptr, [this] { open_portable_list(); }});
}
}  // namespace twill
