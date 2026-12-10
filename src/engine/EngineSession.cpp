#include "engine/Engine.h"

#include <algorithm>
#include <bitset>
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
    const auto* slot = col && active.run && active.scene >= 0 && active.scene < kScenes &&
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
    if (previous == active.run && c.length.load(std::memory_order_relaxed) == length) {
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
  if (!snap_ || !snap_->session.epoch || !workers_.empty()) {
    reply_session(sequence, SessionResult::Unavailable);
    return;
  }
  const SnapSession& grid = snap_->session;
  if (sequence <= applied_stop_ || request.epoch != grid.epoch ||
      request.version != snap_->revision || request.generation != grid.generation) {
    reply_session(sequence, SessionResult::Stale);
    return;
  }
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
  const double bar = snap_->bar_ticks;
  const double tps = tempo() * kTicksPerQuarter / (60.0 * kSampleRate);
  const double now = running ? transport_phase(clock_, tps) : tick_;
  const double boundary = running && !first_block_ && !request.immediate ?
      (std::floor((now + kTickTolerance) / bar) + 1) * bar : now;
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
    rows[col] = item.scene >= 0 && item.tick == boundary ? item.scene : session_runs_[col].scene;
  }
  if (!content) {
    for (auto& item : candidate)
      if (item.sequence == sequence) item.release_only = true;
  }
  if (content && session_cc_conflict(rows)) {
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

bool Engine::session_cc_conflict(const std::array<int, kColumns>& rows) const {
  // Same channel + controller is one physical wire. Incoming Session locks/lanes
  // cannot take that wire from another Session or from another track's Arrangement
  // (which may be returned at any time). Arrangement-only collisions keep their legacy behavior.
  const auto& grid = snap_->session;
  std::bitset<16 * 128> sessions;
  for (int col = 0; col < kColumns; ++col) {
    const int row = rows[col];
    const auto& column = grid.columns[col];
    if (row < 0 || row >= kScenes || column.render_index < 0) continue;
    const auto& track = snap_->tracks[column.render_index];
    const uint8_t cc = column.slots[row].cc;
    if (!cc || track.instrument != InstrumentType::MidiOut || !track.audible) continue;
    const int channel = (track.midi_channel & 15) * 128;
    for (int i = 0; i < 2; ++i) {
      if (!(cc & (1 << i))) continue;
      const int controller = track.midi_cc[i] & 127;
      if (sessions.test(channel + controller)) return true;
      for (const auto& other : snap_->tracks) {
        if (&other == &track || !other.audible || other.instrument != InstrumentType::MidiOut ||
            (other.midi_channel & 15) != (track.midi_channel & 15)) continue;
        for (int j = 0; j < 2; ++j)
          if ((other.arrangement_cc & (1 << j)) && (other.midi_cc[j] & 127) == controller) return true;
      }
    }
    // CC A and B may intentionally target the same controller within one track.
    for (int i = 0; i < 2; ++i)
      if (cc & (1 << i)) sessions.set(channel + (track.midi_cc[i] & 127));
  }
  return false;
}

void Engine::release_session(int column) {
  const auto& source = session_runs_[column];
  const auto& binding = snap_->session.columns[column];
  const int track = binding.render_index;
  if (track < 0) return;
  release_track_expression(track);
  if (source.scene == kMute) return;
  // run == 0 is Arrangement only for sequenced owners. Never touch live/preview/other tracks.
  for (auto& v : voices_)
    if (v->track == track && v->sequenced && v->session_run == source.run && v->gate > 0)
      release(*v);
  for (auto& p : pending_offs_)
    if (p.samples > 0 && p.track >= 0 && p.epoch == snap_->session.epoch &&
        p.track_id == binding.track && p.run == source.run) {
      session_trace(SessionEvent::Off, p.run, p.pitch, 0, clock_, p.occurrence);
      release_midi(MidiEvent{MidiEvent::Message, clock_, 0, MidiMessage{p.status, p.pitch, 0}});
      p.samples = 0;
    }
  lane_counts_[track] = 0;
  cc_sent_[track][0] = cc_sent_[track][1] = -1;
  cc_held_until_[track][0] = cc_held_until_[track][1] = 0;
}

void Engine::clear_session(bool keep_ownership) {
  for (int col = 0; col < kColumns; ++col) {
    auto& active = session_runs_[col];
    if (active.scene < 0) continue;
    release_session(col);
    active = {};
    if (keep_ownership) active.scene = kMute;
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

void Engine::reconcile_session_snapshot(const Snapshot& next) {
  const Snapshot& old = *snap_;
  const bool same_epoch = old.session.epoch == next.session.epoch;
  if (!same_epoch && session_mode_.load()) {
    apply_command(Command{Command::Stop, 0, 0, 0, nullptr});
    leave_session();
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
  for (auto& v : voices_) {
    const bool pad = v->live_owner >= int(kTrackLiveKeys + kPerformanceInputStart);
    if ((v->sequenced || pad) && v->track >= 0 && v->track < int(old.tracks.size()) && old.tracks[v->track].track_id)
      v->track = v->track < kMaxTracks ? to[v->track] : -1;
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
  std::array<int, kColumns> rows{};
  bool check_launch = false;
  for (int col = 0; col < kColumns; ++col) {
    const auto& pending = session_pending_[col];
    const bool due = pending.scene >= 0 && pending.tick <= now + kTickTolerance;
    check_launch |= due && !pending.release_only;
    rows[col] = due ? pending.scene : session_runs_[col].scene;
  }
  // A later launch or cancellation can change the plan after it was accepted.
  const bool conflict = check_launch && session_cc_conflict(rows);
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
      if (was_claimed || pending.scene != kReturn) release_session(col);
      const double origin = pending.immediate ? now : pending.tick;
      if (pending.scene == kReturn) {
        active = {};
        returned = true;
        // Session evaluates a quantized edge on the first sub-block on or after it.
        // Chase only onsets in that sub-block fragment, never an older sustained note.
        // Arrangement's normal forward scheduler handles everything from tick_ onwards.
        if (was_claimed && !pending.immediate && now > origin + kTickTolerance) {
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
    if (!snap_->tracks[track].audible) {
      active.last = at + kTickTolerance;  // advance silently, never replay an entire muted interval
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
  const auto& column = snap_->session.columns[col];
  if (column.render_index < 0 || !snap_->tracks[column.render_index].audible) return;
  const auto& clip = *column.slots[active.scene].clip;
  const double length = clip.length;
  for (double turn = std::floor(std::max(active.last, 0.0) / length) * length; turn <= end; turn += length) {
    const auto begin = std::upper_bound(clip.notes.begin(), clip.notes.end(), active.last - turn,
                                       [](double tick, const Note& note) { return tick < note.start; });
    for (auto it = begin; it != clip.notes.end() && turn + it->start <= end; ++it)
      start_note(column.render_index, *it, tps, clip, active.run);
  }
  active.last = end;
}

}  // namespace twill
