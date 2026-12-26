// What the app needs from a platform. Each port (SDL2, headless, later web and mobile) implements
// this; nothing outside src/platform/ includes OS or SDL headers.
#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include "gfx/Geometry.h"
#include "platform/Midi.h"
#if TWILL_PLUGINS
#include "platform/Plugins.h"
#endif

namespace twill {

// Abstract buttons. Every platform maps its controls onto these.
enum Button : uint32_t {
  kUp = 1u << 0,
  kDown = 1u << 1,
  kLeft = 1u << 2,
  kRight = 1u << 3,
  kA = 1u << 4,
  kB = 1u << 5,
  kX = 1u << 6,
  kY = 1u << 7,
  kL = 1u << 8,
  kR = 1u << 9,
  kL2 = 1u << 10,
  kR2 = 1u << 11,
  kStart = 1u << 12,
  kSelect = 1u << 13,
  kMenu = 1u << 14,  // the handheld's function/hotkey button, where there is one
  kL3 = 1u << 15,    // left Hall stick click (zoom reset / follow)
  kR3 = 1u << 16,    // right Hall stick click (value / dry FX reset)
};
constexpr int kNumButtons = 17;
const char* button_name(Button b);

// A mouse, a finger or a pen, where there is one (the desktop and the browser; not the handhelds):
// what it did since the last frame, in display pixels. The app turns these into taps, drags and
// so on (app/Pointer.h); the buttons stay the main way to work.
struct PointerEvent {
  enum Type : uint8_t { Down, Move, Up, Wheel, Cancel };
  enum Source : uint8_t { Mouse, Touch, Pen };
  Type type = Move;
  Source source = Mouse;
  int id = 0;      // a finger's own number while it's down; 0 for the mouse
  int button = 1;  // the mouse's: 1 left, 2 right, 3 middle; 1 for a finger or pen
  int x = 0, y = 0;
  float wheel_x = 0, wheel_y = 0;  // Wheel: notches, positive right and up (away from the user)
  bool shift = false;  // a keyboard's Shift held
};

// Physical axes (not the current musical assignments). Right and down are positive.
enum StickAxis : uint8_t { kStickLX, kStickLY, kStickRX, kStickRY, kNumStickAxes };

struct InputState {
  uint32_t held = 0;          // Button bits currently down
  bool quit_requested = false;  // window closed, OS asked us to quit
  std::vector<PointerEvent> pointer;  // in the order they happened
  // An input source changed or focus crossed a boundary this poll. Release live button-owned
  // notes; held buttons in this frame are a new baseline, not new presses.
  bool input_discontinuity = false;
  // Full signed travel, [-1, 1], with no dead zone, filtering or keyboard emulation here.
  // Bit (1 << StickAxis) distinguishes a present, centered axis from a missing one.
  std::array<float, kNumStickAxes> stick_axes{};
  uint8_t stick_axis_mask = 0;
  uint64_t stick_source = 0;  // nonzero for the active device; zero while absent/unfocused
};

// Called on the audio thread with interleaved stereo float frames to fill.
using AudioCallback = void (*)(void* user, float* out, int frames);

struct AudioInfo {
  int sample_rate = 0;
  int block_frames = 0;  // frames per callback, as granted by the device
};

// The battery, as far as the system says. `present` is false where there's none (a desktop, the
// browser) or the system doesn't report one; the app then shows nothing.
struct PowerInfo {
  bool present = false;
  int percent = -1;  // 0 to 100; -1 if unknown
  bool charging = false;
  bool operator==(const PowerInfo& o) const {
    return present == o.present && percent == o.percent && charging == o.charging;
  }
  bool operator!=(const PowerInfo& o) const { return !(*this == o); }
};

class Platform {
 public:
  virtual ~Platform() = default;

  virtual const char* name() const = 0;

  // Audio.
  virtual bool audio_open(int preferred_rate, int preferred_block, AudioCallback cb, void* user) = 0;
  virtual AudioInfo audio_info() const = 0;
  virtual void audio_close() = 0;

  // Recording (design §6, "Recording samples"): the system's inputs (a built-in mic, USB mics and
  // interfaces), by name; none where the platform can't record (the browser). capture_open opens
  // exactly the named input (or the system's default if empty), fixes its frame format and starts
  // it. Read passes whole interleaved float frames in that negotiated format. Never reopen or switch
  // a source behind the caller; any known gap or loss invalidates the open session until explicit
  // close/reopen. Only one input at a time.
  // capture_available: whether there's anything to record from, the default at least (a handheld
  // may list no inputs of its own, since the ones its sound system holds are left out, and still
  // record through the default).
  virtual bool capture_available() { return false; }
  virtual std::vector<std::string> capture_devices() { return {}; }
  static constexpr int kMinCaptureRate = 8000, kMaxCaptureRate = 96000, kMaxCaptureChannels = 8;
  static bool valid_capture_format(int rate, int channels) noexcept {
    return rate >= kMinCaptureRate && rate <= kMaxCaptureRate && channels >= 1 && channels <= kMaxCaptureChannels;
  }
  struct CaptureInfo {
    int sample_rate = 0;
    int channels = 0;
    std::string name{};  // actual named device if known (may be "System default")
  };
  enum class CaptureFault : uint8_t {
    None, Overflow, Discontinuity, Disconnected, DeviceError, FormatChanged, InvalidBlock, Stalled
  };
  struct CaptureHealth {
    CaptureFault fault = CaptureFault::None;  // first observed fault, sticky for the open session
    size_t accepted_frames = 0;              // whole frames published by the producer, since open
    size_t refused_frames = 0;               // whole frames known refused at the fault; hardware loss may be unknown
  };
  virtual bool capture_open(const std::string& device, CaptureInfo& info, std::string& error) {
    (void)device;
    (void)info;
    error = "Recording isn't available here";
    return false;
  }
  // Moves what has come in since the last call to the end of `out`; returns how many frames.
  virtual size_t capture_read(std::vector<float>& out) {
    (void)out;
    return 0;
  }
  // Control thread, including immediately before/after a final read. A port capable of exposing
  // hardware errors must not return healthy after it has detected a gap or disconnection.
  virtual CaptureHealth capture_health() { return {}; }
  virtual void capture_close() {}
  // Monitoring: the open input played out with the song as it comes in (one channel, or the mix
  // of all at -1, or the first two in stereo at -2, with `gain`, linear), straight from the input's thread to the output's for the
  // shortest delay. Off when the input closes.
  virtual void capture_monitor(bool on, int channel, float gain) {
    (void)on;
    (void)channel;
    (void)gain;
  }

  // Display: the full-resolution pixel size, and the scale the UI should be laid out at.
  virtual Size display_size() const = 0;
  virtual float ui_scale() const = 0;
  // Shows the finished frame. `dirty` lists the regions that changed since the last present.
  virtual void present(const uint32_t* pixels, int stride, const std::vector<Rect>& dirty) = 0;

  // Input.
  virtual void poll_input(InputState& out) = 0;
  virtual const char* controller_name() const = 0;

  // Files. A path is relative to the app's data folder unless it starts with '/'. write_file
  // replaces the file whole or not at all.
  virtual bool read_file(const char* path, std::vector<uint8_t>& out) = 0;
  virtual bool write_file(const char* path, const std::vector<uint8_t>& data) = 0;
  // Explicit save-and-exit checkpoint; native disk ports also synchronize the atomic replace.
  virtual bool write_checkpoint(const char* path, const std::vector<uint8_t>& data) {
    return write_file(path, data);
  }
  // Recheck the version after making its backup. Native storage rechecks after staging, too.
  virtual bool update_checkpoint(const char* path, const std::vector<uint8_t>& data,
                                 const std::vector<uint8_t>& expected) {
    std::vector<uint8_t> current;
    return read_file(path, current) && current == expected && write_checkpoint(path, data);
  }
  // Publish a new file, never replace an existing one. Disk ports must do this atomically.
  virtual bool create_checkpoint(const char*, const std::vector<uint8_t>&) { return false; }
  struct DirEntry {
    std::string name;
    bool is_dir = false;
  };
  // Lists a folder (not "." or ".."), folders first, then by name. False if it can't be read.
  virtual bool list_dir(const char* path, std::vector<DirEntry>& out) = 0;
  virtual bool make_dir(const char* path) = 0;  // creates missing parent folders too
  virtual bool remove_file(const char* path) { (void)path; return false; }
  virtual std::string data_dir() const = 0;     // absolute, ends with '/'
  // Borrowed FD of the V1A-selected, pinned data root, valid for this Platform's lifetime.
  // PortableStore is control-side only. A path string is not authority; unsupported ports are -1.
  virtual int portable_root_fd() const { return -1; }

  // MIDI: every connected device, merged; null if the platform has no MIDI.
  virtual MidiPort* midi() { return nullptr; }
#if TWILL_PLUGINS
  // Instruments it hosts (Plugin tracks); null if it has none.
  virtual PluginHost* plugins() { return nullptr; }
#endif
  // False when time is simulated (tests): the app then sends MIDI from its frame loop at once
  // rather than from a thread on the wall clock.
  virtual bool real_time() const { return true; }
  virtual bool allows_serial_session() const { return !real_time(); }

  // True where Menu is the system's way to quit and sleep (sndstation, whose SDK also reports Select
  // then Start as Menu): Menu opens the app's quit menu (Sleep, Quit), and the screen's settings are
  // on Select + X alone.
  virtual bool menu_quits() const { return false; }
  // False where closing the app means nothing (the browser): the main menu then has no Quit.
  virtual bool can_quit() const { return true; }
  // True where Select + Start is handled by the app: its own packages save and exit;
  // a PortMaster package can instead leave the chord to an external launcher helper.
  virtual bool select_start_quits() const { return false; }
  // The device sleeps, and this returns once it's awake. False, with why, where it can't.
  virtual bool sleep(std::string& why) {
    why = "Sleep isn't available here";
    return false;
  }

  // While true, music is playing (or being played on a MIDI keyboard): the device shouldn't dim,
  // mute or go to sleep for want of button presses. Called when it changes.
  virtual void keep_awake(bool) {}

  // The battery's charge, for the top bar's readout. A few small file reads, so cheap; the app asks
  // every few seconds while the readout is on, and not at all while it's off.
  virtual PowerInfo power_info() { return {}; }

  // True where the shortest audio buffer is known to drop out now and then, so the app should
  // start with the longer one unless the user chose otherwise: handhelds whose sound goes through
  // PipeWire (KNULLI on the TrimUI Brick Pro clicks a few times every 10 minutes at 512 frames).
  virtual bool prefers_long_audio_buffer() const { return false; }
  // True where the system sets the buffer size for every app (sndstation's Audio page), so the app
  // offers no setting of its own.
  virtual bool system_sets_audio_buffer() const { return false; }

  // How many bytes of samples may be loaded at once (multisamples stop loading past it); 0: no limit.
  virtual size_t sample_budget() const { return 0; }

  // Limits from this platform's benchmarks (design §6).
  virtual int max_tracks() const = 0;
  virtual int max_voices() const = 0;
  // How many of them may play the macro oscillator at once; 0: all of them.
  virtual int max_synth_voices() const { return 0; }
  // Helper threads rendering voices beside the audio thread (Engine::start_workers), and how each
  // sets its own priority: real-time just below the audio thread while that is real-time, as any
  // thread when it isn't (a helper waiting for work must never keep the audio thread off its core).
  // audio_real_time() says which the audio thread is now. None by default.
  // Opt in only on native hosts with a realtime-safe Session wake path.
  virtual bool session_voice_workers() const { return false; }
  virtual int audio_helper_threads() const { return 0; }
  using HelperPriority = void (*)(bool real_time);
  virtual HelperPriority audio_helper_priority() const { return nullptr; }
  const std::atomic<bool>* audio_real_time() const { return &audio_real_time_; }

  virtual uint64_t micros() const = 0;
  virtual void log(const char* fmt, ...) = 0;
 protected:
  std::atomic<bool> audio_real_time_{false};  // the audio thread's scheduling, for audio_real_time()
};

}  // namespace twill
