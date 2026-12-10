// The send effects and the master section (design §6, "Mixer and effects"): chorus, a tempo-synced
// ping-pong delay and a reverb (Clouds' reverb, in engine/SendReverb.h: clean, or Lo-fi as the original)
// on send buses, then a three-band EQ.
// Real-time safe: all memory is allocated up front.
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "model/Project.h"

namespace twill {

class Effects {
 public:
  Effects();
  ~Effects();

  // In: the three send buses (interleaved stereo, n frames). Out: added to `out`.
  // `bar_beats`: a bar's length in beats, for the delay's longest time.
  void process(const MixSettings& m, float tempo, const float* chorus_in, const float* delay_in,
               const float* reverb_in, float* out, int n, float bar_beats = 4);
  // An audition in Chorus ages out of its finite ring. Feedback buses can only be
  // proven clean by bounded scrubbing *after* that processor already sleeps; never wipe a live tail.
  enum AuditionWet : uint8_t { AuditionDelay = 1, AuditionReverb = 2, AuditionLoFi = 4 };
  static constexpr int kChorusHistoryFrames = 4096;
  uint8_t scrub_sleeping_audition_tails(uint8_t dirty) noexcept;

  // The master EQ, in place.
  // The optional provenance bit only tracks whether an audition/preview can still
  // affect the actual output. It does not change a sample or clear any filter history.
  bool master_eq(const MixSettings& m, float* io, int n, bool audition = false);
  // The master compressor, in place: stereo-linked, 10 ms attack, automatic makeup gain.
  bool master_compressor(const MixSettings& m, float* io, int n, bool audition = false);
  float gain_reduction_db() const { return comp_gr_db_; }  // the latest, for a meter
  // The last stage, in place: the master level (smoothed, so automating it doesn't click), then a
  // look-ahead peak limiter with its ceiling at -0.3 dBFS, or with the limiter off, a tanh soft
  // clip. Either way the audio is delayed by kLimiterDelay frames, so switching doesn't jump.
  // `boost` multiplies the master level, before the limiter (the device's output boost).
  static constexpr int kLimiterDelay = 64;  // 1.3 ms
  enum UnsafeMasterCapture : uint8_t { MasterAudition = 1, MasterBoost = 2 };
  uint8_t master_out(const MixSettings& m, float* io, int n, float boost = 1, bool audition = false);

 private:
  struct Biquad {
    float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    float z1[2] = {}, z2[2] = {};
    float process(float x, int ch) {
      const float y = b0 * x + z1[ch];
      z1[ch] = b1 * x - a1 * y + z2[ch];
      z2[ch] = b2 * x - a2 * y;
      return y;
    }
  };
  void update_eq(const MixSettings& m);
  float comp_gr_db_ = 0;  // current gain reduction, dB (positive)
  // Master level and limiter.
  float master_gain_ = -1;                 // smoothed; -1 until the first block
  float lim_audio_[2 * kLimiterDelay] = {};  // stereo delay line
  float lim_need_[kLimiterDelay + 1] = {};   // the gain each recent input frame needs
  float lim_hold_[kLimiterDelay] = {};       // the held-and-released gain, for the averaging
  float lim_hold_sum_ = kLimiterDelay;
  float lim_release_ = 1;                  // the gain before averaging
  int lim_pos_ = 0, lim_need_pos_ = 0;
  float comp_env_ = 0;    // the peak envelope it follows
  // Provenance only; a limiter with contaminated detector/release history cannot certify
  // an exact creative render. A prior boost is tracked against the same unboosted glide.
  bool eq_audition_ = false, comp_audition_ = false, tracking_boost_ = false;
  float unboosted_master_gain_ = 0;
  int master_audition_remaining_ = 0, master_boost_remaining_ = 0;
  uint8_t limiter_capture_history_ = 0;

  // Each effect sleeps once nothing has been sent to it for long enough that it has nothing left to
  // play (its ring all silence), and wakes with the next block sent to it.
  // Chorus.
  std::vector<float> chorus_buf_;  // stereo ring
  int chorus_pos_ = 0;
  float chorus_phase_ = 0;
  int chorus_quiet_ = 0;           // frames since anything was sent to it
  // Delay.
  std::vector<float> delay_buf_;   // ring of three channels: the first echo (centre), left, right
  int delay_pos_ = 0;
  float delay_lp_[3] = {};
  float delay_time_ = 0;           // smoothed, in samples
  int delay_quiet_ = 0;            // frames since it last wrote anything above -140 dB
  bool delay_asleep_ = false;
  int reverb_quiet_ = 0;           // frames since it last had input or played above -120 dB
  // The reverb, clean and Lo-fi (MixSettings::reverb_lofi), each built in zeroed memory: it reads
  // some of its state before setting it. Switching clears the one switched to.
  struct Reverbs;
  struct ReverbsDeleter {
    void operator()(Reverbs* r) const;
  };
  std::unique_ptr<Reverbs, ReverbsDeleter> reverbs_;
  bool reverb_lofi_ = false;
  size_t scrub_delay_ = 0, scrub_clean_reverb_ = 0, scrub_lofi_reverb_ = 0;
  std::vector<float> reverb_frames_;
  // EQ.
  Biquad eq_[3];
  float eq_gains_[3] = {99, 99, 99};
};

}  // namespace twill
