// Workspace-only identities and bindings. ProjectFile never owns Session state.
#pragma once

#include <array>
#include <cstdint>

#include "model/Project.h"

namespace twill {

struct SessionGrid {
  static constexpr int kColumns = 2;
  static constexpr int kScenes = 2;
  struct Column {
    uint64_t track = 0;
    uint64_t reset = 0;
    std::array<uint32_t, kScenes> clips{};
    std::array<bool, kScenes> stops{};
  };

  uint64_t epoch = 0;
  uint64_t generation = 1;
  std::array<Column, kColumns> columns{};
  std::array<uint64_t, kScenes> scenes{1, 2};

  void install(Project& project);
  void refresh(Project& project, int playable_tracks);
  void replace_scene(int row);
  void seed(const Project& project);
  bool set_stop(const Project& project, int scene, int column);
  bool bind(const Project& project, int scene, int column, uint32_t clip);
  bool uses_clip(uint32_t clip) const;
  int track_index(const Project& project, int column) const;

 private:
  uint64_t next_track_ = 0;
  uint64_t next_scene_ = kScenes;
  std::vector<Column> removed_tracks_;
};

}  // namespace twill
