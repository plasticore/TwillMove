#include "app/App.h"

#include "app/ArrangementView.h"
#include "app/PianoRollView.h"

namespace twill {

App::ClipTarget App::selected_clip_target() const {
  if (view_ == View::Session || session_roll()) {
    const auto key = session_roll() ? session_editor_ : session_grid_.slot_key(session_row_, session_column_);
    const int track = session_grid_.track_index(project_, session_grid_.column_for_track(key.track));
    return {track, 0, std::nullopt, key};
  }
  if (view_ == View::PianoRoll) {
    if (const auto* placement = open_placement()) return {track_, placement->start, *placement, std::nullopt};
  }
  if (arrangement_->cursor_bar() < 0) return {};
  return {track_, arrangement_->cursor_song_position(), arrangement_->placement_at_cursor(track_), std::nullopt};
}

void App::use_clip_clipboard() {
  const auto target = selected_clip_target();
  if (clip_clipboard_) paste_clip(target);
  else copy_clip(target);
}

void App::copy_arrangement_clip(int track, const Placement& placement) {
  copy_clip({track, placement.start, placement, std::nullopt});
}

void App::paste_arrangement_clip(int track, Tick position, std::optional<Placement> placement) {
  paste_clip({track, position, placement, std::nullopt});
}

void App::copy_clip(const ClipTarget& target, bool replace_clipboard) {
  if (clip_clipboard_ && !replace_clipboard) {
    message("Clip clipboard is full");
    return;
  }
  ClipId id = target.placement ? target.placement->clip_id : 0;
  if (target.slot) {
    if (const auto slot = session_grid_.slot(*target.slot)) id = slot->clip;
  }
  const Clip* clip = id ? project_.find_clip(id) : nullptr;
  if (target.track < 0 || target.track >= int(project_.tracks.size()) || !clip || clip->loopLengthTicks() <= 0) {
    message("No clip selected");
    return;
  }
  clip_clipboard_.emplace(*clip, project_.tracks[size_t(target.track)], target.placement);
  message("Clip copied");
  invalidate(top_bar_);
}

bool App::can_paste_clip() {
  if (!engine_->playing() && !session_locked() && !sampling_ && !recording_) return true;
  message("Stop playback or recording before pasting a clip", 3);
  return false;
}

void App::paste_clip(const ClipTarget& target) {
  if (!clip_clipboard_) {
    message("Clip clipboard is empty");
    return;
  }
  if (target.track < 0 || target.track >= int(project_.tracks.size())) {
    message("Select a clip slot or Arrangement bar");
    return;
  }
  if (!can_paste_clip()) return;

  const auto slot = target.slot ? session_grid_.slot(*target.slot) : std::nullopt;
  if (target.slot && !slot) {
    message("Session slot is unavailable");
    return;
  }
  const ClipId id = slot ? slot->clip : target.placement ? target.placement->clip_id : 0;
  if (!id) {
    commit_clip_paste(target, 0, false);
    return;
  }
  enum class ConflictAction { Overwrite, Overdub, CopySelected };
  const auto revision = history_.revision();
  const auto choose = [this, target, id, revision](ConflictAction action) {
    close_inspector();
    if (history_.revision() != revision) {
      message("The project changed. Select the destination again.");
      return;
    }
    if (action == ConflictAction::CopySelected) copy_clip(target, true);
    else commit_clip_paste(target, id, action == ConflictAction::Overdub);
  };
  open_inspector("Paste clip", {
    {"Overwrite", [placement = target.placement.has_value()] {
      return std::string(placement ? "Keep destination playback range" : "Replace selected clip");
    }, nullptr, [choose] { choose(ConflictAction::Overwrite); }},
    {"Overdub", [] { return std::string("Merge compatible content"); }, nullptr,
     [choose] { choose(ConflictAction::Overdub); }},
    {"Copy selected clip", [] { return std::string("Replace clipboard"); }, nullptr,
     [choose] { choose(ConflictAction::CopySelected); }},
    {"Cancel", [] { return std::string("Keep clipboard"); }, nullptr, [this] { close_inspector(); }},
  });
  select_inspector_row(int(inspector_fields_.size()) - 1);
}

void App::commit_clip_paste(const ClipTarget& target, ClipId expected, bool overdub) {
  if (!clip_clipboard_ || !can_paste_clip()) return;
  if (target.track < 0 || target.track >= int(project_.tracks.size())) {
    message("Paste destination is unavailable");
    return;
  }
  const ClipClipboard& board = *clip_clipboard_;
  const Track& track = project_.tracks[size_t(target.track)];
  if (!board.compatible_with(track)) {
    message("Clip instrument or MIDI mapping differs from this track", 4);
    return;
  }

  const auto slot = target.slot ? session_grid_.slot(*target.slot) : std::nullopt;
  if (target.slot) {
    if (!slot || slot->clip != expected ||
        session_grid_.track_index(project_, session_grid_.column_for_track(target.slot->track)) != target.track) {
      message("Session slot changed");
      return;
    }
    if (!board.uses_full_loop()) {
      message("Trimmed or offset placements cannot be pasted into a Session slot", 4);
      return;
    }
  }
  Clip content = board.content;
  Placement geometry{target.position, 0, 0, content.loopLengthTicks()};
  if (target.placement) {
    geometry = *target.placement;
    if (overdub && !board.uses_full_loop() &&
        (geometry.offset != board.placement->offset || geometry.length != board.placement->length)) {
      message("Overdub needs matching playback ranges for a trimmed or offset source", 4);
      return;
    }
  } else if (!target.slot && board.placement) {
    geometry.offset = board.placement->offset;
    geometry.length = board.placement->length;
  }
  if (overdub) {
    const Clip* existing = project_.find_clip(expected);
    if (!existing) {
      message("Destination clip is unavailable");
      return;
    }
    if (const char* error = merge_clip_content(*existing, board.content, track, content)) {
      message(error, 4);
      return;
    }
  }

  if (view_ == View::PianoRoll) roll_->finish_edit();
  const ClipId id = slot ? history_.write_session_clip(*target.slot, *slot, std::move(content)) :
      history_.write_arrangement_clip(target.track, geometry, target.placement, std::move(content));
  if (!id) {
    message("Cannot paste here: destination changed or there is no room", 4);
    return;
  }
  if (!slot) {
    geometry.clip_id = id;
    open(target.track, geometry);
  }
  clip_clipboard_.reset();
  message(overdub ? "Clip overdubbed" : "Clip pasted");
  invalidate_all();
}

}  // namespace twill
