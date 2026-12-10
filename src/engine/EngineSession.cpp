#include "engine/Engine.h"

#include <algorithm>
#include <bitset>
#include <cmath>

namespace twill {

namespace {
constexpr int kColumns = SessionGrid::kColumns;
constexpr int kScenes = SessionGrid::kScenes;
constexpr double kTickTolerance = 1e-8;
constexpr int kBitsPerColumn = 8;
static_assert(kColumns * kBitsPerColumn <= 64 && kScenes + 1 < 16,
              "The atomic grid status stores one byte per track and four bits per state");

Engine::SessionState unpack_session_state(uint64_t grid, int column) {
  const auto packed = grid >> (kBitsPerColumn * column);
  return {int(packed & 15u) - 1, int((packed >> 4) & 15u) - 1};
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
    if (request.action == SessionAction::Enter && !session_mode_.load()) {
      arrangement_resume_tick_ = tick_;
      arrangement_tempo_override_ = tempo_override_;
      tempo_override_ = 0;
      tick_ = 0;
      session_mode_.store(true);
    } else if (request.action == SessionAction::Exit && session_mode_.load()) {
      leave_session();
    }
    reply_session(sequence, SessionResult::Applied);
    return;
  }
  const bool already_session = session_mode_.load();
  const bool running = playing_.load();
  if (!already_session && running) {
    reply_session(sequence, SessionResult::Busy);
    return;
  }
  const bool scene = request.action == SessionAction::LaunchScene;
  const bool stop = request.action == SessionAction::StopTrack;
  const auto selected = std::find(grid.scenes.begin(), grid.scenes.end(), request.scene);
  const int row = int(selected - grid.scenes.begin());
  if (!stop && (!request.scene || selected == grid.scenes.end())) {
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
  const double bar = snap_->bar_ticks;
  const double boundary = running && session_grid_started_ ?
      (request.immediate ? tick_ + 2 * kTickTolerance : (std::floor((tick_ + kTickTolerance) / bar) + 1) * bar) : 0;
  auto candidate = session_pending_;
  bool content = false, changed = false;
  for (int col = 0; col < kColumns; ++col) {
    if (!scene && col != target) continue;
    if (!stop) {
      const auto& slot = grid.columns[col].slots[row];
      if (slot.id && !slot.clip) {
        reply_session(sequence, SessionResult::Invalid);
        return;
      }
      content |= slot.clip != nullptr;
      if (!slot.clip && !slot.stop) continue;
      candidate[col] = {slot.clip ? row : kScenes, sequence, boundary, request.immediate};
    } else {
      candidate[col] = {kScenes, sequence, boundary, request.immediate};
    }
    changed = true;
  }
  if (!changed || (!running && !content)) {
    reply_session(sequence, SessionResult::Empty);
    return;
  }
  std::array<int, kColumns> rows{};
  for (int col = 0; col < kColumns; ++col) {
    const auto& item = candidate[col];
    rows[col] = item.scene >= 0 && item.tick == boundary ? item.scene : session_runs_[col].scene;
  }
  if (session_cc_conflict(rows)) {
    reply_session(sequence, SessionResult::Conflict);
    return;
  }
  if (!already_session) {
    arrangement_resume_tick_ = tick_;
    arrangement_tempo_override_ = tempo_override_;
    tempo_override_ = 0;
    session_mode_.store(true);
  }
  session_pending_ = candidate;
  if (!running) {
    session_grid_started_ = false;
    tick_ = 0;
    apply_command(Command{Command::Play, 0, 0, 0, nullptr});
    anchor_clock_ = clock_ + (kSubBlock - clock_ % kSubBlock) % kSubBlock;
    anchor_tick_ = 0;
  }
  publish_session();
  reply_session(sequence, SessionResult::Queued);
}

bool Engine::session_cc_conflict(const std::array<int, kColumns>& rows) const {
  const auto& grid = snap_->session;
  std::bitset<16 * 128> previous_tracks;
  for (int col = 0; col < kColumns; ++col) {
    const int row = rows[col];
    const auto& column = grid.columns[col];
    if (row < 0 || row >= kScenes || column.render_index < 0) continue;
    const auto& track = snap_->tracks[column.render_index];
    const uint8_t cc = column.slots[row].cc;
    if (!cc || track.instrument != InstrumentType::MidiOut) continue;
    const int channel = (track.midi_channel & 15) * 128;
    for (int i = 0; i < 2; ++i)
      if ((cc & (1 << i)) && previous_tracks.test(channel + (track.midi_cc[i] & 127))) return true;
    // CC A and B may intentionally target the same controller within one track.
    for (int i = 0; i < 2; ++i)
      if (cc & (1 << i)) previous_tracks.set(channel + (track.midi_cc[i] & 127));
  }
  return false;
}

void Engine::release_session(int column) {
  const auto& active = session_runs_[column];
  if (!active.run) return;
  for (auto& voice : voices_)
    if (voice->session_run == active.run && voice->track >= 0 && voice->gate > 0)
      release(*voice);
  for (auto& pending : pending_offs_)
    if (pending.samples > 0 && pending.run == active.run) {
      session_trace(SessionEvent::Off, pending.run, pending.pitch, 0, clock_, pending.occurrence);
      release_midi(MidiEvent{MidiEvent::Message, clock_, 0, MidiMessage{pending.status, pending.pitch, 0}});
      pending.samples = 0;
    }
  const int track = snap_->session.columns[column].render_index;
  lane_counts_[track] = 0;
  cc_sent_[track][0] = cc_sent_[track][1] = -1;
  cc_held_until_[track][0] = cc_held_until_[track][1] = 0;
}

void Engine::clear_session() {
  for (int col = 0; col < kColumns; ++col) release_session(col);
  session_grid_started_ = false;
  session_runs_ = {};
  session_pending_ = {};
  publish_session();
}

void Engine::leave_session() {
  clear_session();
  // Once back in the Arrangement, no Session voice may borrow a track by index.
  for (auto& voice : voices_)
    if (voice->session_run) voice->track = -1;
  session_mode_.store(false);
  tempo_override_ = arrangement_tempo_override_;
  tick_ = anchor_tick_ = arrangement_resume_tick_;
  anchor_clock_ = clock_;
}

uint64_t Engine::session_run_for_track(int track) const {
  for (int col = 0; col < kColumns; ++col)
    if (snap_->session.columns[col].render_index == track) return session_runs_[col].run;
  return 0;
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
        column.track, run, sample, occurrence, slot.id, tick_,
        std::fmod(std::max(0.0, tick_ - active.origin), slot.clip->length), id,
        snap_->tracks[column.render_index].instrument == InstrumentType::MidiOut
            ? snap_->tracks[column.render_index].midi_channel & 15 : -1,
        value});
    return;
  }
}

void Engine::session_grid(double tps) {
  if (clock_ < anchor_clock_) return;
  session_grid_started_ = true;
  tick_ = anchor_tick_ + double(clock_ - anchor_clock_) * tps;
  elapsed_ = double(clock_ - anchor_clock_) * tps;
  std::array<int, kColumns> rows{};
  bool any_due = false;
  for (int col = 0; col < kColumns; ++col) {
    const auto& pending = session_pending_[col];
    const bool due = pending.scene >= 0 && pending.tick <= tick_ + kTickTolerance;
    any_due |= due;
    rows[col] = due ? pending.scene : session_runs_[col].scene;
  }
  // A later launch or cancellation can change the plan after it was accepted.
  const bool conflict = any_due && session_cc_conflict(rows);
  uint64_t applied = 0;
  for (int col = 0; col < kColumns; ++col) {
    auto& pending = session_pending_[col];
    if (pending.scene < 0 || pending.tick > tick_ + kTickTolerance) continue;
    if (!conflict) {
      release_session(col);
      const double origin = pending.immediate ? tick_ : pending.tick;
      auto& active = session_runs_[col];
      active = pending.scene == kScenes ? SessionRun{} :
          SessionRun{pending.scene, ++session_run_counter_, pending.sequence, origin, -1};
      session_trace(SessionEvent::Switch, active.run, pending.scene, float(origin), clock_);
    }
    applied = std::max(applied, pending.sequence);
    pending = {};
  }
  if (applied) {
    publish_session();
    reply_session(applied, conflict ? SessionResult::Conflict : SessionResult::Applied);
  }

  // The view of the active source is shared by the lane and note consumers.
  std::fill(std::begin(lane_counts_), std::end(lane_counts_), 0);
  for (int col = 0; col < kColumns; ++col) {
    auto& active = session_runs_[col];
    if (active.scene < 0) continue;
    const auto& column = snap_->session.columns[col];
    const auto& clip = *column.slots[active.scene].clip;
    const int track = column.render_index;
    if (!snap_->tracks[track].audible) continue;
    const double at = std::max(0.0, tick_ - active.origin);
    const double length = clip.length;
    const Tick local = Tick(std::fmod(at + kTickTolerance, length));
    int& count = lane_counts_[track];
    for (const Lane& lane : clip.lanes) {
      if (count == kMaxLanesPerClip) break;
      const float value = lane.value_at(local);
      lane_values_[track][count++] = {lane.param, value};
      session_trace(SessionEvent::Lane, active.run, lane.param, value, clock_);
    }
    const double end = at + kTickTolerance;
    for (double turn = std::floor(std::max(active.last, 0.0) / length) * length; turn <= end; turn += length) {
      const double first = active.last - turn + kTickTolerance;
      const auto begin = std::upper_bound(clip.notes.begin(), clip.notes.end(), first,
                                         [](double tick, const Note& note) { return tick < note.start; });
      for (auto it = begin; it != clip.notes.end() && turn + it->start <= end; ++it)
        start_note(track, *it, tps, active.run);
    }
    active.last = at;
  }
  update_midi_cc();
}

}  // namespace twill
