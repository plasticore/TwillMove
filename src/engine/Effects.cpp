#include "engine/Effects.h"
#include "engine/VoiceDsp.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>
#include <new>

#include "engine/SendReverb.h"

namespace twill {

namespace {
constexpr float kRate = 48000;
constexpr int kChorusFrames = Effects::kChorusHistoryFrames;  // 85 ms
constexpr int kDelayFrames = 48000 * 8;  // 8 s: a bar of 4/4 down to 30 BPM (longer ones are held to it)

void shelf_or_peak(float* b, float* a, int kind, float freq, float gain_db) {
  // RBJ cookbook: kind 0 low shelf, 1 peak (Q 0.7), 2 high shelf.
  const float A = std::pow(10.0f, gain_db / 40);
  const float w = 2 * 3.14159265f * freq / kRate;
  const float cw = std::cos(w), sw = std::sin(w);
  float b0, b1, b2, a0, a1, a2;
  if (kind == 1) {
    const float alpha = sw / (2 * 0.7f);
    b0 = 1 + alpha * A, b1 = -2 * cw, b2 = 1 - alpha * A;
    a0 = 1 + alpha / A, a1 = -2 * cw, a2 = 1 - alpha / A;
  } else {
    const float alpha = sw / 2 * std::sqrt(2.0f);  // shelf slope 1
    const float sA = 2 * std::sqrt(A) * alpha;
    if (kind == 0) {
      b0 = A * ((A + 1) - (A - 1) * cw + sA), b1 = 2 * A * ((A - 1) - (A + 1) * cw), b2 = A * ((A + 1) - (A - 1) * cw - sA);
      a0 = (A + 1) + (A - 1) * cw + sA, a1 = -2 * ((A - 1) + (A + 1) * cw), a2 = (A + 1) + (A - 1) * cw - sA;
    } else {
      b0 = A * ((A + 1) + (A - 1) * cw + sA), b1 = -2 * A * ((A - 1) + (A + 1) * cw), b2 = A * ((A + 1) + (A - 1) * cw - sA);
      a0 = (A + 1) - (A - 1) * cw + sA, a1 = 2 * ((A - 1) - (A + 1) * cw), a2 = (A + 1) - (A - 1) * cw - sA;
    }
  }
  b[0] = b0 / a0, b[1] = b1 / a0, b[2] = b2 / a0;
  a[0] = a1 / a0, a[1] = a2 / a0;
}
}  // namespace

struct Effects::Reverbs {
  ReverbT<clouds::FORMAT_32_BIT> clean;
  ReverbT<clouds::FORMAT_12_BIT> lofi;
  float clean_mem[16384];
  uint16_t lofi_mem[16384];
};

void Effects::ReverbsDeleter::operator()(Reverbs* r) const {
  r->~Reverbs();
  ::operator delete(r);
}

namespace {
template <class R, class T>
void init_reverb(R& r, T* mem) {
  r.Init(mem);
  r.set_diffusion(0.625f);
  r.set_input_gain(0.2f);
  r.set_amount(1.0f);  // fully wet: it's a send
}
}  // namespace

Effects::Effects()
    : chorus_buf_(size_t(kChorusFrames) * 2, 0.0f),
      delay_buf_(size_t(kDelayFrames) * 3, 0.0f),
      reverb_frames_(256 * 2, 0.0f) {
  void* mem = ::operator new(sizeof(Reverbs));
  std::memset(mem, 0, sizeof(Reverbs));
  reverbs_.reset(new (mem) Reverbs);
  init_reverb(reverbs_->clean, reverbs_->clean_mem);
  init_reverb(reverbs_->lofi, reverbs_->lofi_mem);
  std::fill(std::begin(lim_need_), std::end(lim_need_), 1.0f);
  std::fill(std::begin(lim_hold_), std::end(lim_hold_), 1.0f);
}

Effects::~Effects() = default;

uint8_t Effects::scrub_sleeping_audition_tails(uint8_t dirty) noexcept {
  // A sleeper can still have old, sub-threshold SAMPLES, not just its filter history.
  // Bounded work per grid; leave original behavior bit-for-bit when no capture was requested.
  constexpr size_t kCells = 256;
  const auto scrub = [=](auto* data, size_t length, size_t& at) {
    const size_t n = std::min(kCells, length - at);
    std::fill_n(data + at, n, 0);
    at += n;
    return at == length;
  };
  if ((dirty & AuditionDelay) && delay_asleep_) {
    if (scrub(delay_buf_.data(), delay_buf_.size(), scrub_delay_)) {
      // The normal sleep path has already cleared the low-pass history.
      scrub_delay_ = 0;
      dirty &= uint8_t(~AuditionDelay);
    }
  } else scrub_delay_ = 0;

  const bool reverb_asleep = reverb_quiet_ >= 48000;
  // The inactive reverb is not processing Music. If it wakes after a partial pass, discard
  // all progress: its old feedback could have reached an already-cleared cell.
  if ((dirty & AuditionReverb) && (reverb_lofi_ || reverb_asleep)) {
    if (scrub(reverbs_->clean_mem, std::size(reverbs_->clean_mem), scrub_clean_reverb_)) {
      reverbs_->clean.clear_decay_history();
      scrub_clean_reverb_ = 0;
      dirty &= uint8_t(~AuditionReverb);
    }
  } else scrub_clean_reverb_ = 0;
  if ((dirty & AuditionLoFi) && (!reverb_lofi_ || reverb_asleep)) {
    if (scrub(reverbs_->lofi_mem, std::size(reverbs_->lofi_mem), scrub_lofi_reverb_)) {
      reverbs_->lofi.clear_decay_history();
      scrub_lofi_reverb_ = 0;
      dirty &= uint8_t(~AuditionLoFi);
    }
  } else scrub_lofi_reverb_ = 0;
  return dirty;
}

void Effects::update_eq(const MixSettings& m) {
  const float g[3] = {m.eq_low, m.eq_mid, m.eq_high};
  const float freq[3] = {120, 1000, 6000};
  for (int i = 0; i < 3; ++i) {
    if (g[i] == eq_gains_[i]) continue;
    eq_gains_[i] = g[i];
    float b[3], a[2];
    shelf_or_peak(b, a, i, freq[i], g[i] * 12);
    eq_[i].b0 = b[0], eq_[i].b1 = b[1], eq_[i].b2 = b[2], eq_[i].a1 = a[0], eq_[i].a2 = a[1];
  }
}

bool Effects::master_eq(const MixSettings& m, float* io, int n, bool audition) {
  if (m.eq_low == 0 && m.eq_mid == 0 && m.eq_high == 0) return audition;  // a flat EQ is an untouched wire
  const bool contaminated = eq_audition_ || audition;
  update_eq(m);
  for (int i = 0; i < n; ++i)
    for (int ch = 0; ch < 2; ++ch) {
      float x = io[2 * i + ch];
      for (Biquad& b : eq_) x = b.process(x, ch);
      io[2 * i + ch] = x;
    }
  eq_audition_ = contaminated && std::any_of(std::begin(eq_), std::end(eq_), [](const Biquad& b) {
    return b.z1[0] != 0 || b.z1[1] != 0 || b.z2[0] != 0 || b.z2[1] != 0;
  });
  return contaminated;
}

bool Effects::master_compressor(const MixSettings& m, float* io, int n, bool audition) {
  if (m.comp_threshold <= 0) {  // off: untouched
    comp_gr_db_ = 0;
    return audition;
  }
  const bool contaminated = comp_audition_ || audition;
  const float threshold = comp_threshold_db(m.comp_threshold);
  const float slope = 1 - 1 / comp_ratio(m.comp_ratio);
  // Makeup: half the reduction a full-scale signal would get, so it doesn't just get quieter.
  const float makeup = -threshold * slope * 0.5f;
  const float attack = std::exp(-1.0f / (0.010f * 48000));
  const float release = std::exp(-1.0f / (comp_release_seconds(m.comp_release) * 48000));
  // A peak envelope (instant up, falling at the release rate) sets the target reduction; the
  // reduction then rises towards it over the attack time and follows the envelope down.
  float gr = comp_gr_db_, env = comp_env_;
  // Below the threshold there's no reduction: the gain is the makeup alone, with no logs to take.
  const float below_env = std::pow(10.0f, threshold / 20) - 1e-9f;
  const float makeup_gain = std::pow(10.0f, makeup / 20);
  for (int i = 0; i < n; ++i) {
    const float peak = std::max(std::fabs(io[2 * i]), std::fabs(io[2 * i + 1]));
    env = std::max(peak, env * release);
    float g = makeup_gain;
    if (env > below_env || gr != 0) {
      const float over = 20 * std::log10(env + 1e-9f) - threshold;
      const float target = over > 0 ? over * slope : 0;
      gr = target > gr ? target + (gr - target) * attack : target;
      g = std::pow(10.0f, (makeup - gr) / 20);
    }
    io[2 * i] *= g;
    io[2 * i + 1] *= g;
  }
  comp_gr_db_ = gr;
  comp_env_ = env;
  comp_audition_ = contaminated && (gr != 0 || env != 0);
  return contaminated;
}

uint8_t Effects::master_out(const MixSettings& m, float* io, int n, float boost, bool audition) {
  constexpr int L = kLimiterDelay;
  constexpr float kCeiling = 0.966f;  // -0.3 dBFS
  const float release = 1 - std::exp(-1.0f / (0.1f * kRate));     // 100 ms
  const float level_glide = 1 - std::exp(-1.0f / (0.005f * kRate));  // 5 ms
  const float target = m.master * boost;
  bool boosted = boost != 1.f;
  if (boosted && !tracking_boost_) {
    unboosted_master_gain_ = master_gain_ < 0 ? m.master : master_gain_;
    tracking_boost_ = true;
  }
  if (master_gain_ < 0) master_gain_ = target;
  for (int i = 0; i < n; ++i) {
    master_gain_ += (target - master_gain_) * level_glide;
    if (tracking_boost_) {
      unboosted_master_gain_ += (m.master - unboosted_master_gain_) * level_glide;
      boosted |= master_gain_ != unboosted_master_gain_;
    }
    const float l = io[2 * i] * master_gain_, r = io[2 * i + 1] * master_gain_;
    // The gain this frame needs, and the least any frame in the look-ahead window needs.
    const float peak = std::max(std::fabs(l), std::fabs(r));
    lim_need_[lim_need_pos_] = peak > kCeiling ? kCeiling / peak : 1.0f;
    lim_need_pos_ = (lim_need_pos_ + 1) % (L + 1);
    float need = 1;
    for (float g : lim_need_) need = std::min(need, g);
    // Down at once, back up over the release time; then averaged over the window, so the gain
    // has eased all the way down by the time the loudest frame leaves the delay line.
    lim_release_ = need < lim_release_ ? need : lim_release_ + (need - lim_release_) * release;
    lim_hold_sum_ += lim_release_ - lim_hold_[lim_pos_];
    lim_hold_[lim_pos_] = lim_release_;
    const float gain = lim_hold_sum_ / L;
    const float out_l = lim_audio_[2 * lim_pos_], out_r = lim_audio_[2 * lim_pos_ + 1];
    lim_audio_[2 * lim_pos_] = l;
    lim_audio_[2 * lim_pos_ + 1] = r;
    if (m.limiter) {
      io[2 * i] = std::max(-1.0f, std::min(1.0f, out_l * gain));
      io[2 * i + 1] = std::max(-1.0f, std::min(1.0f, out_r * gain));
    } else {
      io[2 * i] = fast_tanh(out_l);
      io[2 * i + 1] = fast_tanh(out_r);
    }
    if (++lim_pos_ == L) {
      lim_pos_ = 0;
      lim_hold_sum_ = 0;  // re-add now and then, so rounding can't drift
      for (float g : lim_hold_) lim_hold_sum_ += g;
    }
  }
  if (boost == 1.f && master_gain_ == unboosted_master_gain_) tracking_boost_ = false;

  // The 64-frame dry delay and detector/hold windows can carry prior preview or boost
  // into later output. Persist release provenance if the limiter was actually reducing
  // gain. Bypassed limiting leaves the fixed dry delay, never the detector's gain.
  if (audition) master_audition_remaining_ = 2 * L + n;
  if (boosted) master_boost_remaining_ = 2 * L + n;
  const uint8_t current = (master_audition_remaining_ ? MasterAudition : 0) |
                          (master_boost_remaining_ ? MasterBoost : 0);
  master_audition_remaining_ = std::max(0, master_audition_remaining_ - n);
  master_boost_remaining_ = std::max(0, master_boost_remaining_ - n);
  if (lim_release_ < 1.f) limiter_capture_history_ |= current;
  else if (limiter_capture_history_ && lim_hold_sum_ == L &&
           std::all_of(std::begin(lim_need_), std::end(lim_need_), [](float v) { return v == 1.f; }) &&
           std::all_of(std::begin(lim_hold_), std::end(lim_hold_), [](float v) { return v == 1.f; }))
    limiter_capture_history_ = 0;
  return current | (m.limiter ? limiter_capture_history_ : 0);
}

namespace {
bool silent(const float* x, int n) {
  for (int i = 0; i < 2 * n; ++i)
    if (x[i] != 0) return false;
  return true;
}
}  // namespace

void Effects::process(const MixSettings& m, float tempo, const float* chorus_in, const float* delay_in,
                      const float* reverb_in, float* out, int n, float bar_beats) {
  // Chorus: two taps per side, swept in opposite directions (a quarter of a cycle apart, so the
  // four sweeps are the sine and cosine of one phase and their negatives, turned sample by sample).
  {
    const float rate_hz = 0.1f + m.chorus_rate * 2.9f;
    const float depth = 2 + m.chorus_depth * 10;  // ms
    const float step = rate_hz / kRate;
    chorus_quiet_ = silent(chorus_in, n) ? std::min(chorus_quiet_ + n, 1 << 30) : 0;
    if (chorus_quiet_ > kChorusFrames + n) {
      // Asleep: the ring holds only silence. Keep time moving, so waking up sounds the same.
      chorus_phase_ += step * float(n);
      chorus_phase_ -= std::floor(chorus_phase_);
      chorus_pos_ = (chorus_pos_ + n) % kChorusFrames;
    } else {
      float s = std::sin(6.2831853f * chorus_phase_), c = std::cos(6.2831853f * chorus_phase_);
      const float rs = std::sin(6.2831853f * step), rc = std::cos(6.2831853f * step);
      for (int i = 0; i < n; ++i) {
        chorus_buf_[size_t(2 * chorus_pos_)] = chorus_in[2 * i];
        chorus_buf_[size_t(2 * chorus_pos_ + 1)] = chorus_in[2 * i + 1];
        chorus_phase_ += step;
        if (chorus_phase_ >= 1) chorus_phase_ -= 1;
        const float s1 = s * rc + c * rs;
        c = c * rc - s * rs;
        s = s1;
        const float sweep[4] = {s, c, -s, -c};  // sin(2 pi (phase + k / 4))
        for (int ch = 0; ch < 2; ++ch) {
          float wet = 0;
          for (int tap = 0; tap < 2; ++tap) {
            const float d_ms = 12 + depth * 0.5f * (1 + sweep[ch * 2 + tap]);
            float rp = float(chorus_pos_) - d_ms * (kRate / 1000);
            if (rp < 0) rp += kChorusFrames;
            int i0 = int(rp);
            const float f = rp - float(i0);
            if (i0 >= kChorusFrames) i0 -= kChorusFrames;  // rounded up to the ring's end (see the delay)
            const int i1 = i0 + 1 == kChorusFrames ? 0 : i0 + 1;
            wet += chorus_buf_[size_t(2 * i0 + ch)] * (1 - f) + chorus_buf_[size_t(2 * i1 + ch)] * f;
          }
          out[2 * i + ch] += wet * 0.5f;
        }
        if (++chorus_pos_ == kChorusFrames) chorus_pos_ = 0;
      }
    }
  }
  // Delay: the time a division of the beat, smoothed so changes glide. The first echo is in the
  // centre; from the second they ping-pong, left then right, as far apart as the width says (0: all
  // in the centre, 1: hard left and right), each panned at constant power.
  {
    const float beats = delay_division_beats(delay_division(m.delay_time), bar_beats);
    const float target = std::min(float(kDelayFrames - 2), beats * 60.0f / std::max(20.0f, tempo) * kRate);
    if (delay_time_ <= 0) delay_time_ = target;
    const float fb = m.delay_feedback * 0.9f;
    const bool in_silent = silent(delay_in, n);
    if (in_silent && delay_quiet_ > kDelayFrames) {
      if (!delay_asleep_) {  // what's left in the ring is below -140 dB (not cleared: 4.6 MB is a while
        delay_lp_[0] = delay_lp_[1] = delay_lp_[2] = 0;  // on the audio thread, and it can't be heard)
        delay_asleep_ = true;
      }
      delay_time_ += (target - delay_time_) * (1 - std::pow(1 - 0.0005f, float(n)));  // the glide, all at once
      delay_pos_ = (delay_pos_ + n) % kDelayFrames;
    } else {
      delay_asleep_ = false;
      float loudest = 0;
      const float theta = (1 - std::max(0.0f, std::min(1.0f, m.delay_width))) * 0.78539816f;
      const float ct = std::cos(theta), st = std::sin(theta);
      const float mid = 0.5f * (ct + st), side = 0.5f * (ct - st);  // an echo on the left: ct left, st right
      constexpr float kCentre = 0.70710678f;
      for (int i = 0; i < n; ++i) {
        delay_time_ += (target - delay_time_) * 0.0005f;
        // In double: as a float, a position just short of the ring's end can round up to the end
        // itself, and the read then goes past the ring.
        double rp = double(delay_pos_) - double(delay_time_);
        if (rp < 0) rp += kDelayFrames;
        int i0 = int(rp);
        const float f = float(rp - double(i0));
        if (i0 >= kDelayFrames) i0 -= kDelayFrames;
        const int i1 = i0 + 1 == kDelayFrames ? 0 : i0 + 1;
        float tap[3];  // centre, left, right
        for (int ch = 0; ch < 3; ++ch) tap[ch] = delay_buf_[size_t(3 * i0 + ch)] * (1 - f) + delay_buf_[size_t(3 * i1 + ch)] * f;
        for (int ch = 0; ch < 3; ++ch) delay_lp_[ch] += (tap[ch] - delay_lp_[ch]) * 0.35f;
        // The input (mono sum) makes the first echo; that feeds the left, and each side the other.
        const float wc = 0.5f * (delay_in[2 * i] + delay_in[2 * i + 1]);
        const float wl = (delay_lp_[0] + delay_lp_[2]) * fb, wr = delay_lp_[1] * fb;
        delay_buf_[size_t(3 * delay_pos_)] = wc;
        delay_buf_[size_t(3 * delay_pos_ + 1)] = wl;
        delay_buf_[size_t(3 * delay_pos_ + 2)] = wr;
        loudest = std::max(loudest, std::max(std::fabs(wc), std::max(std::fabs(wl), std::fabs(wr))));
        const float sum = tap[1] + tap[2], diff = tap[1] - tap[2];
        out[2 * i] += tap[0] * kCentre + mid * sum + side * diff;
        out[2 * i + 1] += tap[0] * kCentre + mid * sum - side * diff;
        if (++delay_pos_ == kDelayFrames) delay_pos_ = 0;
      }
      delay_quiet_ = loudest < 1e-7f ? std::min(delay_quiet_ + n, 1 << 30) : 0;
    }
  }
  // Reverb: asleep a second after its input stopped and its tail fell below -120 dB.
  {
    if (m.reverb_lofi != reverb_lofi_) {  // the other one starts empty, not with an old tail
      reverb_lofi_ = m.reverb_lofi;
      if (reverb_lofi_) init_reverb(reverbs_->lofi, reverbs_->lofi_mem);
      else init_reverb(reverbs_->clean, reverbs_->clean_mem);
    }
    if (!silent(reverb_in, n)) reverb_quiet_ = 0;
    if (reverb_quiet_ < 48000) {
      clouds::FloatFrame* frames = reinterpret_cast<clouds::FloatFrame*>(reverb_frames_.data());
      for (int i = 0; i < n; ++i) frames[i] = clouds::FloatFrame{reverb_in[2 * i], reverb_in[2 * i + 1]};
      auto run = [&](auto& r) {
        r.set_time(0.5f + m.reverb_size * 0.48f);
        r.set_lp(0.3f + m.reverb_tone * 0.6f);
        r.Process(frames, size_t(n));
      };
      if (reverb_lofi_) run(reverbs_->lofi);
      else run(reverbs_->clean);
      float loudest = 0;
      for (int i = 0; i < n; ++i) {
        out[2 * i] += frames[i].l;
        out[2 * i + 1] += frames[i].r;
        loudest = std::max(loudest, std::max(std::fabs(frames[i].l), std::fabs(frames[i].r)));
      }
      if (loudest < 1e-6f) reverb_quiet_ += n;
      else reverb_quiet_ = 0;
    }
  }
}

}  // namespace twill
