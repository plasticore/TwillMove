#include "engine/PlaitsVoice.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <new>

#include "model/Project.h"
#include "plaits/dsp/voice.h"
#include "stmlib/utils/buffer_allocator.h"
#include "stmlib/utils/random.h"

namespace twill {

namespace {

// Plaits computes pitch against its hardware's measured clock (plaits::kCorrectedSampleRate,
// 47872.34 Hz). Running at exactly 48 kHz, everything would be this many semitones sharp.
const float kTuningCorrection = 12.0f * std::log2(48000.0f / plaits::kCorrectedSampleRate);

// Descriptive names, in Plaits' engine order (third_party/eurorack/plaits/dsp/voice.cc).
const char* const kEngineNames[PlaitsVoice::kNumEngines] = {
    "Analog + filter", "Phase distortion", "6-op FM bank 1", "6-op FM bank 2", "6-op FM bank 3",
    "Wave terrain",    "String machine",   "Chiptune Arp",   "Virtual analog", "Waveshaper",
    "Two-op FM",       "Formant",          "Additive",       "Wavetable",      "Chords",
    "Speech",          "Swarm",            "Filtered noise", "Particles",      "Plucked string",
    "Modal resonator", "Bass drum",        "Snare drum",     "Hi-hat",         "Hyper saw",
    "4-op FM",
};

constexpr float kTwoPi = 6.2831853071795864769f;

inline float fast_tanh(float x) {
  const float c = std::clamp(x, -3.0f, 3.0f);
  const float x2 = c * c;
  return c * (27.0f + x2) / (27.0f + 9.0f * x2);
}

inline float poly_blep(float t, float dt) {
  if (t < dt) {
    t /= dt;
    return t + t - t * t - 1.0f;
  }
  if (t > 1.0f - dt) {
    t = (t - 1.0f) / dt;
    return t * t + t + t + 1.0f;
  }
  return 0.0f;
}

}  // namespace

const char* PlaitsVoice::engine_name(int engine) {
  return engine >= 0 && engine < kNumEngines ? kEngineNames[engine] : "?";
}

PlaitsVoice::PlaitsVoice() {
  // Start from zeroed memory: parts of the DSP read state before writing it, and leftover bytes
  // from earlier allocations would otherwise leak faintly into the sound (and make renders differ
  // from run to run).
  void* mem = ::operator new(sizeof(plaits::Voice));
  std::memset(mem, 0, sizeof(plaits::Voice));
  voice_ = new (mem) plaits::Voice;
  std::memset(buffer_, 0, sizeof buffer_);
  stmlib::BufferAllocator allocator(buffer_, sizeof buffer_);
  voice_->Init(&allocator);
}

void PlaitsVoice::reset_dormant() noexcept {
  // The audio thread retired this entire wrapper. Reinitialize its existing storage here,
  // rather than dispatching an audio-thread destructor or allocating a second spare.
  void* mem = voice_;
  voice_->~Voice();
  std::memset(mem, 0, sizeof(plaits::Voice));
  voice_ = new (mem) plaits::Voice;
  std::memset(buffer_, 0, sizeof buffer_);
  stmlib::BufferAllocator allocator(buffer_, sizeof buffer_);
  voice_->Init(&allocator);
  block_pos_ = kBlockSize;
  gate_ = retrigger_ = rendered_high_ = restart_arp_ = chip_attack_ = false;
  arp_pos_ = chip_env_ = 0.f;
  const float init_saw[6] = {0.0f, 0.17f, 0.43f, 0.61f, 0.83f, 0.0f};
  std::memcpy(saw_phase_, init_saw, sizeof(saw_phase_));
  std::memset(fm_phase_, 0, sizeof(fm_phase_));
  fm_fb_ = native_env_ = 0.f;
  native_attack_ = false;
  rng_ = 0x21u;  // the owning engine reseeds it for its next voice slot
}

PlaitsVoice::~PlaitsVoice() {
  voice_->~Voice();
  ::operator delete(voice_);
}

void PlaitsVoice::render_block(const MacroParams& p) {
  if (p.engine == 24) {
    // Hyper saw — native stereo 5-osc PolyBLEP supersaw + sub.
    float env_from = p.envelope;
    float env_to = p.envelope;
    if (p.use_lpg) {
      env_from = native_env_;
      if (native_attack_) {
        native_env_ += kBlockSize / (0.001f * kSampleRate);
        if (native_env_ >= 1.0f) {
          native_env_ = 1.0f;
          native_attack_ = false;
        }
      } else {
        const float t60 = 0.15f * std::pow(10.0f, 1.8f * p.decay);
        native_env_ *= std::exp(-6.9f * kBlockSize / (t60 * kSampleRate));
        if (native_env_ < 1e-5f) native_env_ = 0.0f;
      }
      env_to = native_env_;
    }

    const float det = 0.002f + 0.028f * std::clamp(p.harmonics, 0.0f, 1.0f);
    const float ratios[5] = {1.0f - det, 1.0f - 0.45f * det, 1.0f, 1.0f + 0.47f * det, 1.0f + 1.03f * det};
    const float pan_l_wide[5] = {1.0f, 0.78f, 0.70f, 0.35f, 0.15f};
    const float pan_r_wide[5] = {0.15f, 0.35f, 0.70f, 0.78f, 1.0f};
    constexpr float kInvSr = 1.0f / float(kSampleRate);

    const float base_hz = 440.0f * std::exp2((p.note - 69.0f) / 12.0f);

    for (int i = 0; i < kBlockSize; ++i) {
      const float frac = float(i + 1) / float(kBlockSize);
      const float env = env_from + (env_to - env_from) * frac;
      const float gain = p.use_lpg ? env : p.level;
      const float hz = p.fm_amount != 0.0f
          ? 440.0f * std::exp2((p.note + p.fm_amount * env * 12.0f - 69.0f) / 12.0f)
          : base_hz;
      const float sub_mix = std::clamp(p.timbre + p.timbre_amount * env, 0.0f, 1.0f);
      const float morph = std::clamp(p.morph + p.morph_amount * env, 0.0f, 1.0f);

      float l = 0.0f;
      float r = 0.0f;
      for (int v = 0; v < 5; ++v) {
        const float dt = std::clamp(hz * ratios[v] * kInvSr, 0.0f, 0.49f);
        float ph = saw_phase_[v];
        float s = 2.0f * ph - 1.0f - poly_blep(ph, dt);
        if (morph > 0.0f) {
          const float ph2 = ph + 0.5f >= 1.0f ? ph - 0.5f : ph + 0.5f;
          const float s2 = 2.0f * ph2 - 1.0f - poly_blep(ph2, dt);
          const float pulse_bright = (s - s2) * 0.5f;
          s = s * (1.0f - 0.45f * morph) + pulse_bright * (0.45f * morph);
        }
        ph += dt;
        if (ph >= 1.0f) ph -= 1.0f;
        saw_phase_[v] = ph;

        const float pl = 0.707f + (pan_l_wide[v] - 0.707f) * morph;
        const float pr = 0.707f + (pan_r_wide[v] - 0.707f) * morph;
        l += s * pl;
        r += s * pr;
      }

      const float sub_dt = std::clamp(hz * 0.5f * kInvSr, 0.0f, 0.49f);
      float sub_ph = saw_phase_[5];
      const float saw_sub = 2.0f * sub_ph - 1.0f - poly_blep(sub_ph, sub_dt);
      sub_ph += sub_dt;
      if (sub_ph >= 1.0f) sub_ph -= 1.0f;
      saw_phase_[5] = sub_ph;

      l += 0.5f * saw_sub * sub_mix;
      r += 0.5f * saw_sub * sub_mix;

      block_out_[i] = std::clamp(fast_tanh(l * 0.26f) * 0.85f * gain, -0.85f, 0.85f);
      block_aux_[i] = std::clamp(fast_tanh(r * 0.26f) * 0.85f * gain, -0.85f, 0.85f);
    }
    block_pos_ = 0;
    return;
  }

  if (p.engine == 25) {
    // 4-op FM — programmable 4-operator stereo FM.
    static constexpr float kPalettes[6][4] = {
        {1.0f, 2.0f, 1.0f, 3.0f},
        {1.0f, 1.0f, 2.0f, 4.0f},
        {1.0f, 1.5f, 3.0f, 2.0f},
        {1.0f, 2.0f, 3.0f, 5.0f},
        {1.0f, 3.0f, 2.0f, 7.0f},
        {1.0f, 0.5f, 2.0f, 4.0f},
    };
    float env_from = p.envelope;
    float env_to = p.envelope;
    if (p.use_lpg) {
      env_from = native_env_;
      if (native_attack_) {
        native_env_ += kBlockSize / (0.001f * kSampleRate);
        if (native_env_ >= 1.0f) {
          native_env_ = 1.0f;
          native_attack_ = false;
        }
      } else {
        const float t60 = 0.15f * std::pow(10.0f, 1.8f * p.decay);
        native_env_ *= std::exp(-6.9f * kBlockSize / (t60 * kSampleRate));
        if (native_env_ < 1e-5f) native_env_ = 0.0f;
      }
      env_to = native_env_;
    }

    const int algo = std::clamp(int(p.harmonics * 4.0f), 0, 3);
    constexpr float kInvSr = 1.0f / float(kSampleRate);

    const float base_hz = 440.0f * std::exp2((p.note - 69.0f) / 12.0f);

    for (int i = 0; i < kBlockSize; ++i) {
      const float frac = float(i + 1) / float(kBlockSize);
      const float env = env_from + (env_to - env_from) * frac;
      const float gain = p.use_lpg ? env : p.level;
      const float hz = p.fm_amount != 0.0f
          ? 440.0f * std::exp2((p.note + p.fm_amount * env * 12.0f - 69.0f) / 12.0f)
          : base_hz;
      const float idx = std::clamp(p.timbre + p.timbre_amount * env, 0.0f, 1.0f) * 3.8f;
      const float m = std::clamp(p.morph + p.morph_amount * env, 0.0f, 1.0f);

      const float ppos = m * 5.0f;
      const int p0 = std::min(4, int(ppos));
      const float pt = ppos - float(p0);
      float r[4];
      for (int op = 0; op < 4; ++op) {
        r[op] = kPalettes[p0][op] + (kPalettes[p0 + 1][op] - kPalettes[p0][op]) * pt;
      }
      const float fb = 0.65f * m * idx * 0.25f;

      const float op4 = std::sin(kTwoPi * fm_phase_[3] + fb * fm_fb_);
      fm_fb_ = op4;

      float l = 0.0f;
      float rr = 0.0f;
      if (algo == 0) {
        const float op3 = std::sin(kTwoPi * fm_phase_[2] + idx * op4);
        const float op2 = std::sin(kTwoPi * fm_phase_[1] + idx * op3);
        const float op1 = std::sin(kTwoPi * fm_phase_[0] + idx * op2);
        l = op1;
        rr = 0.85f * op1 + 0.15f * op3;
      } else if (algo == 1) {
        const float op2 = std::sin(kTwoPi * fm_phase_[1]);
        const float c1 = std::sin(kTwoPi * fm_phase_[0] + idx * op2);
        const float c2 = std::sin(kTwoPi * fm_phase_[2] + idx * op4);
        l = 0.7f * c1 + 0.3f * c2;
        rr = 0.3f * c1 + 0.7f * c2;
      } else if (algo == 2) {
        const float op3 = std::sin(kTwoPi * fm_phase_[2] + idx * op4);
        const float op2 = std::sin(kTwoPi * fm_phase_[1] + idx * op4);
        const float op1 = std::sin(kTwoPi * fm_phase_[0] + idx * (op2 + op3));
        l = op1;
        rr = 0.8f * op1 + 0.2f * (op2 - op3);
      } else {
        const float op1 = std::sin(kTwoPi * fm_phase_[0]);
        const float op2 = std::sin(kTwoPi * fm_phase_[1]);
        const float op3 = std::sin(kTwoPi * fm_phase_[2]);
        l = (op1 + op3) * 0.35f;
        rr = (op2 + op4) * 0.35f;
      }

      for (int op = 0; op < 4; ++op) {
        fm_phase_[op] += hz * r[op] * kInvSr;
        if (fm_phase_[op] >= 1.0f) fm_phase_[op] -= std::floor(fm_phase_[op]);
      }

      block_out_[i] = std::clamp(l * 0.85f * gain, -0.85f, 0.85f);
      block_aux_[i] = std::clamp(rr * 0.85f * gain, -0.85f, 0.85f);
    }
    block_pos_ = 0;
    return;
  }

  plaits::Patch patch = {};
  patch.note = p.note - kTuningCorrection;
  // A setting read in steps at the middle of the step shown, whatever step was read before.
  patch.harmonics = stepped_harmonics(p.engine, p.harmonics);
  patch.timbre = stepped_timbre(p.engine, p.timbre);
  patch.morph = p.morph;
  patch.frequency_modulation_amount = p.fm_amount;
  patch.timbre_modulation_amount = p.timbre_amount;
  patch.morph_modulation_amount = p.morph_amount;
  patch.engine = p.engine;
  patch.decay = p.decay;
  patch.lpg_colour = p.lpg_colour;

  // The chiptune engine steps its arpeggio at each trigger: while a note is held, a new edge every
  // arp_step samples (the gate dropped for one block, as for a retriggered note).
  if (restart_arp_) {
    voice_->chiptune_engine().restart_arpeggio();
    restart_arp_ = false;
  }
  if (p.engine == 7 && p.arp_step > 0 && gate_) {
    arp_pos_ += kBlockSize;
    if (arp_pos_ >= p.arp_step) {
      arp_pos_ = std::fmod(arp_pos_, p.arp_step);
      retrigger_ = true;
    }
  }

  plaits::Modulations mod = {};
  mod.trigger_patched = true;
  mod.trigger = gate_ && !retrigger_ ? 1.0f : 0.0f;
  retrigger_ = false;
  const bool was_high = rendered_high_;
  rendered_high_ = mod.trigger > 0;
  mod.level_patched = !p.use_lpg;
  mod.level = p.level;
  if (!p.use_lpg) {
    // The ADSR in place of the internal envelope, as if patched into the FM, timbre and morph
    // inputs; the frequency one curved and scaled like the internal envelope (squared, 48 semitones).
    // Two engines use those amounts for something else, kept as they are: speech's FM and morph
    // amounts (prosody and speed) and chiptune's timbre amount (its own envelope's shape).
    const float e = p.envelope;
    if (p.engine != 15) {
      mod.frequency_patched = mod.morph_patched = true;
      mod.frequency = e * e * 48.0f;
      mod.morph = e;
    }
    if (p.engine != 7) {
      mod.timbre_patched = true;
      mod.timbre = e;
    }
  }

  plaits::Voice::Frame frames[kBlockSize];
  stmlib::Random::Seed(rng_);  // this voice's generator, on this thread
  voice_->Render(patch, mod, frames, kBlockSize);
  rng_ = stmlib::Random::state();
  // Triggered, the chiptune engine makes its own envelope and passes the low-pass gate by, and that
  // envelope only shapes each arpeggio step (with the timbre amount; at 0 it holds): left alone a
  // note would never end. So under the gate setting the gate's part is played here: each trigger
  // (a note, or an arpeggio step) rises to full in a millisecond, without a click, then dies away
  // as the other engines do under the gate, held or not: to -60 dB in about 0.9 s at a decay of
  // 0.25, 2 s at 0.5, 5.5 s at 0.75 and 14 s at 1.
  float from = 1, to = 1;
  if (p.engine == 7 && p.use_lpg) {
    if (mod.trigger > 0 && !was_high) chip_attack_ = true;
    from = chip_env_;
    if (chip_attack_) {
      chip_env_ += kBlockSize / (0.001f * kSampleRate);
      if (chip_env_ >= 1) chip_env_ = 1, chip_attack_ = false;
    } else {
      const float t60 = 0.35f * std::pow(10.0f, 1.6f * p.decay);
      chip_env_ *= std::exp(-6.9f * kBlockSize / (t60 * kSampleRate));
      if (chip_env_ < 1e-5f) chip_env_ = 0;
    }
    to = chip_env_;
  }
  for (int i = 0; i < kBlockSize; ++i) {
    const float g = from + (to - from) * float(i + 1) / kBlockSize;
    block_out_[i] = frames[i].out * (g / 32768.0f);
    block_aux_[i] = frames[i].aux * (g / 32768.0f);
  }
  block_pos_ = 0;
}

void PlaitsVoice::render(const MacroParams& p, float* out, float* aux, int frames) {
  for (int i = 0; i < frames; ++i) {
    if (block_pos_ == kBlockSize) render_block(p);
    if (out) out[i] = block_out_[block_pos_];
    if (aux) aux[i] = block_aux_[block_pos_];
    ++block_pos_;
  }
}

}  // namespace twill
