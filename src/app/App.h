// The application: owns the project, its undo history and the engine; routes buttons to the
// current view; draws the top bar, the view and the hint bar; autosaves.
//
// Global buttons (design §7): Select + left/right switches view, Select + B undoes, Select + A
// redoes, Select + up/down moves between notes and lanes in the roll, Menu or Select + X opens the
// settings of what the screen shows, Start plays/stops, L or R + Start plays from the cursor, Menu +
// Start saves and exits (where the app owns that chord).
#pragma once
#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "app/ClockFollower.h"
#include "app/InputTracker.h"
#include "app/PerformanceAutomation.h"
#include "app/Pointer.h"
#include "app/Theme.h"
#include "app/MidiSender.h"
#include "engine/Resampler.h"
#include "engine/Engine.h"
#include "engine/PlaitsVoice.h"
#include "gfx/Canvas.h"
#include "model/Edit.h"
#include "model/PerformanceArp.h"
#include "model/ClipClipboard.h"
#include "model/Multisample.h"
#include "platform/Platform.h"

namespace twill {

class ArrangementView;
class InstrumentView;
class MixerView;
class PianoRollView;
class PresetLoader;
struct AppCaptureState;
struct AppPortableJob;
struct AppPortableState;

// A list of settings shown in a panel on the right; up/down picks one, left/right changes it.
struct InspectorField {
  std::string label;
  std::function<std::string()> value;
  std::function<void(int step, bool coarse)> adjust;  // step is -1 or +1; may be null
  std::function<void()> press = nullptr;               // A; null if A does nothing
  bool heading = false;  // a section title: drawn as one, and the selection passes over it
  bool buttons = false;  // the label is a button combination ("Sel + X"), drawn as keycaps
  std::string menu_group{};  // semantic category; empty for content browsers and ungrouped panels
};

struct Hint {
  const char* keys;
  const char* action;
};

class App {
 public:
  enum class View { Arrangement, PianoRoll, Instrument, Mixer, Session };
  static constexpr const char* kAutosaveName = "autosave.twill";

  explicit App(Platform& platform, bool session_prototype = false);
  ~App();

  bool start();  // loads the autosave (or the demo song) and opens audio
  void stop();   // saves and closes audio
  // One frame: input, engine hand-off, drawing. Returns false when the app should quit.
  bool frame(const InputState& input, Canvas& canvas);

  // For the views.
  Platform& platform() { return p_; }
  Project& project() { return project_; }
  EditHistory& history() { return history_; }
  Engine& engine() { return *engine_; }
  ArrangementView& arrangement() { return *arrangement_; }
  uint64_t section_project_id() const { return mix_project_generation_; }
  const Theme& theme() const { return theme_; }
  bool mix_transport_busy() const {
    return engine_->playing() || input_.pressed(kStart) || session_locked() || sampling_ || recording_;
  }
  const char* mix_snapshot_status() const;  // accepted by the callback, not just edited in the UI
  MixInputTarget mix_input_target(int track) const;  // author an indexed Note On against the live model
  uint64_t insert_adjustment_token() const { return insert_adjustment_token_; }
  // A track's own colour (it keeps it when moved), from the theme's set.
  Color track_colour(int track) const {
    return track >= 0 && track < int(project_.tracks.size()) ? theme_.track(int(project_.tracks[size_t(track)].colour))
                                                              : theme_.track(track);
  }
  // App settings, kept in settings.txt beside the projects (not in a project, not undoable).
  bool dark_mode() const { return theme_.dark; }
  void set_dark_mode(bool on);
  // New projects get a made-up two-word name ("Velvet Harbour") instead of "Untitled".
  bool auto_names() const { return auto_names_; }
  void set_auto_names(bool on);
  // Output boost: gain before the master limiter for live playback, for a device that plays
  // quietly (0, 3, 6, 9 or 12 dB). Renders are left as mixed.
  int output_boost_db() const { return boost_db_; }
  void set_output_boost_db(int db);
  // The audio buffer: Low keeps the delay short for playing live (512 frames on a handheld, about
  // 11 ms); Safe doubles it (1024, about 21 ms), for systems that drop out with the short one.
  // Until the user picks one, it's whichever the platform suggests. Changing it reopens the audio.
  bool safe_audio() const { return audio_pref_ < 0 ? p_.prefers_long_audio_buffer() : audio_pref_ == 1; }
  void set_safe_audio(bool on);
  std::string audio_buffer_text() const;  // "Low, 11 ms"
  std::string fresh_song_name();  // one no saved project has
  // A battery readout in the top bar ("73%"), for a handheld. Off until the user turns it on; the
  // menu has the row only where the platform reports a battery. It asks the platform every 5 s.
  bool battery_shown() const { return battery_shown_; }
  void set_battery_shown(bool on);
  // What the top bar shows for the battery now; empty when it's off, or there's no reading.
  std::string battery_text() const { return battery_shown_ ? battery_label(battery_) : std::string(); }
  static std::string battery_label(const PowerInfo& info);  // "73%"; "" if no reading
  static constexpr int kBatteryLow = 15;                    // at or below this, and not charging, it's a warning
  // How often the platform is asked: the charge itself moves in minutes, but a charger plugged in
  // or out should show within a few seconds.
  static constexpr uint64_t kBatteryPollUs = 5000000;
  // Track names: a list of parts to step through ("Drums", "Bass", "Lead"...), and the editor for
  // a name of one's own. Both are undoable.
  static const std::vector<std::string>& role_names();
  static std::string next_role_name(const std::string& name, int step);
  void step_track_name(int track, int step);
  void edit_track_name(int track);
  const InputTracker& input() const { return input_; }
  float u(float units) const { return units * scale_; }
  float scale_value() const { return scale_; }

  int track() const { return track_; }
  // Piano Roll note selection uses a separate clipboard.
  std::vector<Note>& note_clipboard() { return note_clipboard_; }
  bool clip_clipboard_full() const { return clip_clipboard_.has_value(); }
  void copy_arrangement_clip(int track, const Placement& placement);
  void paste_arrangement_clip(int track, Tick position, std::optional<Placement> placement);
  void set_track(int t);
  // The clip the piano roll shows for the current track, and where it's placed (null if none).
  const Placement* open_placement() const;
  Clip* open_clip();
  const Clip* open_clip() const { return const_cast<App*>(this)->open_clip(); }
  bool session_roll() const { return view_ == View::PianoRoll && session_editor_.epoch != 0; }
  bool fill_roll() const { return session_roll() && fill_row_for_scene(session_editor_.scene) >= 0; }
  void return_fill_scenes();
  bool session_roll_live() const { return session_roll() && (engine_->playing() || session_locked()); }
  bool create_clip_in_session_roll();
  Engine::SessionCaptureStamp editor_session_capture() const;
  std::string editor_session_status(const Engine::SessionCaptureStamp& stamp) const;
  uint32_t add_editor_note(ClipId clip, Note note);
  bool change_editor_note(ClipId clip, const Note& note);
  bool remove_editor_note(ClipId clip, uint32_t id);
  void set_session_edit_panel() { session_edit_panel_ = true; }
  void open(int track, const Placement& pl);  // makes `pl` the track's open clip
  void show(View v);
  // Moves through the displayed tabs, wrapping round.
  void step_view(int by);
  // The main menu (song files, the song's tempo and key, MIDI, the app's settings, help): Menu or
  // Select + X in the arrangement and mixer, and the last row of the clip's and the track's
  // settings. It's titled kMainMenuTitle, with build_id() beside the title.
  static constexpr const char* kMainMenuTitle = "Main menu";
  static std::string build_id();  // "0.7.0 500fa1e"
  void open_main_menu();
  // Menu, or Select + X: the settings of what the screen shows (the main menu in the arrangement
  // and mixer, the clip in the roll, the track in the sound view), or puts them away if open. The
  // clip's and the track's end with a row that opens the main menu.
  void toggle_screen_menu();
  void open_arpeggiator();  // same Clip submenu in either editor, not a sixth tab
  std::string arp_mode_text() const;
  // App settings kept for other parts (the sample recorder's input, gain...): "rec.*" keys in
  // settings.txt. Empty if never set.
  std::string setting(const std::string& key) const;
  void set_setting(const std::string& key, const std::string& value);
  // A sample being recorded: REC in the top bar, as for recording from MIDI.
  void set_sampling(bool on);
  struct CaptureTarget {
    uint64_t project = 0, scope = 0, track_id = 0, source_reset = 0;
    SamplerMode mode = SamplerMode::Single;
    int slot = -1;
    std::string previous, label;
  };
  CaptureTarget capture_target(int track, int slot) const;
  bool capture_target_current(const CaptureTarget& target) const;
  void open_music_capture(int track = -1, int slot = -1);
  bool music_capture_panel() const;
  bool music_capture_claimed() const;
  bool capture_saving() const;
  bool save_device_capture(const CaptureTarget& target, std::vector<uint8_t> wav, bool assign);
  void play_capture_preview(const std::vector<uint8_t>& wav);
  void stop_capture_preview();
  // Arms or disarms recording from MIDI (the settings panel's "Record from MIDI").
  void toggle_recording();
  // A panel listing every button combination.
  void open_controls(int page = -1, int focus = 0);
  bool quit_menu_open() const { return quit_menu_; }
  std::vector<std::string> quit_menu_items() const;  // as shown, top first
  View view() const { return view_; }

  void audition(int track, int pitch);
  // Y in the views with nothing to select: a note of the track's sound (a kit's first slot, a
  // sample's own note, else middle C).
  void listen(int track);
  // The track's settings panel (X on its header in the arrangement, X in the sound view).
  void open_track_settings(int track);
  // Sound presets and kits (the sound view's Load and Save rows): kits for a kit track, sounds for
  // the rest, in the data folder's kits/ and sounds/. Loading replaces the track's whole sound
  // (copy_sound()) as one undoable edit and plays a note; the list stays open to try the next.
  // A kit's list starts with the factory kit.
  void open_sound_presets(int track, std::string bank = {});
  std::vector<std::string> atlas_banks(bool kit);
  void open_collection_browser();
  // Bitwig-style Startup Hub / Projects dashboard.
  bool startup_open() const { return startup_.open; }
  void open_startup();
  void close_startup();
  void refresh_startup_projects();
  int startup_tab() const { return startup_.tab; }
  int startup_selection() const { return startup_.sel; }
  size_t startup_project_count() const { return startup_.projects.size(); }
  void open_voice_macros();
  void save_sound_preset(int track);  // asks for a name, starting from the track's
  static constexpr const char* kSoundsFolder = "sounds";
  static constexpr const char* kKitsFolder = "kits";
  // A track's sound, as one list: the macro oscillator's engines, then the sampler, then MIDI out.
  // "Engine" in the app means a place in this list.
#if TWILL_PLUGINS
  static constexpr int kNumSounds = PlaitsVoice::kNumEngines + 7;  // the synths, the 5 samplers, MIDI out, Plugin
#else
  static constexpr int kNumSounds = PlaitsVoice::kNumEngines + 6;  // the synths, the 5 samplers, MIDI out
#endif
  static int sound_index(const Track& t);
  static const char* sound_name(const Track& t);
  static const char* sound_category_name(const Track& t);
  void set_sound(int track, int index);  // one undo step; plays a note to hear it
  void step_sound(int track, int step);  // one undo step; plays a note to hear it
  void open_engine_picker(int track);    // categorized engine selector (L2/R2 category tabs)
  bool warp_track_sample_to_bpm(int track);  // offline WSOLA copy of fitted Single/Slice sample at project BPM
  void invalidate(const Rect& r);
  void invalidate_all();
  Rect content_rect() const { return content_; }
  // `note`: a few quiet words beside the title (the main menu's build).
  void open_inspector(std::string title, std::vector<InspectorField> fields, std::string note = "");
  bool inspector_open() const { return !inspector_fields_.empty(); }
  // The audio load as the About panel shows it: "45%, peaks 71%" (peaks over the last 3 s).
  std::string load_text();
  const std::string& inspector_title() const { return inspector_title_; }
  int inspector_scroll() const { return inspector_scroll_; }  // first row shown
  void close_inspector();
  int inspector_tab_count() const { return int(inspector_tabs_.size()); }
  int inspector_tab() const { return inspector_tab_; }
  void set_inspector_back(std::function<void()> back) { inspector_back_ = std::move(back); }
  std::function<void()> inspector_back_action() const { return inspector_back_; }
  int inspector_selection() const { return inspector_sel_; }
  const std::vector<InspectorField>& inspector_fields() const { return inspector_fields_; }
  void select_inspector_row(int row);  // scrolls it into view
  // Where things are, as last drawn, for the pointer (and its tests): a view's tab and the
  // transport in the top bar, a panel's row (empty when it isn't showing), the quit menu's item.
  Rect tab_rect(View v) const { return tab_rects_[int(v)]; }
  Rect transport_rect() const { return transport_rect_; }
  Rect inspector_row_rect(int row) const;
  Rect inspector_rect() const { return inspector_rect_; }
  Rect quit_item_rect(int item) const;
  const PointerTracker& pointer() const { return pointer_; }
  PianoRollView& roll() { return *roll_; }
  MixerView& mixer() { return *mixer_; }
  InstrumentView& instrument() { return *instrument_; }
  void play_from(Tick song_position);  // the song (or, from the roll, the clip's loop) from there
  void start_or_stop();  // Start: the song (the clip, from the roll), or stops it
  // True on the second press of the same thing within four seconds; the first shows `prompt`.
  bool confirm_twice(const char* what, const std::string& prompt);
  void ask_quit();  // the main menu's Quit Twill: on a second press
  void message(const std::string& text, int seconds = 2);  // shown briefly in the hint bar
  const std::string& message_text() const { return message_; }  // the last, for tests
  // Why Select + Start would refuse to exit right now, or null when nothing is in the way.
  const char* save_exit_blocker() const;  // a pure query; exposed for the regression suite
  bool performance_macro_open() const { return perf_macro_.open; }
  bool set_perform_action_recording(bool on);
  void commit_perform_action_recording();
  // The pitch pad `pad` plays on `track` now: a kit slot, a Slicer slice, or a scale degree.
  uint8_t performance_pad_pitch(int track, size_t pad) const { return performance_pitch(track, pad); }
  bool audio_ok() const { return audio_ok_; }
  static constexpr const char* kNoSoundMessage = "No sound: the audio device didn't open (see log.txt)";
  // Adds the project file actions (save, load, new, render) to a settings panel's fields.
  // The settings menu's song, export and MIDI rows.
  void add_song_fields(std::vector<InspectorField>& fields);
  void add_render_fields(std::vector<InspectorField>& fields);
  void add_midi_fields(std::vector<InspectorField>& fields);
  // The Output boost setting, in the menu's settings and the mixer's effects panel.
  void add_output_boost_field(std::vector<InspectorField>& fields);
  // The Battery setting, where the platform has a battery.
  void add_battery_field(std::vector<InspectorField>& fields);
  void open_about();  // version, commit and build date
  // A screenshot on request, for a handheld whose screen can't be read from outside: when the file
  // kScreenshotRequest appears in the data folder, the frame on screen is saved as
  // screenshots/screen-N.bmp (the first N not taken) and the request removed. Checked twice a second.
  static constexpr const char* kScreenshotRequest = "screenshot.request";
  static std::vector<uint8_t> encode_bmp(const Canvas& c);  // 24-bit, the whole canvas
  // Project files, in projects/ in the data folder.
  bool save_project_file();
  bool load_project_file(const std::string& name);
  // Portable actions are asynchronous; true means accepted. finish_portable() waits only on
  // a control/test thread. A recovered generation must be saved to a new container.
  bool save_portable_copy(const std::string& leaf);
  bool open_portable_project(const std::string& leaf, bool previous = false);
  bool portable_busy() const;
  void cancel_portable_open();
  void finish_portable();
  std::string portable_project_name() const;
  void new_project();
  bool render_song_to_wav();
  // Each audible arrangement track rendered in isolation, as a 32-bit float WAV without the
  // master section. Group/track inserts still process isolated tracks. Legacy files remain in
  // "<song> stems"; routed/insert files in "<song> solo tracks" are not additive. Render to WAV
  // is the full Arrangement mix.
  int render_stems(bool* complete = nullptr);
  std::vector<float> render_offline(const Project& song, bool master);  // the song's length + 3 s
  // Bounce: one Clip rendered alone for its exact bar length, published as a WAV beside the
  // project's samples, then loaded on an audible empty track as a Slicer or a melodic Sampler.
  // Stop before bouncing. The source is muted and the target's pads open in one undoable edit.
  void add_bounce_field(std::vector<InspectorField>& fields, ClipId clip, int source, SessionSlotKey slot = {});
  bool bounce_clip(int source, ClipId clip, bool to_sampler);
  // The exact frame count of `ticks` at this song's tempo: one rounding, from the tick count.
  static int bounce_frames(const Project& project, Tick ticks);
  // The tape deck: a fixed-length main buffer and its undo snapshot, allocated here once and handed
  // to the engine, which plays or records it. A closed tape changes nothing about the signal path.
  bool tape_open();     // allocates both buffers and hands them over
  bool tape_close();    // asks the engine to let go; tape_reclaim() frees them
  bool tape_arm();      // Empty -> Armed: records from the next bar head
  bool tape_overdub();  // Playing -> snapshot, then mix new input for one pass
  bool tape_undo();     // back to the snapshot before the last overdub
  bool tape_cancel();   // Armed -> Empty
  void tape_reclaim();  // frees the buffers once the engine has published that it let go
  void pump_tape_input();  // device input -> the deck's lock-free mailbox
  int tape_frames_for(int bars) const;  // exact frames of `bars` bars at this tempo
  int tape_bars() const { return tape_bars_; }
  TapeDeck::Source tape_source() const { return tape_source_; }
  void set_tape_bars(int bars) { tape_bars_ = bars; }
  void set_tape_source(TapeDeck::Source source) { tape_source_ = source; }
  // Varispeed and reverse are read modes: they change what the tape plays, never what it records.
  bool tape_set_speed(TapeDeck::Speed speed);
  bool tape_set_reverse(bool reverse);
  // The tape panel, opened from the existing internal-record entry beside "Record music".
  void open_tape();
  bool tape_panel() const;
  // The tape's unified exit: one pass of the tape exactly as it is heard now (speed and direction
  // included), published as a WAV beside the project's samples, then loaded as a Slicer or a
  // melodic Sampler on the first empty track, or as a Session Clip on the current track.
  enum class TapeDrop : uint8_t { Slicer = 0, Sampler, Clip };
  bool tape_drop(TapeDrop target);  // queues a stable PCM read; completion happens in frame()
  bool tape_drop_pending() const { return tape_drop_token_ != 0; }
  bool tape_owns_input() const { return tape_input_open_; }
  // True while the tape holds a take the project does not have: exiting would lose it.
  bool tape_uncommitted() const;
  bool has_unsaved_changes();  // compared with its file in projects/ (true if it has none)

  // Samples, by path (relative to the data folder unless absolute), loaded once and kept while the
  // project uses them: voices and snapshots point into them. Null (with a reason) if it can't be
  // loaded. One the project stops using is freed once the engine has let go of it (see
  // free_unused_samples()); using it again loads it again.
  std::shared_ptr<const SampleData> load_sample(const std::string& path, std::string* error = nullptr);
  // Browser/recorder picks are explicit NEW source selections. A portable song binds them by
  // content immediately, even if a previous version used the same global filename.
  std::shared_ptr<const SampleData> pick_sample_source(const std::string& path, std::string& logical, std::string& error, bool keep = true);
  int sample_slice_count(const Track& track) const;  // applicable pitches in a loaded Slicer
  size_t loaded_samples() const { return samples_.size(); }
  size_t loaded_sample_bytes() const;
  size_t multisample_bytes(const std::string& preset) const;  // its samples' share of the memory
  // A multisample's preset (.dspreset or .sfz), read once with its zones' samples loaded (they're
  // kept while a track uses the preset). It loads in the background: null until it's ready
  // (multisample_loading() says when it's on its way), or null with why if the preset can't be
  // read or its samples would take more memory than the platform allows. Missing samples are left
  // out, and counted in multisample_missing().
  const Multisample* load_multisample(const std::string& path, std::string* error = nullptr);
  bool multisample_loading(const std::string& path) const;  // queued, or loading now
  // The preset loading now: its name, and its samples read so far of how many. False if none.
  bool loading_status(std::string& name, int& done, int& total) const;
  void finish_loading();  // waits until every queued preset has loaded (export, tests)
  int multisample_missing(const std::string& path) const;  // its zones whose samples couldn't load
  // Forgets that a preset couldn't be loaded, so the next load tries again (picked in the browser).
  void retry_multisample(const std::string& path) { multisample_errors_.erase(path); }
  // A preset picked for a track: once it has loaded, the track takes it and its amp envelope (one
  // undo step), and a notice says what in it isn't played. A later pick replaces a waiting one.
  void pick_multisample(int track, const std::string& path);
  // Memory for samples: what's loaded, and what the platform allows (0: no limit).
  size_t sample_budget() const { return p_.sample_budget(); }
  // A note over the screen, a title and a paragraph, until A or B.
  void show_notice(std::string title, std::string text);
  bool notice_open() const { return !notice_title_.empty(); }
  const std::string& notice_text() const { return notice_text_; }
  void free_unused_samples();  // every frame; checks twice a second

#if TWILL_PLUGINS
  // Plugin tracks (platform/Plugins.h). Each plays the instance in its slot: loaded the first time
  // a snapshot needs it, with the track's saved state, and kept while the engine may play it, as a
  // sample is. Null when the platform has none, the track has none chosen, or it won't load.
  PluginHost* plugin_host() { return p_.plugins(); }
  PluginInstance* plugin_instance(const Track& t);
  std::string plugin_error(const Track& t) const;  // why it isn't loaded; "" if it is
  // The track plays `info` from now: a new slot, no state yet. One undo step.
  void choose_plugin(int track, const PluginInfo& info);
  // A plugin's own parameter moved (not an edit of the project): the song is saved, as after one.
  void plugin_changed();
  // The track's plugin's own screen (PluginInstance::has_screen), over the whole display with the
  // buttons its, until Menu (or the plugin asks to close it). The music plays on meanwhile. False
  // if it has none or won't open it.
  bool open_plugin_screen(int track);
  bool plugin_screen_open() const { return screen_.inst != nullptr; }
  void close_plugin_screen();
#endif

 private:
  void handle_global();
  uint32_t navigation_buttons(const InputState& input, bool suspended);
  // The quit menu, where Menu is for quitting (Platform::menu_quits: sndstation): over whatever
  // shows, a plugin's screen too, until A on an item, B or Menu.
  struct QuitItem {
    std::string label;
    enum Action { Back, Sleep, Quit } action;
  };
  bool quit_menu_ = false;
  int quit_sel_ = 0;
  std::vector<QuitItem> quit_items_;
  void open_quit_menu();
  void close_quit_menu();
  void handle_quit_menu();
  void draw_quit_menu(Canvas& c);
  void screenshot_if_asked(const Canvas& c);
  uint64_t screenshot_checked_us_ = 0;
  enum class AdjustSource { Pad, Tap, Drag };
  bool adjust_inspector(int row, int step, bool coarse, AdjustSource source);
  void handle_inspector();
  void step_inspector(int dir);  // to the next row that isn't a heading, wrapping round

  // The pointer (a mouse, a touch screen; app/Pointer.h): the panels and the top bar are here, the
  // views have their own. Nothing tells of it, on screen or in the help: the buttons are the way
  // to work, and this is for a desktop or a browser where a mouse is to hand.
  void handle_pointer();
  void pointer_inspector(const Gesture& g);
  void pointer_quit_menu(const Gesture& g);
  bool pointer_top_bar(const Gesture& g);  // true if it was on the top bar
  void pointer_view(const Gesture& g);     // the view showing
  int inspector_row_at(int x, int y) const;  // -1: none
  Rect quit_menu_rect() const;
  void do_quit_item();  // the quit menu's selected item
  PointerTracker pointer_;
  Rect tab_rects_[5], transport_rect_;
  Rect inspector_list_;  // where the panel's rows were drawn
  int inspector_row_h_ = 1;
  enum class PanelDrag { None, Adjust, Scroll, Off } panel_drag_ = PanelDrag::Off;
  int panel_drag_row_ = -1;
  bool tap_acted_ = false;  // the last press did a row's job: its double click's second is dropped
  bool press_was_selected_ = false;  // the row pressed was selected already (its tap may act)
  bool press_acted_ = false;         // the press did the row's job (its tap doesn't)
  float panel_drag_acc_ = 0, wheel_acc_ = 0;
  // Only coalesce adjacent edits of the same insert parameter. Never leave an open history
  // group that could absorb a MIDI note transaction while a d-pad or pointer is held.
  struct PadAdjust { int row = -1, step = 0; uint64_t token = 0; } pad_adjust_;
  uint64_t next_adjust_token_ = 0, drag_adjust_token_ = 0, insert_adjustment_token_ = 0;

  void pump_loads();  // takes a finished preset load, and starts the next
  void apply_pick(int track, const std::string& path, const Multisample& m);
  void draw_notice(Canvas& c);
  void sync_engine();
  void autosave(bool force);
  // UI-only recent works. The version digest binds file coordinates to one exact save.
  struct Draft {
    char kind = 'A';  // A restart checkpoint, N named project, P portable project
    std::string name, version, stamp, preview;
    int track = 0, row = 0;
    bool session = false;
  };
  std::vector<Draft> drafts_;
  std::string draft_status_, draft_open_status_;
  bool draft_preview_ = false, draft_index_failed_ = false, draft_recovered_ = false;
  bool draft_copy_name_ = false;
  void read_drafts();
  bool write_drafts();
  void open_drafts();
  void open_quick_start();
  void start_quick_project(bool from_template);
  int quick_voice_ = 0;
  int collection_index_ = 0;
  void open_collection_project(bool demo);
  struct VoiceChoice {
    int id = -1;
    std::string key, name, path;
    int bank = -1;
  };
  struct VoiceBrowser {
    int track = -1, filter = 0, cursor = 0;
    uint64_t epoch = 0, revision = 0, identity = 0, reset = 0;
    std::vector<VoiceChoice> choices;
    std::vector<std::string> banks;
    std::vector<int> visible;
    std::optional<Track> projection;
    std::map<std::string, std::string> pending_assets;
    std::string error, confirmed;
    bool ping = false, waiting = false;
  } voices_;
  uint64_t voice_ticket_ = 0, synced_voice_ticket_ = 0;
  void filter_voices(int dir);
  void preview_voice(int dir);
  void accept_voice();
  void toggle_voice_favorite();
  bool voice_current() const;
  void cancel_voice();
  void voice_input();
  void audition_voice();
  void update_voice_browser();
  int voice_preset_for_play_ = -1;
  uint64_t voice_preset_revision_ = ~uint64_t(0), voice_preset_track_ = 0;
  int play_voice_index(const Track& t);
  void draft_actions(Draft draft);
  void draft_resume(Draft draft, bool previous);
  void save_draft_preview(bool scene);
  void draft_save_copy();
  void draft_report_open();
  void remember_draft(char kind, const std::string& name, const std::string& version,
                      bool opening = false, bool previous = false, bool resume = false,
                      const Draft* position = nullptr);
  // Only Load/Continue of a current named file, or its verified publication, grants
  // permission to replace it. Never infer this receipt from autosave bytes or title.
  struct NamedSave { std::string leaf, title, version; } named_save_;
  bool checkpoint_song(const std::string& path, const std::vector<uint8_t>& bytes,
                       const std::string* expected_version = nullptr);
  bool save_named_project(const std::string& requested, bool copy);
  bool write_named_copy(const std::string& name);
  bool load_checkpoint(const std::string& path, const std::string& name, bool previous, bool resume,
                       const Draft* selected = nullptr);
  void draft_save_failed(const std::string& detail, bool restart = false);
  bool draft_can_switch();
  void remember_position(Draft& d) const;
  void remember_departure();
  void layout(const Canvas& c);
  void draw(Canvas& c);
  void draw_top_bar(Canvas& c);
  void draw_hint_bar(Canvas& c);
  void draw_inspector(Canvas& c);
  // A panel's sheet, shadow and title; returns the y below the title's rule.
  int draw_panel_frame(Canvas& c, const char* title);
  void validate_open_clips();
  void replace_project(Project p, const SessionFileLayout& saved = {}, const AppPortableJob* verified = nullptr);
  SessionFileLayout current_file_layout();
  void add_portable_fields(std::vector<InspectorField>& fields);
  void open_portable_list();
  void name_portable_copy(bool detached = false);
  bool begin_portable_save(const std::string& leaf, bool copy, bool exit_after_save = false, bool detached = false);
  void pump_portable();
  void pump_capture();
  void pump_capture_preview();
  void preview_music_capture();
  bool capture_has_memory(uint64_t bytes) const;
  // Bounce's own state: which target the composite row shows, and where a bounce may land.
  bool bounce_to_sampler_ = false;
  // The tape's settings and its two buffers. The buffers live here until the engine has adopted
  // them, and come back here only after it has published that it let go.
  int tape_bars_ = 4;
  TapeDeck::Source tape_source_ = TapeDeck::Source::MasterPerf;
  std::unique_ptr<float[]> tape_main_, tape_undo_;
  std::vector<float> tape_input_, tape_push_;  // device input, and its stereo downmix
  bool tape_input_open_ = false, tape_closing_ = false;
  int tape_input_channels_ = 1;
  TapeDrop tape_drop_ = TapeDrop::Slicer;   // which target the composite row shows
  bool tape_committed_ = true;  // cleared as soon as any take-changing command is accepted
  bool tape_arm_pending_ = false, tape_input_lost_ = false, tape_solo_degraded_ = false;
  uint64_t tape_saved_version_ = 0;
  TapeDeck::Speed tape_saved_speed_ = TapeDeck::Speed::Normal;
  bool tape_saved_reverse_ = false;
  bool tape_input_incomplete_ = false;
  uint64_t tape_project_ = 0, tape_solo_id_ = 0, tape_solo_reset_ = 0;
  float tape_open_tempo_ = 0;
  Tick tape_open_bar_ = 0;
  uint64_t tape_drop_token_ = 0, tape_drop_track_ = 0, tape_drop_track_reset_ = 0;
  TapeDrop tape_drop_target_ = TapeDrop::Slicer;
  int tape_find_track(uint64_t mix_id) const;
  int tape_source_track() const;
  bool tape_empty_target(int track, TapeDrop target) const;
  bool tape_drop_allowed();
  void finish_tape_drop();
  bool tape_close_for_project();
  void tape_lose_input(const char* reason);
  int tape_open_bars_ = 4;                  // the length the open deck actually took
  TapeDeck::State tape_seen_state_ = TapeDeck::State::Closed;
  void refresh_tape_panel();                // rebuilds the panel when the deck's state changes
  void draw_tape(Canvas& c);
  int bounce_target_track(int source, bool left = true, bool right = true) const;  // channels with signal
  static const char* bounce_render_problem(const Snapshot& snapshot, int source);
  // Validate and prepare a 48 kHz stereo take before verified publication; bind only on success.
  bool publish_rendered_sample(const std::vector<uint8_t>& wav, const std::string& base,
                               std::string& logical, std::string& path, std::string& error,
                               uint64_t extra_resident_bytes = 0);
  // render_offline with an exact frame count instead of the song's length plus its tail.
  std::vector<float> render_offline_frames(const Project& song, bool master, int frames, int bounce_source = -1);
  void cancel_capture_for_project();
  void shutdown_capture();
  void draw_music_capture(Canvas& c);
  void refresh_music_capture_panel();
  void start_music_capture();
  void add_session_output_fields(std::vector<InspectorField>& fields, SessionSlotKey key);
  void open_session_outputs(SessionSlotKey key);
  bool session_output_panel() const;
  void start_session_loop_export(SessionSlotKey key);
  SessionSlotKey session_output_key_{};
  void stop_music_capture();
  void discard_music_capture(bool hide = false);
  void publish_music_capture(bool assign);
  int capture_target_index(const CaptureTarget& target) const;
  bool assign_capture(const CaptureTarget& target, const std::string& path, size_t bytes_expected, std::string& reason);
  void accept_portable_open(const std::shared_ptr<AppPortableJob>& job);
  void reset_resource_scope();
  void install_portable_resources(const AppPortableJob& job);
  std::string sample_key(const std::string& logical) const;
  std::string scope_prefix() const;
  std::shared_ptr<const SampleData> rehydrate_portable(const std::string& token, std::string& error);
  void install_song_grid(const SessionFileLayout& saved);
  std::vector<uint8_t> song_bytes();
  // Asks for a second press within a few seconds before discarding unsaved work.
  bool confirm_discard(const char* what);
  void handle_name_edit();
  bool finish_name_edit(bool accept);
  void handle_midi(bool interrupt_arp_input, bool suspend_input = false);
  // Following an external clock: the engine's tempo, nudged to keep it in step with the master.
  void follow_clock();
  int64_t midi_now_us() const;  // the clock incoming MIDI is stamped with
  ClockFollower clock_in_;
  double tempo_override_ = 0;  // sent to the engine; 0: the project's
  double phase_error_ = 0;     // beats the engine is ahead of the master, smoothed
  int output_latency_ = 0;     // frames from rendering to the speaker
  int block_frames_ = 256;
  int audio_pref_ = -1;  // the Audio buffer the user chose: 0 Low, 1 Safe, -1 not chosen
  bool open_audio();  // with the buffer the setting asks for; logs what the device gave
  void load_settings();
  bool auto_names_ = true;
  int boost_db_ = 0;
  bool battery_shown_ = false;
  PowerInfo battery_;               // the platform's last answer
  uint64_t battery_poll_us_ = ~0ull;  // when it was asked; never, to start
  void poll_battery(uint64_t now);  // asks, and redraws the top bar if the readout changed
  uint32_t names_made_ = 0;
  void save_settings();
  // Recording from MIDI into the open clip (Select + X arms it).
  bool recording_ = false;
  bool sampling_ = false;
  std::map<std::string, std::string> settings_more_;  // setting(): "rec.*"
  // Source and input channel identify the key. Unknown sources are grouped by
  // channel and pitch. Each held key keeps the route from its original Note On.
  struct LiveInput {
    int input_channel = -1;
    int32_t source = -1;
    uint8_t pitch = 0;
    int output_channel = -1;  // -1 for an internal voice
    Placement recorded_at{};
    uint32_t note_id = 0;
    Tick note_start = 0;
    bool until_physical_off = false;
  };
  std::array<LiveInput, Engine::kLiveInputSlots> live_inputs_{};
  bool had_midi_port_ = false;
  void release_midi_input(size_t slot);
  void release_midi_inputs(bool wait_for_physical_off = false, bool finish_notes = false);
  void finish_recorded_midi_note(const LiveInput& note, Tick at);
  void draw_name_edit(Canvas& c);

  Platform& p_;
  std::unique_ptr<AppPortableState> portable_;
  std::unique_ptr<AppCaptureState> capture_;
  Theme theme_ = Theme::dark_theme();
  Project project_;
  SessionGrid session_grid_;
  bool file_had_session_ = false;  // preserve a loaded layout even when its Session tab is disabled
  EditHistory history_{project_, &session_grid_};
  std::unique_ptr<Engine> engine_;
  std::unique_ptr<MidiSender> midi_sender_;  // after engine_: it reads the engine
  std::unique_ptr<ArrangementView> arrangement_;
  std::unique_ptr<PianoRollView> roll_;
  std::unique_ptr<InstrumentView> instrument_;
  std::unique_ptr<MixerView> mixer_;
  std::map<std::string, std::shared_ptr<const SampleData>> samples_;
  std::map<std::string, std::string> sample_errors_;  // so a missing file isn't retried every frame
#if TWILL_PLUGINS
  struct LoadedPlugin {
    std::unique_ptr<PluginInstance> inst;
    std::string id;
    bool idle = false, released = false;  // in no snapshot since idle_snapshot; told so
    uint64_t idle_snapshot = 0, idle_callbacks = 0;
  };
  std::map<uint32_t, LoadedPlugin> plugins_;         // by slot
  std::vector<LoadedPlugin> retired_plugins_;        // another song's, freed once the engine let go
  std::map<uint32_t, std::string> plugin_errors_;    // by slot: not tried again every snapshot
  bool plugin_dirty_ = false;                        // a parameter moved since the last autosave
  bool capture_plugin_states();                      // into project_, before it is written
  void tend_plugins();                               // every frame: idle(), and what nothing plays
  void retire_plugins();                             // a new song: every instance let go of
  uint32_t next_plugin_slot() const;
  struct PluginScreen {
    PluginInstance* inst = nullptr;  // null: none open
    int w = 0, h = 0;                // the size it draws at
    std::vector<uint32_t> pixels;    // its last frame
    uint32_t ignored = 0;            // held when it opened: not its until let go of
    bool cleared = false;            // the display is blanked round it
  } screen_;
  void run_plugin_screen(Canvas& c);  // a frame of it: its buttons, then what it drew
  void forget_plugin_screen(const PluginInstance* inst);  // closed first if `inst` is its plugin
#endif
  std::map<std::string, std::shared_ptr<Multisample>> multisamples_;
  std::map<std::string, std::string> multisample_errors_;
  std::map<std::string, int> multisample_missing_;
  std::unique_ptr<PresetLoader> loader_;
  std::deque<std::string> load_queue_;
  struct Pick {
    int track = -1;
    std::string path;
  } pick_;
  uint64_t loads_done_ = 0, synced_loads_ = ~0ull;  // a finished load changes what the engine plays
  uint64_t load_redraw_us_ = 0;
  std::string notice_title_, notice_text_;
  // Loaded samples the project no longer uses, waiting for the engine to let go of them: the
  // snapshot it must be playing, and the callback count it must pass (two on from when nothing else
  // held the sample, so a preview that was playing it has stopped).
  struct UnusedSample {
    uint64_t snapshot = 0, callbacks = 0;
  };
  std::map<std::string, UnusedSample> unused_samples_;
  uint64_t unused_checked_us_ = 0;
  InputTracker input_;
  uint64_t navigation_stick_source_ = 0;
  uint32_t navigation_stick_directions_ = 0;
  bool navigation_stick_centered_ = false;
  // Brick Pro Dual-Hall-Stick OS state (18% deadzone, 1.6 curve, R1+LS zoom, HUD, L2 Quick-Jump)
  struct AnalogHud {
    bool is_left = false;
    float x = 0.0f, y = 0.0f;
    uint64_t until_us = 0;
    Color accent = Color::rgb(0x4DA6FF);
    std::string title, x_lbl, x_val, y_lbl, y_val;
  } hud_;
  uint64_t stick_last_us_ = 0;
  bool stick_gesture_open_ = false;
  bool l2_tracking_ = false, quick_jump_open_ = false;
  int quick_jump_idx_ = 0;
  uint64_t l2_down_us_ = 0, quick_jump_ls_cd_us_ = 0;
  bool hud_was_visible_ = false;
  void update_dual_sticks(const InputState& state, uint64_t now, bool eligible);
  void draw_analog_hud(Canvas& c);
  void draw_quick_jump(Canvas& c);
  Rect hud_rect() const;
  bool handle_quick_jump(const InputState& state, uint64_t now);
  void set_hud(bool is_left, float x, float y, const char* title,
               std::string x_lbl, std::string x_val,
               std::string y_lbl, std::string y_val, Color accent, uint64_t now);
  float scale_ = 1;
  const bool session_prototype_;
  SessionSlotKey session_editor_;
  ClipId session_editor_clip_ = 0;  // a replaced slot must never retarget a held gesture
  std::array<SnapSession::NoteEdit, SessionGrid::kColumns> session_note_edits_{};
  int session_row_ = 0, session_column_ = 0;
  SessionSlotKey session_cursor_{};  // keep the cell attached to its track/scene across view changes
  bool fill_edit_ = false;
  int fill_row_ = 0, fill_column_ = 0, armed_fill_ = -1;
  uint64_t fill_press_serial_ = 0;
  void open_fill_scenes();
  void open_fill_clip(SessionSlotKey key);
  void use_fill_cell();
  bool fill_edit_allowed();
  bool fill_row_used(int row) const;
  bool fill_row_timing_ok(int row) const;
  void open_fill_menu();
  void handle_fill_scenes();
  void pointer_fill_scenes(const Gesture& gesture);
  void draw_fill_scenes(Canvas& canvas);
  Rect fill_cell(int row, int col) const;
  SessionSlotKey session_launch_press_{};  // L1 tap: remember its cell while checking for L1+Y
  uint64_t synced_session_ = 0;
  uint64_t session_layout_snapshot_ = 0;  // first submitted revision of this generation
  // An ephemeral overlay on Session or Arrangement, not a new tab or stored project mode.
  struct PerformancePad {
    bool down = false;
    uint8_t pitch = 0;
    int track = -1;  // original destination; Note Off addresses the original owner's slot
    Engine::SessionCaptureStamp onset{}, last{};  // last confirmed reading from that same run
    uint8_t velocity = 100, strength = 100;  // frozen on this pad's down edge
  };
  struct Performance {
    SessionSlotKey focus{}, launch_press{};  // the Scene is a launch target, not the current source
    uint64_t track_reset = 0, stop_generation = 0;
    bool armed = false, was_playing = false, control = false;
    uint32_t written = 0;  // successful physical-note edits in this arm on this track
    uint32_t inhibited_buttons = 0;  // held pads must go up before use in a newly selected layer
    int octave_reference = 60, kit_bank = 0, slice_bank = 0;
    bool soft = false, l2_tap = false;
    uint8_t strength = 100;  // live PLAY recording only, not external MIDI
    std::array<PerformancePad, 8> pads{};
    struct Axes {
      uint64_t source = 0, last_us = 0;
      uint8_t present = 0, centered = 0, touched = 0, key_axes = 0;
      bool shared_channel = false, inaudible = false;
      std::array<int, 4> route{{-1, -1, -1, -1}};  // instrument, MIDI channel, CC A/B
      PerformanceMapping mapping;
      std::array<float, kPerformanceAxisCount> filtered{};  // physical axes
      std::array<float, kPerformanceDestinationCount> sent{};  // semantic destinations
      Engine::SessionCaptureStamp observed{}, recording{};
      PerformanceAutomation take;
    } axes;
  } performance_;
  // UI-owned only: accepted PLAY presses, never externally received MIDI or generated playback.
  struct RecallNote {
    uint64_t press = 0;
    int64_t start = 0, end = 0;
    uint8_t pitch = 0, velocity = 0;
    uint64_t frame = 0;  // duration across a stopped -> running handoff
  };
  struct RecallTake {
    uint64_t epoch = 0, track = 0, reset = 0, source = 0, generation = 0;
    InstrumentType instrument = InstrumentType::Macro;
    SamplerSettings sampler;
    MacroSettings macro;
    int num = 0, den = 0;
    float tempo = 0;
    bool running = false, limited = false;
    std::deque<RecallNote> notes;  // bounded to the last eight bars and 512 presses
    bool matches(const Track& t, const Project& p, uint64_t current_epoch) const;
  };
  std::vector<RecallTake> recall_takes_;  // at most one per playable track
  // Accepted armed presses start here. A successful Clip edit consumes just its own
  // press; only an actual gap in recording can supersede an earlier free phrase.
  std::optional<RecallTake> armed_recall_;
  std::array<uint64_t, 8> recall_held_{};
  uint64_t recall_press_ = 0, recall_serial_ = 0, synced_recall_ = 0;
  struct RecallPanel {
    bool open = false, clipped = false;
    uint8_t strength = 0;  // raw by default; changing a preview never edits the take
    int bars = 4;
    int64_t origin = 0, offset = 0;
    uint64_t ticket = 0, clock = 0;
    SessionSlotKey target{};
    Clip clip;
  } recall_;
  const char* recall_blocker(int track, bool capture = false) const;
  const RecallTake* recall_take(int track) const;
  RecallTake* recall_slot(uint64_t track);
  void retain_armed_recall();
  void recall_on(size_t pad, int track, uint8_t pitch, uint8_t velocity, Engine::RecallClock clock);
  void recall_off(size_t pad, bool written = false);
  static Tick performance_onset(Tick local, Tick length, int strength);
  void open_recall();
  void close_recall();
  void update_recall_candidate();
  void handle_recall(const InputState& state);
  void draw_recall(Canvas& c);
  std::string recall_hint(int track) const;
  struct PerformanceMacroUi {
    bool open = false, r2 = false, bare_r2 = false, launch = false, solo = false;
    uint32_t raw = 0, carried = 0, inhibited = 0;
    uint8_t groups = 0;
    PerformanceFilter filter = PerformanceFilter::Off;
    SessionSlotKey target{};
    uint64_t stop = 0;
    uint64_t fill_token = 0, fill_epoch = 0, fill_layout = 0;
    int fill_row = -1;
    Engine::FillStatus shown_fill{};
    uint32_t shown_fill_missed = 0;
    int fx_bank = 0;  // 0 = HP/LP/STUT/STOP, 1 = HALF/WASH/STUT/STOP
    bool rec_actions = false;
    bool r_chord = false;  // tracks whether R1 was used in a chord
    std::vector<PerformanceAction> rec_buf;
    PerformanceAction rec_open{};
    bool rec_has_open = false;
    bool active() const { return solo || groups || filter != PerformanceFilter::Off || fill_token; }
  } perf_macro_;
  bool handle_performance_macro_input(const InputState& state, bool app_has_buttons);
  void close_performance_macro();
  void publish_performance_macro(bool releasing);
  void draw_performance_macro(Canvas& canvas);
  bool session_loop_exporting() const;
  bool performance_open() const { return performance_.focus.epoch != 0; }
  static bool same_performance_run(const Engine::SessionCaptureStamp& a, const Engine::SessionCaptureStamp& b) {
    return a.run && a.run == b.run && a.epoch == b.epoch && a.track == b.track &&
           a.scene == b.scene && a.clip == b.clip && a.length == b.length;
  }
  // One explicitly bound audition. Physical owners and the clock live in Engine, not this view.
  struct ArpEdit {
    SessionSlotKey key{};  // scene=0: a particular Arrangement placement
    ClipId clip = 0;
    int track_at_bind = -1;
    uint64_t reset = 0;
    std::optional<Placement> placement;
    PerfArpSettings settings, saved;  // audition draft / last observed defaults on the bound stable track
    bool listening = false, latch = false, retained = false;  // explicit live route, never inferred from project defaults
    uint64_t take = 0, checked_revision = 0, checked_generation = 0;
    std::optional<Clip> original;  // exact, unmodified source at arm; UI thread only
    std::vector<PerfArpReceipt> receipts;
    Engine::ArpTakeState status = Engine::ArpTakeState::Empty;
    bool damaged = false, pad_take = false;
  } arp_;
  void switch_view(View v, bool transfer_arp);
  const char* arp_binding_error() const;
  const char* arp_route_error(int track) const;
  bool arp_editor_matches() const;
  bool arp_matches_input(SessionSlotKey key) const;
  int arp_references() const;
  bool apply_arp_settings(PerfArpSettings settings, bool activate = false);
  void save_arp_defaults();
  void toggle_arp_latch();
  void clear_arp(const char* reason = nullptr);
  void discard_arp_take();
  void update_arp();
  std::string arp_take_text() const;
  void start_arp_take();
  void commit_arp_take(bool confirmed = false);
  void play_arp_pads();
  void return_to_arp_clip();
  void open_arrangement_performance();
  void open_performance(SessionSlotKey focus);
  bool set_performance_focus(SessionSlotKey focus);
  void set_performance_control(bool control);
  void launch_performance_target(bool cancel_queued = false);
  void stop_performance_transport();
  void leave_performance(bool finish_notes);
  void release_performance(bool finish_notes);
  void end_performance_note(size_t index, const Engine::SessionCaptureStamp& end);
  bool performance_can_write(const Engine::SessionCaptureStamp& stamp) const;
  const char* performance_record_label() const;
  int performance_track() const;
  uint8_t performance_pitch(int track, size_t pad) const;
  void handle_performance(const InputState& state, uint64_t now);
  void finish_released_performance_pads(uint32_t held, const Engine::SessionCaptureStamp& stamp);
  void open_performance_axis_menu();
  void update_performance_axes(const InputState& state, uint64_t now, int track,
                               const Engine::SessionCaptureStamp& stamp, bool can_play);
  bool finish_performance_automation(bool commit, const Engine::SessionCaptureStamp& end);
  void release_performance_axes(bool commit, const Engine::SessionCaptureStamp& end);
  bool commit_performance_macros();
  std::string performance_axes_status() const;
  void draw_performance(Canvas& canvas);
  // Nested Song screen. The chain belongs to the model; only selection and a display cache live here.
  bool song_open_ = false;
  int song_cursor_ = 0, song_scroll_ = 0;
  uint64_t song_start_request_ = 0, song_view_revision_ = ~0ull, song_view_generation_ = 0;
  uint64_t song_view_epoch_ = 0;
  Tick song_view_bar_ = 0;
  int song_total_bars_ = 0;
  std::vector<int> song_entry_bars_;
  std::string song_plan_error_;
  int song_last_entry_ = -1, song_last_queued_ = -1;
  bool song_last_active_ = false;
  Engine::SessionResult song_last_result_ = Engine::SessionResult::Idle;
  bool song_busy() const;
  bool song_editable();
  bool song_selection_current(uint64_t revision, uint64_t epoch);
  bool commit_song_sections(const std::vector<SongSection>& sections, int selection);
  void open_song();
  void handle_song();
  void draw_song(Canvas& canvas);
  void pointer_song(const Gesture& g);
  Rect song_list_rect() const;
  int song_row_height() const;
  void refresh_song_view();
  void toggle_song_transport();
  void open_song_actions();
  struct SongRenderWork;
  std::shared_ptr<SongRenderWork> song_render_;
  void review_song_render();
  void start_song_render();
  void pump_song_render();
  bool arrangement_export_ready(bool master);
  std::string arrangement_range() const;
  void open_song_entry();
  void choose_song_scene(bool replace);
  void preview_song_append();
  void change_song_repeats(int delta);
  void rename_song_entry();
  uint64_t song_name_revision_ = 0, song_name_epoch_ = 0;
  int song_name_entry_ = -1;
  uint64_t session_request_ = 0, session_seen_reply_ = 0;
  bool session_route_panel_ = false;  // the only Session inspector accepting input while playing
  bool session_edit_panel_ = false;   // only Note-safe Piano Roll panel rows stay actionable live
  std::array<uint16_t, SessionGrid::kColumns> session_seen_routes_{};
  bool session_seen_playing_ = false;
  struct TakeSource;
  std::shared_ptr<TakeSource> take_source_;  // UI-owned, never exposed to the live engine
  bool retain_take_source();
  bool take_source_current() const;
  std::unique_ptr<Snapshot> take_reconstruction(std::string& why);
  void listen_to_take(bool save);
  static std::string validate_take_audio(const Project&, const Snapshot&);
  void render_take_wav(std::unique_ptr<Snapshot>, std::vector<std::shared_ptr<const SampleData>>);
  void launch_song_render(std::shared_ptr<SongRenderWork>);
  SessionTake::State take_seen_ = SessionTake::Idle;
  int take_seen_bar_ = 0, take_preview_bar_ = 0;
  InspectorField take_field();
  void update_take_notice();
  void open_session_take();
  bool build_session_take(SongExportBatch&, std::string& why);
  void preview_session_take();
  bool session_locked() const;
  void handle_session();
  void move_session_cursor(int rows, int columns);
  void restore_session_cursor();
  Tick new_session_clip_length() const;
  void open_session_editor(SessionSlotKey key);
  void choose_session_variant(SessionSlotKey source);
  bool can_duplicate_live_session_clip();
  std::optional<SnapSession::NoteEdit> admit_editor_note(ClipId clip, bool locked);
  void mark_editor_note(const SnapSession::NoteEdit& edit);
  void undo_editor_notes(bool redo);
  void open_session_cell_menu();
  void collect_scene_menu();
  void open_session_reference_menu(SessionSlotKey key);
  void duplicate_session_clip(SessionSlotKey key, bool in_place);
  bool edit_session_cell_allowed();
  bool focus_session_slot(SessionSlotKey key);
  void play_session_editor(bool immediate = true);
  bool send_session(Engine::SessionAction action, bool immediate = false, bool cancel_cue = false);
  bool send_session_at(SessionSlotKey target, Engine::SessionAction action,
                       bool immediate = false, bool cancel_cue = false);
  void draw_session(Canvas& canvas);
  void pointer_session(const Gesture& gesture);
  void update_session_notice();
  Rect session_cell(int row, int column) const;
  View view_ = View::Arrangement;
  int track_ = 0;
  std::vector<Placement> open_;  // per track: the placement the roll shows (clip_id 0: none)

  uint64_t synced_revision_ = ~0ull;
  uint64_t transport_changes_ = 0, synced_transport_ = ~0ull, snapshot_counter_ = 0;
  uint64_t mix_project_generation_ = 1;  // live project identity, even without a Session grid
  uint64_t saved_revision_ = 0, last_edit_us_ = 0;
  uint64_t last_revision_seen_ = 0;
  bool quit_ = false;
  bool save_exit_wait_neutral_ = false;
  void save_and_exit();

  // Layout and drawing.
  Size size_;
  Rect top_bar_, content_, hint_bar_, inspector_rect_;
  bool inspector_live_ = false;  // its values change by themselves (the About panel's audio load)
  uint64_t live_redraw_us_ = 0;
  uint64_t last_midi_in_us_ = 0;  // when a MIDI keyboard last sent anything
  bool awake_ = false;            // the platform has been asked to keep the device awake
  float load_peaks_[6] = {};     // the engine's peak load, a slot per half second
  int load_slot_ = 0;
  std::vector<Rect> dirty_;
  std::string top_text_cache_, hint_cache_;
  std::string message_;
  bool audio_ok_ = true;
  Resampler out_rs_;  // the audio thread's: 48 kHz to a device at another rate  // the output opened: without it, the song can't play (its clock is the audio)
  uint64_t message_until_us_ = 0;

  // Name editing (a character at a time, with the d-pad).
  bool name_edit_ = false;
  int name_track_ = -1;  // the track being named; -1: the song
  bool name_portable_ = false, name_portable_export_ = false;
  bool name_sound_ = false;  // naming a sound preset (or kit) of name_track_'s, to save it
  // A newly selected Multi may still be decoding when the Load button returns.
  int multi_preview_track_ = -1;
  uint64_t multi_preview_revision_ = 0;
  void update_multi_preview();
  void load_sound_preset(int track, const Track& sound, const std::string& name);
  bool write_sound_preset(int track, const std::string& name);  // false: not saved (asked first)
  std::string name_draft_;
  std::function<void()> track_name_back_;
  int name_cursor_ = 0;
  // Discard confirmations.
  std::string confirm_what_;
  uint64_t confirm_until_us_ = 0;

  // Inspector.
  std::string inspector_title_, inspector_note_;
  std::vector<InspectorField> inspector_fields_;
  struct InspectorTab {
    std::string label;
    std::vector<int> rows;
    int selected = 0, scroll = 0;
  };
  std::vector<InspectorTab> inspector_tabs_;
  std::vector<Rect> inspector_tab_rects_;
  int inspector_tab_ = 0;
  uint32_t inspector_shoulder_ = 0;
  bool inspector_shoulder_chord_ = false;
  std::function<void()> inspector_back_;
  // Bitwig-style Startup Hub state.
  void handle_startup();
  void draw_startup(Canvas& c);
  void activate_startup_item();
  void open_startup_item_menu();
  bool duplicate_project_file(const std::string& name);
  bool delete_project_file(const std::string& name);
  struct StartupProjectEntry {
    std::string name;
    float tempo = 0;
    int tracks = 0;
    int clips = 0;
    int key = 0;
    ScaleType scale = ScaleType::Minor;
    size_t bytes = 0;
    bool valid = false;
  };
  struct StartupUi {
    bool open = false;
    int tab = 0;           // 0=Home, 1=Projects, 2=New, 3=System
    int sel = 0;
    int scroll = 0;
    bool new_demo = true;  // Demo vs Starter in New tab
    std::vector<StartupProjectEntry> projects;
  };
  StartupUi startup_;
  int inspector_page_size() const;
  int inspector_page_row(int row) const;
  int inspector_local_row(int row) const;
  void switch_inspector_tab(int next);
  // Notes from a MIDI keyboard passed on to a MIDI Out track: where each one went, for its note off.
  int inspector_sel_ = 0;
  uint32_t voices_stolen_seen_ = 0;
  uint64_t voices_full_until_us_ = 0;  // "Voices full" shows in the top bar until then
  int inspector_scroll_ = 0;
  int controls_back_row_ = -1;  // highlighted index row to restore when leaving a Controls page
  bool menu_used_ = false;
  bool menu_panel_ = false;  // the panel open came from tapping Menu: another tap closes it
  std::vector<Note> note_clipboard_;
  std::optional<ClipClipboard> clip_clipboard_;
  struct ClipTarget {
    int track = -1;
    Tick position = 0;
    std::optional<Placement> placement;
    std::optional<SessionSlotKey> slot;
  };
  ClipTarget selected_clip_target() const;
  void use_clip_clipboard();
  void copy_clip(const ClipTarget& target, bool replace_clipboard = false);
  void paste_clip(const ClipTarget& target);
  void commit_clip_paste(const ClipTarget& target, ClipId expected, bool overdub);
  bool can_paste_clip();
};

}  // namespace twill
