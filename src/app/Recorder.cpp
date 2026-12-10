#include "app/Recorder.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>

#include "engine/Sample.h"

namespace twill {

namespace {
float to_db(float v) { return v > 1e-5f ? 20 * std::log10(v) : -100; }
float from_db(float db) { return std::pow(10.0f, db / 20); }
float input_gain(float db) {
  return std::isfinite(db) ? from_db(std::clamp(db, Recorder::kMinGainDb, Recorder::kMaxGainDb)) : 1.f;
}
const char* fault_reason(Platform::CaptureFault fault) {
  using F = Platform::CaptureFault;
  switch (fault) {
    case F::Overflow: return "Input buffer overflow";
    case F::Discontinuity: return "Audio was lost at the input device";
    case F::Disconnected: return "Input device disconnected";
    case F::DeviceError: return "Input device stopped with an error";
    case F::FormatChanged: return "Input frame format changed";
    case F::InvalidBlock: return "Input returned invalid or incomplete frames";
    case F::Stalled: return "Input device stopped sending audio";
    case F::None: return "Input closed";
  }
  return "Unknown input fault";
}
}  // namespace

bool Recorder::open(const std::string& input, std::string& error) {
  const std::string selected = input;  // permit calling open(requested_input(), error)
  close();
  requested_input_ = selected;
  info_.name = selected.empty() ? "System default" : selected;
  error.clear();
  if (!p_.capture_open(selected, info_, error)) {
    if (info_.name.empty()) info_.name = selected.empty() ? "System default" : selected;
    if (error.empty()) error = "Can't open the selected input";
    failure_reason_ = error;
    state_ = State::Failed;
    return false;
  }
  input_live_ = true;
  if (info_.name.empty()) info_.name = selected.empty() ? "System default" : selected;
  if (!Platform::valid_capture_format(info_.sample_rate, info_.channels)) {
    input_failed(Platform::CaptureFault::FormatChanged);
    error = "Unsupported input format (8 to 96 kHz, 1 to 8 channels)";
    failure_reason_ = error;
    return false;
  }
  p_.capture_monitor(false, channel, input_gain(gain_db));
  state_ = State::Ready;
  return true;
}

void Recorder::tear_down_input() {
  monitor = false;
  if (input_live_) {
    p_.capture_monitor(false, 0, 0);
    p_.capture_close();
    input_live_ = false;
  }
}

void Recorder::reset_take() {
  take_.clear();
  pre_.clear();
  pre_at_ = keep_start_ = keep_end_ = 0;
  pre_full_ = false;
  completion_ = Completion::None;
}

void Recorder::close() {
  tear_down_input();
  reset_take();
  state_ = State::Closed;
  take_.shrink_to_fit();
  in_.clear();
  in_.shrink_to_fit();
  info_ = {};
  health_ = {};
  requested_input_.clear();
  failure_reason_.clear();
  level_db_ = peak_db_ = -100;
  peak_hold_ = 0;
}

void Recorder::input_failed(Platform::CaptureFault fault) {
  health_.fault = fault;
  failure_reason_ = fault_reason(fault);
  const bool unfinished = state_ == State::Recording || state_ == State::Listening;
  if (unfinished) failure_reason_ += "; take discarded";
  tear_down_input();
  // A gap *after* the stop boundary does not invalidate an already completed take. It does
  // prevent new recording until the owner explicitly reopens the same (or a different) input.
  if (state_ == State::Review) return;
  reset_take();
  take_.shrink_to_fit();
  level_db_ = peak_db_ = -100;
  in_.clear();
  state_ = State::Failed;
}

void Recorder::start(bool on_sound) {
  if (state_ != State::Ready && state_ != State::Listening) return;
  // Drop Ready-state input queued *before* the press; when already armed, ingest the complete
  // pre-roll up to the press instead. Either read can reveal a fault or auto-trigger the take.
  if (!read_input() || (state_ != State::Ready && state_ != State::Listening)) return;
  if (state_ == State::Ready) {
    reset_take();
    take_ch_ = channel == kStereo && info_.channels >= 2 ? 2 : 1;
    if (on_sound) {
      pre_.assign(size_t(std::max(1.0f, kPreRollSeconds * float(rate()))) * size_t(take_ch_), 0.0f);
      state_ = State::Listening;
      return;
    }
  }
  begin_recording();
}

void Recorder::begin_recording() {
  take_.reserve(size_t(kMaxSeconds * float(rate())) * size_t(take_ch_));
  if (state_ == State::Listening) {  // at once: with what was waiting
    const auto split = pre_.begin() + std::ptrdiff_t(pre_at_);
    if (pre_full_) take_.insert(take_.end(), split, pre_.end());
    take_.insert(take_.end(), pre_.begin(), split);
  }
  state_ = State::Recording;
}

void Recorder::stop() {
  if (state_ == State::Listening) return cancel();
  if (state_ != State::Recording) return;
  // UI input runs before its periodic tick. Do not lose the unread whole frames (or convert a
  // fault already pending at the boundary into a good-looking Review) when A stops the take.
  if (!read_input() || state_ != State::Recording) return;
  finish(Completion::Manual);
}

void Recorder::finish(Completion how) {
  if (take_.empty()) return cancel();
  find_keep();
  completion_ = how;
  monitor = false;
  p_.capture_monitor(false, channel, input_gain(gain_db));
  state_ = State::Review;
}

void Recorder::cancel() {
  if (state_ == State::Closed || state_ == State::Failed) return;
  reset_take();
  state_ = input_live_ ? State::Ready : State::Failed;
}

void Recorder::tick() {
  if (!input_live_ || !read_input()) return;
  p_.capture_monitor(monitor && state_ != State::Review, channel, input_gain(gain_db));
}

bool Recorder::read_input() {
  if (!input_live_) return false;
  health_ = p_.capture_health();
  if (health_.fault != Platform::CaptureFault::None) {
    input_failed(health_.fault);
    return false;
  }
  in_.clear();
  const size_t frames = p_.capture_read(in_);
  health_ = p_.capture_health();
  if (health_.fault != Platform::CaptureFault::None) {
    input_failed(health_.fault);
    return false;
  }
  const size_t ch = size_t(info_.channels);
  if (in_.size() % ch || frames != in_.size() / ch ||
      !std::all_of(in_.begin(), in_.end(), [](float v) { return std::isfinite(v); })) {
    input_failed(Platform::CaptureFault::InvalidBlock);
    return false;
  }
  take_in(in_.data(), frames);
  return state_ != State::Failed;
}

void Recorder::take_in(const float* in, size_t frames) {
  const int ch = info_.channels;
  const bool stereo = channel == kStereo && ch >= 2;
  const int use = channel >= ch ? ch - 1 : channel;
  const float g = input_gain(gain_db), thr = from_db(kThresholdDb);
  const size_t max_len = size_t(kMaxSeconds * float(rate()));
  float block_peak = 0;
  for (size_t f = 0; f < frames; ++f) {
    const float* fr = in + f * size_t(ch);
    float x[2] = {0, 0};
    if (stereo) {
      x[0] = fr[0];
      x[1] = fr[1];
    } else if (use < 0) {  // the mix (Stereo, with a one-channel input, is the mix too)
      double sum = 0;
      for (int c = 0; c < ch; ++c) sum += fr[c];
      x[0] = float(sum / ch);
      x[1] = x[0];
    } else {
      x[0] = x[1] = fr[use];
    }
    const double l = double(x[0]) * g, r = double(x[1]) * g;
    if (std::fabs(l) > std::numeric_limits<float>::max() || std::fabs(r) > std::numeric_limits<float>::max()) {
      input_failed(Platform::CaptureFault::InvalidBlock);
      return;
    }
    x[0] = float(l);
    x[1] = float(r);
    const float peak = std::max(std::fabs(x[0]), std::fabs(x[1]));
    block_peak = std::max(block_peak, peak);
    const size_t n = size_t(take_ch_);
    if (state_ == State::Listening) {
      if (peak >= thr) {
        begin_recording();  // from the moment kept before it, with no recursive platform read
        take_.insert(take_.end(), x, x + n);
        continue;
      }
      for (size_t c = 0; c < n; ++c) pre_[pre_at_ + c] = x[c];
      pre_at_ += n;
      if (pre_at_ >= pre_.size()) pre_at_ = 0, pre_full_ = true;
    } else if (state_ == State::Recording) {
      take_.insert(take_.end(), x, x + n);
      if (take_frames() >= max_len) {
        finish(Completion::Limit);
        // A valid frame arriving after the exact limit cannot change the completed take.
        break;
      }
    }
  }
  // The meter: up at once, down about 20 dB a second; the peak stands a second and a half.
  const float dt = rate() > 0 ? float(frames) / float(rate()) : 0;
  const float db = to_db(block_peak);
  level_db_ = std::max(db, level_db_ - 20 * dt);
  peak_hold_ += dt;
  if (db >= peak_db_ || peak_hold_ > 1.5f) {
    peak_db_ = std::max(db, level_db_);
    if (db >= peak_db_) peak_hold_ = 0;
  }
}

float Recorder::frame_peak(size_t frame) const {
  if (frame >= take_frames()) return 0;
  const size_t n = size_t(take_ch_), i = frame * n;
  return n == 2 ? std::max(std::fabs(take_[i]), std::fabs(take_[i + 1])) : std::fabs(take_[i]);
}

// What to keep: from just before the sound starts (30 dB under the peak) to where it has died away
// (50 dB under it, or into the input's own noise), with a short fade after. Frames: in stereo, the
// louder channel.
void Recorder::find_keep() {
  const size_t frames = take_frames();
  float peak = 0;
  for (size_t i = 0; i < frames; ++i) peak = std::max(peak, frame_peak(i));
  keep_start_ = 0;
  keep_end_ = frames;
  if (peak <= 1e-5f) return;
  const float on = peak * from_db(-30);
  size_t first = 0;
  while (first < frames && frame_peak(first) < on) ++first;
  double noise = 0;
  for (size_t i = 0; i < first; ++i) noise += double(frame_peak(i)) * frame_peak(i);
  noise = first ? std::sqrt(noise / double(first)) : 0;
  const float off = std::max(peak * from_db(-50), float(noise) * 2.5f);
  size_t last = frames;
  while (last > first && frame_peak(last - 1) < off) --last;
  const size_t lead = size_t(0.005f * float(rate())), fade = size_t(0.01f * float(rate()));
  keep_start_ = first > lead ? first - lead : 0;
  keep_end_ = std::min(frames, last + fade);
  if (keep_end_ <= keep_start_) keep_start_ = 0, keep_end_ = frames;
}

std::vector<float> Recorder::result() const {
  if (state_ != State::Review || completion_ == Completion::None) return {};
  const size_t n = size_t(take_ch_);
  if (keep_end_ <= keep_start_ || keep_end_ > take_frames()) return {};
  std::vector<float> out(take_.begin() + long(keep_start_ * n), take_.begin() + long(keep_end_ * n));
  const size_t frames = out.size() / n;
  // A short fade in where it was cut, and out at the end, so neither clicks.
  const size_t in_len = keep_start_ > 0 ? std::min(frames, size_t(0.002f * float(rate()))) : 0;
  const size_t out_len = std::min(frames, size_t(0.01f * float(rate())));
  for (size_t i = 0; i < in_len; ++i)
    for (size_t c = 0; c < n; ++c) out[i * n + c] *= float(i) / float(in_len);
  for (size_t i = 0; i < out_len; ++i)
    for (size_t c = 0; c < n; ++c) out[(frames - 1 - i) * n + c] *= float(i) / float(out_len);
  if (normalize) {
    float peak = 0;
    for (float x : out) peak = std::max(peak, std::fabs(x));
    if (peak > 1e-5f) {
      const float g = from_db(-1) / peak;
      for (float& x : out) x *= g;
    }
  }
  return out;
}

std::vector<uint8_t> Recorder::wav() const {
  const std::vector<float> r = result();
  if (r.empty()) return {};
  return encode_wav16_channels(r.data(), int(r.size() / size_t(take_ch_)), rate(), take_ch_);
}

}  // namespace twill
