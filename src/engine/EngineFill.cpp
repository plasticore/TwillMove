// Temporary Session source override on the existing audio scheduler. There is one clock,
// no normal scene relaunch, and the override owns no Snapshot pointers across callbacks.
#include "engine/Engine.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace twill {
namespace {
constexpr double kFillTolerance = 1.e-8;
constexpr double earlier(double tick) { return tick - kFillTolerance; }
}

void Engine::fill_status(FillResult result, int row, uint8_t mask) {
  fill_public_.store(uint32_t(row + 1) | (uint32_t(mask) << 8) | (uint32_t(result) << 16),
                     std::memory_order_release);
}

Engine::FillStatus Engine::fill_status() const {
  const auto p = fill_public_.load(std::memory_order_acquire);
  return {int(p & 255u) - 1, uint8_t(p >> 8), FillResult(p >> 16)};
}

void Engine::release_sequence_owner(int track, uint64_t track_id, uint64_t run) {
  // run==0 addresses only this track's Arrangement events; external/live owners are separate.
  for (auto& voice : voices_)
    if (voice->track == track && voice->sequenced && voice->session_run == run && voice->gate > 0)
      release(*voice);
  for (auto& p : pending_offs_)
    if (p.samples > 0 && p.track >= 0 && p.epoch == snap_->session.epoch &&
        p.track_id == track_id && p.run == run) {
      session_trace(SessionEvent::Off, p.run, p.pitch, 0, clock_, p.occurrence);
      release_midi(MidiEvent{MidiEvent::Message, clock_, 0, MidiMessage{p.status, p.pitch, 0}});
      p.samples = 0;
    }
}

void Engine::finish_fill(double now, bool resume, FillResult result) {
  if (!fill_.mask) return;
  const bool same_project = snap_ && fill_.key.project == snap_->mix_project_generation &&
                            fill_.key.epoch == snap_->session.epoch;
  for (const auto& source : fill_.tracks) {
    if (!source.run) continue;
    // A unique audio run ID follows voices even if a newly adopted track order differs.
    for (auto& v : voices_)
      if (v->sequenced && v->session_run == source.run && v->gate > 0) release(*v);
    if (!resume || !same_project) continue;
    for (int c = 0; c < SessionGrid::kColumns; ++c) {
      if (snap_->session.columns[c].track != source.track) continue;
      auto& base = session_runs_[c];
      if (base.run) {
        // Resume the current underlying source (even if it was cued during Fill),
        // from this edge forward only. No historical ons or Fill notes are replayed.
        const double at = std::max(0., now - base.origin);
        advance_silent_session_run(base, std::nextafter(earlier(at), -INFINITY));
      }
      break;
    }
  }
  const int row = fill_.key.row;
  fill_ = {};
  fill_status(result, row);
  publish_performance_macro();
}

void Engine::fill_edges(double now, double tps) {
  const bool playing = playing_.load(std::memory_order_relaxed);
  const bool clock_ok = snap_ && snap_->session.fill_internal_clock && !song_sequence_;
  if (fill_.mask) {
    const auto& key = fill_.key;
    const bool layout_ok = snap_ && key.project == snap_->mix_project_generation &&
        key.epoch == snap_->session.epoch && key.layout == snap_->session.generation &&
        std::abs((fill_.end - fill_.origin) - snap_->session.fill_rows[key.row].length) < kFillTolerance;
    if (!playing || !clock_ok || !layout_ok) {
      finish_fill(now, playing && clock_ok, !playing ? FillResult::Stopped : FillResult::Stale);
    } else if (now + kFillTolerance >= fill_.end) {
      // As for a normal Session handoff, account for the outgoing fractional slice
      // before the boundary. A note at the next downbeat is never a Fill note.
      schedule_fill_notes(fill_.end, tps);
      finish_fill(now, true);
    } else if (fill_request_.token != key.token) {
      finish_fill(now, true);
    }
  }
  const auto request = fill_request_;
  if (!request.token || request.token == seen_fill_token_) return;
  seen_fill_token_ = request.token;  // rejected/expired requests never restart while the key is held
  const int row = request.row;
  if (row < 0 || row >= kFillRows || !snap_ || !request.project || request.project != snap_->mix_project_generation ||
      !request.epoch || request.epoch != snap_->session.epoch || request.layout != snap_->session.generation)
    return fill_status(FillResult::Stale, row);
  if (!playing) return fill_status(FillResult::Stopped, row);
  if (!clock_ok) return fill_status(FillResult::Unsupported, row);
  if (music_capture_->audio_loop_active()) return fill_status(FillResult::Exporting, row);
  const auto& timing = snap_->session.fill_rows[row];
  if (timing.unsupported_controls) return fill_status(FillResult::Unsupported, row);
  if (timing.bad_length || timing.length <= 0 || !std::isfinite(now))
    return fill_status(FillResult::Timing, row);

  uint8_t mask = 0;
  for (int c = 0; c < SessionGrid::kColumns; ++c) {
    const auto& column = snap_->session.columns[c];
    const auto& source = column.fills[row];
    if (!column.track || column.render_index < 0 || column.render_index >= int(snap_->tracks.size()) ||
        !source.clip || source.clip->length != timing.length) continue;
    const auto instrument = snap_->tracks[column.render_index].instrument;
    if (instrument != InstrumentType::Macro && instrument != InstrumentType::Sampler) continue;
    const auto& base = session_runs_[c];
    if (base.scene != SessionGrid::kScenes) release_sequence_owner(column.render_index, column.track, base.run);
    fill_.tracks[c] = {column.track, ++session_run_counter_, source.id};
    std::fill_n(fill_seq_turn_[column.render_index], kSeqGroups, 0);
    std::fill_n(fill_seq_last_[column.render_index], kSeqGroups, -1);
    mask |= uint8_t(1u << c);
  }
  if (!mask) return fill_status(FillResult::Empty, row);
  double local = std::fmod(std::max(0., now), double(timing.length));
  if (timing.length - local <= kFillTolerance) local = 0;
  fill_.key = request;
  fill_.mask = mask;
  fill_.origin = now - local;
  fill_.end = fill_.origin + timing.length;
  fill_.last = std::nextafter(earlier(local), -INFINITY);
  fill_status(FillResult::Playing, row, mask);
  publish_performance_macro();
}

void Engine::schedule_fill_notes(double now, double tps) {
  if (!fill_.mask) return;
  const double end = std::min(now - fill_.origin + kFillTolerance,
                              std::nextafter(fill_.end - fill_.origin, -INFINITY));
  if (end <= fill_.last) return;
  for (int c = 0; c < SessionGrid::kColumns; ++c) {
    const auto& source = fill_.tracks[c];
    if (!source.run) continue;
    const auto& column = snap_->session.columns[c];
    const auto& slot = column.fills[fill_.key.row];
    const int track = column.render_index;
    if (track < 0 || !snap_->tracks[track].audible || column.track != source.track ||
        slot.id != source.clip || !slot.clip) continue;
    lane_counts_[track] = 0;  // ordinary Fill notes don't claim any parameter lane
    const auto& notes = slot.clip->notes;
    const auto first = std::upper_bound(notes.begin(), notes.end(), fill_.last,
                                        [](double tick, const Note& n) { return tick < n.start; });
    for (auto it = first; it != notes.end() && it->start <= end; ++it)
      start_note(track, *it, tps, *slot.clip, source.run);
  }
  fill_.last = end;
}

void Engine::advance_silent_session_run(SessionRun& active, double until) {
  if (active.earlier_notes && until >= active.note_edge) {
    active.earlier_notes = nullptr;
    active.note_owner = nullptr;
    active.note_applied_revision = active.note_edit_revision;
  }
  active.last = std::max(active.last, until);
}

}  // namespace twill
