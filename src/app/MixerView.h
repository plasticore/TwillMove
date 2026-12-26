// The mixer (design §7, "Mixer"): a strip per track (meter, level, pan, the three sends, mute,
// solo) and a master strip (level and a three-band EQ).
//
//   D-pad              move between strips and rows
//   A held + d-pad     change the value under the cursor (R held: bigger steps)
//   Left from strip 1  focus GROUPS; A opens routing, Right returns to strip 1
//   A                  on Mute or Solo: switch it
//   B                  reset the value to its default
//   X                  effect settings; first row opens the selected strip's insert
//   L1 + X             Group routing directly (available during Session/Song playback)
//
// The pointer (App.h, "The pointer"), where there is one: a press on a slider sets it there, and a
// drag goes on setting it; a right-click or a double press puts it back to its default; a press
// on M or S switches it; the wheel over a slider moves it a little (Shift: more).
#pragma once
#include <vector>

#include "app/App.h"

namespace twill {

class MixerView {
 public:
  explicit MixerView(App& app) : app_(app) {}

  void handle_input();
  bool handle_group_focus(bool update_active_track = true);  // no strip edits
  void tick();  // per frame: meters
  void draw(Canvas& c);
  std::vector<Hint> hints() const;

  void pointer(const Gesture& g);
  void open_routing(bool return_to_insert = false);
  bool routing_open() const;
  void open_strip_insert();
  bool insert_open() const;
  void back_from_insert(bool session_locked);
  std::vector<Hint> insert_hints() const;
  bool pointer_routing_button(const Gesture& g);
  void forget_project();  // close stale routing editors when the Project is replaced
  Rect cell_rect(int strip, int row) const;  // for the pointer's tests
  bool groups_focused() const { return groups_focused_; }
  int strip() const { return strip_; }
  int row() const { return row_; }
  bool sculpt_stick(float rx, float ry, bool shift, bool reset, std::string& x_lbl, std::string& x_val,
                    std::string& y_lbl, std::string& y_val);
  static constexpr int kLevelRow = 0, kPanRow = 1, kMuteRow = 5, kSoloRow = 6;

 private:
  enum Row { kLevel, kPan, kChorus, kDelay, kReverb, kMute, kSolo, kNumRows };
  struct Layout {
    Rect labels;
    int strip_w, x0;
    int name_h, level_h, row_h, top;
  };
  Layout layout() const;
  int strips() const { return int(app_.project().tracks.size()) + 1; }  // tracks, then master
  bool is_master(int strip) const { return strip == strips() - 1; }
  ParamId param_at(int strip, int row) const;  // kParamNone for mute/solo and empty cells
  Rect strip_rect(const Layout& l, int strip) const;
  void open_effects();
  int track_for_mix_id(uint64_t id) const;
  void select_routing_track(int index);
  int routing_track() const;
  void change_destination(int step);
  enum class BusControl { Level, Pan, Mute, Solo };
  void change_bus(BusControl control, int step, bool coarse, bool toggle = false);
  enum class InsertBus { Track, Group, Master };
  enum class InsertBack { Mixer, Effects, Groups };
  enum class InsertControl { Type, Bypass, Low, Mid, High, Threshold, Ratio, BusComp, BusAttack };
  struct InsertTarget {
    InsertBus bus = InsertBus::Track;
    InsertBack back = InsertBack::Mixer;
    uint64_t track = 0;
    int group = 0;  // 1..2; independent of any selected arrangement track
  };
  const InsertFxSettings* insert_settings(InsertTarget target) const;
  std::string insert_unavailable(InsertTarget target) const;
  std::string insert_value(InsertControl control) const;
  void open_insert(InsertTarget target, int keep_row = 1);
  void change_insert(InsertControl control, int step, bool coarse, bool toggle = false);
  float insert_reduction() const;
  void tick_inspectors();
  int row_y(const Layout& l, int row) const;
  int row_height(const Layout& l, int row) const;
  // The pointer: the strip and row under a point (false if none); a slider's value at a point.
  bool cell_at(const Layout& l, int x, int y, int& strip, int& row) const;
  float value_at(const Layout& l, int strip, int row, int x, int y) const;
  void set_value(int strip, int row, float v);
  void show_value();  // the value under the cursor, in words, in the hint bar

  App& app_;
  int strip_ = 0, row_ = kLevel;
  bool a_used_ = false;
  bool groups_focused_ = false;  // separate button, never a sentinel track index
  // Routing and insert editors use the independent mixer ID, also present outside Session mode.
  uint64_t routing_track_id_ = 0;
  int bus_id_ = 1;
  InsertTarget insert_{};
  InsertFxType shown_insert_type_ = InsertFxType::Empty;
  bool shown_insert_available_ = false;
  std::array<float, kMixGroupCount> bus_peaks_{};
  uint64_t mix_redraw_us_ = 0;
  std::vector<float> meters_;  // shown levels, decaying
  float master_meter_ = 0;
  float comp_shown_ = -1;  // the master compressor's gain reduction as last drawn (dB); -1 off
  bool sliding_ = false, pointer_group_ = false;  // a slider held with the pointer
  float wheel_acc_ = 0;
  float stick_x_acc_ = 0.0f, stick_y_acc_ = 0.0f;
};

}  // namespace twill
