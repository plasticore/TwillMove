#include "model/ClipClipboard.h"

#include <algorithm>
#include <map>

namespace twill {

namespace {
bool uses_cc(const Clip& clip, ParamId id) {
  const Lane* lane = clip.lane(id);
  return (lane && !lane->points.empty()) ||
      std::any_of(clip.notes.begin(), clip.notes.end(), [id](const Note& note) { return note.lock(id); });
}
}  // namespace

ClipClipboard::ClipClipboard(const Clip& source, const Track& track, std::optional<Placement> instance)
    : content(source), placement(instance), instrument(track.instrument), midi_channel(track.midi_channel),
      midi_cc_a(track.midi_cc[0]), midi_cc_b(track.midi_cc[1])
#if TWILL_PLUGINS
      , plugin_id(track.plugin.id)
#endif
{
  content.id = 0;
  if (placement) {
    placement->start = 0;
    placement->clip_id = 0;
  }
}

bool ClipClipboard::compatible_with(const Track& track) const {
  if (track.instrument != instrument) return false;
#if TWILL_PLUGINS
  if (instrument == InstrumentType::Plugin && plugin_id != track.plugin.id) return false;
#endif
  if (instrument != InstrumentType::MidiOut) return true;
  if (track.midi_channel != midi_channel) return false;
  return (midi_cc_a == track.midi_cc[0] || !uses_cc(content, kParamMidiCcA)) &&
      (midi_cc_b == track.midi_cc[1] || !uses_cc(content, kParamMidiCcB));
}

bool ClipClipboard::uses_full_loop() const {
  return !placement || (placement->offset == 0 && placement->length == content.loopLengthTicks());
}

const char* merge_clip_content(const Clip& destination, const Clip& incoming, const Track& track, Clip& result) {
  if (destination.loopLengthTicks() != incoming.loopLengthTicks())
    return "Overdub requires clips with the same loop length";

  Clip merged = destination;
  // Compare onsets without quantizing and keep every note's lengths, velocity and locks.
  std::multimap<std::pair<Tick, uint8_t>, size_t> onsets;
  for (size_t i = 0; i < merged.notes.size(); ++i) {
    const auto& note = merged.notes[i];
    onsets.emplace(std::make_pair(note.start, note.pitch), i);
    const auto next = note.id == UINT32_MAX ? note.id : note.id + 1;
    merged.next_note_id = std::max(merged.next_note_id, next);
  }
  std::vector<bool> matched(merged.notes.size());
  for (const Note& note : incoming.notes) {
    const auto key = std::make_pair(note.start, note.pitch);
    const auto matches = onsets.equal_range(key);
    if (matches.first != matches.second) {
      bool equivalent = false, consumed = false;
      for (auto it = matches.first; it != matches.second; ++it) {
        const size_t index = it->second;
        Note copy = note;
        copy.id = merged.notes[index].id;
        if (!(copy == merged.notes[index])) continue;
        equivalent = true;
        if (matched[index]) continue;
        matched[index] = true;
        consumed = true;
        break;
      }
      if (!equivalent) return "Overdub has different notes at the same pitch and tick";
      if (consumed) continue;
    }
    if (!merged.next_note_id || merged.next_note_id == UINT32_MAX)
      return "No more note IDs available";
    merged.notes.push_back(note);
    merged.notes.back().id = merged.next_note_id++;
  }

  // A lane is a whole interpolated curve. Combining points in two different curves
  // could change both curves between points, including MIDI CC automation.
  for (const Lane& lane : incoming.lanes) {
    if (lane.points.empty()) continue;
    if (Lane* old = merged.lane(lane.param)) {
      if (old->points.empty()) *old = lane;
      else if (!(*old == lane)) return "Overdub has different automation on the same parameter";
    } else {
      if (merged.lanes.size() >= size_t(kMaxLanesPerClip)) return "Overdub exceeds the automation lane limit";
      merged.lanes.push_back(lane);
    }
  }
  if (track.instrument == InstrumentType::MidiOut && track.midi_cc[0] == track.midi_cc[1] &&
      uses_cc(merged, kParamMidiCcA) && uses_cc(merged, kParamMidiCcB))
    return "Overdub would automate the same MIDI controller through both lanes";
  merged.sort();
  result = std::move(merged);
  return nullptr;
}

}  // namespace twill
