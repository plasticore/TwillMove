#pragma once

#include "model/Session.h"

namespace twill {

// IDs are persistent browser keys; role order is also the track order in every starter.
constexpr int kFactoryCollectionCount = 5;
constexpr int kFactoryRoleCount = 8;
struct FactoryVoice {
  const char* id;
  const char* role;
  const char* name;
  const char* macro1;
  const char* macro2;
  float range1, range2;  // maximum bipolar travel in native normalized units
};

const char* factory_collection_name(int collection);
const FactoryVoice& factory_voice(int collection, int role);
Track factory_voice_track(int collection, int role);
// UI thread only. Identification survives renaming, mix edits, and the two performance controls.
// Unknown or substantially edited sounds fall back to the generic instrument controls.
int factory_voice_index(const Track& track);  // collection * 8 + role, or -1

// New, independent data each time. Demo is an editable Arrangement plus launchable Session rows.
// A starter carries no clips, placements or saved transport state.
Project factory_collection(int collection, bool demo, SessionFileLayout& layout);

}  // namespace twill
