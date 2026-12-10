#include "app/MidiSender.h"

#include <algorithm>
#include <chrono>
#include <cmath>

namespace twill {

int64_t MidiSender::now_us() {
  return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

void MidiSender::send_live(const MidiMessage& message, int32_t exclude) {
  send(message, true, exclude);
}

void MidiSender::send(const MidiMessage& message, bool live, int32_t exclude) {
  if (!port_) return;
  std::lock_guard<std::mutex> lock(wire_lock_);
  if (!message.is_note_on() && !message.is_note_off()) {
    port_->send(message);
    return;
  }
  WireNote& note = wire_notes_[message.channel()][message.data1 & 127];
  const bool held = note.live || note.engine;
  if (message.is_note_on()) {
    if (live) ++note.live;
    else note.engine = true;
    if (!held) {
      note.exclude = exclude;
      port_->send_except(message, exclude);
    }
  } else {
    if (live && note.live) --note.live;
    if (!live) note.engine = false;
    if (held && !note.live && !note.engine) port_->send_except(message, note.exclude);
  }
}

void MidiSender::pump(int64_t now) {
  constexpr double kUsPerSample = 1e6 / Engine::kSampleRate;
  Engine::MidiEvent e;
  while (engine_.pop_midi_out(e)) {
    switch (e.kind) {
      case Engine::MidiEvent::Anchor: {
        // Callbacks run early or late by up to a block; follow the average slowly, but jump if
        // the two drift far apart (the audio stalled, or this is the first anchor).
        const double offset = double(e.wall_us) - double(e.sample) * kUsPerSample;
        if (!have_offset_ || std::fabs(offset - offset_us_) > 50000) offset_us_ = offset;
        else offset_us_ += (offset - offset_us_) * 0.05;
        have_offset_ = true;
        break;
      }
      case Engine::MidiEvent::Now: {
        const auto same_key = [&e](const Pending& p) {
          return (p.m.is_note_on() || p.m.is_note_off()) &&
              p.m.channel() == e.m.channel() && p.m.data1 == e.m.data1;
        };
        // Keep a new immediate note behind earlier scheduled events on its key.
        // Otherwise its On could reach the port before the previous On and Off.
        if (std::any_of(pending_.begin(), pending_.end(), same_key))
          pending_.push_back(Pending{e.sample, e.m});
        else
          send(e.m);
        break;
      }
      case Engine::MidiEvent::Message:
        pending_.push_back(Pending{e.sample, e.m});
        break;
    }
  }
  if (pending_.empty()) return;
  // Events come in order within a callback; keep them in order across callbacks too.
  std::stable_sort(pending_.begin(), pending_.end(), [](const Pending& a, const Pending& b) { return a.sample < b.sample; });
  const double latency = double(latency_us_.load());
  size_t sent = 0;
  for (; sent < pending_.size(); ++sent) {
    const double due = offset_us_ + double(pending_[sent].sample) * kUsPerSample + latency;
    if (have_offset_ && due > double(now)) break;
    send(pending_[sent].m);
  }
  pending_.erase(pending_.begin(), pending_.begin() + long(sent));
}

void MidiSender::start_thread() {
  if (thread_.joinable()) return;
  quit_.store(false);
  thread_ = std::thread([this] {
    while (!quit_.load()) {
      pump(now_us());
      std::this_thread::sleep_for(std::chrono::microseconds(500));
    }
  });
}

void MidiSender::stop() {
  if (thread_.joinable()) {
    quit_.store(true);
    thread_.join();
  }
  if (!port_) return;
  std::lock_guard<std::mutex> lock(wire_lock_);
  for (size_t channel = 0; channel < wire_notes_.size(); ++channel)
    for (size_t pitch = 0; pitch < wire_notes_[channel].size(); ++pitch) {
      WireNote& note = wire_notes_[channel][pitch];
      if (note.live || note.engine)
        port_->send_except(MidiMessage{uint8_t(0x80 | channel), uint8_t(pitch), 0}, note.exclude);
      note = {};
    }
  pending_.clear();
}

}  // namespace twill
