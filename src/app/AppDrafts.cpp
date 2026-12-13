// R1.2: a small, optional shelf over existing .twill checkpoints and portable generations.
// No project-specific paths from the index are ever opened verbatim, no audio-thread I/O,
// no change to either project format. The index is never authoritative for project contents.
#include "app/App.h"
#include "app/AppPortable.h"
#include "app/CaptureFile.h"
#include "model/ProjectFile.h"

#include <algorithm>
#include <cmath>
#include <ctime>
#include <iomanip>
#include <sstream>

namespace twill {
namespace {
using Bytes = std::vector<uint8_t>;
constexpr char kIndex[] = "drafts/recent-v1.txt";
constexpr size_t kRecentLimit = 12;
bool safe_name(const std::string& s) {
  return !s.empty() && s.size() <= 240 && s != "." && s != ".." &&
      std::none_of(s.begin(), s.end(), [](unsigned char c) { return c < 32 || c == '/' || c == '\\' || c == 127; });
}
std::string sha(const Bytes& b) { return portable_sha256(b.data(), b.size()); }
std::string previous_path(const std::string& path) {
  return "drafts/" + portable_sha256(reinterpret_cast<const uint8_t*>(path.data()), path.size()) + ".previous.twill";
}
std::string source_path(char kind, const std::string& name) {
  return kind == 'A' ? App::kAutosaveName : "projects/" + name + ".twill";
}
std::string when_saved() {
  const auto now = std::time(nullptr);
  char buf[24] = {};
  if (const auto* local = std::localtime(&now)) std::strftime(buf, sizeof buf, "%Y-%m-%d %H:%M", local);
  return buf;
}
bool readback(Platform& p, const std::string& path, const Bytes& bytes) {
  Bytes disk;
  return p.write_checkpoint(path.c_str(), bytes) && p.read_file(path.c_str(), disk) && disk == bytes;
}
bool checkpoint_ok(const Bytes& bytes) {
  std::string why;
  Project p;
  SessionFileLayout layout;
  return !bytes.empty() && load_project(bytes.data(), bytes.size(), p, why, &layout) &&
      !p.tracks.empty() && !uses_portable_assets(p);
}
}  // namespace

void App::read_drafts() {
  Bytes b;
  if (!p_.read_file(kIndex, b) || b.size() > 32768) return;
  std::istringstream in(std::string(b.begin(), b.end()));
  std::string line;
  if (!std::getline(in, line) || line != "TWILL-RECENT 1") return;
  while (drafts_.size() < kRecentLimit && std::getline(in, line)) {
    Draft d;
    std::istringstream row(line);
    if (!(row >> d.kind >> std::quoted(d.name) >> d.version >> std::quoted(d.stamp)
              >> d.track >> d.row >> d.session >> std::quoted(d.preview))) continue;
    if ((d.kind != 'A' && d.kind != 'N' && d.kind != 'P') || !safe_name(d.name) ||
        (d.kind == 'P' && !portable_leaf(d.name)) || !portable_digest(d.version) ||
        (!d.preview.empty() && !portable_digest(d.preview)) || d.stamp.size() > 20 ||
        d.track < 0 || d.track >= kMaxTracks || d.row < 0 || d.row >= SessionGrid::kScenes) continue;
    drafts_.push_back(std::move(d));
  }
}

bool App::write_drafts() {
  std::ostringstream out;
  out << "TWILL-RECENT 1\n";
  for (const Draft& d : drafts_)
    out << d.kind << ' ' << std::quoted(d.name) << ' ' << d.version << ' ' << std::quoted(d.stamp)
        << ' ' << d.track << ' ' << d.row << ' ' << d.session << ' ' << std::quoted(d.preview) << '\n';
  const auto text = out.str();
  p_.make_dir("drafts");
  draft_index_failed_ = !readback(p_, kIndex, Bytes(text.begin(), text.end()));
  return !draft_index_failed_;
}

void App::remember_position(Draft& d) const {
  d.session = session_prototype_ && (view_ == View::Session || session_roll());
  d.track = d.session ? session_grid_.track_index(project_, session_column_) : track_;
  if (d.track < 0 || d.track >= int(project_.tracks.size())) d.track = 0;
  d.row = std::clamp(session_row_, 0, SessionGrid::kScenes - 1);
}

void App::remember_departure() {
  // A cursor is meaningful only against the same bytes/generation. A moved track in an
  // unsaved edit must not replace the saved position in an older revision.
  if (drafts_.empty() || draft_recovered_) return;
  const auto bytes = song_bytes();
  if (bytes.empty()) return;
  const bool package = !portable_->leaf.empty();
  if (package && (portable_->saved_song != bytes || portable_->uncertain)) return;
  const std::string key = package ? portable_->generation : sha(bytes);
  bool changed = false;
  for (auto& d : drafts_) {
    if (d.version != key || (package ? d.kind != 'P' || d.name != portable_->leaf : d.kind == 'P')) continue;
    if (d.kind == 'N' && d.name != named_save_.leaf) continue;
    Draft next = d;
    remember_position(next);
    if (next.row == d.row && next.track == d.track && next.session == d.session) continue;
    d = std::move(next);
    changed = true;
  }
  if (changed) write_drafts();
}

void App::remember_draft(char kind, const std::string& name, const std::string& version,
                         bool opening, bool previous, bool resume, const Draft* position) {
  if (!portable_digest(version) || (kind != 'A' && !safe_name(name))) return;
  Draft d;
  d.kind = kind;
  d.name = safe_name(name) ? name : "Untitled";
  d.version = version;
  auto match = [&](const Draft& item) { return item.kind == kind && (kind == 'A' || item.name == d.name); };
  const auto found = std::find_if(drafts_.begin(), drafts_.end(), match);
  const bool known = found != drafts_.end() && found->version == version;
  if (known) d = *found;
  // Continue targets the selected receipt, not the location of the project we just
  // left. A same-version replacement may have refreshed that index in the meantime.
  if (position) {
    d.track = position->track;
    d.row = position->row;
    d.session = position->session;
  }
  if (opening && (known || position)) {
    if (d.track < std::min(int(project_.tracks.size()), p_.max_tracks())) {
      set_track(d.track);
      if (session_prototype_) {
        const int col = session_grid_.column_for_track(project_.tracks[size_t(d.track)].session_id);
        if (col >= 0) {
          session_cursor_ = session_grid_.slot_key(d.row, col);
          restore_session_cursor();
          if (resume && d.session) show(View::Session);
        }
      }
    }
    if (resume && !d.session) show(View::Arrangement);
  } else if (!position) remember_position(d);
  if (!opening && (!known || d.stamp.empty())) d.stamp = when_saved();
  const std::string label = previous ? "Recovered copy " : kind == 'P' ? "Portable " :
                            kind == 'A' ? "Restart " : "Saved ";
  draft_status_ = label + (d.stamp.empty() ? "#" + version.substr(0, 8) : d.stamp);
  if (opening) {
    draft_recovered_ = previous;
    draft_open_status_ = draft_status_;
    if (!previous) {
      Bytes last;
      const bool available = kind == 'P' ? portable_previous_available(p_.portable_root_fd(), d.name) :
          (p_.read_file(previous_path(source_path(kind, d.name)).c_str(), last) && checkpoint_ok(last));
      if (available) draft_open_status_ += " | Previous in Drafts";
    }
  }
  // A recovered LAST_GOOD is never promoted or indexed as the current version.
  if (previous) return;
  if (opening && known && found == drafts_.begin() && !position) return;
  drafts_.erase(std::remove_if(drafts_.begin(), drafts_.end(), match), drafts_.end());
  drafts_.insert(drafts_.begin(), std::move(d));
  if (drafts_.size() > kRecentLimit) drafts_.resize(kRecentLimit);
  if (!write_drafts()) p_.log("Draft index update failed; saved projects are still accessible directly");
}

void App::draft_report_open() {
  if (draft_open_status_.empty() || notice_open() || !load_queue_.empty()) return;
  // A routine receipt must not replace the audio-device error at boot.
  if (!audio_ok_ && message_ == kNoSoundMessage && p_.micros() < message_until_us_) return;
  // Wait for live Multi loads; report only sources this project actually uses.
  size_t missing = 0;
  std::string first;
  auto note = [&](const std::string& path, int track, int count) {
    if (count <= 0) return;
    missing += size_t(count);
    if (first.empty()) first = "T" + std::to_string(track + 1) + ": " + path.substr(path.find_last_of('/') + 1);
  };
  for (int i = 0; i < int(project_.tracks.size()); ++i) {
    const auto& t = project_.tracks[size_t(i)];
    if (t.instrument != InstrumentType::Sampler) continue;
    const auto& s = t.sampler;
    if (s.mode == SamplerMode::Multi) {
      if (multisample_loading(s.preset)) return;
      note(s.preset, i, multisample_errors_.count(s.preset) ? 1 : multisample_missing(s.preset));
    } else if (s.mode == SamplerMode::Kit) {
      for (const auto& pad : s.kit) if (sample_errors_.count(pad.sample)) note(pad.sample, i, 1);
    } else if (sample_errors_.count(s.sample)) note(s.sample, i, 1);
  }
  if (missing) show_notice("Missing sample sources", draft_open_status_ + ". " + std::to_string(missing) +
      " unreadable. " + first + ". Restore the original files and reopen.");
  else message(draft_open_status_, 5);
  draft_open_status_.clear();
}

bool App::checkpoint_song(const std::string& path, const Bytes& bytes,
                          const std::string* expected_version) {
  // Retain one parsed revision alongside each ordinary file. Never rotate an unreadable
  // revision onto the good backup. Stop before publishing when the backup cannot be verified.
  if (!checkpoint_ok(bytes)) return false;
  // An empty receipt requests a create-only publication. A directory listing alone
  // cannot authorize replacement: another writer may claim the name before publish.
  if (expected_version && expected_version->empty()) {
    Bytes disk;
    return p_.create_checkpoint(path.c_str(), bytes) && p_.read_file(path.c_str(), disk) && disk == bytes;
  }
  Bytes before;
  const bool read = p_.read_file(path.c_str(), before);
  if (expected_version && (!read || sha(before) != *expected_version)) return false;
  if (!read) {
    // read_file does not distinguish ENOENT from EIO. Never treat an existing
    // unreadable file as an empty slot just because its bytes are unavailable.
    const auto slash = path.find_last_of('/');
    const auto parent = slash == std::string::npos ? std::string{} : path.substr(0, slash);
    const auto leaf = path.substr(slash + 1);
    std::vector<Platform::DirEntry> files;
    if (p_.list_dir(parent.c_str(), files)) {
      for (const auto& f : files) if (f.name == leaf) return false;
    } else if (p_.portable_root_fd() >= 0) return false;
  }
  if (read && before != bytes && checkpoint_ok(before)) {
    p_.make_dir("drafts");
    if (!readback(p_, previous_path(path), before)) return false;
  }
  if (expected_version) {
    // The destination might have changed during backup or staging.
    if (before == bytes) return true;
    Bytes current;
    return p_.update_checkpoint(path.c_str(), bytes, before) &&
           p_.read_file(path.c_str(), current) && current == bytes;
  }
  return readback(p_, path, bytes);
}

bool App::draft_can_switch() {
  if (const auto* why = save_exit_blocker()) { message(why, 5); return false; }
  return true;
}

bool App::load_checkpoint(const std::string& path, const std::string& name, bool previous, bool resume,
                          const Draft* selected) {
  if (!draft_can_switch()) return false;
  Bytes bytes;
  Project next;
  SessionFileLayout grid;
  std::string why;
  if (!p_.read_file(path.c_str(), bytes) || !load_project(bytes.data(), bytes.size(), next, why, &grid) ||
      next.tracks.empty() || uses_portable_assets(next)) {
    show_notice("Project not opened", why.empty() ? "Missing or unreadable. Try Previous in Drafts." : why);
    return false;
  }
  if (selected && sha(bytes) != selected->version) {
    show_notice("Draft has changed", "Reopen Drafts or use Load for the latest file. Current project kept.");
    return false;
  }
  if (!tape_close_for_project()) return false;
  close_inspector();
  replace_project(std::move(next), grid);
  portable_source_supported(bytes, portable_->import_block);
  portable_->protect_autosave = previous || !portable_->import_block.empty();
  const auto version = sha(bytes);
  if (!previous && !name.empty()) named_save_ = {name, project_.name, version};
  remember_draft(name.empty() ? 'A' : 'N', name.empty() ? project_.name : name, version, true, previous, resume, selected);
  if (previous) show_notice("Previous version", "Opened separately. Save a copy in Drafts before exiting. The current file is unchanged.");
  return true;
}

void App::draft_resume(Draft d, bool previous) {
  if (!draft_can_switch()) return;
  const auto action = std::string(previous ? "recover " : "open ") + d.kind + " " + d.name;
  if (!confirm_discard(action.c_str())) return;
  if (d.kind == 'P') {
    if (open_portable_project(d.name, previous)) {
      portable_->job->resume_draft = true;
      if (!previous) {
        auto& job = *portable_->job;
        job.draft_version = d.version;
        job.cursor_track = d.track;
        job.cursor_row = d.row;
        job.cursor_session = d.session;
      }
      open_inspector("Checking portable project", {{"Cancel open", [] { return std::string("press A"); }, nullptr,
        [this] { cancel_portable_open(); close_inspector(); }}}, "B: cancel");
    }
    return;
  }
  const auto path = source_path(d.kind, d.name);
  load_checkpoint(previous ? previous_path(path) : path, d.kind == 'A' ? "" : d.name, previous, true,
                  previous ? nullptr : &d);
}

void App::draft_actions(Draft d) {
  std::vector<InspectorField> list;
  list.push_back({"Continue", [d] { return "T" + std::to_string(d.track + 1) + " R" + std::to_string(d.row + 1); },
      nullptr, [this,d] { draft_resume(d, false); }});
  if (!d.preview.empty()) list.push_back({"Play saved preview", [] { return std::string("4 bars"); }, nullptr, [this,d] {
    if (engine_->playing() || tape_main_ || !draft_can_switch()) { message("Stop playback and close the tape first", 4); return; }
    Bytes wav;
    if (!p_.read_file(("drafts/" + d.preview + ".wav").c_str(), wav) || sha(wav) != d.preview) {
      message("Preview missing or changed. The project can still open.", 4); return;
    }
    play_capture_preview(wav);
    draft_preview_ = true;
  }});
  Bytes old;
  const bool previous = d.kind == 'P' ? portable_previous_available(p_.portable_root_fd(), d.name) :
      (p_.read_file(previous_path(source_path(d.kind, d.name)).c_str(), old) && checkpoint_ok(old));
  if (previous) list.push_back({"Open previous", [] { return std::string("copy"); }, nullptr,
      [this,d] { draft_resume(d, true); }});
  list.push_back({"Project", [d] { return d.name; }, nullptr});
  open_inspector("Draft", std::move(list), d.stamp.empty() ? "#" + d.version.substr(0, 8) : d.stamp);
}

void App::open_drafts() {
  std::vector<InspectorField> rows;
  rows.push_back({"Save a copy", [] { return std::string("name..."); }, nullptr, [this] { draft_save_copy(); }});
  if (session_prototype_) rows.push_back({"Save row preview", [this] { return "R" + std::to_string(session_row_ + 1); },
    nullptr, [this] { save_draft_preview(true); }});
  rows.push_back({"Save intro preview", [] { return std::string("4 bars"); }, nullptr, [this] { save_draft_preview(false); }});
  rows.push_back({"Recent works", nullptr, nullptr, nullptr, true});
  for (const auto& d : drafts_) {
    std::string label = d.kind == 'A' ? "Auto: " : d.kind == 'P' ? "P: " : "";
    rows.push_back({label + d.name, [d] { return "T" + std::to_string(d.track + 1) + " R" +
        std::to_string(d.row + 1) + (d.preview.empty() ? "" : " *"); }, nullptr, [this,d] { draft_actions(d); }});
  }
  if (std::none_of(drafts_.begin(), drafts_.end(), [](const Draft& d) { return d.kind == 'A'; })) {
    Bytes old;
    if (p_.read_file(previous_path(kAutosaveName).c_str(), old) && checkpoint_ok(old))
      rows.push_back({"Previous autosave", [] { return std::string("recover"); }, nullptr, [this] {
        Draft d; d.name = "Restart"; draft_resume(d, true);
      }});
  }
  open_inspector("Drafts", std::move(rows), draft_index_failed_ ? "Index not saved" :
                 draft_status_.empty() ? "No save yet" : draft_status_);
}

void App::save_draft_preview(bool scene) {
  if (engine_->playing() || tape_main_ || session_locked() || !draft_can_switch()) {
    message("Stop playback and close the tape first", 4); return;
  }
  if (draft_recovered_ || portable_->uncertain) { message("Save a verified copy first", 4); return; }
  if (!pick_.path.empty()) { message("Wait for the current sound to load", 4); return; }
  const auto bytes = song_bytes();
  if (bytes.empty()) { message("Save a valid song first", 4); return; }
  const bool package = !portable_->leaf.empty();
  if (package && bytes != portable_->saved_song) { message("Save the portable project before previewing", 4); return; }
  const auto version = package ? portable_->generation : sha(bytes);
  auto current = std::find_if(drafts_.begin(), drafts_.end(), [&](const Draft& d) {
    if (d.version != version) return false;
    if (package) return d.kind == 'P' && d.name == portable_->leaf;
    if (d.kind == 'P' || (d.kind == 'N' && d.name != named_save_.leaf)) return false;
    Bytes saved;
    return p_.read_file(source_path(d.kind, d.name).c_str(), saved) && saved == bytes;
  });
  if (current == drafts_.end()) { message("Save this work first, then save a preview", 4); return; }
  // When the restart checkpoint and named save contain identical bytes, prefer the
  // named version: normal autosave rotation must not detach a deliberately kept preview.
  if (!package && current->kind == 'A') {
    for (auto i = drafts_.begin(); i != drafts_.end(); ++i) {
      if (i->kind != 'N' || i->name != named_save_.leaf || i->version != version) continue;
      Bytes saved;
      if (p_.read_file(source_path(i->kind, i->name).c_str(), saved) && saved == bytes) {
        current = i;
        break;
      }
    }
  }

  Project work = project_;
  const Tick length = 4 * work.bar_ticks();
  const int frames = bounce_frames(work, length);
  if (frames <= 0 || uint64_t(frames) > kCaptureFileMaxFrames ||
      !capture_has_memory(uint64_t(frames) * 20 + (1u << 20))) {
    message("Four bars exceed the 30s or memory budget", 4); return;
  }
  if (scene) {
    work.actions.clear();  // audition a Session row, not the Arrangement performance
    for (int i = 0; i < int(work.tracks.size()); ++i) {
      auto& t = work.tracks[size_t(i)];
      t.arrangement.clear();
      const int col = session_grid_.column_for_track(t.session_id);
      if (col < 0) continue;
      const auto& column = session_grid_.columns[size_t(col)];
      const auto id = column.clips[size_t(session_row_)];
      if (id && !column.stops[size_t(session_row_)] && work.find_clip(id))
        t.arrangement.push_back(Placement{0, id, 0, length});
    }
  }
  if (work.song_end() <= 0) { message(scene ? "No clips in this row" : "Arrangement is empty", 4); return; }
  const auto pcm = render_offline_frames(work, true, frames);
  if (pcm.size() != size_t(frames) * 2 || !std::all_of(pcm.begin(), pcm.end(), [](float s) { return std::isfinite(s); })) {
    message("Preview not rendered", 4); return;
  }
  const auto wav = encode_wav16(pcm.data(), frames);
  if (wav.size() <= 44 || std::none_of(wav.begin() + 44, wav.end(), [](uint8_t c) { return c != 0; })) {
    message("Silent preview; previous preview kept", 4); return;
  }
  const std::string digest = sha(wav);
  p_.make_dir("drafts");
  if (!readback(p_, "drafts/" + digest + ".wav", wav)) { message("Could not save preview. Check storage.", 4); return; }
  const auto before = *current;
  current->preview = digest;
  remember_position(*current);
  if (!write_drafts()) { *current = before; message("Preview index failed; retry after freeing space", 4); return; }
  open_drafts();
  message("Four-bar preview saved (*)", 4);
}

void App::draft_save_copy() {
  if (portable_busy()) { message("Wait for the save to finish", 4); return; }
  if (!portable_->leaf.empty()) { name_portable_copy(); return; }
  close_inspector();
  name_edit_ = draft_copy_name_ = true;
  name_track_ = -1;
  name_sound_ = name_portable_ = name_portable_export_ = false;
  name_draft_ = project_.name.substr(0, 24) + " Copy";
  name_cursor_ = int(name_draft_.size());
  invalidate_all();
}

void App::draft_save_failed(const std::string& detail, bool restart) {
  std::vector<InspectorField> choices;
  choices.push_back({"Keep editing", [] { return std::string("B"); }, nullptr, [this] { close_inspector(); }});
  choices.push_back({"Retry save", [] { return std::string("A"); }, nullptr, [this,restart] {
    if (restart) save_and_exit();
    else if (!portable_->leaf.empty()) begin_portable_save(portable_->leaf, false);
    else if (save_project_file()) { close_inspector(); message("Saved"); }
  }});
  choices.push_back({"Save a copy", [] { return std::string("name..."); }, nullptr, [this] { draft_save_copy(); }});
  open_inspector("Save paused", std::move(choices));
  show_notice("Still editing", detail + " Retry, save a copy or keep editing.");
}
}  // namespace twill
