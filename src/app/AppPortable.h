// Control/UI side of portable projects. Nothing here is reachable from the audio callback.
#pragma once
#include <atomic>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "engine/Sample.h"
#include "model/Session.h"
#include "platform/PortableStore.h"

namespace twill {

// One captured operation. The worker only sees these copies and a borrowed, pinned platform root.
// It does not hold App, Engine, View, Project history or Platform pointers.
struct AppPortableJob {
  enum Kind { Save, Open } kind = Save;
  int root = -1;
  uint64_t scope = 0, edit_revision = 0, transport = 0, session_generation = 0;
  size_t pcm_room = 0, new_pcm = 0;
  std::string data_dir, leaf, expected_head, generation, error, head_error;
  bool previous = false, recovery_offer = false, ok = false, with_layout = false, exit_after_save = false;
  bool resume_draft = false, cursor_session = false;
  int cursor_track = 0, cursor_row = 0;
  std::string draft_version;  // control thread only; never trust a stale shelf coordinate
  bool detached_copy = false;  // export, never switch the live project's container
  PortableCommit commit_result = PortableCommit::Failed;
  Project project;
  SessionFileLayout layout;
  std::vector<uint8_t> captured_song;
  std::map<std::string,std::string> aliases, origins, imports, rewrites;
  using Samples = std::map<std::string,std::shared_ptr<const SampleData>>;
  Samples verified, decoded;
  std::atomic<bool> done{false}, cancelled{false};
  std::thread thread;

  ~AppPortableJob() { if (thread.joinable()) thread.join(); }
  void launch();
  void save();
  bool read(bool last, std::string& why);
};

struct AppPortableState {
  // Scope is the identity of the active in-memory work, NOT an index or a disk name.
  uint64_t scope = 1, loader_scope = 0;
  std::string leaf, generation, import_block;
  bool read_only = false, uncertain = false, last_saved = false, protect_autosave = false;
  bool quit_pending = false, allow_quit = false;
  std::vector<uint8_t> saved_song;  // live representation, not a rewritten copy with different names
  // Aliases keep Undo and live snapshots valid after Save as. origins belongs only to this song;
  // it also permits an evicted digest to be rehydrated after Undo, without consulting old paths.
  std::map<std::string,std::string> aliases, origins, imports;
  std::shared_ptr<AppPortableJob> job;
};

bool reserved_asset(const std::string& path);
bool uses_portable_assets(const Track& track);
bool uses_portable_assets(const Project& project);

}  // namespace twill
