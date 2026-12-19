// One voice of the macro-oscillator instrument: wraps the vendored Plaits DSP
// (third_party/eurorack), renders float audio at 48 kHz in any block size, and corrects its tuning.
//
// User-facing names for this instrument must not be "Plaits" or "Mutable Instruments" (see
// third_party/eurorack/README.md); engine_name() gives descriptive names instead.
#pragma once
#include <cstddef>
#include <cstdint>

namespace plaits {
class Voice;
}

namespace twill {

struct MacroParams {
  int engine = 8;            // 0-23, see engine_name()
  float note = 60;           // MIDI note number, fractional for pitch bends
  float harmonics = 0.5f;    // 0-1
  float timbre = 0.5f;       // 0-1
  float morph = 0.5f;        // 0-1
  float decay = 0.5f;        // 0-1, the internal envelope and low-pass gate
  float lpg_colour = 0.5f;   // 0-1
  float fm_amount = 0;       // -1..1, internal envelope to frequency
  float timbre_amount = 0;   // -1..1, internal envelope to timbre
  float morph_amount = 0;    // -1..1, internal envelope to morph
  bool use_lpg = true;       // true: each trigger runs the internal low-pass gate envelope
  float level = 1;           // used only when use_lpg is false (an external envelope drives it)
  // Without the gate (the ADSR in charge): the ADSR's level, 0-1, which the FM, timbre and morph
  // amounts then follow in place of the internal decay envelope.
  float envelope = 0;
  // The chiptune engine's arpeggio: one step every this many samples while a note is held (0: it
  // doesn't step). Each note starts it again on the note's own pitch.
  float arp_step = 0;
};

class PlaitsVoice {
 public:
  static constexpr int kNumEngines = 26;
  static constexpr int kSampleRate = 48000;
  static constexpr int kBlockSize = 12;  // Plaits renders in blocks of this many samples
  static const char* engine_name(int engine);
  // The DSP's noise: each voice has its own generator (stmlib::Random, put in place while it renders),
  // so it sounds the same whichever thread renders it. Seeding it makes renders repeat.
  void seed_random(uint32_t seed) { rng_ = seed; }

  PlaitsVoice();
  ~PlaitsVoice();
  PlaitsVoice(const PlaitsVoice&) = delete;
  PlaitsVoice& operator=(const PlaitsVoice&) = delete;
  // Control thread only, with no readers. Reuse preallocated storage after an audition.
  void reset_dormant() noexcept;

  // Gate: high from note_on until note_off, as the module's trigger input sees a held gate. Engines
  // with their own envelopes (the six-op FM banks, for one) sustain while the gate is high. A
  // note_on while the gate is high, or when it went low since the last block rendered (a note
  // ending exactly where the next begins), lowers it for one block first, so Plaits sees a new edge.
  void note_on() {
    retrigger_ = rendered_high_;
    gate_ = true;
    arp_pos_ = 0;
    restart_arp_ = true;
    native_attack_ = true;
    fm_fb_ = 0.f;
  }
  void note_off() { gate_ = false; }
  // Legato: the gate stays (or goes back) high with no new edge, so nothing retriggers.
  void legato_on() {
    gate_ = true;
    retrigger_ = false;
  }

  // Renders `frames` samples of the main and auxiliary outputs, as floats in -1..1. Either output
  // pointer may be null. Any frame count works; partial blocks are carried over between calls.
  void render(const MacroParams& p, float* out, float* aux, int frames);

 private:
  void render_block(const MacroParams& p);

  plaits::Voice* voice_;
  alignas(16) uint8_t buffer_[16384];  // the working memory each voice needs
  float block_out_[kBlockSize], block_aux_[kBlockSize];
  int block_pos_ = kBlockSize;  // samples of the current block already handed out
  bool gate_ = false;
  bool retrigger_ = false;  // drop the gate for one block before the next one
  bool rendered_high_ = false;  // the gate Plaits saw in the last block
  bool restart_arp_ = false;    // the next block starts the chiptune arpeggio again
  float arp_pos_ = 0;           // samples since the arpeggio's last step
  float chip_env_ = 0;          // the chiptune engine's level under the low-pass gate setting
  bool chip_attack_ = false;    // rising to full after a trigger
  float saw_phase_[6] = {0.0f, 0.17f, 0.43f, 0.61f, 0.83f, 0.0f};  // 5 supersaw voices + 1 sub oscillator
  float fm_phase_[4] = {};   // 4 FM operators
  float fm_fb_ = 0.f;        // op4 feedback state
  float native_env_ = 0.f;   // internal LPG decay envelope for engines 24/25
  bool native_attack_ = false;
  uint32_t rng_ = 0x21;         // this voice's noise generator (see seed_random)
};

}  // namespace twill
