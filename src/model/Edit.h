// Edits to a Project, as reversible commands with undo and redo (design §6, "Threads and edits").
// The UI changes the project only through EditHistory; each change bumps revision(), which tells
// the app to build a new snapshot for the engine.
#pragma once
#include <cstdint>
#include <memory>
#include <vector>

#include "model/Project.h"
#include "model/Session.h"

namespace twill {

// Confirmed Scene -> Arrangement export, built OFF the audio thread. Each content is
// independent; its final Clip ID is assigned here and installed in all its geometries.
// All coordinates are absolute. No caller may nominate/overwrite an existing Clip ID.
struct SongExportClip {
  uint64_t track = 0;  // stable Session track, never a UI index
  Clip content;
  std::vector<Placement> placements;
};
struct SongExportBatch {
  uint64_t epoch = 0, generation = 0;
  Tick append_start = 0;
  std::vector<std::vector<Placement>> expected_arrangements;
  std::vector<SongExportClip> clips;
  std::optional<uint64_t> expected_revision;
  bool performed = false;  // live Session does not require a Song chain
  std::vector<PerformanceAction> actions;  // new intervals only, absolute Arrangement ticks
};
struct SongAppendRecord;
struct SongChange;

struct Edit {
  enum class Kind : uint8_t {
    AddNote, RemoveNote, ChangeNote, SetTrackParam, SetTempo,
    AddClip, RemoveClip, ChangeClip,  // clip: `clip` (ChangeClip: before), `clip_after`
    SetSessionSlot,                   // a stable scene/track key and its old/new reference
    SetFillBars,                      // one Fill row and its authoring length
    SetArrangement,                   // track's placements: `placements` before, `placements_after`
    SetKeyScale,                      // before/after = key + 12 * scale
    SetTrackFlags,                    // before/after = mute | solo << 1 | voices << 2
    ChangeTrack,                      // `track_before`, `track_after`, all but the arrangement
    SetProjectParam,                  // `param`, before/after (master and effects)
    MoveTrack,                        // the track at `before` moves to `after`, the rest close up
    SetSwing,                         // before/after = swing + 100 * swing grid
    SetTimeSig,                       // before/after = top number + 100 * bottom
    SetScaleLock,                     // before/after = input lock off/on; no clip notes changed
    SetPerformanceAxis,               // a whole reversible mapping, including the axis swapped out
    SetSong, AppendSong,              // one immutable record shared by both Undo directions
    SetTrackPerformanceArp,           // slot_key epoch/track, track_before/after.performance_arp only
    SetTrackMixGroup,                 // stable runtime track identity; before/after are route IDs
    SetMixGroup,                      // track = fixed 1-based group ID; group_before/after
    SetTrackInsertFx, SetGroupInsertFx, SetMasterInsertFx,  // one reversible slot transaction
  };
  static Edit of(Kind k) {
    Edit e;
    e.kind = k;
    return e;
  }
  Kind kind = Kind::AddNote;
  uint32_t clip_id = 0;
  Note note;        // AddNote / RemoveNote: the note; ChangeNote: the note before
  Note note_after;  // ChangeNote: the note after
  int track = 0;
  ParamId param = kParamNone;
  float before = 0, after = 0;  // SetTrackParam, SetTempo, SetKeyScale, SetTrackFlags
  PerformanceMapping axes_before, axes_after;
  MixGroupSettings group_before, group_after;
  InsertFxSettings insert_before, insert_after;
  uint64_t mix_track_identity = 0, insert_gesture = 0;
  Clip clip, clip_after;
  SessionSlotKey slot_key;
  SessionSlot slot_before, slot_after;
  std::shared_ptr<const SongChange> song_change;
  std::shared_ptr<const SongAppendRecord> song_append;
  std::vector<Placement> placements, placements_after;
  Track track_before, track_after;
  bool reset_mix_source = false;  // explicit track clear: a new generation in both directions
};

class EditHistory {
 public:
  explicit EditHistory(Project& project, SessionGrid* session = nullptr) : p_(project), session_(session) {}

  // Each returns false (and changes nothing) if the clip or note doesn't exist.
  uint32_t add_note(uint32_t clip_id, Note note);  // returns the new note's id, or 0
  bool remove_note(uint32_t clip_id, uint32_t note_id);
  bool change_note(uint32_t clip_id, const Note& updated);  // matched by updated.id
  // Consecutive changes to the same parameter of the same track merge into one undo step, so
  // turning a knob is one step.
  void set_track_param(int track, ParamId id, float value);
  void set_tempo(float bpm);
  // Master and effects settings; consecutive changes to one merge like set_track_param.
  void set_project_param(ParamId id, float value);
  void set_key_scale(int key, ScaleType scale);
  void set_scale_lock(bool locked);
  bool set_performance_axis(int axis, PerformanceTarget target);
  // A narrow authored-settings transaction. Resolve the runtime track ID when bound;
  // an Arrangement-only history without Session identities uses its ordered track edits.
  bool set_track_performance_arp(int track, const PerfArpSettings& settings);
  // Routes accept 0 (direct), 1 and 2; MIDI and plugins may only be direct. Group settings
  // take a bus ID (1 or 2). Invalid requests leave project and undo history untouched.
  bool set_track_mix_group(int track, int group_id);
  bool set_mix_group(int group_id, const MixGroupSettings& settings);
  // Fixed insert slots. A unique nonzero gesture token may coalesce consecutive adjustments
  // of the same numeric control on the same target. Type, bypass and multi-field edits stay discrete.
  bool set_track_insert_fx(int track, const InsertFxSettings& settings, uint64_t gesture = 0);
  bool set_group_insert_fx(int group_id, const InsertFxSettings& settings, uint64_t gesture = 0);
  bool set_master_insert_fx(const InsertFxSettings& settings, uint64_t gesture = 0);
  // The song's swing (kSwingStraight to kSwingMax) and its grid; consecutive changes merge.
  void set_swing(int swing, SwingGrid grid);
  void set_time_signature(int num, int den);  // clamped as Project::set_time_signature
  void set_track_flags(int track, bool mute, bool solo, int voices);
  // Replaces a track's settings (instrument, samples, names...); its arrangement is kept.
  void change_track(int track, const Track& updated);
  // Moves a track, with its clips and settings, to another position; the tracks between shift
  // over by one.
  void move_track(int from, int to);
  // Moving a track shifts every intervening track; true if a grouped or insert-equipped track would shift.
  bool moves_routed_track(int from, int to) const;
  // Empties a track: no clips, default sound and settings, named for its position. Keeps its
  // colour. One undo step.
  void clear_track(int track);
  // Arrangement.
  uint32_t add_clip(int track, Tick length, Tick place_at);  // a new clip, placed; returns its id
  ClipId create_session_clip(SessionSlotKey key, Tick loop_length, ClipId duplicate = 0);
  ClipId write_session_clip(SessionSlotKey key, SessionSlot expected, Clip content);
  ClipId write_arrangement_clip(int track, Placement geometry,
                                const std::optional<Placement>& expected, Clip content);
  bool set_session_slot(SessionSlotKey key, SessionSlot slot);
  bool collect_scene(int row, const std::array<SessionSlot, SessionGrid::kColumns>& inputs,
                     bool linked, uint64_t epoch, uint64_t generation, uint64_t revision);
  enum class SectionAction { Independent, Copy, Move };
  bool edit_section(SectionAction action, int track, Tick begin, Tick end, Tick destination,
                    int octaves, uint64_t revision, std::string& why);
  // Replace only the intersection with [begin,end); null clears that slice.
  bool edit_action(size_t index, PerformanceAction expected, Tick begin, Tick end,
                   std::optional<PerformanceAction> replacement, uint64_t revision, std::string& why);
  bool set_actions(std::vector<PerformanceAction> next, const char* label = "Record perform FX");
  bool resize_fill_row(int row, uint8_t bars);
  bool erase_fill_clip(SessionSlotKey key);
  bool set_song(uint64_t expected_epoch, const std::vector<SongSection>& sections);
  bool append_song_arrangement(const SongExportBatch& batch, std::string& reason);
  bool set_clip_loop_length(ClipId id, Tick length);
  bool change_clip(const Clip& updated);                      // replaces the clip with the same id
  void set_arrangement(int track, std::vector<Placement> placements);

  // Edits between begin_group() and end_group() undo together (moving several notes at once).
  void begin_group();
  void end_group();
  // A held button's edits (A held to resize, B held to move): one group from the press until the
  // gesture ends. Ending is idempotent, and the app ends it as soon as neither button is held, even
  // when the view never saw the release (Select held, the view changed), so a later edit can't
  // join it.
  void begin_gesture() {
    if (!gesture_) {
      gesture_ = true;
      begin_group();
    }
  }
  void end_gesture() {
    if (gesture_) {
      gesture_ = false;
      end_group();
    }
  }

  bool can_undo() const { return !undo_.empty(); }
  bool can_redo() const { return !redo_.empty(); }
  bool undo();
  bool undo_removes_session_clip(const SessionGrid& grid) const;
  bool clip_notes_pending(ClipId clip, bool redo) const;  // only unlocked Note commands on this exact clip
  // True if the next undo (redo=false) or redo would re-patch/reorder a track or change an
  // insert's topology. Guard these during playback without blocking numeric controls.
  bool mix_destination_pending(bool redo) const;
  // Forgets all undo and redo steps (after loading or starting a project).
  void clear() {
    undo_.clear();
    redo_.clear();
    group_depth_ = 0;
    gesture_ = false;
    last_mergeable_ = false;
    next_authored_clip_id_ = 1;
    ++revision_;
  }
  bool redo();

  uint64_t revision() const { return revision_; }  // changes on every edit, undo and redo

 private:
  using Group = std::vector<Edit>;
  bool apply(const Edit& e);
  Track* resolve_authored_track(const Edit& e, bool allow_uninstalled = false);
  InsertFxSettings* resolve_insert_fx(const Edit& e);
  bool set_insert_fx(Edit::Kind kind, int index, const InsertFxSettings& settings, uint64_t gesture);
  void change_track_settings(int track, const Track& updated, bool reset_mix_source);
  bool commit_arrangement(const std::shared_ptr<SongAppendRecord>& record, std::string& reason);
  bool apply_song_append(const SongAppendRecord& record, bool forward);
  static Edit inverse(const Edit& e);
  bool replay(const Group& group, bool reverse);
  ClipId reserve_clip_id();
  ClipId install_clip(Clip content, Edit bind, size_t placement_index = 0);
  void record(const Edit& e);

  Project& p_;
  SessionGrid* session_;
  ClipId next_authored_clip_id_ = 1;
  std::vector<Group> undo_, redo_;
  int group_depth_ = 0;
  bool gesture_ = false;
  bool open_group_started_ = false;
  bool last_mergeable_ = false;  // the last undo step is a single parameter change
  uint64_t revision_ = 0;
};

}  // namespace twill
