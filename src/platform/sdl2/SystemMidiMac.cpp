// macOS: CoreMIDI. Every source is connected to one input port; sends go to every destination.
// Sources added later are connected when CoreMIDI reports a setup change.
#include <CoreMIDI/CoreMIDI.h>

// MIDIInputPortCreate is deprecated in favour of the MIDI 2.0 protocol API, but it is what every
// macOS version this targets supports, and MIDI 1.0 is all we need.
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <vector>

#include "platform/sdl2/SystemMidi.h"

namespace twill {

namespace {

class CoreMidi : public MidiPort {
 public:
  CoreMidi() {
    parsed_.reserve(kParseChunk);  // no allocation in CoreMIDI's read callback
    MIDIClientCreate(CFSTR("Twill Move"), &CoreMidi::notify, this, &client_);
    if (!client_) return;
    MIDIInputPortCreate(client_, CFSTR("Twill Move In"), &CoreMidi::read, this, &in_);
    MIDIOutputPortCreate(client_, CFSTR("Twill Move Out"), &out_);
    connect_all();
  }
  ~CoreMidi() override {
    if (client_) MIDIClientDispose(client_);
  }

  void poll(std::vector<MidiMessage>& in) override {
    if (setup_changed_.exchange(false)) connect_all();
    std::lock_guard<std::mutex> lock(mutex_);
    inbox_.drain(in);
  }

  bool poll_with_input_loss(std::vector<MidiMessage>& in, std::vector<int32_t>& lost_sources) override {
    if (setup_changed_.exchange(false)) connect_all();
    std::lock_guard<std::mutex> lock(mutex_);
    return inbox_.drain(in, &lost_sources);
  }

  void send(const MidiMessage& m) override { send_except(m, -1); }

  // A device's input and output are separate endpoints of one entity; the entity is the source id.
  void send_except(const MidiMessage& m, int32_t source) override {
    if (!out_) return;
    Byte buffer[64];
    MIDIPacketList* list = reinterpret_cast<MIDIPacketList*>(buffer);
    MIDIPacket* packet = MIDIPacketListInit(list);
    const Byte bytes[3] = {m.status, m.data1, m.data2};
    packet = MIDIPacketListAdd(list, sizeof buffer, packet, 0, ByteCount(m.size()), bytes);
    if (!packet) return;
    for (ItemCount i = 0; i < MIDIGetNumberOfDestinations(); ++i) {
      const MIDIEndpointRef dest = MIDIGetDestination(i);
      if (source != -1 && id_of(dest) == source) continue;
      MIDISend(out_, dest, list);
    }
  }

  std::string describe() const override {
    const ItemCount ins = MIDIGetNumberOfSources(), outs = MIDIGetNumberOfDestinations();
    if (!ins && !outs) return "no devices";
    return std::to_string(ins) + " in, " + std::to_string(outs) + " out";
  }

 private:
  // Virtual endpoints have no entity: they stand for themselves.
  static int32_t id_of(MIDIEndpointRef e) {
    MIDIEntityRef entity = 0;
    MIDIEndpointGetEntity(e, &entity);
    return int32_t(entity ? entity : e);
  }

  struct Source {
    MIDIEndpointRef endpoint = 0;
    MIDIEntityRef entity = 0;
    MIDIDeviceRef device = 0;
    uintptr_t cookie = 0;
    bool retired = false;
    MidiParser parser;
    int32_t id() const { return int32_t(entity ? entity : endpoint); }  // same as id_of()
  };

  static bool offline(MIDIObjectRef object) {
    SInt32 value = 0;
    return MIDIObjectGetIntegerProperty(object, kMIDIPropertyOffline, &value) == noErr && value != 0;
  }

  // Called with mutex_. Invalidate the connection cookie immediately, even if a similarly
  // named or identically numbered endpoint is reattached before the next UI poll.
  void retire(Source& s) {
    if (!s.retired) inbox_.lose(s.id());
    s.retired = true;
  }

  void retire_object(MIDIObjectRef object) {
    if (!object) return;
    std::lock_guard<std::mutex> lock(mutex_);
    for (Source& s : sources_)
      if (s.endpoint == object || s.entity == object || s.device == object) retire(s);
  }

  // Reconcile actual input endpoints, not an arbitrary setup notification. Adding a MIDI
  // output or changing an audio route does not invalidate an existing input. Never hold
  // mutex_ across CoreMIDI connect/disconnect calls, which may synchronously invoke us.
  void connect_all() {
    if (!in_) return;
    std::vector<Source> online;
    for (ItemCount i = 0; i < MIDIGetNumberOfSources(); ++i) {
      Source s;
      s.endpoint = MIDIGetSource(i);
      if (!s.endpoint || offline(s.endpoint)) continue;
      MIDIEndpointGetEntity(s.endpoint, &s.entity);
      if (s.entity) MIDIEntityGetDevice(s.entity, &s.device);
      online.push_back(s);
    }
    std::vector<MIDIEndpointRef> disconnect;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      sources_.erase(std::remove_if(sources_.begin(), sources_.end(), [&](Source& old) {
        const bool present = std::any_of(online.begin(), online.end(), [&](const Source& s) {
          return s.endpoint == old.endpoint && s.entity == old.entity && s.device == old.device;
        });
        if (present && !old.retired) return false;
        retire(old);
        disconnect.push_back(old.endpoint);
        return true;
      }), sources_.end());
    }
    for (MIDIEndpointRef src : disconnect) MIDIPortDisconnectSource(in_, src);
    for (Source& s : online) {
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (std::any_of(sources_.begin(), sources_.end(),
                        [&](const Source& old) { return old.endpoint == s.endpoint; })) continue;
        s.cookie = ++next_cookie_;
        if (!s.cookie) s.cookie = ++next_cookie_;
        sources_.push_back(s);
      }
      if (MIDIPortConnectSource(in_, s.endpoint, reinterpret_cast<void*>(s.cookie)) == noErr) continue;
      std::lock_guard<std::mutex> lock(mutex_);
      sources_.erase(std::remove_if(sources_.begin(), sources_.end(),
                                    [&](const Source& old) { return old.cookie == s.cookie; }), sources_.end());
    }
  }

  static void notify(const MIDINotification* n, void* self_ptr) {
    auto& self = *static_cast<CoreMidi*>(self_ptr);
    switch (n->messageID) {
      case kMIDIMsgObjectRemoved:
        self.retire_object(reinterpret_cast<const MIDIObjectAddRemoveNotification*>(n)->child);
        break;
      case kMIDIMsgPropertyChanged: {
        const auto* change = reinterpret_cast<const MIDIObjectPropertyChangeNotification*>(n);
        if (!CFEqual(change->propertyName, kMIDIPropertyOffline)) return;
        if (offline(change->object)) self.retire_object(change->object);
        break;
      }
      case kMIDIMsgSetupChanged: case kMIDIMsgObjectAdded: break;
      default: return;
    }
    self.setup_changed_.store(true);
  }

  static void read(const MIDIPacketList* list, void* self_ptr, void* src_ptr) {
    CoreMidi* self = static_cast<CoreMidi*>(self_ptr);
    const uintptr_t cookie = reinterpret_cast<uintptr_t>(src_ptr);
    std::lock_guard<std::mutex> lock(self->mutex_);
    auto source = std::find_if(self->sources_.begin(), self->sources_.end(),
                               [&](const Source& s) { return s.cookie == cookie && !s.retired; });
    if (source == self->sources_.end()) return;  // late callback for a removed/replaced source
    const int64_t now = std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count();
    const MIDIPacket* p = &list->packet[0];
    for (UInt32 i = 0; i < list->numPackets; ++i) {
      // At most one message can finish per byte. The shared scratch capacity was reserved
      // before connecting; parsing retains partial messages and running status across chunks.
      for (size_t off = 0; off < p->length; off += kParseChunk) {
        self->parsed_.clear();
        source->parser.feed(p->data + off, std::min(kParseChunk, size_t(p->length) - off), self->parsed_);
        for (MidiMessage& m : self->parsed_) {
          m.source = source->id();
          m.time_us = now;
          self->inbox_.push(m);
        }
      }
      p = MIDIPacketNext(p);
    }
  }

  MIDIClientRef client_ = 0;
  MIDIPortRef in_ = 0, out_ = 0;
  static constexpr size_t kParseChunk = 256;
  uintptr_t next_cookie_ = 0;
  std::vector<Source> sources_;
  std::mutex mutex_;
  std::vector<MidiMessage> parsed_;
  SystemMidiInbox inbox_;
  std::atomic<bool> setup_changed_{false};
};

}  // namespace

std::unique_ptr<MidiPort> make_system_midi() { return std::make_unique<CoreMidi>(); }

}  // namespace twill
