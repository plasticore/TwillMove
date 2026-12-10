// The system's MIDI devices for the SDL2 platform: ALSA raw MIDI devices on Linux, CoreMIDI on
// macOS. Null where there's no implementation yet (Windows).
#pragma once
#include <algorithm>
#include <array>
#include <memory>

#include "platform/Midi.h"

namespace twill {

std::unique_ptr<MidiPort> make_system_midi();

// Common bounded inbox for the native MIDI backends. Producer and consumer use their port's
// existing mutex; no allocation on push/loss. A lost Note Off must not leave a stale Note On
// in the next batch. Dropping one source leaves all other sources' ordered events intact.
class SystemMidiInbox {
 public:
  void push(MidiMessage m) {
    if (count_ == messages_.size()) lose_all();
    messages_[count_++] = m;
  }

  void lose(int32_t source) {
    if (source == -1) { lose_all(); return; }
    auto end = messages_.begin() + count_;
    count_ = size_t(std::remove_if(messages_.begin(), end, [source](const MidiMessage& m) {
      return m.source == source;
    }) - messages_.begin());
    if (all_lost_) return;
    auto last = lost_.begin() + lost_count_;
    if (std::find(lost_.begin(), last, source) != last) return;
    if (lost_count_ == lost_.size()) { lose_all(); return; }
    lost_[lost_count_++] = source;
  }

  bool drain(std::vector<MidiMessage>& in, std::vector<int32_t>* lost_sources = nullptr) {
    const bool lost = all_lost_ || lost_count_ != 0;
    if (lost_sources) lost_sources->assign(lost_.begin(), lost_.begin() + lost_count_);
    in.insert(in.end(), messages_.begin(), messages_.begin() + count_);
    count_ = lost_count_ = 0;
    all_lost_ = false;
    return lost;
  }

 private:
  void lose_all() {
    count_ = lost_count_ = 0;
    all_lost_ = true;
  }
  std::array<MidiMessage, 4096> messages_{};
  std::array<int32_t, 64> lost_{};
  size_t count_ = 0, lost_count_ = 0;
  bool all_lost_ = false;
};

}  // namespace twill
