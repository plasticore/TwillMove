// Epochs and live identities stay in memory; files store Clip IDs in the order of their tracks.
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "model/Project.h"

namespace twill {

struct SessionSlotKey {
  uint64_t epoch = 0;
  uint64_t scene = 0;
  uint64_t track = 0;
};

struct SessionSlot {
  ClipId clip = 0;
  bool stop = false;
  bool operator==(const SessionSlot& other) const { return clip == other.clip && stop == other.stop; }
};

constexpr int kFillRows = 3;
// Disjoint address namespace: a Fill key can use the editor/history infrastructure,
// but can never be resolved by row_for_scene, Song, or a normal Session launch.
constexpr uint64_t kFirstFillScene = UINT64_MAX - kFillRows + 1;
constexpr uint64_t fill_scene_id(int row) { return kFirstFillScene + uint64_t(row); }
constexpr int fill_row_for_scene(uint64_t id) { return id >= kFirstFillScene ? int(id - kFirstFillScene) : -1; }

constexpr int kMaxSongSections = 64;
constexpr int kMaxSongRepeats = 16;
constexpr int kMaxSongCaptionBytes = 32;
// Repeating a section extends its span without retriggering. A new section, even one
// pointing to the same scene, is a new launch. Captions never participate in identity.
struct SongSection {
  uint64_t scene = 0;
  int repeats = 1;
  std::string caption;
  bool operator==(const SongSection& other) const {
    return scene == other.scene && repeats == other.repeats && caption == other.caption;
  }
};
bool valid_song_caption(const std::string& caption);
struct SongFileSection {
  int row = -1;  // -1 in a live export means the source scene was replaced; never serialize it
  int repeats = 1;
  std::string caption;
  bool valid() const;
};

// File-only coordinates are resolved once on load, never reused to address a live track.
struct SessionFileLayout {
  static constexpr int kRows = 8;
  bool present = false;
  std::array<std::array<SessionSlot, kRows>, kMaxTracks> tracks{};
  std::vector<SongFileSection> song;
  std::array<uint8_t, kFillRows> fill_bars{{1, 1, 1}};
  std::array<std::array<ClipId, kFillRows>, kMaxTracks> fill_tracks{};
  bool has_fill() const;
  bool valid_fill(const Project& project) const;
  bool valid_song(const Project& project) const;
};

struct SessionGrid {
  static constexpr int kColumns = 8;
  static constexpr int kScenes = SessionFileLayout::kRows;
  struct Column {
    uint64_t track = 0;
    uint64_t reset = 0;
    std::array<ClipId, kScenes> clips{};
    std::array<bool, kScenes> stops{};
    std::array<ClipId, kFillRows> fills{};
  };

  uint64_t epoch = 0;
  uint64_t generation = 1;
  std::array<Column, kColumns> columns{};
  std::array<uint64_t, kScenes> scenes{};
  std::vector<SongSection> song;
  std::array<uint8_t, kFillRows> fill_bars{{1, 1, 1}};

  void install(Project& project);
  void refresh(Project& project, int playable_tracks);
  void replace_scene(int row);
  void seed(const Project& project);
  SessionFileLayout file_layout(const Project& project) const;
  bool restore_layout(const Project& project, const SessionFileLayout& saved);
  bool set_stop(const Project& project, int scene, int column);
  bool bind(const Project& project, int scene, int column, uint32_t clip);
  bool uses_clip(ClipId clip) const;
  bool uses_fill_clip(ClipId clip) const;
  SessionSlotKey fill_key(int row, int column) const;
  bool set_fill_bars(int row, uint8_t bars);
  Tick fill_length(const Project& project, int row) const;
  SessionSlotKey slot_key(int row, int column) const;
  int row_for_scene(uint64_t scene) const;
  int column_for_track(uint64_t track) const;
  std::optional<SessionSlot> slot(SessionSlotKey key) const;
  bool set_slot(SessionSlotKey key, SessionSlot value);
  int track_index(const Project& project, int column) const;

 private:
  const Column* find_column(uint64_t track) const;
  uint64_t next_track_ = 0;
  uint64_t next_scene_ = kScenes;
  std::vector<Column> removed_tracks_;
};

}  // namespace twill
