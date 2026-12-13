#include "engine/Engine.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace twill {

namespace {
constexpr int kColumns = SessionGrid::kColumns;
constexpr int kScenes = SessionGrid::kScenes;
constexpr int kMute = kScenes;
constexpr int kReturn = kScenes + 1;
constexpr double kTickTolerance = 1e-8;
constexpr int kBitsPerColumn = 8;
static_assert(kColumns * kBitsPerColumn <= 64 && kReturn + 1 < 16,
              "The atomic grid status stores one byte per track and four bits per state");
static_assert(std::atomic<uint64_t>::is_always_lock_free && std::atomic<int64_t>::is_always_lock_free &&
              std::atomic<ClipId>::is_always_lock_free && std::atomic<Tick>::is_always_lock_free,
              "Publishing recording coordinates must never lock the audio callback");

Engine::SessionState unpack_session_state(uint64_t grid, int column) {
  const auto packed = grid >> (kBitsPerColumn * column);
  const int source = int(packed & 15u) - 1;
  return {source == kMute ? -1 : source, int((packed >> 4) & 15u) - 1, source == kMute};
}
}

uint64_t Engine::request_session(SessionRequest request) {
  Command command{Command::Session, 0, 0, 0, nullptr, ++command_sequence_};
  command.session = request;
  return commands_.push(command) ? command.sequence : 0;
}

Engine::SongState Engine::song_state() const {
  const auto word = song_status_.load(std::memory_order_acquire);
  return {bool(word & (1u << 16)), int(word & 255u) - 1, int((word >> 8) & 255u) - 1,
          SessionResult((word >> 17) & 255u)};
}

void Engine::publish_song(SessionResult result) {
  static_assert(kMaxSongSections < 255, "Song cursor must fit its lock-free UI status");
  song_status_.store(uint64_t(song_entry_ + 1) | (uint64_t(song_next_ + 1) << 8) |
                     (uint64_t(song_sequence_ != 0) << 16) | (uint64_t(result) << 17),
                     std::memory_order_release);
}

void Engine::clear_song_status(SessionResult result) {
  const uint64_t sequence = song_sequence_;
  song_sequence_ = 0;
  song_entry_ = song_next_ = -1;
  publish_song(result);
  reply_session(sequence, result);
}

void Engine::cue_song_entry(int index) {
  song_next_ = index;
  const auto& entry = snap_->song_plan.entries[index];
  const double edge = song_origin_ + entry.start;
  for (int c = 0; c < kColumns; ++c) {
    const auto& slot = snap_->session.columns[c].slots[entry.row];
    if (slot.clip || slot.stop)
      session_pending_[c] = {slot.clip ? entry.row : kMute, song_sequence_, edge, false, false, entry.row};
    // EMPTY: deliberately not even a queued command. Keep the previous owner's note gates and phase.
  }
  publish_session();
}

void Engine::start_song(uint64_t sequence) {
  const auto reject = [&](SessionResult why) {
    if (!song_sequence_) publish_song(why);
    reply_session(sequence, why);
  };
  if (sequence <= applied_song_stop_) { reject(SessionResult::Stale); return; }
  if (playing_.load() || song_sequence_ ||
      std::any_of(session_runs_.begin(), session_runs_.end(), [](const auto& r) { return r.scene >= 0; }) ||
      std::any_of(session_pending_.begin(), session_pending_.end(), [](const auto& q) { return q.scene >= 0; })) {
    reject(SessionResult::Busy);
    return;
  }
  switch (snap_->song_admission) {
    case SongAdmission::Empty: reject(SessionResult::Empty); return;
    case SongAdmission::Invalid: reject(SessionResult::Invalid); return;
    case SongAdmission::Conflict: reject(SessionResult::Conflict); return;
    case SongAdmission::Unsupported: reject(SessionResult::Unsupported); return;
    case SongAdmission::Ready: break;
  }
  const auto& plan = snap_->song_plan;
  if (plan.epoch != snap_->session.epoch || plan.generation != snap_->session.generation ||
      plan.bar_ticks != snap_->bar_ticks || plan.count < 1 || plan.count > kMaxSongSections ||
      plan.total_ticks <= 0) { reject(SessionResult::Stale); return; }
  const bool wraps = snap_->loop && tick_ < snap_->loop_end;
  if (tempo_override_ > 0 || !std::isfinite(snap_->tempo) || snap_->tempo <= 0 ||
      tick_ < 0 || (!wraps && tick_ + plan.total_ticks + 1 > std::numeric_limits<Tick>::max())) {
    reject(SessionResult::Unsupported);
    return;
  }
  song_previous_mode_ = session_mode_.load();
  song_sequence_ = sequence;
  song_entry_ = -1;
  song_origin_ = tick_;  // launch the first Scene at phase zero, regardless of the Arrangement cursor
  cue_song_entry(0);
  session_mode_.store(true);
  apply_command(Command{Command::Play, 0, 0, 0, nullptr});
  // Starting in the remainder of a split audio grid must not advance one clock ahead of the other.
  phase_clock_ = anchor_clock_ = clock_ + (kSubBlock - clock_ % kSubBlock) % kSubBlock;
  publish_song(SessionResult::Queued);
  reply_session(sequence, SessionResult::Queued);
}

void Engine::finish_song(SessionResult result) {
  if (!song_sequence_) return;
  arp_transport_change(false);
  // A Song owns the transport it explicitly started. Remove only sequenced gates; an external
  // keyboard, a held performance pad and a timed audition have their own owners and releases.
  // Plugins with an audible background arrangement were refused at UI-side preflight.
  if (playing_.load() && snap_->midi_clock_out) midi_out(MidiMessage{0xFC, 0, 0}, clock_);
  playing_.store(false);
  clear_session();  // specifically releases the outgoing run, CC holds and per-track expression
  for (auto& v : voices_)
    if (v->sequenced && v->track >= 0 && v->gate > 0) release(*v);
  for (auto& off : pending_offs_) {
    if (off.samples <= 0 || off.track < 0) continue;  // timed audition is not Song content
    release_midi(MidiEvent{MidiEvent::Message, clock_, 0, {off.status, off.pitch, 0}});
    off.samples = 0;
  }
  // Unclaimed Arrangement tracks can have held automation too. Release its ownership, not an
  // independent live axis on such a track; update_performance returns unowned wires to baseline.
  std::fill(std::begin(lane_counts_), std::end(lane_counts_), 0);
  reset_midi_cc();
  session_mode_.store(song_previous_mode_);
  publish_session_captures();
  clear_song_status(result);
  stop_generation_.fetch_add(1, std::memory_order_release);
}

Engine::SessionState Engine::session_state(int column) const {
  if (column < 0 || column >= kColumns) return {};
  return unpack_session_state(session_columns_.load(), column);
}

std::array<Engine::SessionState, SessionGrid::kColumns> Engine::session_states() const {
  std::array<SessionState, kColumns> states;
  const uint64_t packed = session_columns_.load();
  for (int column = 0; column < kColumns; ++column)
    states[column] = unpack_session_state(packed, column);
  return states;
}

Engine::SessionCaptureStamp Engine::session_capture(int column) const {
  if (column < 0 || column >= kColumns) return {};
  const auto& c = capture_columns_[column];
  // Bounded read-only sample. Never wait for a preempted audio thread. Sequentially consistent
  // payload accesses also make a read spanning an identity/length change distinguishable.
  for (int attempt = 0; attempt < 3; ++attempt) {
    const uint64_t version = c.version.load();
    if (version & 1) continue;
    SessionCaptureStamp out;
    out.run = c.run.load();
    if (!out.run) return {};
    out.epoch = c.epoch.load();
    out.scene = c.scene.load();
    out.track = c.track.load();
    out.clip = c.clip.load();
    out.length = c.length.load();
    out.elapsed = c.elapsed.load();
    out.note_revision = c.note_revision.load();
    if (version == c.version.load() && out.length > 0) {
      out.local = Tick(out.elapsed % out.length);
      return out;
    }
  }
  return {};
}

void Engine::publish_session_captures() {
  // No pointers leave this callback. active.last is the SAME unwrapped tick just visited by
  // schedule_session_notes, with the scheduler's tolerance; the Arrangement playhead may wrap.
  const SnapSession* grid = snap_ && playing_.load(std::memory_order_relaxed) &&
      session_mode_.load(std::memory_order_relaxed) ? &snap_->session : nullptr;
  if (!grid && !capture_visible_) return;
  capture_visible_ = false;
  for (int i = 0; i < kColumns; ++i) {
    auto& c = capture_columns_[i];
    const auto& active = session_runs_[i];
    const auto* col = grid ? &grid->columns[i] : nullptr;
    const auto* slot = col && !fill_run(i) && active.run && active.scene >= 0 && active.scene < kScenes &&
        col->render_index >= 0 && col->render_index < int(snap_->tracks.size()) &&
        snap_->tracks[col->render_index].audible ? &col->slots[active.scene] : nullptr;
    const uint64_t previous = c.run.load(std::memory_order_relaxed);  // sole writer
    if (!slot || !slot->clip || slot->clip->length <= 0 ||
        !(active.last >= 0 && active.last < double(std::numeric_limits<int64_t>::max()))) {
      if (previous) c.run.store(0);  // single-word invalidation; all other words stay unchanged
      continue;
    }
    capture_visible_ = true;
    const int64_t elapsed = int64_t(active.last);
    const Tick length = slot->clip->length;
    // A run is unique to its epoch+scene+track+clip and cannot be reused after relaunch.
    // Most grids need at most one store. A track move or a clip resize is a new publication.
    if (previous == active.run && c.length.load(std::memory_order_relaxed) == length &&
        c.note_revision.load(std::memory_order_relaxed) == active.note_applied_revision) {
      if (c.elapsed.load(std::memory_order_relaxed) != elapsed) c.elapsed.store(elapsed);
      continue;
    }
    const uint64_t version = c.version.load(std::memory_order_relaxed);
    c.version.store(version + 1);
    c.epoch.store(grid->epoch);
    c.scene.store(grid->scenes[active.scene]);
    c.track.store(col->track);
    c.clip.store(slot->id);
    c.length.store(length);
    c.elapsed.store(elapsed);
    c.note_revision.store(active.note_applied_revision);
    c.run.store(active.run);
    c.version.store(version + 2);
  }
}

void Engine::publish_session() {
  uint64_t packed = 0;
  for (int column = 0; column < kColumns; ++column) {
    const uint64_t active = uint64_t(session_runs_[column].scene + 1);
    const uint64_t queued = uint64_t(session_pending_[column].scene + 1);
    packed |= (active | (queued << 4)) << (kBitsPerColumn * column);
  }
  session_columns_.store(packed);
}

void Engine::reply_session(uint64_t sequence, SessionResult result) {
  if (sequence >= reply_sequence(session_reply_.load()))
    session_reply_.store((sequence << 8) | uint8_t(result));
}

void Engine::apply_session(const SessionRequest& request, uint64_t sequence) {
  const bool start = request.action == SessionAction::StartSong;
  if (!snap_ || !snap_->session.epoch || !workers_.empty()) {
    if (start && !song_sequence_) publish_song(SessionResult::Unavailable);
    reply_session(sequence, SessionResult::Unavailable);
    return;
  }
  const SnapSession& grid = snap_->session;
  if (sequence <= applied_stop_ || request.epoch != grid.epoch ||
      request.version != snap_->revision || request.generation != grid.generation) {
    if (start && !song_sequence_) publish_song(SessionResult::Stale);
    reply_session(sequence, SessionResult::Stale);
    return;
  }
  if (start) { start_song(sequence); return; }
  // A different command cannot replace just part of the Song's preflighted scene group.
  if (song_sequence_) { reply_session(sequence, SessionResult::Busy); return; }
  if (request.action == SessionAction::Enter || request.action == SessionAction::Exit) {
    if (playing_.load()) {
      reply_session(sequence, SessionResult::Busy);
      return;
    }
    if (request.action == SessionAction::Enter) session_mode_.store(true);
    else if (session_mode_.load()) leave_session();
    reply_session(sequence, SessionResult::Applied);
    return;
  }
  const bool running = playing_.load();
  const bool scene = request.action == SessionAction::LaunchScene;
  const bool stop = request.action == SessionAction::StopTrack;
  const bool give_back = request.action == SessionAction::ReturnTrack;
  const auto selected = std::find(grid.scenes.begin(), grid.scenes.end(), request.scene);
  const int row = int(selected - grid.scenes.begin());
  if (!stop && !give_back && (!request.scene || selected == grid.scenes.end())) {
    reply_session(sequence, SessionResult::Invalid);
    return;
  }
  int target = -1;
  if (!scene) {
    for (int col = 0; col < kColumns; ++col)
      if (request.track && grid.columns[col].track == request.track) target = col;
    if (target < 0 || grid.columns[target].render_index < 0) {
      reply_session(sequence, SessionResult::Invalid);
      return;
    }
  }
  if (request.cancel_cue && target >= 0 && session_pending_[target].scene >= 0) {
    session_pending_[target] = {};
    publish_session();
    reply_session(sequence, SessionResult::Applied);
    return;
  }
  // STOP and return while stopped change only the selected owner; neither starts transport.
  if (!running && !scene && (stop || give_back)) {
    arp_handoff(grid.columns[target].render_index);
    release_track_expression(grid.columns[target].render_index);
    session_pending_[target] = {};
    session_runs_[target] = {};
    if (stop) session_runs_[target].scene = kMute;
    if (stop) session_mode_.store(true);
    else if (std::none_of(session_runs_.begin(), session_runs_.end(),
                         [](const auto& r) { return r.scene >= 0; }))
      session_mode_.store(false);
    publish_session();
    reply_session(sequence, SessionResult::Applied);
    return;
  }
  if (give_back && session_runs_[target].scene < 0) {
    // It was only queued, not yet owned. Let Arrangement continue with no hole at the bar.
    session_pending_[target] = {};
    if (std::none_of(session_runs_.begin(), session_runs_.end(), [](const auto& r) { return r.scene >= 0; }) &&
        std::none_of(session_pending_.begin(), session_pending_.end(), [](const auto& q) { return q.scene >= 0; }))
      session_mode_.store(false);
    publish_session();
    reply_session(sequence, SessionResult::Applied);
    return;
  }
  const bool quantized_launch = !stop && !give_back && !request.immediate;
  const int bars = quantized_launch ? int(request.launch_quantization) : 1;
  if ((bars != 1 && bars != 2 && bars != 4) || snap_->bar_ticks <= 0) {
    reply_session(sequence, SessionResult::Invalid);
    return;
  }
  const double quantum = double(snap_->bar_ticks) * bars;
  const double tps = tempo() * kTicksPerQuarter / (60.0 * kSampleRate);
  // Global musical grid (tick zero), independent of the Arrangement loop or which Clip is active.
  // This absolute unwrapped edge is stored with the request, never recalculated by later menu changes.
  const double now = running ? transport_phase(clock_, tps) : tick_;
  double boundary = now;
  if (quantized_launch || (running && !first_block_ && !request.immediate)) {
    const double current_edge = std::floor((now + kTickTolerance) / quantum) * quantum;
    // A stopped/inaugural downbeat is still available. From a stopped mid-grid cursor, start
    // advancing that same transport and leave the prior track source alone until the next edge.
    boundary = (!running || first_block_) && std::abs(now - current_edge) <= kTickTolerance
        ? current_edge : current_edge + quantum;
  }
  auto candidate = session_pending_;
  bool content = false, changed = false;
  for (int col = 0; col < kColumns; ++col) {
    if (!scene && col != target) continue;
    if (!stop && !give_back) {
      const auto& slot = grid.columns[col].slots[row];
      if (slot.id && !slot.clip) {
        reply_session(sequence, SessionResult::Invalid);
        return;
      }
      content |= slot.clip != nullptr;
      if (!slot.clip && !slot.stop) continue;
      candidate[col] = {slot.clip ? row : kMute, sequence, boundary, request.immediate, false, row};
    } else {
      candidate[col] = {give_back ? kReturn : kMute, sequence, boundary, request.immediate};
    }
    changed = true;
  }
  if (!changed) {
    reply_session(sequence, SessionResult::Empty);
    return;
  }
  if (!running && !content) {
    // Triggering a STOP cell (including a STOP-only scene) arms silence without pressing Play.
    for (int col = 0; col < kColumns; ++col) {
      if (candidate[col].sequence != sequence) continue;
      arp_handoff(grid.columns[col].render_index);
      release_track_expression(grid.columns[col].render_index);
      session_runs_[col] = {};
      session_runs_[col].scene = kMute;
      session_pending_[col] = {};
    }
    session_mode_.store(true);
    publish_session();
    reply_session(sequence, SessionResult::Applied);
    return;
  }
  std::array<int, kColumns> rows{};
  for (int col = 0; col < kColumns; ++col) {
    const auto& item = candidate[col];
    // A different column may already have an earlier cue at another quantization. Predict
    // its owner at this edge; session_grid still rechecks the actual MIDI wire plan when due.
    rows[col] = item.scene >= 0 && item.tick <= boundary + kTickTolerance ? item.scene : session_runs_[col].scene;
  }
  if (!content) {
    for (auto& item : candidate)
      if (item.sequence == sequence) item.release_only = true;
  }
  if (content && session_cc_conflict(*snap_, rows)) {
    reply_session(sequence, SessionResult::Conflict);
    return;
  }
  session_mode_.store(true);
  session_pending_ = candidate;
  if (!running) {
    apply_command(Command{Command::Play, 0, 0, 0, nullptr});
    // Both projections begin at the current Arrangement playhead, on the same audio grid.
    phase_clock_ = anchor_clock_ = clock_ + (kSubBlock - clock_ % kSubBlock) % kSubBlock;
  }
  publish_session();
  reply_session(sequence, SessionResult::Queued);
}

void Engine::release_session(int column) {
  const auto& source = session_runs_[column];
  const auto& binding = snap_->session.columns[column];
  const int track = binding.render_index;
  if (track < 0) return;
  arp_handoff(track);
  release_track_expression(track);
  if (source.scene == kMute) return;
  release_sequence_owner(track, binding.track, source.run);
  lane_counts_[track] = 0;
  cc_sent_[track][0] = cc_sent_[track][1] = -1;
  cc_held_until_[track][0] = cc_held_until_[track][1] = 0;
}

void Engine::clear_session(bool keep_ownership) {
  for (int col = 0; col < kColumns; ++col) {
    auto& active = session_runs_[col];
    if (active.scene < 0) continue;
    release_session(col);
    const bool keep = keep_ownership && !active.temporary_stop;
    active = {};
    if (keep) active.scene = kMute;
  }
  session_pending_ = {};
  publish_session();
}

void Engine::leave_session() {
  if (axis_track_ >= 0) release_track_expression(axis_track_);
  clear_session();
  session_mode_.store(false);
  // The Arrangement clock never stopped. Do not seek, restart or re-send MIDI Start.
}

void Engine::reconcile_session_pending(const Snapshot& next, const std::array<int, kMaxTracks>& track_map) {
  if (std::none_of(session_pending_.begin(), session_pending_.end(),
                   [](const auto& item) { return item.scene >= 0; })) return;
  const auto& old = *snap_;
  const bool same_clock_and_grid = old.session.epoch == next.session.epoch &&
      old.session.generation == next.session.generation && old.tempo == next.tempo &&
      old.bar_ticks == next.bar_ticks;
  const auto destination = [&](int col, const SessionPending& item) {
    if (!same_clock_and_grid) return -1;
    const auto& source = old.session.columns[col];
    const int from = source.render_index;
    if (!source.track || from < 0 || from >= kMaxTracks || from >= int(old.tracks.size())) return -1;
    const int track = track_map[from];
    if (track < 0) return -1;
    const auto& before = old.tracks[from];
    const auto& after = next.tracks[track];
    const bool midi = before.instrument == InstrumentType::MidiOut;
    if (before.audible != after.audible ||
        (midi && (before.midi_channel != after.midi_channel || before.midi_cc[0] != after.midi_cc[0] ||
                  before.midi_cc[1] != after.midi_cc[1]))) return -1;
    const int dst = after.session_column;
    if (dst < 0 || dst >= kColumns) return -1;
    const auto& column = next.session.columns[dst];
    if (column.track != source.track || column.render_index != track) return -1;
    if (item.source_row < 0) return dst;  // explicit StopTrack or ReturnTrack, not from a cell
    const int row = item.source_row;
    if (row >= kScenes || old.session.scenes[row] != next.session.scenes[row]) return -1;
    const auto& old_slot = source.slots[row];
    const auto& new_slot = column.slots[row];
    if (item.scene == kMute)
      return old_slot.stop && new_slot.stop && !old_slot.id && !new_slot.id ? dst : -1;
    if (!old_slot.clip || !new_slot.clip || old_slot.id != new_slot.id ||
        old_slot.clip->length != new_slot.clip->length || (midi && old_slot.cc != new_slot.cc)) return -1;
    // Notes and non-wire parameters can change within the same clip. The cue uses the new
    // payload, at its original tick. New conflicts with other tracks are checked at that tick.
    return dst;
  };
  std::array<int, kColumns> destinations{};
  std::array<uint64_t, kColumns> stale{};
  uint64_t cancelled = 0;
  for (int col = 0; col < kColumns; ++col) {
    const auto& item = session_pending_[col];
    if (item.scene < 0) continue;
    destinations[col] = destination(col, item);
    if (destinations[col] >= 0) continue;
    stale[col] = item.sequence;
    cancelled = std::max(cancelled, item.sequence);
  }
  std::array<SessionPending, kColumns> retained{};
  for (int col = 0; col < kColumns; ++col) {
    const auto& item = session_pending_[col];
    // A scene's clip launches and STOP cells share its sequence: do not carry one surviving
    // column without the rest of its still-queued group. More recent per-track actions still win.
    if (item.scene >= 0 && destinations[col] >= 0 &&
        std::find(stale.begin(), stale.end(), item.sequence) == stale.end())
      retained[destinations[col]] = item;
  }
  session_pending_ = retained;
  if (cancelled) reply_session(cancelled, SessionResult::Stale);
}

void Engine::reconcile_session_snapshot(const Snapshot& next, bool reconcile_voices) {
  const Snapshot& old = *snap_;
  // Every read of outgoing sources (and their note-offs) occurs before the old Snapshot is retired.
  // Compatible content/recording edits can ride the same runs; a changed Scene, route, clock or
  // unplayable future section must stop the whole chain, never just drop a single pending column.
  const bool same_epoch = old.session.epoch == next.session.epoch;
  if (!same_epoch && session_mode_.load()) {
    if (song_sequence_) clear_song_status(SessionResult::Stale);
    // Preserve the existing project-replacement panic for physical pads and their old routes.
    apply_command(Command{Command::Stop, 0, 0, 0, nullptr});
    leave_session();
  } else if (song_sequence_ && !compatible_song_snapshots(old, next)) {
    finish_song(next.song_admission == SongAdmission::Conflict ? SessionResult::Conflict : SessionResult::Stale);
  }
  // Map old identities before handing the old snapshot to its retirement queue.
  // A sample or MIDI gate must never silently migrate to the new occupant of its index.
  std::array<int, kMaxTracks> to{};
  to.fill(-1);
  for (int i = 0; same_epoch && i < int(old.tracks.size()) && i < kMaxTracks; ++i) {
    const auto& was = old.tracks[i];
    if (!was.track_id) continue;
    for (int j = 0; j < int(next.tracks.size()); ++j)
      if (next.tracks[j].track_id == was.track_id && next.tracks[j].instrument == was.instrument) {
        to[i] = j;
        break;
      }
  }

  if (session_mode_.load()) {
    std::array<SessionRun, kColumns> retained{};
    for (int col = 0; col < kColumns; ++col) {
      const auto& active = session_runs_[col];
      if (active.scene < 0) continue;
      const auto& was = old.session.columns[col];
      if (was.render_index < 0 || was.render_index >= kMaxTracks ||
          was.render_index >= int(old.tracks.size())) continue;
      const int j = to[was.render_index];
      const int dst = j >= 0 ? next.tracks[j].session_column : -1;
      const auto& old_track = old.tracks[was.render_index];
      if (dst >= 0 && (active.scene == kMute ||
          (next.session.scenes[active.scene] == old.session.scenes[active.scene] &&
           next.session.columns[dst].slots[active.scene].clip &&
           next.session.columns[dst].slots[active.scene].id == was.slots[active.scene].id &&
           (old_track.instrument != InstrumentType::MidiOut ||
            (old_track.midi_channel == next.tracks[j].midi_channel &&
             old_track.midi_cc[0] == next.tracks[j].midi_cc[0] &&
             old_track.midi_cc[1] == next.tracks[j].midi_cc[1]))))) {
        retained[dst] = active;
        if (active.scene == kMute) continue;
        auto& run = retained[dst];
        const auto& before = was.slots[active.scene];
        const auto& column = next.session.columns[dst];
        const auto& after = column.slots[active.scene];
        if (run.earlier_notes && (after.clip->length != run.earlier_notes->length ||
                                 old_track.track_reset != next.tracks[j].track_reset)) {
          run.note_owner = nullptr;
          run.earlier_notes = nullptr;
        }
        const auto& edit = column.note_edit;
        if (edit.revision > run.note_edit_revision && edit.run == run.run &&
            edit.key.epoch == next.session.epoch && edit.key.track == column.track &&
            edit.key.scene == next.session.scenes[active.scene] && edit.clip == after.id &&
            before.clip->length == after.clip->length && before.cc == after.cc &&
            old_track.track_reset == next.tracks[j].track_reset) {
          if (!run.earlier_notes) {
            run.note_owner = &old;
            run.earlier_notes = before.clip;
            const double length = before.clip->length;
            run.note_edge = (std::floor(std::max(run.last, 0.0) / length) + 1.0) * length;
          }
          // Latest submitted content wins up to this boundary; the baseline
          // remains the actual sounding variant, not an unheard intermediate.
          run.note_edit_revision = edit.revision;
        }
      } else {
        release_session(col);
        if (dst >= 0) retained[dst].scene = kMute;  // changed/deleted binding: do not play another clip
      }
    }
    session_runs_ = retained;
    reconcile_session_pending(next, to);
    publish_session();
  }
  // Keep the original wire channel/pitch for the Off, even if new routing is different.
  for (auto& p : pending_offs_) {
    if (p.samples <= 0 || p.track < 0 || p.epoch != old.session.epoch || !p.track_id) continue;
    const int j = p.track < kMaxTracks ? to[p.track] : -1;
    if (j >= 0 && next.tracks[j].track_id == p.track_id &&
        (next.tracks[j].midi_channel & 15) == (p.status & 15)) p.track = j;
    else {
      release_midi(MidiEvent{MidiEvent::Message, clock_, 0, MidiMessage{p.status, p.pitch, 0}});
      p.samples = 0;
    }
  }
  if (reconcile_voices) {
    // Group routing uses its broader source map for *all* audio owners, exactly once.
    for (auto& v : voices_) {
      const bool pad = v->live_owner >= int(kTrackLiveKeys + kPerformanceInputStart);
      if ((v->sequenced || pad || v->arp_source) && v->track >= 0 && v->track < int(old.tracks.size()) && old.tracks[v->track].track_id)
        v->track = v->track < kMaxTracks ? to[v->track] : -1;
    }
  }
  // Controller cache and hold duration follow the physical track across reordering.
  int16_t sent[kMaxTracks][2];
  uint64_t held[kMaxTracks][2];
  for (int i = 0; i < kMaxTracks; ++i)
    for (int k = 0; k < 2; ++k) { sent[i][k] = cc_sent_[i][k]; held[i][k] = cc_held_until_[i][k]; }
  reset_midi_cc();
  for (int i = 0; i < kMaxTracks; ++i)
    if (to[i] >= 0 && to[i] < kMaxTracks) {
      const auto& before = old.tracks[i];
      const auto& after = next.tracks[to[i]];
      for (int k = 0; k < 2; ++k)
        if (before.midi_channel == after.midi_channel && before.midi_cc[k] == after.midi_cc[k]) {
          cc_sent_[to[i]][k] = sent[i][k];
          cc_held_until_[to[i]][k] = held[i][k];
        }
    }
}

bool Engine::session_pins(const Snapshot* snapshot) const noexcept {
  return std::any_of(session_runs_.begin(), session_runs_.end(), [snapshot](const auto& run) {
    return run.note_owner == snapshot;
  });
}

void Engine::publish_retired_snapshot(Snapshot* snapshot) noexcept {
  const uint64_t revision = observer_ ? snapshot->revision : 0;
  if (observer_) observer_->snapshot_event(Observer::SnapshotEvent::LastRead, revision);
  outgoing_.push(snapshot);  // the sole producer has already reserved room
  if (observer_) observer_->snapshot_event(Observer::SnapshotEvent::Published, revision);
}

void Engine::collect_session_note_owners() noexcept {
  for (auto& owner : session_note_owners_) {
    if (!owner || session_pins(owner)) continue;
    if (!outgoing_.has_space()) return;  // never free or publish early on the audio thread
    publish_retired_snapshot(owner);
    owner = nullptr;
  }
}

int Engine::session_column_for_track(int track) const {
  return track >= 0 && track < int(snap_->tracks.size()) ? snap_->tracks[track].session_column : -1;
}

uint64_t Engine::session_run_for_track(int track) const {
  const int col = session_column_for_track(track);
  return col >= 0 ? session_runs_[col].run : 0;
}

void Engine::session_trace(SessionEvent::Kind kind, uint64_t run, int id, float value, uint64_t sample,
                           uint64_t occurrence) {
  if (!observer_ || !run) return;
  if (fill_.mask) for (const auto& source : fill_.tracks) {
    if (source.run != run) continue;
    observer_->session_event(SessionEvent{kind, fill_.key.epoch, snap_->revision, fill_.key.token,
        source.track, run, sample, occurrence, source.clip, grid_phase_,
        std::clamp(grid_phase_ - fill_.origin, 0., fill_.end - fill_.origin), id, -1, value});
    return;
  }
  for (int col = 0; col < kColumns; ++col) {
    const auto& active = session_runs_[col];
    if (active.run != run) continue;
    const auto& column = snap_->session.columns[col];
    const auto& slot = column.slots[active.scene];
    observer_->session_event(SessionEvent{kind, snap_->session.epoch, snap_->revision, active.sequence,
        column.track, run, sample, occurrence, slot.id, grid_phase_,
        std::fmod(std::max(0.0, grid_phase_ - active.origin), slot.clip->length), id,
        snap_->tracks[column.render_index].instrument == InstrumentType::MidiOut
            ? snap_->tracks[column.render_index].midi_channel & 15 : -1,
        value});
    return;
  }
}

void Engine::session_grid(double tps, double now) {
  if (song_sequence_ && song_next_ < 0) {
    const double end = song_origin_ + snap_->song_plan.total_ticks;
    if (end <= now + kTickTolerance) {
      for (int c = 0; c < kColumns; ++c)
        if (session_runs_[c].run)
          schedule_session_notes(c, std::nextafter(end - session_runs_[c].origin, -INFINITY), tps);
      // The callback evaluates the edge on its sample grid; report the exact musical end
      // rather than the first fractional tick beyond it. Keep Arrangement's loop coordinate.
      const double overshoot = std::max(0.0, now - end);
      double final_tick = tick_ - overshoot;
      if (snap_->loop && looped_ && final_tick < snap_->loop_start &&
          tick_ >= snap_->loop_start && tick_ < snap_->loop_end)
        final_tick += double(snap_->loop_end) - snap_->loop_start;
      if (std::abs(final_tick - std::round(final_tick)) < kTickTolerance) final_tick = std::round(final_tick);
      if (snap_->loop && looped_ && final_tick == snap_->loop_end) final_tick = snap_->loop_start;
      tick_ = final_tick;
      elapsed_ = snap_->song_plan.total_ticks;
      finish_song(SessionResult::Applied);
      return;
    }
  }
  const bool song_edge = song_sequence_ && song_next_ >= 0 &&
      song_origin_ + snap_->song_plan.entries[song_next_].start <= now + kTickTolerance;
  std::array<int, kColumns> rows{};
  bool check_launch = false;
  for (int col = 0; col < kColumns; ++col) {
    const auto& pending = session_pending_[col];
    const bool due = pending.scene >= 0 && pending.tick <= now + kTickTolerance;
    check_launch |= due && !pending.release_only;
    rows[col] = due ? pending.scene : session_runs_[col].scene;
  }
  // A later launch or cancellation can change the plan after it was accepted.
  const bool conflict = check_launch && session_cc_conflict(*snap_, rows);
  if (song_edge && conflict) { finish_song(SessionResult::Conflict); return; }
  uint64_t applied = 0;
  SessionResult result = SessionResult::Applied;
  bool returned = false;
  for (int col = 0; col < kColumns; ++col) {
    auto& pending = session_pending_[col];
    if (pending.scene < 0 || pending.tick > now + kTickTolerance) continue;
    const bool accepted = !conflict || pending.release_only;
    if (accepted) {
      auto& active = session_runs_[col];
      const bool was_claimed = active.scene >= 0;
      if (active.run && !pending.immediate) {
        // An outgoing clip may still have an onset in the fraction of a sub-block
        // preceding the bar. Include that fraction, but exclude the incoming downbeat.
        schedule_session_notes(col, std::nextafter(pending.tick - active.origin, -INFINITY), tps);
      }
      if (was_claimed || pending.scene != kReturn) {
        // A cue under an audible Fill updates the base source but does not own
        // the Fill, live pads or axes. Its old sequence already left on punch-in.
        if (!fill_run(col)) release_session(col);
      }
      if (pending.scene == kReturn) take_->interrupt(SessionTake::Mixed);
      else if (pending.immediate) take_->interrupt(SessionTake::Unsupported);
      const double origin = pending.immediate ? now : pending.tick;
      if (pending.scene == kReturn) {
        active = {};
        returned = true;
        // Session evaluates a quantized edge on the first sub-block on or after it.
        // Chase only onsets in that sub-block fragment, never an older sustained note.
        // Arrangement's normal forward scheduler handles everything from tick_ onwards.
        if (!fill_run(col) && was_claimed && !pending.immediate && now > origin + kTickTolerance) {
          const int ti = snap_->session.columns[col].render_index;
          double from = tick_ - (now - origin);
          if (std::abs(from - std::round(from)) < kTickTolerance) from = std::round(from);
          const double ls = snap_->loop_start, le = snap_->loop_end;
          if (snap_->loop && looped_ && from < ls && tick_ >= ls && tick_ < le) {
            schedule_arrangement_track(ti, le - (ls - from), le, tps);
            from = ls;
          }
          if (from < tick_) schedule_arrangement_track(ti, std::max(0.0, from), tick_, tps);
        }
      } else if (pending.scene == kMute) {
        active = {};
        active.scene = kMute;
      } else {
        active = SessionRun{pending.scene, ++session_run_counter_, pending.sequence, origin, -1};
        session_trace(SessionEvent::Switch, active.run, pending.scene, float(origin), clock_);
      }
    }
    if (pending.sequence >= applied) {
      applied = pending.sequence;
      result = accepted ? SessionResult::Applied : SessionResult::Conflict;
    }
    pending = {};
  }
  if (applied) {
    if (returned && std::none_of(session_runs_.begin(), session_runs_.end(),
                                 [](const auto& r) { return r.scene >= 0; }) &&
        std::none_of(session_pending_.begin(), session_pending_.end(),
                     [](const auto& p) { return p.scene >= 0; }))
      session_mode_.store(false);
    publish_session();
    reply_session(applied, result);
  }

  // A rest-only section has no pending columns but is still one real Song entry. Install the
  // next entry here, BEFORE Arrangement looks ahead for onsets in the current grid block.
  if (song_edge) {
    song_entry_ = song_next_;
    song_next_ = -1;
    if (song_entry_ + 1 < snap_->song_plan.count) cue_song_entry(song_entry_ + 1);
    publish_song(SessionResult::Applied);
    reply_session(song_sequence_, SessionResult::Applied);
  }

  // The view of the active source is shared by the lane and note consumers.
  for (int col = 0; col < kColumns; ++col) {
    auto& active = session_runs_[col];
    if (active.scene < 0) continue;
    const auto& column = snap_->session.columns[col];
    const int track = column.render_index;
    if (track < 0) continue;
    lane_counts_[track] = 0;
    if (active.scene == kMute) continue;
    const double at = std::max(0.0, now - active.origin);
    if (fill_run(col) || !snap_->tracks[track].audible) {
      advance_silent_session_run(active, at + kTickTolerance);
      continue;
    }
    const auto& clip = *column.slots[active.scene].clip;
    const double length = clip.length;
    const Tick local = Tick(std::fmod(at + kTickTolerance, length));
    int& count = lane_counts_[track];
    for (const Lane& lane : clip.lanes) {
      if (count == kMaxLanesPerClip) break;
      const float value = lane.value_at(local);
      lane_values_[track][count++] = {lane.param, value};
      session_trace(SessionEvent::Lane, active.run, lane.param, value, clock_);
    }
    schedule_session_notes(col, at + kTickTolerance, tps);
  }
  publish_session_captures();
}

void Engine::schedule_session_notes(int col, double end, double tps) {
  auto& active = session_runs_[col];
  if (end <= active.last) return;
  if (fill_run(col)) { advance_silent_session_run(active, end); return; }
  const auto& column = snap_->session.columns[col];
  if (column.render_index < 0 || !snap_->tracks[column.render_index].audible) return;
  const auto schedule = [&](const SnapClip& clip, double through) {
    if (through <= active.last) return;
    const double length = clip.length;
    for (double turn = std::floor(std::max(active.last, 0.0) / length) * length; turn <= through; turn += length) {
      const auto begin = std::upper_bound(clip.notes.begin(), clip.notes.end(), active.last - turn,
                                         [](double tick, const Note& note) { return tick < note.start; });
      for (auto it = begin; it != clip.notes.end() && turn + it->start <= through; ++it)
        start_note(column.render_index, *it, tps, clip, active.run);
    }
    active.last = through;
  };
  if (active.earlier_notes) {
    if (end < active.note_edge) { schedule(*active.earlier_notes, end); return; }
    schedule(*active.earlier_notes, std::nextafter(active.note_edge, -INFINITY));
    active.note_owner = nullptr;  // used only at onsets; voices keep their original gate and own data
    active.earlier_notes = nullptr;
    active.note_applied_revision = active.note_edit_revision;
  }
  schedule(*column.slots[active.scene].clip, end);
}

}  // namespace twill
