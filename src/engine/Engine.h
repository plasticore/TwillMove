// The audio engine (design §6): a transport on a sample clock, a scheduler that walks each track's
// arrangement, a shared pool of voices (macro oscillator or sampler, each followed by filter, drive
// and amp envelope), and a simple mixer. Runs at 48 kHz.
//
// Threads: the UI thread calls submit(), the transport methods and collect_garbage(); the audio
// thread calls render(). They share only lock-free queues and atomics.
#pragma once
#include <array>
#include <atomic>
#include <bitset>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "audio/MusicCapture.h"
#include "audio/SpscQueue.h"
#include "audio/TapeDeck.h"
#include "engine/GrainVoice.h"
#include "engine/Effects.h"
#include "engine/GroupMixer.h"
#include "engine/PlaitsVoice.h"
#include "engine/Sample.h"
#include "engine/Snapshot.h"
#include "engine/VoiceDsp.h"
#include "engine/MatrixDsp.h"
#include "engine/PerformanceMacro.h"
#include "model/PerformanceArp.h"
#include "model/SessionTake.h"
#include "platform/Midi.h"
#if TWILL_PLUGINS
#include "platform/Plugins.h"
#endif

namespace twill {

// Optional UI-authored source. A pending/saturated snapshot queue cannot make an input
// addressed to an edited song play the previous occupant of the same numeric index.
struct MixInputTarget {
  uint64_t project_generation = 0, track_id = 0, source_reset = 0;
  uint8_t group = 0;
  InstrumentType instrument = InstrumentType::Macro;
  bool routed = false;
};

class Engine {
 public:
  static constexpr int kSampleRate = PlaitsVoice::kSampleRate;
  static constexpr int kSubBlock = PlaitsVoice::kBlockSize;  // scheduling resolution, 0.25 ms
  // Audio leaves the engine this many frames after the sample clock it was made at (the master
  // limiter's look-ahead); MIDI out waits the same.
  static constexpr int kOutputDelay = Effects::kLimiterDelay;
#if TWILL_PLUGINS
  // Plugin tracks: their notes are gathered over this long, timed within it, and each plugin plays
  // the whole of it at once at its end, so it sounds this much after the other instruments (2 ms;
  // with helpers twice that, as a helper plays it while the next block is gathered).
  static constexpr int kPluginBlock = 8 * kSubBlock;
#endif

  enum class SessionAction : uint8_t { Enter, Exit, LaunchSlot, LaunchScene, StopTrack, ReturnTrack, StartSong };
  enum class SessionQuantization : uint8_t { OneBar = 1, TwoBars = 2, FourBars = 4 };
  enum class SessionResult : uint8_t { Idle, Queued, Applied, Empty, Stale, Busy, Invalid, Conflict, Unavailable, Unsupported };
  struct SessionRequest {
    SessionAction action = SessionAction::Enter;
    uint64_t epoch = 0;
    uint64_t version = 0;
    uint64_t generation = 0;
    uint64_t track = 0;
    uint64_t scene = 0;
    bool immediate = false;
    bool cancel_cue = false;
    // Only ordinary manual Clip/Scene launches. STOP/return and Song keep their own timing.
    SessionQuantization launch_quantization = SessionQuantization::OneBar;
  };
  struct SessionState {
    int active = -1;
    int queued = -1;  // kScenes = STOP; kScenes + 1 = hand back to Arrangement
    bool muted = false;  // when not muted and no active Session clip, Arrangement owns the track
  };
  struct SongState {
    bool active = false;
    int entry = -1, queued = -1;  // zero-based explicit sections; never count a repeat as a launch
    SessionResult result = SessionResult::Idle;
  };
  struct SessionCaptureStamp {
    uint64_t epoch = 0, scene = 0, track = 0, run = 0;
    ClipId clip = 0;
    Tick local = 0, length = 0;
    int64_t elapsed = 0;  // whole ticks since this launch; unlike local, never wraps at the clip end
    uint64_t note_revision = 0;  // staged Note content applied to this run; not the mix snapshot revision
  };
  struct SessionEvent {
    enum Kind { Switch, On, Off, Lane, Parameter, Control } kind;
    uint64_t epoch, version, sequence, track, run, sample, occurrence;
    uint32_t clip;
    double tick, local;
    int id, channel;
    float value;
  };

  // For tests: told about every note the scheduler starts. Called on the audio thread.
  struct Observer {
    virtual ~Observer() = default;
    virtual void note_on(int track, uint8_t pitch, uint64_t sample, const MacroParams& params) = 0;
    // Lifecycle observation for offline tests. Callback notifications must be
    // recorded without waiting, allocating or doing I/O.
    enum class SnapshotEvent { BeforeEnqueue, LastRead, Published, Collected };
    virtual void snapshot_event(SnapshotEvent, uint64_t) {}
    virtual void session_event(const SessionEvent&) {}
  };

  // max_synth_voices: how many of them may play the macro oscillator at once (it costs far more
  // than playing a sample); 0: as many as there are voices.
  explicit Engine(int max_voices, int max_synth_voices = 0);
  // Helper threads that render voices alongside the audio thread, a grid block at a time (none by
  // default). Each sets its own priority with set_priority(real_time): real-time while `follow`
  // says the audio thread is (always, without `follow`), not when it isn't, so a helper can never
  // hold the audio thread off. They sleep between callbacks, and during one once there has been
  // nothing to take for a moment. The sound is the same, sample for sample, with any number of them.
  // Not in the web build.
  void start_workers(int count, void (*set_priority)(bool real_time) = nullptr,
                     const std::atomic<bool>* follow = nullptr);
  int workers() const { return int(workers_.size()); }
  ~Engine();

  // UI thread.
  // Returns whether the snapshot was queued. playing_revision() confirms adoption.
  bool submit(std::unique_ptr<Snapshot> snapshot);
  void collect_garbage();                            // frees snapshots the audio thread let go of
  void play();
  // UI thread only. The audio thread may not have consumed the queued Arrangement Play yet.
  bool play_start_pending() const { return callbacks() < play_checked_after_; }
  uint64_t request_session(SessionRequest request);  // 0 means queue refused
  SongState song_state() const;                      // coherent, pointer-free transport feedback
  void stop_song();                                  // ordered, reliable; never stops an ordinary Session
  bool session_mode() const { return session_mode_.load(); }
  uint64_t session_reply() const { return session_reply_.load(); }
  static SessionResult reply_result(uint64_t reply) { return SessionResult(reply & 255); }
  static uint64_t reply_sequence(uint64_t reply) { return reply >> 8; }
  SessionTake& session_take() { return *take_; }
  SessionState session_state(int column) const;
  std::array<SessionState, SessionGrid::kColumns> session_states() const;
  // Most recent audible scheduler grid of a Session COLUMN (not a project track index).
  // A zero run means no recordable source: stopped, muted, Arrangement-owned, or a concurrent
  // handover. Compare the held identities/run/length at release before writing a shared clip.
  SessionCaptureStamp session_capture(int column) const;
  void stop();                                       // stops and silences
  // Counts applied stops, including Stop followed immediately by Play between two UI frames.
  uint64_t stop_generation() const { return stop_generation_.load(std::memory_order_acquire); }
  void locate(Tick position);
  // Plays at this tempo instead of the project's (following an external MIDI clock); 0 goes back.
  void set_tempo_override(double bpm);
  // Ticks played since the last play(), however the song position jumped (loops, locates): for
  // keeping in step with an external clock.
  double elapsed_ticks() const { return elapsed_ticks_.load(std::memory_order_relaxed); }
  bool playing() const { return playing_.load(); }
  Tick position() const { return position_.load(); }
  // The revision of the snapshot playing. Once it reaches a snapshot's, no voice uses a sample that
  // snapshot doesn't (voices on samples a new snapshot drops are stopped when it arrives).
  uint64_t playing_revision() const { return revision_.load(); }
  // Audio callbacks so far. Once it has gone up by two, every command sent before has been applied.
  uint64_t callbacks() const { return callbacks_.load(); }
  int active_voices() const { return active_voices_.load(); }
  // The multisample zones sounding on `track` now (indexes in its Multisample's zones), or for a
  // drum kit its pads (0-15), as of the last audio callback; for the zone map and the pads. Any thread.
  void sounding_zones(int track, std::vector<int>& out) const;
  // How many times a note took a voice that was still sounding because every voice was busy (a
  // note or tail cut off). It only goes up.
  uint32_t voices_stolen() const { return voices_stolen_.load(); }
  // Meters: the loudest sample since the last call, per track (after level and pan) and master.
  float take_track_peak(int track) { return track < kMaxTracks ? track_peak_[track].exchange(0) : 0; }
  // Zero-based G1/G2. Exact peak of the summed stereo dry bus, post group fader/balance/mute,
  // before a shared FX return or master processing. Reading consumes this UI meter only.
  float take_group_peak(int group) {
    return group >= 0 && group < kMixGroupCount ? group_peak_[group].exchange(0, std::memory_order_relaxed) : 0.f;
  }
  float take_master_peak() { return master_peak_.exchange(0); }
  float compressor_reduction_db() const { return comp_gr_.load(); }  // the original master compressor's, now
  // The one new slot per target; positive stereo-linked attenuation, zero at identity/EQ.
  float track_insert_reduction_db(int track) const {
    return track >= 0 && track < kMaxTracks ? insert_gr_[track].load(std::memory_order_relaxed) : 0.f;
  }
  float group_insert_reduction_db(int group) const {
    return group >= 0 && group < kMixGroupCount ? insert_gr_[kMaxTracks + group].load(std::memory_order_relaxed) : 0.f;
  }
  float master_insert_reduction_db() const { return insert_gr_.back().load(std::memory_order_relaxed); }
  // Audio load: the time a callback takes to make its block, as a share of the time the block lasts
  // (1 = only just in time). Averaged over about a second; the highest since the last take; the
  // highest ever; and how many callbacks took longer than their block lasts (each a dropout).
  float load_average() const { return load_avg_.load(std::memory_order_relaxed); }
  float take_load_peak() { return load_peak_.exchange(0); }
  float load_highest() const { return load_max_.load(std::memory_order_relaxed); }
  uint32_t late_blocks() const { return late_.load(std::memory_order_relaxed); }
  // Plays a note on a track now, whether or not the transport is running.
  void matrix_focus(int t) { matrix_focus_.store(t, std::memory_order_relaxed); }
  float matrix_meter(int t, int source) const {
    return t >= 0 && t < kMaxTracks && source >= 0 && source < MCount + 3
               ? matrix_meter_[t][source].load(std::memory_order_relaxed) / 32767.f
               : 0;
  }
  void audition(int track, uint8_t pitch, float seconds, MixInputTarget mix = {});
  // Plays a sample as it is (the sample browser). The caller keeps it alive until it has finished
  // or preview(nullptr) has been called and a callback has passed.
  bool preview(const SampleData* sample);  // whether the command was queued

  // Internal capture is independent of transport and the normal, possibly full command queue.
  // Control calls below are from one UI producer. The pinned reader is the only PCM consumer.
  uint64_t start_music_capture(uint64_t project_generation) {
    return music_capture_->request_start(project_generation);
  }
  // Exact, next full cycle of this already-playing Session source; self-completes at
  // the scheduler's second loop edge, through the creative master but before device monitoring.
  uint64_t start_session_loop_capture(uint64_t project_generation, const SessionCaptureStamp& source);
  // One UI producer; latest-state mailbox. Clearing is independent of the command queue.
  void set_performance_macro(const PerformanceMacroRequest& request);
  bool performance_macro_busy() const { return macro_audible_.load(std::memory_order_acquire); }
  enum class FillResult : uint8_t { Idle, Playing, Finished, Empty, Timing, Unsupported, Stale, Stopped, Exporting };
  struct FillStatus { int row = -1; uint8_t mask = 0; FillResult result = FillResult::Idle; };
  FillStatus fill_status() const;
  uint32_t fill_missed_notes() const { return fill_missed_.load(std::memory_order_relaxed); }
  bool stop_music_capture(uint64_t take) { return music_capture_->request_end(take, false); }
  bool cancel_music_capture(uint64_t take) { return music_capture_->request_end(take, true); }
  MusicCaptureInfo music_capture_info(uint64_t take) const { return music_capture_->info(take); }
  size_t read_music_capture(uint64_t take, float* stereo, size_t frames, uint64_t& first_frame) {
    return music_capture_->read(take, stereo, frames, first_frame);
  }
  bool release_music_capture(uint64_t take, bool discard = false) { return music_capture_->release(take, discard); }
  std::shared_ptr<MusicCapture> music_capture_reader() const { return music_capture_; }
  // The tape deck: a fixed-length main buffer and its undo snapshot, handed over by the control
  // thread and played or recorded by the callback. Closed, it writes nothing and adds nothing.
  TapeDeck& tape() { return tape_; }
  // Samples rendered since the engine started, as of the last audio callback.
  uint64_t frames() const { return clock_frames_.load(std::memory_order_relaxed); }
  // One callback-boundary observation, including when there is no active Clip.
  struct RecallClock { uint64_t generation = 0; int64_t tick = 0; bool playing = false; };
  RecallClock recall_clock() const;
  void request_recall(uint64_t ticket) { recall_requested_.store(ticket, std::memory_order_release); }
  bool snapshot_space() const { return incoming_.has_space(); }
  // A note played live (a MIDI keyboard): velocity 0 releases it. On MIDI Out tracks it goes
  // straight out.
  void live_note(int track, uint8_t pitch, uint8_t velocity, MixInputTarget mix = {});
  // External MIDI and the eight performance keys use disjoint stable owner slots. The Off
  // follows the owner even after track/routing changes. Pass target on a performance On to
  // address its stable epoch/track (the scene is ignored). False means the On was not queued;
  // a valid Off has a bounded fallback even when the normal command queue is full.
  static constexpr size_t kExternalInputSlots = 128;
  static constexpr size_t kLiveInputSlots = kExternalInputSlots;  // existing external allocator
  static constexpr size_t kPerformanceInputStart = kExternalInputSlots;
  static constexpr size_t kPerformanceInputCount = 8;
  // arp_intent explicitly claims this owner for the enabled Clip route. A stale claimed
  // On is dropped, never replayed as its raw chord. Zero retains normal live input.
  bool live_input(size_t slot, int track, uint8_t pitch, uint8_t velocity,
                  SessionSlotKey target = {}, ClipId arp_intent = 0, MixInputTarget mix = {});
  // UI producer. A scene-less target addresses an Arrangement clip on that stable track.
  // Only the internal macro and single pitched sampler are supported. Empty/Off always
  // releases the old target, including under queue saturation.
  // Latch is live input policy, not a stored Track setting or a second playback source.
  bool set_arp(SessionSlotKey target, ClipId clip, const PerfArpSettings& settings,
               uint64_t track_reset = UINT64_MAX, bool latch = false);
  // Ordered even with a saturated FIFO. Kill only the generated gesture; leave the current
  // route and a completed take intact. A still-held former owner needs an actual Off.
  void reset_arp_input();
  bool arp_latch_enabled() const { return arp_latch_enabled_.load(std::memory_order_acquire); }
  bool arp_has_latched_input() const { return arp_latch_populated_.load(std::memory_order_acquire); }
  bool arp_config_pending() const { return arp_config_ack_.load(std::memory_order_acquire) < arp_ui_config_; }
  bool arp_active() const { return arp_enabled_.load(std::memory_order_acquire); }
  enum class ArpTakeState : uint8_t { Pending, Recording, Ready, Stale, Overflow, Unsupported, Empty };
  static constexpr size_t kArpReceiptCapacity = 1024;
  uint64_t begin_arp_take(Tick length);  // 0: command refused; otherwise a unique take serial
  void cancel_arp_take();
  ArpTakeState arp_take_state(uint64_t id) const;
  // UI may drain progressively; only a matching Ready status authorizes a whole-take commit.
  bool pop_arp_receipt(PerfArpReceipt& receipt) { return arp_receipts_.pop(receipt); }
  // UI producer: one coalesced frame for the stable epoch/track (scene is not an address).
  // Destinations, not physical sticks: pitch bend, mod wheel, macro 1, macro 2. Signed [-1,1],
  // zero releases that destination back to its current automation. An empty key releases all.
  void set_performance_axes(SessionSlotKey target, const std::array<float, kPerformanceDestinationCount>& values);
  // MIDI the engine wants sent (MIDI Out tracks), oldest first. UI thread.
  // MIDI out, stamped with the sample it belongs to (the engine's clock), oldest first. Each callback
  // also adds an anchor: the sample it started at and the time it ran (steady clock, microseconds),
  // which is how a sender turns samples into times. Read by one thread only.
  struct MidiEvent {
    enum Kind : uint8_t { Message, Now, Anchor } kind = Message;  // Now: a live note, send at once
    uint64_t sample = 0;
    int64_t wall_us = 0;  // anchors only
    MidiMessage m;
  };
  bool pop_midi_out(MidiEvent& e) { return midi_out_.pop(e); }
  void set_observer(Observer* o) { observer_ = o; }  // set before rendering starts
  // Offline stems: no master insert, EQ, compressor, level or limiter. Set before rendering starts.
  void set_master_bypass(bool on) { master_bypass_ = on; }
  // Gain before the master limiter, for a device whose output is quiet (App's Output boost); live
  // playback only: offline renders use an engine of their own, at 0 dB. Any thread.
  void set_output_boost_db(float db) { output_boost_.store(std::pow(10.0f, db / 20.0f)); }

  // Audio thread. Interleaved stereo.
  void render(float* out, int frames);

 private:
  struct Command {
    enum Kind : uint8_t { Play, Stop, Locate, Audition, Preview, LiveOn, LiveOff, Tempo, Session, StopSong,
                          SetArp, ClearArp, BeginArpTake, CancelArpTake,
                          ResetArpInput, ArpQueuePressure, DisableArpLatch } kind;
    int track;
    uint8_t pitch;
    double value;
    const SampleData* sample;
    uint64_t sequence = 0;
    int owner = -1;
    SessionRequest session{};
    ClipId arp_clip = 0;
    PerfArpSettings arp_settings{};
    uint64_t arp_reset = UINT64_MAX;
    bool arp_latch = false;
    MixInputTarget mix_input{};
  };
  struct Voice {
    int track = -1;            // -1: free
    InstrumentType instrument = InstrumentType::Macro;
    Note note;                 // the note playing (pitch, velocity, parameter locks)
    float gain = 1;
    int64_t gate = 0;          // samples until note off; 0 once released
    uint64_t started = 0;      // sample clock at note on, for stealing the oldest
    uint64_t released = 0;     // sample clock at note off, to tell a note that ends where the next begins
    Adsr env;
    ToneStage tone;
    float cached_pan = -2, pan_l = 0, pan_r = 0;
    // Modulators. A legato note carries them on from the note before.
    uint64_t mod_started = 0;  // sample clock the modulator envelopes run from
    MatrixVoice mx;
    float mod_phase[kModulators] = {};
    float mod_random[kModulators] = {};
    float mod_out[kModulators] = {};
    // Macro oscillator.
    std::unique_ptr<PlaitsVoice> synth = std::make_unique<PlaitsVoice>();
    MacroParams params;
    float glide_note = 60;     // the pitch, sliding towards pitch_target when gliding
    float pitch_target = 60;
    int quiet = 0;             // consecutive quiet grid blocks after release
    float block_peak = 0;      // loudest sample so far in the current grid block
    float last_peak = 0;       // the loudest sample in the last whole grid block
    // Sampler.
    const SampleData* sample = nullptr;
    bool grain_mode = false;
    float grain_fine_at_onset = 0;
    GrainVoice grain;
    double pos = 0, inc = 1, base_inc = 1;
    int dir = 1;
    int begin = 0, end = 0, loop_a = 0, loop_b = 0;
    LoopMode loop = LoopMode::Off;
    int xfade = 0;             // a multisample zone's loop crossfade, frames
    bool xfade_linear = false;
    bool done = false;
    float pan = 0;             // kit slot pan
    float send_add[3] = {};    // kit slot sends (chorus, delay, reverb), added to the track's
    int choke = 0;
    uint64_t session_run = 0, session_occurrence = 0;
    bool fill_source = false;
    bool arp_source = false;  // includes its release/cut tail; keeps modulation RNG independent
    bool sequenced = false;   // live and audition voices never belong to a playback handoff
    bool audition_sound = false;  // tagged through a voice's release or reuse of contaminated state
    bool audition_synth_dirty = false, audition_filter_dirty = false;
    int live_owner = -1;       // held by a live note, rather than a timer
    bool one_shot = false;     // a kit drum: plays to the end of its sample, whatever the note length
    float fade = 1;            // a kit slot's decay: the level now, and its fall per grid block
    float fade_per_block = 1;
    int zone = -1;             // a multisample's: its zone in the snapshot track's zones
    int cut_left = 0;          // cut off for a new note: samples of its fade-out to go (0: not cut)
    static constexpr int kWideDelay = 36;  // 0.75 ms Haas decorrelation at 48 kHz
    float wide_buf[kWideDelay] = {};
    int wide_pos = 0;
    float kit_filter = 0, kit_drive = 0;
    float kit_filter_a = 0, kit_drive_g = 1, kit_drive_mk = 1;
    bool kit_filter_hp = false;
    float kit_lp[2] = {};
  };

  void apply_command(const Command& c);
  bool has_authored_mix_target(const Command& c) const;
  int resolve_mix_input(const Command& c, int track, bool session_bound = false) const;
  // Starts the notes whose start falls in [t0, t1) ticks, at the current sub-block. A track with a
  // timing (SnapTrack::timing_ms) looks that much later or earlier in the song, wrapping at the loop.
  void schedule(double t0, double t1, double phase);
  void schedule_arrangement_track(int track, double t0, double t1, double tps);
  void schedule_track(int track, double t0, double t1, double tps);
  void start_note(int track, const Note& n, double tps, const SnapClip& source, uint64_t run = 0);
  void start_voice(Voice& v, int track, const Note& n, int64_t gate, bool legato, int zone = -1,
                   const SnapClip* source = nullptr, bool arp_generated = false, bool audition = false,
                   uint64_t fill_owner = 0);
  bool start_sampler(Voice& v, const SnapTrack& t, const SnapSamplerParams& sampler, const Note& n, int zone);
  // A multisample's note: a voice for each zone it plays (layers, a round robin's turn), the track's
  // polyphony counted in notes. True if it's a multisample track (whether or not anything played).
  bool start_multi(int track, const SnapTrack& t, const Note& n, int64_t gate, int live_owner, uint64_t run = 0,
                   const SnapClip* source = nullptr, bool audition = false);
  void render_sampler(Voice& v, float* l, float* r, int n);
  void render_sampler_run(Voice& v, float* l, float* r, int n);  // no edges in reach
  void update_modulators(Voice& v, const SnapTrack& t);
  // A voice's grid block, ready to be added up: its samples after the track's level and pan, its
  // sends and its meter's track. See render_voice.
  struct VoiceOut {
    float l[kSubBlock], r[kSubBlock];
    float send_c = 0, send_d = 0, send_r = 0;
    bool sends = false, audition = false;
    int tl = 0;
    float meter = 0;
  };
  void render_voice(Voice& v, int n, bool grid_start, bool grid_end, float glide_step, VoiceOut& out);
  // The voices sounding in the grid block being rendered (indices into voices_) and their output.
  std::vector<int> jobs_;
  std::vector<VoiceOut> job_out_;
  int n_jobs_ = 0;
  // Sharing the voices out. Per grid block the audio thread sets the block's details (job_n_ ...),
  // resets job_done_ and publishes job_state_: the block's number, its job count and the next job
  // to take. A thread takes job k by changing (block, count, k) to (block, count, k + 1); that only
  // succeeds while the block is still the one it read the details for, as the audio thread changes
  // nothing until every job is done. So a thread late from the block before can't take a job of
  // this one by mistake, or lose one.
  void render_jobs();
  void claim_jobs();
  void worker_main(void (*set_priority)(bool), const std::atomic<bool>* follow);
  // A helper with nothing to take spins this long for more, then sleeps until there is some.
  static constexpr int kHelperSpinUs = 200;
  bool work_waiting() const;
  void wake_sleepers();
  alignas(64) std::atomic<int> sleepers_{0};  // helpers asleep waiting for work during a callback
  std::vector<std::thread> workers_;
  std::atomic<int> job_n_{0};  // (atomic only because a late thread may read them as they change)
  std::atomic<bool> job_grid_start_{false}, job_grid_end_{false};
  std::atomic<float> job_glide_{0};
  alignas(64) std::atomic<uint64_t> job_state_{0};  // block << 32 | count << 16 | next
  alignas(64) std::atomic<int> job_done_{0};
  alignas(64) std::atomic<bool> in_callback_{false};
  std::atomic<bool> quit_workers_{false};
  std::atomic<uint32_t> wake_epoch_{0};
  std::mutex wake_mutex_;
  std::condition_variable wake_;
  // LFOs that don't restart with each note: one phase per track, a grid block at a time.
  void update_track_lfos(bool playing);
  float lfo_hz_now(const Modulator& m) const;  // at the current tempo, when synced
  void update_lanes(double tick);
  // A voice for a new note. A track's polyphony (t.voices) counts its notes; in a kit it counts
  // each drum's own, so drums never cut each other off.
  Voice* allocate(int track, const SnapTrack& t, uint8_t pitch);
  Voice* allocate_fill(int track, const SnapTrack& t, uint8_t pitch, uint64_t run, bool layered = false);
  // A free voice, else the oldest released, else the oldest of all. For a macro note with the
  // synth voices all in use, one of those instead.
  Voice* any_voice(bool synth);
  // A note cut off for a new one (a track's polyphony, the voice pool, a drum hit again) fades out
  // over kCutSamples on its own voice, while the new note starts at once on another: no click.
  // kCutReserve voices beyond the pool are kept for these fades, so there is one even when every
  // voice is in use.
  static constexpr int kCutSamples = 240;  // 5 ms
  static constexpr int kCutReserve = 2;
  void cut(Voice& v);
  int max_voices_ = 1;
  int max_synth_voices_ = 0;
  // Round robins: each preset group's turn, and the zone a random one played last, per track.
  static constexpr int kSeqGroups = 32;
  int seq_turn_[kMaxTracks][kSeqGroups] = {};
  int seq_last_[kMaxTracks][kSeqGroups] = {};
  int fill_seq_turn_[kMaxTracks][kSeqGroups] = {};
  int fill_seq_last_[kMaxTracks][kSeqGroups] = {};
  void release(Voice& v, uint64_t trace_sample = 0);
  void release_all();
  void drain_commands();
  bool queue_command(Command cmd);
  void apply_ordered_command(const Command& cmd);
  static constexpr size_t kMidiPitches = 128;
  static constexpr size_t kTrackLiveKeys = kMaxTracks * kMidiPitches;
  static constexpr size_t kInputSlots = kPerformanceInputStart + kPerformanceInputCount;
  static constexpr size_t kLiveKeys = kTrackLiveKeys + kInputSlots;
  void release_live(int owner, bool stop_one_shots = false);
  // Generated voices are NOT source-key owners, sequenced voices or physical MIDI owners.
  // This value never indexes the live-MIDI/urgent-Off arrays.
  static constexpr int kArpVoiceOwner = int(kLiveKeys);
  static_assert(kInputSlots == PerfArpHeld::kOwners, "keep ARP physical ownership disjoint");
  void apply_arp_command(const Command& cmd);
  void arp_press_input(unsigned slot, uint8_t pitch, uint8_t velocity);
  void arp_release_input(int owner, bool physical_off);
  void arp_forget_inputs();
  void arp_grid(double tps);
  void arp_transport_change(bool keep_keys);
  void arp_reanchor_preview(double old_tps);
  void arp_handoff(int track);
  void reconcile_arp(const Snapshot& next);
  void invalidate_arp(ArpTakeState why, bool completed_too);
  void publish_arp(ArpTakeState state);
  double arp_phase(double tps) const;
  double arp_phase() const;
  void close_arp_pulse(double end);
  // One selected route and at most one generated gate, owned by the audio thread.
  SessionSlotKey arp_key_{};
  ClipId arp_clip_ = 0;
  int arp_track_ = -1;
  Tick arp_length_ = 0;
  PerfArpSettings arp_settings_{};
  PerfArpHeld arp_held_;      // actually-down owners (including distinct sources sharing a root)
  PerfArpHeld arp_gesture_;   // latch: union of the roots in this gesture, indexed by pitch
  std::array<uint8_t, kMidiPitches> arp_gesture_peak_{};
  PerfArpPool arp_pool_;      // pre-voiced on input changes, consumed once per existing grid edge
  std::bitset<kInputSlots> arp_claimed_, arp_wait_off_;
  bool arp_latch_ = false;
  std::atomic<bool> arp_latch_enabled_{false}, arp_latch_populated_{false};
  PerfArpCursor arp_cursor_;
  std::atomic<bool> arp_enabled_{false};
  std::atomic<uint64_t> arp_config_ack_{0};
  uint64_t arp_ui_config_ = 0;  // UI producer only
  Command arp_ui_last_{Command::ClearArp, 0, 0, 0, nullptr};  // recognize latch-only Off for guaranteed delivery
  uint32_t recall_dsp_rng_ = 0x6a74c3d9u;  // audition must not advance backing randomness
  uint32_t arp_dsp_rng_ = 0x54f1a4b3u;  // never perturb ordinary note probability or modulation draws
  uint64_t arp_preview_clock_ = 0, arp_watchdog_ = 0;
  double arp_preview_phase_ = 0;
  bool arp_new_preview_ = true;
  int64_t arp_next_step_ = -1;
  Voice* arp_voice_ = nullptr;  // points only into the Engine's preallocated, never-moving voice pool
  double arp_on_ = 0, arp_off_ = 0;
  PerfArpReceipt arp_open_receipt_{};
  uint64_t arp_take_id_ = 0;
  PerfArpTarget arp_target_{};
  Tick arp_take_length_ = 0;
  double arp_take_origin_ = 0;
  size_t arp_take_notes_ = 0;
  ArpTakeState arp_state_ = ArpTakeState::Stale;
  SpscQueue<PerfArpReceipt, kArpReceiptCapacity> arp_receipts_;
  std::atomic<uint64_t> arp_published_{0};
  uint64_t arp_ui_take_ = 0;  // UI producer/consumer; never read by audio
  uint64_t arp_clear_sequence_ = 0, arp_cancel_sequence_ = 0, arp_input_barrier_ = 0;
  uint64_t arp_pressure_barrier_ = 0;  // a queued latch-enable can be older than an urgent barrier
  std::atomic<uint64_t> urgent_arp_clear_{0}, urgent_arp_cancel_{0};
  std::atomic<uint64_t> urgent_arp_reset_{0}, urgent_arp_pressure_{0}, urgent_latch_off_{0};
  static constexpr size_t live_key(int track, uint8_t pitch) {
    return size_t(track) * kMidiPitches + pitch;
  }
  static constexpr size_t kWireKeys = 16 * kMidiPitches;
  static constexpr size_t kMidiStop = kWireKeys;
  static size_t midi_debt_key(const MidiMessage& m) {
    return m.status == 0xFC ? kMidiStop : size_t(m.channel()) * kMidiPitches + (m.data1 & 127);
  }
  bool emit_midi(MidiEvent event);
  void retry_midi_offs();
  void midi_note(const SnapTrack& t, uint8_t pitch, uint8_t velocity, int64_t gate, int track = -1, uint64_t run = 0);
  bool midi_out(const MidiMessage& m, uint64_t sample) {
    return emit_midi(MidiEvent{MidiEvent::Message, sample, 0, m});
  }
  void flush_midi_notes();
  // MIDI Out controllers: lanes send a value when it changes; a note's lock holds the value it
  // sets for as long as the note lasts.
  void send_cc(int track, int which, int value);
  void update_midi_cc();
  void reset_midi_cc();

  // The UI publishes four signed 16-bit destination values as one atomic word. All seqlock
  // words are atomic; a preempted producer costs the audio thread no more than one missed read.
  struct AxisMailbox {
    std::atomic<uint64_t> stamp{0}, epoch{0}, track{0}, packed_lo{0}, packed_hi{0};
  } axis_mailbox_;
  uint64_t axis_seen_ = 0;
  uint64_t axis_retired_epoch_ = 0, axis_retired_track_ = 0, axis_retired_through_ = 0;
  int axis_track_ = -1;                           // resolved stable key in the current Snapshot
  std::array<float, kPerformanceDestinationCount> axis_live_{};
  struct PerformanceFrame {
    std::array<float, kPerformanceDestinationCount> values{};                // effective semantic values at this scheduler grid
    float pitch = 0;                             // bend + wheel vibrato, shared by every held voice
  };
  std::array<PerformanceFrame, kMaxTracks> performance_{};
  bool have_performance_ = false;
  void read_performance_axes(bool final_snapshot);
  void clear_performance_axes(bool all_tracks = true);
  void release_track_expression(int track);
  void reconcile_performance_routes(const Snapshot& next, const MixTrackMatches* matched);
  void update_performance();
  // Physical MIDI ownership, not a second sequencer. Only wires we actually change get a reset;
  // a normal lock/lane taking ownership supersedes it. Retirements survive a full output FIFO.
  static constexpr int kWireBend = 128, kExpressionWireCount = 16 * 129;
  struct ExpressionWire {
    uint64_t wanted_grid = 0;
    int16_t track = -1, last = -1, value = 0, base = 0;
    bool listed = false, owned = false;
  };
  std::array<ExpressionWire, kExpressionWireCount> expression_wires_{};
  std::array<uint16_t, kExpressionWireCount> expression_keys_{};
  size_t expression_count_ = 0;
  uint64_t expression_grid_ = 0;
  void request_expression(int track, int controller, int value, int base);
  bool send_expression(int key, int value);
  void retire_expression(int key);
  void flush_expression();

  // Shared.
  static constexpr size_t kSnapshotQueueSize = 16;
  SpscQueue<Snapshot*, kSnapshotQueueSize> incoming_;
  SpscQueue<Snapshot*, kSnapshotQueueSize> outgoing_;
  static constexpr size_t kCommandQueueSize = 64;
  SpscQueue<Command, kCommandQueueSize> commands_;
  std::atomic<uint64_t> urgent_stop_{0}, urgent_song_stop_{0};
  std::array<std::atomic<uint64_t>, kLiveKeys> urgent_off_{};
  std::atomic<bool> have_urgent_off_{false};
  uint64_t command_sequence_ = 0;  // UI producer only
  uint64_t play_checked_after_ = 0;  // UI producer only; see the callbacks() completion fence
  SpscQueue<MidiEvent, 1024> midi_out_;
  std::atomic<bool> playing_{false};
  std::atomic<uint64_t> stop_generation_{0};
  std::atomic<Tick> position_{0};
  std::atomic<uint64_t> revision_{0};
  std::atomic<uint64_t> callbacks_{0};
  std::atomic<double> elapsed_ticks_{0};
  std::atomic<int> active_voices_{0};
  // Per voice, what sounding_zones() reads: track << 20 | zone index, or -1.
  std::unique_ptr<std::atomic<int32_t>[]> voice_zones_;
  std::atomic<uint32_t> voices_stolen_{0};
  std::atomic<float> track_peak_[kMaxTracks] = {};
  static_assert(std::atomic<float>::is_always_lock_free, "Group meters may not lock the audio callback");
  std::array<std::atomic<float>, kMixGroupCount> group_peak_{};
  GroupMixer<kSubBlock> group_mixer_;
  PerformanceMacroDsp<kSubBlock, kSampleRate> macro_dsp_;
  struct MacroMailbox {
    std::atomic<uint64_t> version{0}, project{0}, stop{0}, solo{0};
    std::atomic<uint32_t> flags{0};
    std::atomic<uint64_t> fill_token{0}, fill_epoch{0}, fill_layout{0};
  } macro_mailbox_;
  static_assert(std::atomic<uint64_t>::is_always_lock_free && std::atomic<uint32_t>::is_always_lock_free,
                "Performance control must not take an audio-thread lock");
  uint64_t macro_seen_ = 0;  // audio thread only
  std::atomic<bool> macro_audible_{false};
  // Single music-bus DSP: live filter wins, temporary group mutes combine.
  PerformanceMacroRequest live_macro_{};
  PerformanceAction playing_action_{};
  bool action_tail_ = false;
  void combine_performance_macro(bool live_edge);
  void update_arrangement_action(bool arrangement);
  void read_performance_macro();
  void publish_performance_macro();
  struct FillRequest { uint64_t token = 0, project = 0, epoch = 0, layout = 0; int row = -1; } fill_request_;
  struct FillPlayback {
    struct Source { uint64_t track = 0, run = 0; ClipId clip = 0; };
    std::array<Source, SessionGrid::kColumns> tracks{};
    FillRequest key{};
    uint8_t mask = 0;
    double origin = 0, end = 0, last = -1;
  } fill_;
  uint64_t seen_fill_token_ = 0;
  std::atomic<uint32_t> fill_public_{0}, fill_missed_{0};
  uint32_t fill_rng_ = 0x23a6be67u;
  void fill_status(FillResult result, int row, uint8_t mask = 0);
  void fill_edges(double now, double tps);
  void schedule_fill_notes(double now, double tps);
  void finish_fill(double now, bool resume, FillResult result = FillResult::Finished);
  uint64_t fill_run(int column) const { return column >= 0 && fill_.mask ? fill_.tracks[column].run : 0; }
  void release_sequence_owner(int track, uint64_t track_id, uint64_t run);
  std::array<InsertProcessor, kMaxTracks> track_inserts_{};
  std::array<InsertProcessor, kMixGroupCount> group_inserts_{};
  InsertProcessor master_insert_{};
  std::array<std::array<float, 2 * kSubBlock>, kMaxTracks> track_insert_dry_{};
  static_assert(kMaxTracks <= 16, "Track insert mask bounds the fixed work");
  uint16_t track_insert_mask_ = 0;
  bool was_insert_metered_ = false;
  bool kick_triggered_ = false;
  std::array<std::atomic<float>, kMaxTracks + kMixGroupCount + 1> insert_gr_{};
  bool inserts_processing() const;
  void adopt_inserts(const Snapshot* old, const Snapshot& next, const MixTrackMatches& matched);
  void prepare_track_inserts(int frames, bool group_mix, bool grid_end, const InsertContext& ctx);
  void publish_insert_meters();
  void reconcile_mix_sources(const Snapshot& next, const MixTrackMatches& matched);
  // Audio-thread sequence barriers: index-only attacks cannot go to a new index occupant.
  // Stable Session attacks may follow a move but never attach to a retired source generation.
  std::array<uint64_t, kMaxTracks> stale_mix_index_{}, stale_mix_source_{};
  std::atomic<float> master_peak_{0};
  std::atomic<float> comp_gr_{0};
  std::atomic<float> load_avg_{0}, load_peak_{0}, load_max_{0};
  std::atomic<uint32_t> late_{0};
  void render_block(float* out, int frames);
  Observer* observer_ = nullptr;

  std::unique_ptr<SessionTake> take_ = std::make_unique<SessionTake>();
  void capture_session_take(bool playing, double now);
  std::array<bool, SessionGrid::kColumns> last_fill_{};
  std::atomic<bool> session_mode_{false};
  std::atomic<uint64_t> session_reply_{0};
  std::atomic<uint64_t> session_columns_{0};
  // Single audio writer; all payload words are atomic as a UI read may overlap a handover.
  struct CaptureColumn {
    std::atomic<uint64_t> version{0}, epoch{0}, scene{0}, track{0}, run{0};
    std::atomic<ClipId> clip{0};
    std::atomic<Tick> length{0};
    std::atomic<int64_t> elapsed{0};
    std::atomic<uint64_t> note_revision{0};
  };
  std::array<CaptureColumn, SessionGrid::kColumns> capture_columns_{};
  bool capture_visible_ = false;  // audio writer only
  struct SessionRun {
    int scene = -1;
    uint64_t run = 0;
    uint64_t sequence = 0;
    double origin = 0;
    double last = -1;  // previous local tick visited, including earlier clip loops
    const Snapshot* note_owner = nullptr;  // pins only the immutable Note payload below
    const SnapClip* earlier_notes = nullptr;
    double note_edge = 0;
    uint64_t note_edit_revision = 0, note_applied_revision = 0;
    bool temporary_stop = false;  // Session-only Take: restore previous Arrangement ownership on Stop
  };
  void advance_silent_session_run(SessionRun& active, double until);
  struct SessionPending {
    int scene = -1;
    uint64_t sequence = 0;
    double tick = 0;
    bool immediate = false;
    bool release_only = false;  // independent STOP / return can never be blocked by an unrelated CC conflict
    int source_row = -1;        // source cell for a launch, even if it resolved to STOP
  };
  std::array<SessionRun, SessionGrid::kColumns> session_runs_{};
  // At most one old payload per active column. Both the pinned and not-yet-returned
  // snapshots stay here until the original bounded retirement queue has room.
  std::array<Snapshot*, SessionGrid::kColumns + 1> session_note_owners_{};  // one transient adoption slot
  bool session_pins(const Snapshot* snapshot) const noexcept;
  void collect_session_note_owners() noexcept;
  void publish_retired_snapshot(Snapshot* snapshot) noexcept;
  std::array<SessionPending, SessionGrid::kColumns> session_pending_{};
  uint64_t session_run_counter_ = 0, session_note_counter_ = 0;
  // A second coordinate of the SAME transport: the unwrapped beat, for Session loop phase
  // and pending bar boundaries while Arrangement position may wrap.
  double phase_anchor_ = 0, grid_phase_ = 0;
  uint64_t phase_clock_ = 0;
  double transport_phase(uint64_t sample, double tps) const {
    return phase_anchor_ + double(sample >= phase_clock_ ? sample - phase_clock_ : 0) * tps;
  }
  // Only a cursor into the CURRENT immutable plan. No snapshot-owned pointer survives adoption.
  // Exactly one next explicit section occupies the existing SessionPending columns. Empty rows
  // can still be pending in the chain without taking any column; repeats have no separate clock.
  uint64_t song_sequence_ = 0;
  int song_entry_ = -1, song_next_ = -1;
  double song_origin_ = 0;
  bool song_previous_mode_ = false;
  std::atomic<uint64_t> song_status_{0};
  void start_song(uint64_t sequence);
  void cue_song_entry(int index);
  void finish_song(SessionResult result);
  void clear_song_status(SessionResult result);
  void publish_song(SessionResult result);
  void apply_session(const SessionRequest& request, uint64_t sequence);
  void reply_session(uint64_t sequence, SessionResult result);
  void publish_session();
  void publish_session_captures();
  void session_grid(double tps, double now);
  void schedule_session_notes(int col, double end, double tps);
  int session_column_for_track(int track) const;
  void release_session(int column);
  void clear_session(bool keep_ownership = false);
  void leave_session();
  void reconcile_session_pending(const Snapshot& next, const std::array<int, kMaxTracks>& track_map);
  void reconcile_session_snapshot(const Snapshot& next, bool reconcile_voices);
  uint64_t session_run_for_track(int track) const;
  void session_trace(SessionEvent::Kind kind, uint64_t run, int id, float value, uint64_t sample,
                     uint64_t occurrence = 0);

  // Only the audio callback manipulates the retry state. One debt per wire key
  // is enough because its next Note On is suppressed until the Off is queued.
  std::array<MidiEvent, kWireKeys + 1> deferred_midi_{};
  std::array<bool, kWireKeys + 1> midi_owed_{};
  size_t midi_debt_start_ = 0;
  size_t midi_debt_count_ = 0;

  struct LiveMidi {
    int16_t wire_key = -1;
  };
  std::array<LiveMidi, kLiveKeys> live_midi_{};
  std::array<uint16_t, kWireKeys> midi_holds_{};
  std::array<bool, kWireKeys> midi_timed_{};
  bool hold_midi(MidiEvent event);
  void release_midi(MidiEvent event);
#if TWILL_PLUGINS
  struct LivePlugin {
    PluginInstance* instance = nullptr;
    uint8_t pitch = 0;
  };
  std::array<LivePlugin, kLiveKeys> live_plugin_{};
#endif

  uint64_t applied_stop_ = 0, applied_song_stop_ = 0;
  std::array<uint64_t, kLiveKeys> applied_off_{};
  // Reused as scratch when there are overflow releases.
  struct UrgentCommand {
    uint64_t sequence;
    size_t key;  // physical owner, or kLiveKeys+[Stop, SongStop, ArpOff, CancelTake, InputReset, Pressure, LatchOff]
  };
  std::array<UrgentCommand, kLiveKeys + 7> urgent_commands_{};

  // Audio thread.
  Snapshot* snap_ = nullptr;
  MatrixFrame matrix_frames_[kMaxTracks]{};
  std::atomic<int> matrix_meter_[kMaxTracks][MCount + 3]{};
  std::atomic<int> matrix_focus_{-1};
  float track_lfo_phase_[kMaxTracks][kModulators] = {};
  float track_lfo_random_[kMaxTracks][kModulators] = {};
  std::vector<std::unique_ptr<Voice>> voices_;
  double tick_ = 0;            // transport position, in ticks
  double anchor_tick_ = 0;     // tick_ = anchor_tick_ + (clock_ - anchor_clock_) * ticks per sample
  uint64_t anchor_clock_ = 0;
  // For tracks played early or late: where playback last started (Play or Locate), whether the first
  // grid block from there is still to come (an early track's notes just after the start play at once),
  // and whether the loop has wrapped since (a late track's notes from the loop's end play after the wrap;
  // before it, nothing from before the start plays).
  double started_at_ = 0;
  bool first_block_ = false;
  bool looped_ = false;
  uint64_t recall_generation_ = 1, recall_ticket_ = 0;
  std::atomic<uint64_t> recall_requested_{0}, recall_version_{0}, recall_published_generation_{0};
  std::atomic<int64_t> recall_tick_{0};
  std::atomic<bool> recall_playing_{false};
  int recall_track_ = -1;
  double recall_origin_ = 0;
  size_t recall_next_ = 0;
  void update_recall(double tps);
  void schedule_recall(double tps);
  uint64_t clock_ = 0;         // samples rendered since start
  uint32_t rng_ = 0x2545F491;  // for note probability; fixed seed so renders repeat exactly
  std::unique_ptr<Effects> effects_;
  std::shared_ptr<MusicCapture> music_capture_;
  TapeDeck tape_;
  std::atomic<uint64_t> clock_frames_{0};
  void capture_boundary(bool frames);
  void loop_capture_clock(bool scheduled, double tps);
  bool audition_blocks_capture();
  void clean_dormant_audition();
  void mark_audition_sends(float chorus, float delay, float reverb, int frames);
  uint64_t audition_chorus_until_ = 0;
  uint8_t audition_wet_ = 0;
  bool audition_cleanup_ = false;
  // One spare, built/recycled on control, swapped only into a dormant synth on audio.
  SpscQueue<PlaitsVoice*, 1> clean_audition_synth_, used_audition_synth_;
  bool master_bypass_ = false;
  std::atomic<float> output_boost_{1.0f};
  const SampleData* preview_ = nullptr;
  int preview_pos_ = 0;
  // Automation: each track's lane values at the current block (none while stopped).
  // MIDI Out notes waiting for their note off.
  struct PendingOff {
    uint8_t status = 0, pitch = 0;
    int64_t samples = 0;
    uint64_t run = 0, occurrence = 0;
    int track = -1;           // -1 is audition; live input uses the separate LiveMidi table
    uint64_t track_id = 0, epoch = 0;
  };
  PendingOff pending_offs_[64] = {};
#if TWILL_PLUGINS
  // Plugin tracks (audio thread): each one's notes for the block being gathered, and what it played
  // for the last, which sounds over this one. A plugin moved to another track keeps all of it.
  struct PluginTrack {
    PluginInstance* inst = nullptr;
    PluginEvent events[256];
    int count = 0;
    float out[2][kPluginBlock] = {};
    uint8_t held[128] = {};  // notes on, not yet off (a count: a note can be struck again while held)
    bool audition = false;  // hosted DSP tails are opaque until that instance leaves the graph
  };
  PluginTrack plugin_[kMaxTracks];
  struct PluginOff {
    int track = -1;
    uint8_t pitch = 0;
    int64_t samples = 0;
  };
  PluginOff plugin_offs_[256] = {};
  void plugin_event(int track, uint8_t pitch, uint8_t velocity, uint64_t sample);
  void plugin_note(int track, uint8_t pitch, uint8_t velocity, int64_t gate);  // gate 0: held (live)
  void plugins_all_off();
  void sync_plugins();  // after a new snapshot: each track's instance, its state following it
  void run_plugins();   // at a plugin block's start: the last one played
  // With helpers, the plugins play a block on one of them while the next is gathered and the voices
  // render, and it sounds a block later (2 ms more): `plugin_task_` holds what is posted to it.
  struct PluginTask {
    PluginInstance* inst = nullptr;
    PluginEvent events[256];
    int count = 0;
    float out[2][kPluginBlock] = {};
  };
  PluginTask plugin_task_[kMaxTracks];
  alignas(64) std::atomic<int> plugin_task_state_{0};  // 0 none, 1 posted, 2 taken, 3 done
  void run_plugin_task();
  void finish_plugin_task();  // waits for it, or plays it here if no helper took it
#endif
  double next_midi_clock_ = 0;  // the sample of the next MIDI clock while playing
  int16_t cc_sent_[kMaxTracks][2] = {};       // the last value sent; -1: none since play
  uint64_t cc_held_until_[kMaxTracks][2] = {};  // a note's lock holds the value until this sample
  LaneValue lane_values_[kMaxTracks][kMaxLanesPerClip] = {};
  MixSettings mix_;          // the project's master and effects, with automation on top
  double tempo_override_ = 0;
  double tempo() const { return tempo_override_ > 0 ? tempo_override_ : double(snap_->tempo); }
  double elapsed_ = 0;       // elapsed_ticks_, on the audio thread
  int lane_counts_[kMaxTracks] = {};
};

}  // namespace twill
