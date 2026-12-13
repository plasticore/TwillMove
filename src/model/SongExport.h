// Non-destructive Session -> Arrangement conversion. All previewing and copying
// happens on the UI thread; the export does not change the transport or Session.
#pragma once
#include <functional>
#include <string>
#include "model/Session.h"

namespace twill {

class EditHistory;
struct SessionTake;
struct SongExportBatch;
// UI-side lookup in the same decoded 48 kHz cache used by the audio snapshot.
// Model-only callers without a resolver retain the old conservative Kit refusal.
using SongSampleFrames = std::function<int(const std::string&)>;
struct SongExportPreview {
  Tick start = 0, end = 0, bar_ticks = 0;  // absolute Arrangement ticks, end exclusive
  int placements = 0;
  uint64_t epoch = 0, generation = 0, revision = 0;
};
bool preview_song_export(const Project&, const SessionGrid&, const EditHistory&,
                         SongExportPreview&, std::string& error, const SongSampleFrames& = {});
// Rebuilds and revalidates against the current project and the preview the user
// confirmed. The EditHistory installs every clone and placement as one undo step.
bool append_song_export(const Project&, const SessionGrid&, EditHistory&,
                        const SongExportPreview& expected, std::string& error, const SongSampleFrames& = {});

// Ready journal -> revalidated Arrangement clones. Never references a temporary arrangement.
bool prepare_session_take(const Project&, const SessionGrid&, const EditHistory&, const SessionTake&,
                          SongExportBatch&, std::string&, const SongSampleFrames&);

}  // namespace twill
