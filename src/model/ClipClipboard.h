#pragma once

#include <optional>

#include "model/Project.h"

namespace twill {

// A value copy owned by the UI, with no references back to the source project.
struct ClipClipboard {
  Clip content;
  std::optional<Placement> placement;
  InstrumentType instrument;
  int midi_channel;
  int midi_cc_a;
  int midi_cc_b;
#if TWILL_PLUGINS
  std::string plugin_id;
#endif

  ClipClipboard(const Clip& source, const Track& track, std::optional<Placement> instance);
  bool compatible_with(const Track& track) const;
  bool uses_full_loop() const;
};

// Returns a reason if merging would lose information. The result is staged off the audio thread.
const char* merge_clip_content(const Clip& destination, const Clip& incoming, const Track& track, Clip& result);

}  // namespace twill
