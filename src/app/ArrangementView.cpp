#include "app/ArrangementView.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "app/Paper.h"
#include "engine/PlaitsVoice.h"

namespace twill {

namespace {
// Sizes, in layout units (x2 on the Brick Pro). Tuned for reading on a handheld at arm's length.
constexpr float kRulerH = 22, kHeaderW = 128, kRowH = 46, kBarW = 64;
constexpr float kNameSize = 20, kSmallSize = 12, kRulerText = 14;
constexpr float kNameBaseline = 21, kEngineBaseline = 37;  // from the top of the row

// A clip stretched longer in the arrangement gets a longer loop to match, its new bars empty, rather
// than repeating (Duplicate repeats it). Shrinking leaves the loop alone, so notes past the new end
// come back when it's stretched again; a clip that already repeated (as songs from before did, and
// as a loop set shorter in the roll does) keeps repeating. Call after changing the placement's
// length from `old_length`, inside the same undo group.
void grow_loop(EditHistory& h, const Project& p, const Placement& pl, Tick old_length) {
  const Clip* c = p.find_clip(pl.clip_id);
  if (!c || pl.offset + old_length > c->length || pl.offset + pl.length <= c->length) return;
  Clip copy = *c;
  copy.length = pl.offset + pl.length;
  h.change_clip(copy);
}
}  // namespace

Tick ArrangementView::bar_ticks() const { return app_.project().bar_ticks(); }
Tick ArrangementView::cursor_song_position() const { return std::max(0, cursor_bar_) * bar_ticks(); }

ArrangementView::Layout ArrangementView::layout() const {
  const Rect c = app_.content_rect();
  Layout l;
  const int ruler_h = int(app_.u(kRulerH)), header_w = int(app_.u(kHeaderW));
  l.ruler = Rect{c.x + header_w, c.y, c.w - header_w, ruler_h};
  l.headers = Rect{c.x, c.y + ruler_h, header_w, c.h - ruler_h};
  l.grid = Rect{c.x + header_w, c.y + ruler_h, c.w - header_w, c.h - ruler_h};
  l.row_h = std::max(18, int(app_.u(kRowH * row_zoom_)));
  l.bar_w = std::max(8, int(app_.u(kBarW * bar_zoom_)) / bars_per_cell_);
  return l;
}

void ArrangementView::zoom_by(float dx, float dy) {
  bar_zoom_ = std::clamp(bar_zoom_ * std::pow(2.0f, dx), 0.5f, 2.2f);
  row_zoom_ = std::clamp(row_zoom_ - dy * 0.6f, 0.72f, 1.38f);
  clamp_scroll(layout());
  app_.invalidate_all();
}

void ArrangementView::pan_by(float dx, float dy) {
  scroll_by(layout(), dy, dx);
  app_.invalidate(app_.content_rect());
}

void ArrangementView::reset_zoom() {
  bar_zoom_ = 1.0f;
  row_zoom_ = 1.0f;
  clamp_scroll(layout());
  app_.invalidate_all();
}

int ArrangementView::bar_x(const Layout& l, double bar) const {
  return l.grid.x + int((bar - scroll_bar_) * l.bar_w);
}

int ArrangementView::placement_at(int track, int bar) const {
  const auto& arr = app_.project().tracks[size_t(track)].arrangement;
  const Tick t = bar * bar_ticks();
  for (size_t i = 0; i < arr.size(); ++i)
    if (arr[i].start <= t && t < arr[i].start + arr[i].length) return int(i);
  return -1;
}

std::optional<Placement> ArrangementView::placement_at_cursor(int track) const {
  if (cursor_bar_ < 0 || track < 0 || track >= int(app_.project().tracks.size())) return std::nullopt;
  const int index = placement_at(track, cursor_bar_);
  if (index < 0) return std::nullopt;
  return app_.project().tracks[size_t(track)].arrangement[size_t(index)];
}

void ArrangementView::copy() {
  if (const auto placement = placement_at_cursor(app_.track()))
    app_.copy_arrangement_clip(app_.track(), *placement);
  else
    app_.message("No clip selected");
}

void ArrangementView::paste() {
  if (cursor_bar_ < 0) {
    app_.message("Select a bar to paste into");
    return;
  }
  app_.paste_arrangement_clip(app_.track(), cursor_song_position(), placement_at_cursor(app_.track()));
}

void ArrangementView::clamp_scroll(const Layout& l) {
  const int visible_bars = std::max(1, l.grid.w / l.bar_w);
  auto show = [&](int bar) {
    if (bar < 0) return;
    if (bar < scroll_bar_) scroll_bar_ = bar;
    if (bar >= scroll_bar_ + visible_bars) scroll_bar_ = bar - visible_bars + 1;
  };
  show(cursor_bar_);
  show(edge_bar_);  // second, so it wins when a clip is wider than the view
  const int visible_tracks = std::max(1, l.grid.h / l.row_h);
  const int t = app_.track();
  if (t < top_track_) top_track_ = t;
  if (t >= top_track_ + visible_tracks) top_track_ = t - visible_tracks + 1;
}

void ArrangementView::open_track_settings(int track, int select_row, bool keep_back) {
  App& app = app_;
  auto back = keep_back ? app.inspector_back_action() : std::function<void()>{};
  std::vector<InspectorField> fields;
  const InstrumentType instrument = app.project().tracks[size_t(track)].instrument;
  // Name: Left/Right step through part names, A spells one out.
  fields.push_back({"Name", [&app, track] { return app.project().tracks[size_t(track)].name; },
                    [&app, track](int step, bool) { app.step_track_name(track, step); },
                    [&app, track] { app.edit_track_name(track); }});
  fields.push_back({"Engine", [&app, track] { return std::string(App::sound_name(app.project().tracks[size_t(track)])); },
                    [this, &app, track, instrument](int step, bool) {
                      app.step_sound(track, step);
                      // Past the synth engines to the sampler (or back): its settings differ.
                      if (app.project().tracks[size_t(track)].instrument != instrument) open_track_settings(track, 1, true);
                    }});
  if (instrument != InstrumentType::Macro)
    fields.push_back({"Sound settings", [] { return std::string("press A"); }, nullptr, [&app] {
                        app.close_inspector();
                        app.show(App::View::Instrument);
                      }});
  for (const ParamInfo& info : macro_params()) {
    if (instrument != InstrumentType::Macro) break;
    if (info.id == kParamEngine) continue;
    // The low-pass gate's settings do nothing while the ADSR is the amplifier.
    if ((info.id == kParamDecay || info.id == kParamLpgColour) &&
        app.project().tracks[size_t(track)].tone.amp_mode == 1)
      continue;
    const ParamId id = info.id;
    const float span = info.max - info.min;
    fields.push_back({info.name,
                      [&app, track, id] {
                        char b[16];
                        std::snprintf(b, sizeof b, "%.2f", app.project().track_param(track, id));
                        return std::string(b);
                      },
                      [&app, track, id, span](int step, bool coarse) {
                        float v = app.project().track_param(track, id) + step * span * (coarse ? 0.1f : 0.01f);
                        app.history().set_track_param(track, id, v);
                      }});
  }
  for (auto& f : fields)
    f.menu_group = f.label == "Name" || f.label == "Engine" || f.label == "Sound settings" ? "Track" : "Synth";
  auto flags = [&app, track](bool mute, bool solo, int voices) {
    app.history().set_track_flags(track, mute, solo, voices);
  };
  const Track& tr = app.project().tracks[size_t(track)];
  const bool kit = tr.instrument == InstrumentType::Sampler && tr.sampler.mode == SamplerMode::Kit;
  fields.push_back({kit ? "Voices per drum" : "Voices",
                    [&app, track] {
                      const Track& t = app.project().tracks[size_t(track)];
                      const bool grain = t.instrument == InstrumentType::Sampler && t.sampler.mode == SamplerMode::Grain;
                      return voices_label(grain ? std::clamp(t.voices, 1, kGrainHeldVoices) : t.voices);
                    },
                    [&app, track, flags](int step, bool) {
                      const Track& t = app.project().tracks[size_t(track)];
                      const bool grain = t.instrument == InstrumentType::Sampler && t.sampler.mode == SamplerMode::Grain;
                      const int voices = grain ? std::clamp(std::clamp(t.voices, 1, kGrainHeldVoices) + step, 1, kGrainHeldVoices)
                                               : t.voices + step;
                      flags(t.mute, t.solo, voices);
                    }});
  fields.push_back({"Level",
                    [&app, track] {
                      char b[16];
                      std::snprintf(b, sizeof b, "%.0f%%", app.project().tracks[size_t(track)].level * 100);
                      return std::string(b);
                    },
                    [&app, track](int step, bool coarse) {
                      float v = app.project().tracks[size_t(track)].level + step * (coarse ? 0.1f : 0.01f);
                      app.history().set_track_param(track, kParamLevel, v);
                    }});
  fields.push_back({"Pan",
                    [&app, track] {
                      char b[16];
                      std::snprintf(b, sizeof b, "%+.2f", app.project().tracks[size_t(track)].pan);
                      return std::string(b);
                    },
                    [&app, track](int step, bool coarse) {
                      float v = app.project().tracks[size_t(track)].pan + step * (coarse ? 0.2f : 0.02f);
                      app.history().set_track_param(track, kParamPan, v);
                    }});
  fields.push_back({"Mute", [&app, track] { return std::string(app.project().tracks[size_t(track)].mute ? "On" : "Off"); },
                    [&app, track, flags](int, bool) {
                      const Track& t = app.project().tracks[size_t(track)];
                      flags(!t.mute, t.solo, t.voices);
                    }});
  fields.push_back({"Solo", [&app, track] { return std::string(app.project().tracks[size_t(track)].solo ? "On" : "Off"); },
                    [&app, track, flags](int, bool) {
                      const Track& t = app.project().tracks[size_t(track)];
                      flags(t.mute, !t.solo, t.voices);
                    }});
  for (auto& f : fields) if (f.menu_group.empty()) f.menu_group = "Mixer";
  // Where the track sits. Left/Right moves it one place, R + Left/Right to the top or the end.
  // The panel reopens for the track at its new place, on this row.
  const int position_row = int(fields.size());
  fields.push_back({"Position",
                    [&app, track] {
                      return std::to_string(track + 1) + " of " + std::to_string(app.project().tracks.size());
                    },
                    [this, &app, track, position_row](int step, bool coarse) {
                      const int n = int(app.project().tracks.size());
                      const int to = coarse ? (step > 0 ? n - 1 : 0) : std::max(0, std::min(n - 1, track + step));
                      if (to == track) return;
                      if (app.mix_transport_busy() && app.history().moves_routed_track(track, to)) {
                        app.message("Stop and disarm before moving routed or insert tracks", 4);
                        return;
                      }
                      app.history().move_track(track, to);
                      app.set_track(to);
                      open_track_settings(to, position_row, true);  // last: this replaces the field
                    }});
  fields.push_back({"Clear track", [] { return std::string("press A"); }, nullptr,
                    [this, &app, track] {
                      const Track& t = app.project().tracks[size_t(track)];
                      if (app.mix_transport_busy() && (t.mix_group || has_insert_fx_settings(t.insert_fx))) {
                        app.message("Stop and disarm before clearing this track's mixer settings", 4);
                        return;
                      }
                      const int row = app.inspector_selection();
                      app.history().clear_track(track);
                      open_track_settings(track, row, true);  // new name and sound; last, as above
                    }});
  // The way up to the main menu (Menu and Select + X open this panel in the sound view).
  fields.push_back({"Main menu", [] { return std::string("press A"); }, nullptr, [&app] { app.open_main_menu(); }});
  for (auto& f : fields) if (f.menu_group.empty()) f.menu_group = "Track";
  app.open_inspector(app.project().tracks[size_t(track)].name, std::move(fields));
  app.set_inspector_back(std::move(back));
  if (select_row > 0) app.select_inspector_row(select_row);
}

void ArrangementView::open_main_menu() {
  App& app = app_;
  std::vector<InspectorField> fields;
  // In sections, as a desktop app's menus run: the song's file (new, load, save, render) first,
  // then its music, MIDI, and last the app's own settings and help, which are rarely changed.
  auto heading = [&fields](const char* name) {
    InspectorField h{name, nullptr, nullptr};
    h.heading = true;
    fields.push_back(h);
  };
  heading("Song");
  fields.push_back({"Startup", [] { return std::string("projects hub"); }, nullptr, [&app] { app.open_startup(); }});
  app.add_song_fields(fields);
  app.add_render_fields(fields);
  heading("Music");
  fields.push_back({"Tempo",
                    [&app] {
                      char b[16];
                      std::snprintf(b, sizeof b, "%.0f BPM", app.project().tempo);
                      return std::string(b);
                    },
                    [&app](int step, bool coarse) { app.history().set_tempo(app.project().tempo + step * (coarse ? 10 : 1)); }});
  // Time signature: Left/Right walks through them all in order (1/1, 1/2, 1/4, 1/8, 1/16, 2/1 ...
  // 16/16), R + Left/Right a top number at a time, keeping the bottom one. Notes stay where they
  // are in time; only the bars change.
  fields.push_back({"Time signature",
                    [&app] {
                      return std::to_string(app.project().time_sig_num) + "/" + std::to_string(app.project().time_sig_den);
                    },
                    [&app](int step, bool coarse) {
                      const Project& p = app.project();
                      const int n = int(sizeof kTimeSigDens / sizeof kTimeSigDens[0]);
                      int d = 0;
                      while (d < n - 1 && kTimeSigDens[d] != p.time_sig_den) ++d;
                      int i = (p.time_sig_num - 1) * n + d + step * (coarse ? n : 1);
                      i = std::max(coarse ? d : 0, std::min(kTimeSigNumMax * n - (coarse ? n - d : 1), i));
                      app.history().set_time_signature(i / n + 1, kTimeSigDens[i % n]);
                    }});
  // Swing: every second 16th (or 8th) later; tracks can have their own on the sound page.
  fields.push_back({"Swing", [&app] { return swing_label(app.project().swing); },
                    [&app](int step, bool coarse) {
                      app.history().set_swing(app.project().swing + step * (coarse ? 5 : 1), app.project().swing_grid);
                    }});
  fields.push_back({"Swing on", [&app] { return std::string(swing_grid_name(app.project().swing_grid)); },
                    [&app](int, bool) {
                      const SwingGrid g = app.project().swing_grid == SwingGrid::Eighths ? SwingGrid::Sixteenths : SwingGrid::Eighths;
                      app.history().set_swing(app.project().swing, g);
                    }});
  fields.push_back({"Key", [&app] { return std::string(key_name(app.project().key)); },
                    [&app](int step, bool) { app.history().set_key_scale(app.project().key + step + 12, app.project().scale); }});
  fields.push_back({"Scale", [&app] { return std::string(scale_name(app.project().scale)); },
                    [&app](int step, bool) {
                      app.history().set_key_scale(app.project().key, cycle_scale(app.project().scale, step));
                    }});
  heading("MIDI");
  app.add_midi_fields(fields);
  heading("Settings");
  fields.push_back({"Theme", [&app] { return std::string(app.dark_mode() ? "Dark" : "Light"); },
                    [&app](int, bool) { app.set_dark_mode(!app.dark_mode()); }});
  fields.push_back({"New song names", [&app] { return std::string(app.auto_names() ? "Made up" : "Untitled"); },
                    [&app](int, bool) { app.set_auto_names(!app.auto_names()); }});
  app.add_output_boost_field(fields);
  app.add_battery_field(fields);
  if (!app.platform().system_sets_audio_buffer())
    fields.push_back({"Audio buffer", [&app] { return app.audio_buffer_text(); },
                      [&app](int, bool) { app.set_safe_audio(!app.safe_audio()); }});
  heading("Help");
  fields.push_back({"Controls", [] { return std::string("press A"); }, nullptr, [&app] { app.open_controls(); }});
  fields.push_back({"About", [] { return std::string("press A"); }, nullptr, [&app] { app.open_about(); }});
  if (app.platform().can_quit())
    fields.push_back({"Quit Twill", [] { return std::string("press A"); }, nullptr, [&app] { app.ask_quit(); }});
  app.open_inspector(App::kMainMenuTitle, std::move(fields), App::build_id());
}

void ArrangementView::open_section() {
  if (app_.mix_transport_busy() || app_.engine().play_start_pending()) {
    app_.message("Stop and disarm before editing sections", 3); return;
  }
  const Tick bar = bar_ticks();
  const int limit = INT32_MAX / bar;
  const int cursor = std::clamp(cursor_bar_, 0, limit-1);
  const auto here = placement_at_cursor(app_.track());
  const int count = here ? std::clamp(int((int64_t(here->start)+here->length+bar-1)/bar)-cursor, 1, limit-cursor) : 1;
  if (!mark_visible_ || mark_project_ != app_.section_project_id() || mark_meter_ != bar) {
    mark_bar_ = cursor;
    mark_count_ = count;
    mark_to_ = int(std::min<int64_t>(limit-1, (int64_t(app_.project().song_end())+bar-1)/bar));
  }
  mark_project_ = app_.section_project_id();
  mark_meter_ = bar;
  mark_revision_ = app_.history().revision();
  mark_visible_ = true;
  mark_octave_ = 0;
  std::vector<InspectorField> fields;
  fields.push_back({"First bar", [this] { return std::to_string(mark_bar_ + 1); },
      [this, limit](int step, bool coarse) {
        mark_bar_ = std::clamp(mark_bar_ + step*(coarse ? 8 : 1), 0, limit-mark_count_);
      }, [this, cursor, count] { mark_bar_ = cursor; mark_count_ = count; }});
  fields.push_back({"Last bar", [this] { return std::to_string(mark_bar_ + mark_count_); },
      [this, limit](int step, bool coarse) {
        mark_count_ = std::clamp(mark_count_ + step*(coarse ? 8 : 1), 1, limit-mark_bar_);
      }});
  fields.push_back({"Keep mark", [this] { return std::to_string(mark_count_) + " bars"; }, nullptr,
      [this] { app_.close_inspector(); app_.message("Marked in this project view", 2); }});
  fields.push_back({"Octave (this track)", [this] { return std::to_string(mark_octave_); },
      [this](int step, bool) { mark_octave_ = std::clamp(mark_octave_ + step, -1, 1); }});
  fields.push_back({"Only this time", [this] { return "T" + std::to_string(app_.track()+1) + " / split"; },
      nullptr, [this] { preview_section(EditHistory::SectionAction::Independent); }});
  fields.push_back({"Copy to end", [] { return std::string("All tracks"); }, nullptr,
      [this] { preview_section(EditHistory::SectionAction::Copy); }});
  fields.push_back({"Move to bar", [this] { return std::to_string(mark_to_+1); },
      [this, limit](int step, bool coarse) {
        mark_to_ = std::clamp(mark_to_ + step*(coarse ? 8 : 1), 0, limit-1);
      }, [this, cursor] { mark_to_ = cursor; }});
  fields.push_back({"Move section", [] { return std::string("All tracks"); }, nullptr,
      [this] { preview_section(EditHistory::SectionAction::Move); }});
  fields.push_back({"Clear mark", [] { return std::string("View only"); }, nullptr,
      [this] { mark_visible_ = false; app_.close_inspector(); }});
  if (!app_.project().actions.empty()) {
    fields.push_back({"Mix actions", [this, bar] {
        const auto& actions = app_.project().actions;
        const int n = int(std::count_if(actions.begin(), actions.end(), [&](const auto& a) {
          return a.start < (mark_bar_+mark_count_)*bar && a.end > mark_bar_*bar;
        }));
        return std::to_string(n) + " marked";
      }, nullptr, [this] { open_actions(); }});
  }
  app_.open_inspector("Mark bars / section", std::move(fields), "A on First resets to cursor. R1 + arrows: 8 bars.");
}

void ArrangementView::open_actions() {
  const auto& actions = app_.project().actions;
  const Tick bar = bar_ticks();
  if (mark_project_ != app_.section_project_id() || mark_meter_ != bar ||
      mark_revision_ != app_.history().revision() || !valid_actions(actions)) {
    app_.message("Reopen marked bars", 3); return;
  }
  const Tick begin = mark_bar_*bar, end = (mark_bar_+mark_count_)*bar;
  struct Draft {
    size_t first = 0, limit = 0, index = 0;
    PerformanceAction original{}, value{};
    Tick low = 0, high = 0;
    bool deleting = false;
  };
  auto draft = std::make_shared<Draft>();
  while (draft->first < actions.size() && actions[draft->first].end <= begin) ++draft->first;
  draft->limit = draft->first;
  while (draft->limit < actions.size() && actions[draft->limit].start < end) ++draft->limit;
  if (draft->first == draft->limit) { app_.message("No mix actions in marked bars", 3); return; }
  auto select = [this, draft, begin, end](size_t i) {
    const auto& list = app_.project().actions;
    if (mark_revision_ != app_.history().revision() || mark_project_ != app_.section_project_id() ||
        list.size() < draft->limit) return;
    draft->index = i;
    draft->value = draft->original = list[i];
    draft->value.start = std::max(begin, list[i].start);
    draft->value.end = std::min(end, list[i].end);
    draft->low = i ? std::max(begin, list[i-1].end) : begin;
    draft->high = std::min(kMaxActionTick, i+1 < list.size() ? std::min(end, list[i+1].start) : end);
    draft->deleting = false;
  };
  select(draft->first);
  auto stamp = [bar](Tick t) { return std::to_string(t/bar+1) + ":" + std::to_string(t%bar); };
  auto commit = [this, draft, begin, end, bar](bool remove) {
    if (app_.mix_transport_busy() || app_.engine().play_start_pending() ||
        mark_project_ != app_.section_project_id() || bar != bar_ticks()) {
      app_.message("Stop and reopen the section", 3); return;
    }
    std::optional<PerformanceAction> change;
    if (!remove) {
      const auto& a = draft->value;
      if (!a.muted_groups && a.filter == PerformanceFilter::Off) {
        app_.message("No effect: use Delete slice", 3); return;
      }
      change = a;
    }
    std::string why;
    if (!app_.history().edit_action(draft->index, draft->original, begin, end, change, mark_revision_, why)) {
      app_.message(why, 3); return;
    }
    app_.close_inspector();
    app_.invalidate_all();
    app_.message(remove ? "Action slice removed / Select+B undo" : "Action edited / Select+B undo", 3);
  };
  std::vector<InspectorField> fields;
  fields.push_back({"Action", [draft] {
      return std::to_string(draft->index-draft->first+1) + " / " + std::to_string(draft->limit-draft->first);
    }, [draft,select](int d, bool coarse) {
      const auto next = size_t(std::clamp(int(draft->index) + d*(coarse?8:1), int(draft->first), int(draft->limit)-1));
      if (draft->index != next) select(next);
    }});
  fields.push_back({"Original", [draft, stamp] { return stamp(draft->original.start) + "-" + stamp(draft->original.end); }, nullptr});
  fields.push_back({"Filter", [draft] {
      const auto& a = draft->value;
      const char* name = "Off";
      switch (a.filter) {
        case PerformanceFilter::HighPass: name = "HP"; break;
        case PerformanceFilter::LowPass: name = "LP"; break;
        case PerformanceFilter::Stutter: name = "ST"; break;
        case PerformanceFilter::TapeStop: name = "TS"; break;
        case PerformanceFilter::HalfTime: name = "HT"; break;
        case PerformanceFilter::Wash: name = "WS"; break;
        default: break;
      }
      return std::string(name) + (a.releasing ? " slow" : "");
    }, [draft](int d, bool) {
      auto& a = draft->value;
      a.filter = PerformanceFilter((int(a.filter) + d + 7) % 7);
      a.releasing = false;
      draft->deleting = false;
    }});
  for (int g = 0; g < 2; ++g) {
    fields.push_back({g ? "Group B" : "Group A",
        [draft,g] { return std::string((draft->value.muted_groups & (1<<g)) ? "Mute" : "Pass"); },
        [draft,g](int, bool) { draft->value.muted_groups ^= uint8_t(1<<g); draft->deleting = false; }});
  }
  for (int mode = 0; mode < 3; ++mode) {
    fields.push_back({mode == 0 ? "Start" : mode == 1 ? "End (excl.)" : "Move",
        [draft, stamp, mode] { return stamp(mode == 1 ? draft->value.end : draft->value.start); },
        [draft, mode, bar](int d, bool coarse) {
          auto& a = draft->value;
          const Tick delta = d * (coarse ? std::max<Tick>(1, bar/16) : 1);
          if (mode == 0) a.start += std::clamp(delta, draft->low-a.start, a.end-1-a.start);
          if (mode == 1) a.end += std::clamp(delta, a.start+1-a.end, draft->high-a.end);
          if (mode == 2) {
            const Tick move = std::clamp(delta, draft->low-a.start, draft->high-a.end);
            a.start += move; a.end += move;
          }
          draft->deleting = false;
        }});
  }
  fields.push_back({"Apply slice", [draft,stamp] { return stamp(draft->value.start) + "-" + stamp(draft->value.end); },
      nullptr, [commit] { commit(false); }});
  fields.push_back({"Delete slice", [draft,stamp,begin,end] {
      if (draft->deleting) return std::string("A again to erase");
      return stamp(std::max(begin,draft->original.start)) + "-" + stamp(std::min(end,draft->original.end));
    }, nullptr, [draft,commit] { if (draft->deleting) commit(true); else draft->deleting = true; }});
  app_.open_inspector("Marked mix actions", std::move(fields),
                      "Bar:tick. R1: 1/16 bar. Switching action discards edits. B cancels.");
}

void ArrangementView::preview_section(EditHistory::SectionAction action) {
  using Action = EditHistory::SectionAction;
  const auto& p = app_.project();
  const int track = app_.track();
  if (app_.mix_transport_busy() || mark_revision_ != app_.history().revision() ||
      mark_project_ != app_.section_project_id() || mark_meter_ != bar_ticks()) {
    app_.message("Project changed: reopen sections", 3); return;
  }
  const Tick bar = bar_ticks();
  const Tick begin = mark_bar_ * bar, end = (mark_bar_ + mark_count_) * bar;
  const int target = action == Action::Independent ? mark_bar_ :
      action == Action::Move ? mark_to_ : int((int64_t(std::max(p.song_end(), end)) + bar - 1) / bar);
  if (target > INT32_MAX / bar - mark_count_) { app_.message("Section exceeds timeline", 3); return; }
  std::vector<InspectorField> preview;
  auto range = [this](int b) { return std::to_string(b+1) + "-" + std::to_string(b+mark_count_); };
  const auto from = range(mark_bar_), to = range(target);
  const auto label = action == Action::Independent ? "Make independent" :
      action == Action::Move ? "Move all tracks" : "Copy all tracks";
  preview.push_back({"From", [from] { return from; }, nullptr});
  preview.push_back({"To", [to] { return to; }, nullptr});
  int parts = 0;
  for (int i = 0; i < int(p.tracks.size()); ++i) {
    if (action == Action::Independent && i != track) continue;
    for (const auto& pl : p.tracks[i].arrangement) {
      const int64_t edge = int64_t(pl.start)+pl.length;
      if (edge <= begin || pl.start >= end) continue;
      ++parts;
      if (parts > 4096) { app_.message("Choose fewer bars", 3); return; }
      if (pl.start >= begin && edge <= end) continue;
      const std::string info = "T" + std::to_string(i+1) + " clip " + std::to_string(pl.clip_id);
      const std::string bars = std::to_string(pl.start/bar+1) + "-" + std::to_string((edge+bar-1)/bar);
      preview.push_back({info, [bars] { return "Slice " + bars; }, nullptr});
    }
  }
  int gestures = 0, cuts = 0;
  for (const auto& a : p.actions) {
    if (a.start >= end || a.end <= begin) continue;
    ++gestures;
    if (a.start < begin || a.end > end) ++cuts;
  }
  if (gestures) preview.push_back({"Mix actions", [gestures,cuts,action] {
      return std::to_string(gestures) + (action == Action::Independent ? " unchanged" :
          " / " + std::to_string(cuts) + " sliced");
    }, nullptr});
  if (!parts && (!gestures || action == Action::Independent)) {
    app_.message("No matching parts in marked bars", 3); return;
  }
  const int oct = action == Action::Independent ? mark_octave_ : 0;
  const std::string summary = std::to_string(parts) + " parts" +
      (oct ? (oct > 0 ? " / +12" : " / -12") : "");
  preview.push_back({"Confirm", [summary] { return summary; }, nullptr,
    [this, action, track, begin, end, target, bar, oct] {
      if (app_.mix_transport_busy() || app_.engine().play_start_pending() ||
          mark_project_ != app_.section_project_id() || bar != bar_ticks()) {
        app_.message("Stop and reopen the section", 3); return;
      }
      std::string why;
      if (!app_.history().edit_section(action, track, begin, end, target*bar, oct, mark_revision_, why)) {
        app_.message(why, 4); return;
      }
      app_.close_inspector();
      cursor_bar_ = mark_bar_ = target;
      mark_revision_ = app_.history().revision();
      mark_octave_ = 0;
      edge_bar_ = -1;
      clamp_scroll(layout());
      follow_cursor();
      app_.invalidate_all();
      app_.message("Section edited / Select+B undo", 3);
    }});
  app_.open_inspector(label, std::move(preview), "Only marked bars. Source clips stay intact. B: cancel.");
}

void ArrangementView::handle_input() {
  const InputTracker& in = app_.input();
  Project& p = app_.project();
  EditHistory& h = app_.history();
  const int track = app_.track();
  const Layout l = layout();
  bool moved = false;

  if (in.raw() == (kL | kX) && in.pressed(kX)) {
    open_section();
    return;
  }
  // L/R held: zoom and page.
  if (in.held(kL) || in.held(kR)) {
    if (!in.held(kA) && !in.held(kB)) {
      if (in.pressed_or_repeat(kLeft)) bars_per_cell_ = std::min(4, bars_per_cell_ * 2);
      if (in.pressed_or_repeat(kRight)) bars_per_cell_ = std::max(1, bars_per_cell_ / 2);
      const int page = std::max(1, l.grid.h / l.row_h);
      if (in.pressed_or_repeat(kUp)) app_.set_track(track - page);
      if (in.pressed_or_repeat(kDown)) app_.set_track(track + page);
      if (in.pressed_or_repeat(kLeft | kRight | kUp | kDown)) {
        clamp_scroll(layout());
        app_.invalidate_all();
      }
      return;
    }
  }

  const int pi = cursor_bar_ >= 0 ? placement_at(track, cursor_bar_) : -1;
  std::vector<Placement> arr = p.tracks[size_t(track)].arrangement;
  if (!in.held(kA) && !in.held(kB)) edge_bar_ = -1;
  auto last_bar = [this](const Placement& pl) { return int((pl.start + pl.length - 1) / bar_ticks()); };

  // A: create or select; held: resize (or change engine on the header).
  if (in.pressed(kA)) {
    a_used_ = false;
    a_clip_ = 0;
    h.begin_gesture();
    if (cursor_bar_ >= 0 && pi < 0) {
      h.add_clip(track, bar_ticks(), cursor_bar_ * bar_ticks());
      app_.message("New clip");
    }
  }
  if (in.held(kA)) {
    int step = in.pressed_or_repeat(kRight) ? 1 : in.pressed_or_repeat(kLeft) ? -1 : 0;
    if (step && cursor_bar_ < 0) {
      app_.step_sound(track, step);
      a_used_ = true;
    }
    if (pi >= 0 && a_clip_ == 0) {  // the hold's first moment on a clip: how it was
      const Placement& pl = arr[size_t(pi)];
      if (const Clip* c = p.find_clip(pl.clip_id)) {
        a_clip_ = c->id;
        a_loop_ = c->length;
        a_length_ = pl.length;
        a_offset_ = pl.offset;
      }
    }
    bool changed = false;
    if (step && pi >= 0) {
      Placement& pl = arr[size_t(pi)];
      Tick len = std::max(bar_ticks(), pl.length + step * bar_ticks());
      // Don't run into the next clip.
      for (const Placement& o : arr)
        if (o.start > pl.start) len = std::min(len, o.start - pl.start);
      pl.length = len;
      h.set_arrangement(track, arr);
      changed = true;
      edge_bar_ = last_bar(pl);
      moved = true;
    }
    if ((in.pressed(kY) || in.released(kY)) && pi >= 0) changed = true;
    if (changed && a_clip_) {
      // The loop: with Y held, as it was, so a longer clip repeats it; without, grown to what the
      // clip plays when it's longer than it was and wasn't repeating (see grow_loop()).
      const Tick plays = a_offset_ + arr[size_t(pi)].length;
      const bool repeated = a_offset_ + a_length_ > a_loop_;
      const Tick loop = in.held(kY) || repeated ? a_loop_ : std::max(a_loop_, plays);
      if (const Clip* c = p.find_clip(a_clip_); c && c->length != loop) {
        Clip copy = *c;
        copy.length = loop;
        h.change_clip(copy);
      }
      a_used_ = true;
    }
  }
  if (in.released(kA)) h.end_gesture();

  // B: delete; held: move along the track.
  if (in.pressed(kB)) {
    b_used_ = false;
    h.begin_gesture();
  }
  if (in.held(kB) && pi >= 0) {
    int step = in.pressed_or_repeat(kRight) ? 1 : in.pressed_or_repeat(kLeft) ? -1 : 0;
    if (step) {
      Placement moved_pl = arr[size_t(pi)];
      Tick start = moved_pl.start + step * bar_ticks();
      bool clear = start >= 0;
      for (size_t i = 0; i < arr.size() && clear; ++i)
        if (int(i) != pi && start < arr[i].start + arr[i].length && arr[i].start < start + moved_pl.length)
          clear = false;
      if (clear) {
        arr[size_t(pi)].start = start;
        h.set_arrangement(track, arr);
        cursor_bar_ += step;
        moved = true;
      }
      // The end it's moving towards in view.
      edge_bar_ = step > 0 ? last_bar(arr[size_t(pi)]) : int(arr[size_t(pi)].start / bar_ticks());
      b_used_ = true;
    }
  }
  if (in.released(kB)) {
    if (!b_used_ && pi >= 0) remove(track, pi);
    h.end_gesture();
  }

  // Y: duplicate after the clip (the copy plays the same clip). With A held, see above.
  if (in.pressed(kY) && pi >= 0 && !in.held(kA)) moved = duplicate(track, pi);

  // X: open the clip in the roll; the track's settings (on its header); the project's.
  if (in.pressed(kX)) {
    if (pi >= 0) {
      app_.open(track, arr[size_t(pi)]);
      app_.show(App::View::PianoRoll);
    } else if (cursor_bar_ < 0) {
      open_track_settings(track);
    } else {
      app_.open_main_menu();
    }
    return;
  }

  // Plain d-pad: move.
  if (!in.held(kA) && !in.held(kB)) {
    // Left and Right step a clip at a time, and an empty bar at a time between clips: whatever is
    // done on a clip is done to all of it, so the cursor never sits part way along one.
    auto bars_of = [&](int t, int bar, int& first, int& end) {
      const int i = bar >= 0 ? placement_at(t, bar) : -1;
      if (i < 0) return false;
      const Placement& pl = p.tracks[size_t(t)].arrangement[size_t(i)];
      first = int(pl.start / bar_ticks());
      end = int((pl.start + pl.length + bar_ticks() - 1) / bar_ticks());  // the first bar after it
      return true;
    };
    int first = 0, end = 0;
    if (in.pressed_or_repeat(kLeft)) {
      cursor_bar_ = bars_of(track, cursor_bar_, first, end) ? first - 1 : cursor_bar_ - 1;
      if (bars_of(track, cursor_bar_, first, end)) cursor_bar_ = first;  // onto the clip before
      cursor_bar_ = std::max(-1, cursor_bar_);
      moved = true;
    }
    if (in.pressed_or_repeat(kRight)) {
      cursor_bar_ = bars_of(track, cursor_bar_, first, end) ? end : cursor_bar_ + 1;
      moved = true;
    }
    if (in.pressed_or_repeat(kUp)) app_.set_track(track - 1), moved = true;
    if (in.pressed_or_repeat(kDown)) app_.set_track(track + 1), moved = true;
  }
  if (moved || in.pressed(~0u)) {
    follow_cursor();
    clamp_scroll(layout());
    app_.invalidate(app_.content_rect());
  }
}

void ArrangementView::follow_cursor() {
  // The roll follows the clip under the arrangement cursor.
  const int t = app_.track();
  const int cur = cursor_bar_ >= 0 ? placement_at(t, cursor_bar_) : -1;
  if (cur < 0) return;
  const Placement& pl = app_.project().tracks[size_t(t)].arrangement[size_t(cur)];
  if (!(app_.open_placement() && *app_.open_placement() == pl)) app_.open(t, pl);
}

bool ArrangementView::duplicate(int track, int pi) {
  std::vector<Placement> arr = app_.project().tracks[size_t(track)].arrangement;
  Placement copy = arr[size_t(pi)];
  copy.start += copy.length;
  for (const Placement& o : arr)
    if (copy.start < o.start + o.length && o.start < copy.start + copy.length) {
      app_.message("No room after this clip");
      return false;
    }
  arr.push_back(copy);
  app_.history().set_arrangement(track, arr);
  cursor_bar_ = int(copy.start / bar_ticks());
  app_.message("Duplicated (linked)");
  return true;
}

void ArrangementView::remove(int track, int pi) {
  std::vector<Placement> arr = app_.project().tracks[size_t(track)].arrangement;
  arr.erase(arr.begin() + pi);
  app_.history().set_arrangement(track, arr);
  app_.message("Clip removed");
}

void ArrangementView::drag_to(const Layout& l, int x) {
  EditHistory& h = app_.history();
  const Rect content = app_.content_rect();
  if (drag_track_ < 0 || drag_track_ >= int(app_.project().tracks.size())) return;
  // Whole bars from where it was taken hold of, counting the bars the view has scrolled since.
  const int bars = int(std::floor(float(x - drag_x0_) / l.bar_w + 0.5f)) + scroll_bar_ - drag_scroll0_;
  std::vector<Placement> arr = app_.project().tracks[size_t(drag_track_)].arrangement;
  auto it = std::find_if(arr.begin(), arr.end(), [&](const Placement& p) { return p.start == drag_start_; });
  if (it == arr.end()) return;
  if (drag_ == Drag::Resize) {
    Tick len = std::max(bar_ticks(), orig_length_ + bars * bar_ticks());
    for (const Placement& o : arr)
      if (o.start > it->start) len = std::min(len, o.start - it->start);
    if (len == it->length) return;
    const Tick old = it->length;
    it->length = len;
    h.set_arrangement(drag_track_, arr);
    grow_loop(h, app_.project(), *it, old);
  } else {
    const Tick start = std::max<Tick>(0, orig_start_ + bars * bar_ticks());
    if (start == it->start) return;
    for (const Placement& o : arr)
      if (&o != &*it && start < o.start + o.length && o.start < start + it->length) return;  // no room
    cursor_bar_ += int((start - it->start) / bar_ticks());
    it->start = drag_start_ = start;
    h.set_arrangement(drag_track_, arr);
  }
  follow_cursor();
  app_.invalidate(content);
}

void ArrangementView::tick() {
  const Layout l = layout();
  // A clip dragged to (or past) either side of the bars: the view scrolls a bar at a time while it's
  // held there, and the clip goes with it.
  if (drag_ == Drag::Move || drag_ == Drag::Resize) {
    const int zone = std::max(int(app_.u(12)), l.bar_w / 3);
    const int dir = drag_x_ >= l.grid.right() - zone ? 1 : drag_x_ < l.grid.x + zone && scroll_bar_ > 0 ? -1 : 0;
    const uint64_t now = app_.platform().micros();
    if (!dir) {
      edge_scroll_us_ = now;
    } else if (now - edge_scroll_us_ >= 150000) {
      edge_scroll_us_ = now;
      scroll_bar_ = std::max(0, std::min(9999, scroll_bar_ + dir));
      app_.invalidate(app_.content_rect());
      drag_to(l, drag_x_);
    }
  }
  int x = -1;
  if (app_.engine().playing()) x = bar_x(l, double(app_.engine().position()) / bar_ticks());
  if (x != last_playhead_x_) {
    const int w = int(app_.u(6)) + 2;  // the line, and the marker in the ruler (5 points each side)
    if (last_playhead_x_ >= 0) app_.invalidate(Rect{last_playhead_x_ - w, l.ruler.y, 2 * w + 1, l.ruler.h + l.grid.h});
    if (x >= 0) app_.invalidate(Rect{x - w, l.ruler.y, 2 * w + 1, l.ruler.h + l.grid.h});
    last_playhead_x_ = x;
  }
}

std::vector<Hint> ArrangementView::hints() const {
  const InputTracker& in = app_.input();
  if (in.held(kA)) {
    if (cursor_bar_ < 0) return {{"Left/Right", "engine"}};
    if (in.held(kY)) return {{"Left/Right", "repeat"}};
    return {{"Left/Right", "length"}, {"Y", "repeat"}};
  }
  if (in.held(kB)) return {{"Left/Right", "move clip"}, {"release", "delete"}};
  if (in.held(kL)) return {{"X", "sections"}, {"Left/Right", "zoom"}, {"Up/Down", "page"}, {"Start", "from cursor"}};
  if (in.held(kR)) return {{"Left/Right", "zoom"}, {"Up/Down", "page"}, {"Start", "from cursor"}};
  if (cursor_bar_ < 0) return {{"A+Left/Right", "engine"}, {"X", "track settings"}};
  if (placement_at(app_.track(), cursor_bar_) < 0) return {{"A", "new clip"}, {"X", "menu"}, {"Start", "play"}};
  return {{"A", "select"}, {"B", "delete"}, {"Y", "duplicate"}, {"X", "open"}, {"Start", "play"}};
}

void ArrangementView::draw(Canvas& c) {
  const Theme& th = app_.theme();
  const Project& p = app_.project();
  const Layout l = layout();
  const Rect content = app_.content_rect();
  const Font& name_f = Font::get(FontFace::CondensedBold, app_.u(kNameSize));
  const Font& small = Font::get(FontFace::CondensedSemiBold, app_.u(kSmallSize));
  const Font& ruler_f = Font::get(FontFace::CondensedBold, app_.u(kRulerText));
  const float sp = app_.u(kCapsSpacing);
  const int line = std::max(1, int(app_.u(1)));
  const int ntracks = int(p.tracks.size());

  // Ruler, and the corner above the headers (a sheet like them).
  c.fill(Rect{content.x, content.y, l.headers.w, l.ruler.h}, th.panel);
  c.text(ruler_f, content.x + app_.u(10), ruler_f.baseline_in(l.ruler.y, l.ruler.h), "ARRANGE", th.text_secondary,
         app_.u(0.6f));
  c.fill(l.ruler, th.header);
  if (mark_visible_ && mark_project_ == app_.section_project_id() && mark_meter_ == bar_ticks()) {
    const int x = std::max(l.ruler.x, bar_x(l, mark_bar_));
    const int right = std::min(l.ruler.right(), bar_x(l, mark_bar_ + mark_count_));
    if (right > x) c.fill(Rect{x, l.ruler.y, right-x, int(app_.u(3))}, th.cursor);
  }
  const int base = ruler_f.baseline_in(l.ruler.y, l.ruler.h);
  const int label_every = bars_per_cell_ >= 4 ? 4 : bars_per_cell_ >= 2 ? 2 : 1;
  for (int bar = scroll_bar_; bar_x(l, bar) < l.ruler.right(); ++bar) {
    int x = bar_x(l, bar);
    if (bar % label_every) continue;
    c.vline(x, l.ruler.y + int(app_.u(6)), l.ruler.bottom(), th.grid_bar);
    c.text(ruler_f, x + app_.u(4), base, std::to_string(bar + 1).c_str(), th.text);
  }
  // Filter and Group A/B activity sit on the time ruler, not any one track.
  for (const auto& a : p.actions) {
    const int left = bar_x(l, double(a.start)/bar_ticks());
    if (left >= l.ruler.right()) break;
    const int right = std::max(left+1, bar_x(l, double(a.end)/bar_ticks()));
    const int x = std::max(left, l.ruler.x), width = std::min(right, l.ruler.right()) - x;
    if (width <= 0) continue;
    const int bottom = l.ruler.bottom() - line;
    if (a.filter != PerformanceFilter::Off)
      c.fill(Rect{x, bottom-3*line, width, line}, th.cursor);
    if (a.muted_groups & 1) c.fill(Rect{x, bottom-2*line, width, line}, th.track_fill(1));
    if (a.muted_groups & 2) c.fill(Rect{x, bottom-line, width, line}, th.track_fill(2));
  }
  c.fill(Rect{content.x, l.ruler.bottom() - line, content.w, line}, th.text);

  // Rows.
  const Tick loop_end = std::max(bar_ticks(), p.song_end());
  for (int row = 0; ; ++row) {
    const int t = top_track_ + row;
    const int y = l.grid.y + row * l.row_h;
    if (y >= l.grid.bottom()) break;
    Rect header{l.headers.x, y, l.headers.w, l.row_h};
    Rect lane{l.grid.x, y, l.grid.w, l.row_h};
    if (t >= ntracks) {
      c.fill(Rect{l.headers.x, y, l.headers.w, l.grid.bottom() - y}, th.panel);
      c.fill(Rect{l.grid.x, y, l.grid.w, l.grid.bottom() - y}, th.background);
      break;
    }
    const Track& tr = p.tracks[size_t(t)];
    const Color col = app_.track_colour(t);

    // Header: colour swatch, number, name, engine, mute/solo.
    c.fill(header, t == app_.track() ? th.chip : th.panel);
    const int sw = int(app_.u(9));
    c.fill(Rect{header.x + int(app_.u(8)), y + int(app_.u(10)), sw, sw}, col);
    char num[8];
    std::snprintf(num, sizeof num, "%02d", t + 1);
    c.text(small, header.x + app_.u(22), y + int(app_.u(19)), num, th.text_secondary);
    std::string name = caps(tr.name);
    const char* badge = tr.solo ? "S" : tr.mute ? "M" : "";
    const float name_x = header.x + app_.u(38);
    const float name_room = header.right() - app_.u(8) - name_x - (badge[0] ? name_f.measure(badge) + app_.u(6) : 0);
    while (name.size() > 1 && name_f.measure(name.c_str()) > name_room) name.pop_back();
    const int nb = y + int(app_.u(kNameBaseline));
    c.text(name_f, name_x, nb, name.c_str(), tr.mute ? th.text_secondary : th.text);
    if (badge[0]) c.text(name_f, header.right() - app_.u(8) - name_f.measure(badge), nb, badge, tr.solo ? th.cursor : th.text_secondary);
    std::string engine = caps(App::sound_name(tr));
    while (engine.size() > 1 && small.measure(engine.c_str(), sp) > header.right() - app_.u(6) - name_x) engine.pop_back();
    c.text(small, name_x, y + int(app_.u(kEngineBaseline)), engine.c_str(), th.text_secondary, sp);
    c.hline(header.x, header.right(), y + l.row_h - 1, th.divider);

    // Lane: bar lines, stronger every four bars, and beat lines when the bars are wide.
    c.fill(lane, th.row_white);
    for (int bar = scroll_bar_; bar_x(l, bar) < lane.right(); ++bar) {
      const int x = bar_x(l, bar);
      if (bars_per_cell_ == 1)
        for (int q = 1; q < 4; ++q) c.vline(x + l.bar_w * q / 4, y, y + l.row_h, th.grid_step);
      if (bars_per_cell_ == 1 || bar % 4 == 0) c.vline(x, y, y + l.row_h, bar % 4 == 0 ? th.grid_bar : th.grid_beat);
    }
    c.hline(lane.x, lane.right(), y + l.row_h - 1, th.grid_step);

    // Clips, cut off at the lane's edges when they start before the scrolled view: a pale fill of
    // the track's colour, the notes in a deep shade of it.
    const Color fill = th.track_fill(int(tr.colour)), ink = th.track_ink(int(tr.colour));
    const Rect saved_clip = c.clip();
    c.set_clip(saved_clip.intersect(lane));
    for (const Placement& pl : tr.arrangement) {
      int x0 = bar_x(l, double(pl.start) / bar_ticks()), x1 = bar_x(l, double(pl.start + pl.length) / bar_ticks());
      if (x1 < lane.x || x0 > lane.right()) continue;
      Rect block{x0 + 1, y + int(app_.u(4)), x1 - x0 - 2, l.row_h - int(app_.u(8))};
      c.fill(block, fill);
      const Clip* clip = p.find_clip(pl.clip_id);
      if (clip && clip->length > 0) {
        // A miniature of the notes, the clip repeating across the placement.
        int lo = 127, hi = 0;
        for (const Note& n : clip->notes) lo = std::min(lo, int(n.pitch)), hi = std::max(hi, int(n.pitch));
        const Rect inner = block.inset(int(app_.u(5)));
        const double px_per_tick = double(block.w) / pl.length;
        for (Tick rep = -pl.offset; rep < pl.length; rep += clip->length)
          for (const Note& n : clip->notes) {
            Tick s = rep + n.start;
            if (s < 0 || s >= pl.length) continue;
            int nx = block.x + int(s * px_per_tick);
            int nw = std::max(1, int(std::min<Tick>(n.length, pl.length - s) * px_per_tick) - 1);
            int ny = hi == lo ? inner.y + inner.h / 2
                              : inner.bottom() - 1 - (n.pitch - lo) * (inner.h - 2) / std::max(1, hi - lo);
            c.fill(Rect{nx, ny, nw, std::max(1, int(app_.u(2.5f)))}, ink);
          }
        // Clips placed more than once are linked: editing one changes all.
        int uses = 0;
        for (const Track& ot : p.tracks)
          for (const Placement& op : ot.arrangement) uses += op.clip_id == pl.clip_id;
        if (uses > 1 && block.w > app_.u(24)) {
          char b[8];
          std::snprintf(b, sizeof b, "x%d", uses);
          c.text(small, block.right() - small.measure(b) - app_.u(4), block.y + small.cap_height() + int(app_.u(3)), b, ink);
        }
      }
    }
    c.set_clip(saved_clip);
  }
  // Song end marker.
  int ex = bar_x(l, double(loop_end) / bar_ticks());
  if (ex > l.grid.x && ex < l.grid.right()) c.vline(ex, l.grid.y, l.grid.bottom(), th.grid_bar);

  // The headers lie on the lanes like a sheet: a soft shadow over the lanes' edge.
  c.vline(l.headers.right() - 1, content.y, l.headers.bottom(), th.grid_bar);
  draw_shadow(c, l.headers.right(), l.grid.y, l.grid.h, int(app_.u(6)), false, th.shadow_strength * 3 / 4);

  // Cursor: viewfinder corners around the clip, the empty bar or the header.
  const int crow = app_.track() - top_track_;
  if (crow >= 0 && l.grid.y + crow * l.row_h < l.grid.bottom()) {
    const int y = l.grid.y + crow * l.row_h;
    Rect cur = cursor_bar_ < 0 ? Rect{l.headers.x + int(app_.u(4)), y + int(app_.u(4)), l.headers.w - int(app_.u(8)),
                                      l.row_h - int(app_.u(8))}
                               : Rect{bar_x(l, cursor_bar_) + 1, y + int(app_.u(4)), l.bar_w - 2, l.row_h - int(app_.u(8))};
    const int pi = cursor_bar_ >= 0 ? placement_at(app_.track(), cursor_bar_) : -1;
    if (pi >= 0) {
      const Placement& pl = p.tracks[size_t(app_.track())].arrangement[size_t(pi)];
      int x0 = bar_x(l, double(pl.start) / bar_ticks()), x1 = bar_x(l, double(pl.start + pl.length) / bar_ticks());
      cur = Rect{x0 + 1, cur.y, x1 - x0 - 2, cur.h};
    }
    // The corners stand off above and below, but not sideways: the next clip along is only a pixel
    // or two away, and they'd reach into it.
    if (cursor_bar_ >= 0) {
      const int off = std::min(int(3 * app_.u(1)), std::max(0, (cur.w - 2) / 2));
      cur = Rect{cur.x + off, cur.y, cur.w - 2 * off, cur.h};
    }
    // A clip that starts before the view: its corners stop at the grid's edge.
    const Rect saved_clip = c.clip();
    if (cursor_bar_ >= 0) c.set_clip(saved_clip.intersect(Rect{l.grid.x, content.y, l.grid.w, content.h}));
    draw_brackets(c, cur, th.text, app_.u(1));
    c.set_clip(saved_clip);
  }

  // Playhead: an ink line with a marker in the ruler.
  if (app_.engine().playing()) {
    int x = bar_x(l, double(app_.engine().position()) / bar_ticks());
    if (x >= l.grid.x && x < l.grid.right()) {
      c.fill(Rect{x, l.ruler.y + int(app_.u(2)), line, l.ruler.h + l.grid.h - int(app_.u(2))}, th.playhead_line);
      draw_marker(c, x, l.ruler.y + int(app_.u(15)), int(app_.u(5)), th.playhead_line);
    }
  }
}

// The pointer.

int ArrangementView::track_at(const Layout& l, int y) const {
  if (y < l.grid.y || y >= l.grid.bottom()) return -1;
  const int t = top_track_ + (y - l.grid.y) / l.row_h;
  return t < int(app_.project().tracks.size()) ? t : -1;
}

int ArrangementView::bar_at(const Layout& l, int x) const {
  if (x < l.grid.x) return -1;
  return scroll_bar_ + (x - l.grid.x) / l.bar_w;
}

Rect ArrangementView::bar_rect(int track, int bar) const {
  const Layout l = layout();
  const int row = track - top_track_;
  if (row < 0 || bar < scroll_bar_) return Rect{};
  return Rect{bar_x(l, bar), l.grid.y + row * l.row_h, l.bar_w, l.row_h}.intersect(l.grid);
}

Rect ArrangementView::header_rect(int track) const {
  const Layout l = layout();
  const int row = track - top_track_;
  if (row < 0) return Rect{};
  return Rect{l.headers.x, l.grid.y + row * l.row_h, l.headers.w, l.row_h}.intersect(l.headers);
}

void ArrangementView::scroll_by(const Layout& l, float tracks, float bars) {
  scroll_tracks_ += tracks;
  scroll_bars_ += bars;
  const int dt = int(scroll_tracks_), db = int(scroll_bars_);
  scroll_tracks_ -= float(dt);
  scroll_bars_ -= float(db);
  if (!dt && !db) return;
  const int visible = std::max(1, l.grid.h / l.row_h);
  const int ntracks = int(app_.project().tracks.size());
  const int top = std::max(0, std::min(std::max(0, ntracks - visible), top_track_ + dt));
  const int sb = std::max(0, std::min(9999, scroll_bar_ + db));
  if (top == top_track_ && sb == scroll_bar_) return;
  top_track_ = top;
  scroll_bar_ = sb;
  app_.invalidate(app_.content_rect());
}

void ArrangementView::open_clip_menu(int track, Tick start) {
  App& app = app_;
  // The placement starting at `start` on the track, now (the panel outlives edits): its index, or -1.
  auto find = [&app, track](Tick at) {
    const auto& arr = app.project().tracks[size_t(track)].arrangement;
    for (size_t i = 0; i < arr.size(); ++i)
      if (arr[i].start == at) return int(i);
    return -1;
  };
  const int pi = find(start);
  if (pi < 0) return;
  std::vector<InspectorField> fields;
  fields.push_back({"Open in the roll", [] { return std::string("press A"); }, nullptr, [&app, track, start, find] {
                      const int i = find(start);
                      app.close_inspector();
                      if (i < 0) return;
                      app.open(track, app.project().tracks[size_t(track)].arrangement[size_t(i)]);
                      app.show(App::View::PianoRoll);
                    }});
  fields.push_back({"Length",
                    [&app, track, start, find] {
                      const int i = find(start);
                      if (i < 0) return std::string("-");
                      const Tick len = app.project().tracks[size_t(track)].arrangement[size_t(i)].length;
                      char b[24];
                      std::snprintf(b, sizeof b, "%g bar%s", double(len) / app.project().bar_ticks(), len == app.project().bar_ticks() ? "" : "s");
                      return std::string(b);
                    },
                    [&app, track, start, find](int step, bool) {
                      const int i = find(start);
                      if (i < 0) return;
                      std::vector<Placement> arr = app.project().tracks[size_t(track)].arrangement;
                      Placement& pl = arr[size_t(i)];
                      const Tick old = pl.length;
                      Tick len = std::max(app.project().bar_ticks(), pl.length + step * app.project().bar_ticks());
                      for (const Placement& o : arr)
                        if (o.start > pl.start) len = std::min(len, o.start - pl.start);
                      pl.length = len;
                      app.history().begin_group();
                      app.history().set_arrangement(track, arr);
                      grow_loop(app.history(), app.project(), pl, old);
                      app.history().end_group();
                    }});
  // The clip's loop made as long as this placement plays it (its notes stay where they are; a longer
  // loop has empty bars at its end, a shorter one hides later notes): after shrinking a clip, or to
  // stop one repeating. Every placement of the clip plays the new loop.
  fields.push_back({"Fit loop",
                    [&app, track, start, find] {
                      const int i = find(start);
                      if (i < 0) return std::string("-");
                      const Placement& pl = app.project().tracks[size_t(track)].arrangement[size_t(i)];
                      const Clip* c = app.project().find_clip(pl.clip_id);
                      if (!c || c->length == pl.offset + pl.length) return std::string("fits");
                      return std::string("press A");
                    },
                    nullptr,
                    [&app, track, start, find] {
                      const int i = find(start);
                      if (i < 0) return;
                      const Placement& pl = app.project().tracks[size_t(track)].arrangement[size_t(i)];
                      const Clip* c = app.project().find_clip(pl.clip_id);
                      if (!c) return;
                      Clip copy = *c;
                      copy.length = pl.offset + pl.length;
                      if (copy.length != c->length) app.history().change_clip(copy);
                      char b[64];
                      std::snprintf(b, sizeof b, "Loop %g bar%s", double(copy.length) / app.project().bar_ticks(), copy.length == app.project().bar_ticks() ? "" : "s");
                      app.message(b);
                    }});
  fields.push_back({"Duplicate (linked)", [] { return std::string("press A"); }, nullptr, [this, &app, track, start, find] {
                      const int i = find(start);
                      app.close_inspector();
                      if (i >= 0 && duplicate(track, i)) follow_cursor();
                    }});
  fields.push_back({"Copy", [] { return std::string("press A"); }, nullptr, [this, &app, track, start, find] {
                      app.close_inspector();
                      app.set_track(track);
                      cursor_bar_ = int(start / bar_ticks());
                      if (const int i = find(start); i >= 0)
                        app.copy_arrangement_clip(track, app.project().tracks[size_t(track)].arrangement[size_t(i)]);
                    }});
  fields.push_back({"Delete", [] { return std::string("press A"); }, nullptr, [this, &app, track, start, find] {
                      const int i = find(start);
                      app.close_inspector();
                      if (i >= 0) remove(track, i);
                    }});
  fields.push_back({"Main menu", [] { return std::string("Project / settings"); }, nullptr,
                    [&app] { app.open_main_menu(); }});
  const Clip* clip = app.project().find_clip(app.project().tracks[size_t(track)].arrangement[size_t(pi)].clip_id);
  app.open_inspector(clip && !clip->name.empty() ? clip->name : std::string("Clip"), std::move(fields));
}

void ArrangementView::open_bar_menu(int track, int bar) {
  App& app = app_;
  std::vector<InspectorField> fields;
  fields.push_back({"New clip", [] { return std::string("press A"); }, nullptr, [this, &app, track, bar] {
                      app.close_inspector();
                      if (placement_at(track, bar) >= 0) return;
                      app.history().add_clip(track, bar_ticks(), bar * bar_ticks());
                      app.message("New clip");
                      follow_cursor();
                    }});
  if (app.clip_clipboard_full())
    fields.push_back({"Paste clip", [] { return std::string("press A"); }, nullptr, [this, &app, track, bar] {
                        app.close_inspector();
                        app.paste_arrangement_clip(track, bar * bar_ticks(), std::nullopt);
                        follow_cursor();
                      }});
  fields.push_back({"Main menu", [] { return std::string("press A"); }, nullptr, [&app] { app.open_main_menu(); }});
  char title[24];
  std::snprintf(title, sizeof title, "Bar %d", bar + 1);
  app.open_inspector(title, std::move(fields));
}

void ArrangementView::pointer(const Gesture& g) {
  const Layout l = layout();
  const Rect content = app_.content_rect();
  EditHistory& h = app_.history();
  auto end_group = [&] {
    if (pointer_group_) h.end_group();
    pointer_group_ = false;
  };
  auto begin_group = [&] {
    if (!pointer_group_) h.begin_group();
    pointer_group_ = true;
  };
  // Whether a point is on the right end of a placement (to change its length): a finger reaches
  // further, but never more than a third of the way along it.
  auto at_end = [&](const Placement& pl, int x, bool touch) {
    const int x1 = bar_x(l, double(pl.start + pl.length) / bar_ticks()), x0 = bar_x(l, double(pl.start) / bar_ticks());
    const int reach = std::min(int(app_.u(touch ? 14 : 6)), (x1 - x0) / 3);
    return x >= x1 - reach;
  };
  auto grab = [&](int track, const Placement& pl, bool end) {
    grabbed_ = true;
    grabbed_end_ = end;
    drag_track_ = track;
    drag_start_ = orig_start_ = pl.start;
    orig_length_ = pl.length;
  };

  switch (g.kind) {
    case Gesture::Press: {
      drag_ = Drag::None;
      grabbed_ = pressed_empty_ = false;
      if (!content.contains(g.x, g.y)) return;
      if (l.ruler.contains(g.x, g.y)) {  // the cursor to that bar; playback too, if playing
        if (g.button != 1) return;
        cursor_bar_ = bar_at(l, g.x);
        if (app_.engine().playing()) app_.play_from(cursor_song_position());
        follow_cursor();
        app_.invalidate(content);
        return;
      }
      const int t = track_at(l, g.y);
      if (t < 0) return;
      app_.set_track(t);
      if (l.headers.contains(g.x, g.y)) {
        cursor_bar_ = -1;
        if (g.button == 2 || g.taps == 2) open_track_settings(t);
        app_.invalidate(content);
        return;
      }
      const int bar = bar_at(l, g.x);
      cursor_bar_ = bar;
      const int pi = placement_at(t, bar);
      if (pi >= 0) {
        const Placement pl = app_.project().tracks[size_t(t)].arrangement[size_t(pi)];
        follow_cursor();
        app_.invalidate(content);
        if (g.button == 2) return open_clip_menu(t, pl.start);
        if (g.taps == 2) {
          app_.show(App::View::PianoRoll);
          return;
        }
        if (g.button == 1) grab(t, pl, at_end(pl, g.x, g.touch()));
        return;
      }
      app_.invalidate(content);
      if (g.button == 2) return open_bar_menu(t, bar);
      if (g.button != 1) return;
      // An empty bar: a clip, at once, from a mouse (a drag from here makes it longer); a finger
      // waits for its tap.
      if (g.touch()) {
        pressed_empty_ = true;
        return;
      }
      begin_group();
      h.add_clip(t, bar_ticks(), bar * bar_ticks());
      app_.message("New clip");
      follow_cursor();
      const int ni = placement_at(t, bar);
      if (ni >= 0) grab(t, app_.project().tracks[size_t(t)].arrangement[size_t(ni)], true);
      return;
    }
    case Gesture::Tap: {
      if (pressed_empty_) {
        const int t = track_at(l, g.y), bar = bar_at(l, g.x);
        if (t >= 0 && bar >= 0 && placement_at(t, bar) < 0) {
          h.add_clip(t, bar_ticks(), bar * bar_ticks());
          app_.message("New clip");
          follow_cursor();
          app_.invalidate(content);
        }
      }
      pressed_empty_ = grabbed_ = false;
      end_group();
      return;
    }
    case Gesture::LongPress: {
      // A finger's right-click: the menu of what's under it.
      pressed_empty_ = grabbed_ = false;
      if (!l.grid.contains(g.x, g.y) && !l.headers.contains(g.x, g.y)) return;
      const int t = track_at(l, g.y);
      if (t < 0) return;
      if (l.headers.contains(g.x, g.y)) return open_track_settings(t);
      const int bar = bar_at(l, g.x), pi = placement_at(t, bar);
      if (pi >= 0) return open_clip_menu(t, app_.project().tracks[size_t(t)].arrangement[size_t(pi)].start);
      return open_bar_menu(t, bar);
    }
    case Gesture::DragStart:
      pressed_empty_ = false;
      if (!content.contains(g.start_x, g.start_y)) return;
      if (grabbed_) {
        drag_ = grabbed_end_ ? Drag::Resize : Drag::Move;
        drag_x0_ = drag_x_ = g.start_x;
        drag_scroll0_ = scroll_bar_;
        edge_scroll_us_ = app_.platform().micros();
        begin_group();
      } else if (g.touch() || l.headers.contains(g.start_x, g.start_y)) {
        drag_ = Drag::Scroll;
      }
      return;
    case Gesture::Drag: {
      if (drag_ == Drag::Scroll) return scroll_by(l, -float(g.dy) / l.row_h, -float(g.dx) / l.bar_w);
      if (drag_ != Drag::Move && drag_ != Drag::Resize) return;
      drag_x_ = g.x;
      return drag_to(l, g.x);
    }
    case Gesture::DragEnd:
    case Gesture::Cancel:
      drag_ = Drag::None;
      grabbed_ = pressed_empty_ = false;
      end_group();
      app_.invalidate(content);
      return;
    case Gesture::Wheel:
      if (!content.contains(g.x, g.y)) return;
      // Away from the user: up the tracks (Shift, or a sideways wheel: back along the bars).
      if (g.shift) scroll_by(l, 0, -g.wheel_y * 2);
      else scroll_by(l, -g.wheel_y, g.wheel_x * 2);
      return;
    case Gesture::Pan:
      if (content.contains(g.x, g.y)) scroll_by(l, -float(g.dy) / l.row_h, -float(g.dx) / l.bar_w);
      return;
    case Gesture::Pinch: {
      if (!content.contains(g.x, g.y) || g.scale <= 0) return;
      // Spread: the bars wider (fewer to a cell); pinched: narrower.
      pinch_ += std::log(g.scale);
      const float step = std::log(1.5f);
      int by = 0;
      while (pinch_ >= step) pinch_ -= step, ++by;
      while (pinch_ <= -step) pinch_ += step, --by;
      const int was = bars_per_cell_;
      for (; by > 0; --by) bars_per_cell_ = std::max(1, bars_per_cell_ / 2);
      for (; by < 0; ++by) bars_per_cell_ = std::min(4, bars_per_cell_ * 2);
      if (bars_per_cell_ != was) app_.invalidate(content);
      return;
    }
  }
}

}  // namespace twill
