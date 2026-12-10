// Epochs and live identities stay in memory; files store Clip IDs in the order of their tracks.
#pragma once

#include <array>
#include <cstdint>
#include <optional>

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

// File-only coordinates are resolved once on load, never reused to address a live track.
struct SessionFileLayout {
  static constexpr int kRows = 8;
  bool present = false;
  std::array<std::array<SessionSlot, kRows>, kMaxTracks> tracks{};
};

struct SessionGrid {
  static constexpr int kColumns = 8;
  static constexpr int kScenes = SessionFileLayout::kRows;
  struct Column {
    uint64_t track = 0;
    uint64_t reset = 0;
    std::array<ClipId, kScenes> clips{};
    std::array<bool, kScenes> stops{};
  };

  uint64_t epoch = 0;
  uint64_t generation = 1;
  std::array<Column, kColumns> columns{};
  std::array<uint64_t, kScenes> scenes{};

  void install(Project& project);
  void refresh(Project& project, int playable_tracks);
  void replace_scene(int row);
  void seed(const Project& project);
  SessionFileLayout file_layout(const Project& project) const;
  void restore_layout(const Project& project, const SessionFileLayout& saved);
  bool set_stop(const Project& project, int scene, int column);
  bool bind(const Project& project, int scene, int column, uint32_t clip);
  bool uses_clip(ClipId clip) const;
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
