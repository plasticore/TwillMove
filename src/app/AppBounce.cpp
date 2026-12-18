// Bounce: a Clip rendered alone for its exact bar length, published as a WAV beside the project's
// samples, then loaded on an empty, playable track as a Slicer or a melodic Sampler.
// The source is muted and the target's pads open, with both edits in one Undo step.
//
// Nothing here runs on the audio thread: the render is a separate offline Engine, and the WAV is
// published and bound through the same verified paths a recorded take uses.
#include "app/App.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>

#include "app/AppCapture.h"
#include "app/CaptureFile.h"
#include "app/InstrumentView.h"
#include "engine/Engine.h"
#include "engine/Sample.h"
#include "model/Edit.h"
#include "model/InsertFx.h"
#include "model/MixRouting.h"
#include "platform/Platform.h"

namespace twill {
namespace {
constexpr int kBounceSlices = 8;  // one per pad
constexpr int kBounceRoot = 60;   // slice i and sampler note i both start here
constexpr int kBounceBars[] = {1, 2, 4, 8};

// A file name from a track's display text: letters, digits, spaces, - and _ only, never a path.
std::string bounce_basename(const std::string& label, int bars, bool to_sampler) {
  std::string name;
  for (const unsigned char ch : label) {
    if (name.size() >= 16) break;  // leave space for the bar/type text and 16-character digest
    const bool alnum = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9');
    if (alnum || (!name.empty() && (ch == '-' || ch == '_' || ch == ' '))) name += char(ch);
  }
  while (!name.empty() && name.back() == ' ') name.pop_back();
  if (!name.empty()) name += " ";
  return name + std::to_string(bars) + (bars == 1 ? " bar " : " bars ") + (to_sampler ? "Sampler" : "Slicer");
}

const MixGroupSettings* bounce_group(const Project& p, const Track& t) {
  return t.mix_group ? &p.mix_groups[size_t(t.mix_group - 1)] : nullptr;  // routing was validated
}

bool bounce_route_open(const Project& p, const Track& t) {
  const auto* group = bounce_group(p, t);
  return !group || (!group->mute && group->level > 0);
}

bool bounce_note_playable(const Note& n) {
  return n.probability > 0 && n.velocity > 0;  // Snapshot already filters disabled and invalid notes
}
}  // namespace

int App::bounce_frames(const Project& project, Tick ticks) {
  if (!(project.tempo > 0) || !std::isfinite(project.tempo) || ticks <= 0) return 0;
  const double frames = double(ticks) / double(kTicksPerQuarter) * 60.0 / project.tempo * Engine::kSampleRate;
  return frames <= std::numeric_limits<int>::max() ? int(std::llround(frames)) : 0;
}

int App::bounce_target_track(int source, bool left, bool right) const {
  const int playable = std::min(int(project_.tracks.size()), p_.max_tracks());
  const int n = std::min(playable, SessionGrid::kColumns);
  const bool transfer_solo = project_.tracks[size_t(source)].solo;
  const bool any_solo = std::any_of(project_.tracks.begin(), project_.tracks.begin() + playable,
                                  [](const Track& t) { return t.solo; }) ||
                        std::any_of(project_.mix_groups.begin(), project_.mix_groups.end(),
                                    [](const MixGroupSettings& g) { return g.solo; });
  for (int i = 0; i < n; ++i) {
    if (i == source) continue;
    const Track& t = project_.tracks[size_t(i)];
    // Nothing plays from it: no Arrangement placement and no Session cell. A clip it still owns
    // but nothing references does not count, as a bounce replaces the sound, not its clips.
    if (!t.arrangement.empty()) continue;
    const int col = session_grid_.column_for_track(t.session_id);
    if (col < 0 || session_grid_.track_index(project_, col) != i) continue;
    const auto& column = session_grid_.columns[size_t(col)];
    const auto used = [](ClipId id) { return id != 0; };
    if (std::any_of(column.clips.begin(), column.clips.end(), used) ||
        std::any_of(column.stops.begin(), column.stops.end(), [](bool stop) { return stop; }) ||
        std::any_of(column.fills.begin(), column.fills.end(), used)) continue;
    const auto* group = bounce_group(project_, t);
    if (t.mute || !(t.level > 0) || !std::isfinite(t.level) || !bounce_route_open(project_, t)) continue;
    if (any_solo && !(t.solo || transfer_solo || (group && group->solo))) continue;
    // Stereo sampler pan and Group pan are balance controls, not mono panners.
    if (!(left && t.pan < 1 && (!group || group->pan < 1)) &&
        !(right && t.pan > -1 && (!group || group->pan > -1))) continue;
    return i;
  }
  return -1;
}

const char* App::bounce_render_problem(const Snapshot& snapshot, int source) {
  if (source >= int(snapshot.tracks.size())) return "Bounce: source track cannot play on this device";
  const SnapTrack& t = snapshot.tracks[size_t(source)];
  const auto* clip = t.placements.empty() ? nullptr : t.placements.front().clip;
  if (!clip || std::none_of(clip->notes.begin(), clip->notes.end(), bounce_note_playable))
    return "Bounce needs an enabled note with nonzero velocity and probability";
#if TWILL_PLUGINS
  if (t.instrument == InstrumentType::Plugin && !t.plugin) return "Bounce: plug-in could not open offline";
#endif
  if (t.instrument != InstrumentType::Sampler) return nullptr;
  const auto loaded = [](const SampleData* sample) { return sample && sample->frames >= 2; };
  for (const Note& note : clip->notes) {
    if (!bounce_note_playable(note)) continue;
    switch (t.sampler.mode) {
      case SamplerMode::Grain:
      case SamplerMode::Single:
        if (loaded(t.sample)) return nullptr;
        break;
      case SamplerMode::Slice: {
        if (!loaded(t.sample)) break;
        // The scheduler reads note-on automation before applying the step's locks.
        SnapSampler sampler = t.sampler;
        for (size_t i = 0; i < std::min<size_t>(clip->lanes.size(), kMaxLanesPerClip); ++i) {
          const auto& lane = clip->lanes[i];
          sampler.set(lane.param, lane.value_at(note.start));
        }
        for (int i = 0; i < note.num_locks; ++i) sampler.set(note.locks[i].id, note.locks[i].value);
        const int index = note.pitch - sampler.root;
        const int slices = sampler.slice_transients ? int(t.slice_points.size()) - 1 : sampler.slices;
        if (index >= 0 && index < slices) return nullptr;
        break;
      }
      case SamplerMode::Kit: {
        const int slot = note.pitch - kKitFirstNote;
        if (slot >= 0 && slot < kKitSlots && loaded(t.kit[slot])) return nullptr;
        break;
      }
      case SamplerMode::Multi:
        if (std::any_of(t.zones.begin(), t.zones.end(), [&](const SnapZone& z) {
              return loaded(z.sample) && note.pitch >= z.lo_key && note.pitch <= z.hi_key &&
                     note.velocity >= z.lo_vel && note.velocity <= z.hi_vel;
            })) return nullptr;
        break;
    }
  }
  return "Bounce: no playable samples for these notes";
}

void App::add_bounce_field(std::vector<InspectorField>& fields, ClipId clip, int source, SessionSlotKey slot) {
  if (!session_prototype_) return;  // the bounce workflow needs the Performance keyboard
  const auto identity = mix_input_target(source);
  if (!identity.track_id) return;
  if (!slot.epoch && session_roll()) slot = session_editor_;
  // One composite row: left/right picks the target, A bounces. The default is the Slicer.
  fields.push_back({"< Bounce:",
                    [this] { return bounce_to_sampler_ ? std::string("Sampler >") : std::string("Slicer  >"); },
                    [this](int, bool) {
                      bounce_to_sampler_ = !bounce_to_sampler_;
                      invalidate(inspector_rect_);
                    },
                    [this, clip, identity, slot] {
                      const auto& tracks = project_.tracks;
                      const auto track = std::find_if(tracks.begin(), tracks.end(), [&](const Track& candidate) {
                        return candidate.mix_track_id == identity.track_id &&
                               candidate.mix_source_reset == identity.source_reset;
                      });
                      const auto binding = slot.epoch ? session_grid_.slot(slot) : std::nullopt;
                      if (identity.project_generation != mix_project_generation_ || track == tracks.end() ||
                          (slot.epoch && (!binding || binding->clip != clip || slot.track != track->session_id))) {
                        message("Bounce: the source changed; select the clip again", 4);
                        return;
                      }
                      bounce_clip(int(track - tracks.begin()), clip, bounce_to_sampler_);
                    }});
}

bool App::bounce_clip(int source, ClipId clip_id, bool to_sampler) {
  const Clip* clip = project_.find_clip(clip_id);
  if (!clip || clip->notes.empty()) { message("Bounce needs a clip with notes", 3); return false; }
  // A Play still in the Arrangement command queue must not cross this stopped edit. Session
  // and Song starts have their own receipt checks, and input_ can still contain a Play chord.
  if (engine_->play_start_pending() || engine_->playing() || input_.pressed(kStart) ||
      session_locked() || song_busy()) {
    message("Stop playback before bouncing", 3);
    return false;
  }
  if (recording_ || sampling_ || arp_.take || music_capture_claimed() ||
      (capture_ && capture_->work) || instrument_->recorder_open() || portable_busy() || tape_uncommitted()) {
    message("Finish the recording or project operation before bouncing", 3);
    return false;
  }
  if (!session_prototype_ || !audio_ok_) {
    message("Bounce needs available audio and the Performance keyboard", 3);
    return false;
  }
  if (!valid_mix_routing(project_) || !valid_insert_fx(project_)) {
    message("Bounce rejected: invalid mixer settings", 4);
    return false;
  }
  if (project_.time_sig_num <= 0 || project_.time_sig_num > kTimeSigNumMax ||
      std::find(std::begin(kTimeSigDens), std::end(kTimeSigDens), project_.time_sig_den) == std::end(kTimeSigDens)) {
    message("Bounce needs a valid time signature", 4);
    return false;
  }
  const Tick bar = project_.bar_ticks();
  if (clip->length <= 0 || bar <= 0 || clip->length % bar != 0) {
    message("Bounce needs a whole number of bars", 4);
    return false;
  }
  const int bars = int(clip->length / bar);
  if (std::find(std::begin(kBounceBars), std::end(kBounceBars), bars) == std::end(kBounceBars)) {
    message("Bounce supports 1, 2, 4 or 8 bars", 4);
    return false;
  }
  if (source < 0 || source >= std::min(int(project_.tracks.size()), p_.max_tracks())) {
    message("Bounce: source track cannot play on this device", 3);
    return false;
  }
  const Track& from = project_.tracks[size_t(source)];
  // A Clip can be shared. The selected slot or placement supplies the instrument and
  // the track to mute; Clip::track is library metadata and can survive a track move.
  const int column = session_grid_.column_for_track(from.session_id);
  const auto in_session = [&] {
    if (column < 0) return false;
    const auto& col = session_grid_.columns[size_t(column)];
    return std::find(col.clips.begin(), col.clips.end(), clip_id) != col.clips.end() ||
           std::find(col.fills.begin(), col.fills.end(), clip_id) != col.fills.end();
  };
  if (std::none_of(from.arrangement.begin(), from.arrangement.end(),
                   [clip_id](const Placement& placement) { return placement.clip_id == clip_id; }) &&
      !in_session()) {
    message("Bounce: the selected track no longer contains this clip", 4);
    return false;
  }
  if (from.instrument == InstrumentType::MidiOut) {
    message("Bounce cannot render MIDI Out; use Tape to capture external audio", 4);
    return false;
  }
  if (!bounce_route_open(project_, from)) {
    message("Unmute or raise the source Group before bouncing", 4);
    return false;
  }
  if (!(from.level > 0) && std::none_of(clip->lanes.begin(), clip->lanes.end(), [](const Lane& l) {
        return l.param == kParamLevel && std::any_of(l.points.begin(), l.points.end(),
                                                     [](const LanePoint& p) { return p.value > 0; });
      })) {
    message("Raise the source track level before bouncing", 4);
    return false;
  }
  if (!(project_.mix.master > 0)) {
    message("Raise the Master to audition the bounce", 4);
    return false;
  }
  if (bounce_target_track(source) < 0) {
    message("Bounce needs an audible empty track; check Mute, Solo and Group levels", 4);
    return false;
  }
  if (!capture_file_supported(p_.portable_root_fd())) { message("No protected WAV folder", 4); return false; }
  const int frames = bounce_frames(project_, clip->length);
  if (frames <= 0 || uint64_t(frames) > kCaptureFileMaxFrames) {
    message("Bounce is limited to 30 s; use fewer bars or a faster tempo", 4);
    return false;
  }
  // Peak before publication: WAV + two stereo float decode buffers + retained PCM, plus headroom.
  if (!capture_has_memory(uint64_t(frames) * 2 * (2 * sizeof(float) + 2 * sizeof(int16_t)) + (1u << 20))) {
    message("Not enough sample memory; bounce fewer bars", 4);
    return false;
  }

  // Isolate this clip on its own track, exactly as the stems export isolates one track: the other
  // tracks are muted and emptied, and this one keeps its bus, inserts and sends.
  Project p = project_;
  p.loop = false;
  for (int i = 0; i < int(p.tracks.size()); ++i) {
    Track& t = p.tracks[size_t(i)];
    t.solo = false;
    t.mute = i != source;
    if (i != source) t.arrangement.clear();
  }
  for (auto& bus : p.mix_groups) bus.solo = false;
  Placement only;
  only.start = 0;
  only.clip_id = clip_id;
  only.offset = 0;
  only.length = clip->length;
  p.tracks[size_t(source)].arrangement = {only};

  std::vector<uint8_t> wav;
  {
    const std::vector<float> pcm = render_offline_frames(p, false, frames, source);
    if (pcm.empty()) return false;  // the renderer already reports the exact preflight failure
    if (pcm.size() != size_t(frames) * 2 ||
        !std::all_of(pcm.begin(), pcm.end(), [](float sample) { return std::isfinite(sample); })) {
      message("Bounce render produced incomplete or invalid audio", 4);
      return false;
    }
    wav = encode_wav16(pcm.data(), frames);
  }
  // Inspect the actual encoded take before publication: playable notes may still produce
  // silence (probability, automation, or values that round to zero in PCM16).
  bool left = false, right = false;
  for (size_t i = 44; i + 3 < wav.size() && !(left && right); i += 4) {  // canonical stereo WAV
    left |= (wav[i] | wav[i + 1]) != 0;
    right |= (wav[i + 2] | wav[i + 3]) != 0;
  }
  if (!left && !right) { message("Bounce rendered silence; source unchanged", 4); return false; }
  const int target = bounce_target_track(source, left, right);
  if (target < 0) { message("Bounce: check the empty track and Group pan", 4); return false; }
  std::string path, logical, error;
  if (!publish_rendered_sample(wav, bounce_basename(from.name, bars, to_sampler), logical, path, error)) {
    message("Bounce not assigned: " + error, 5);
    return false;
  }

  history_.begin_group();
  Track t = project_.tracks[size_t(target)];
  t.solo = t.solo || from.solo;  // move the source's Solo to the replacement, preserving every other Solo
  t.instrument = InstrumentType::Sampler;
  t.sampler = SamplerSettings{};  // a fresh sound: no kit slots, preset or stale sample survives
  t.sampler.mode = to_sampler ? SamplerMode::Single : SamplerMode::Slice;
  t.sampler.sample = logical;
  t.sampler.root = kBounceRoot;
  t.sampler.start = 0;
  t.sampler.end = 1;
  t.sampler.loop = LoopMode::Off;
  t.sampler.reverse = false;
  t.sampler.slices = kBounceSlices;
  t.sampler.slice_transients = false;
  history_.change_track(target, t);
  history_.set_track_flags(source, true, false, from.voices);  // the source stops doubling
  history_.end_group();

  session_grid_.refresh(project_, p_.max_tracks());
  const int col = session_grid_.column_for_track(project_.tracks[size_t(target)].session_id);
  close_inspector();
  message("Bounced " + std::to_string(bars) + (bars == 1 ? " bar" : " bars") + " to " +
          (to_sampler ? "Sampler" : "Slicer") + ": " + path, 5);
  // After the message: a refusal to open the pads must stay readable.
  if (col >= 0) open_performance(session_grid_.slot_key(session_row_, col));
  invalidate_all();
  return true;
}
}  // namespace twill
