#include "app/MixerView.h"
#include "app/Paper.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string_view>

namespace twill {

namespace {
constexpr float kLabelW = 64, kNameH = 30, kLevelH = 118, kMinLevelH = 80, kRowH = 28;
constexpr int kRows = 6;  // under the level: pan, three sends, mute, solo
const char* const kRowNames[] = {"Level", "Pan", "Chorus", "Delay", "Reverb", "Mute", "Solo"};
const char* const kMasterRowNames[] = {"Level", "EQ low", "EQ mid", "EQ high", "", "", ""};
const char* const kMasterRowShort[] = {"Level", "Low", "Mid", "High", "", "", ""};  // narrow strips
constexpr const char* kRoutingTitle = "Group routing";
constexpr const char* kInsertTitle = "Insert effect";

const char* insert_name(InsertFxType type) {
  switch (type) {
    case InsertFxType::Empty: return "Empty";
    case InsertFxType::EQ: return "3-band EQ";
    case InsertFxType::Compressor: return "Compressor";
    case InsertFxType::BusComp: return "Bus Comp";
    case InsertFxType::Duck: return "Duck";
    case InsertFxType::LoFi: return "Lo-Fi";
    case InsertFxType::Saturator: return "Saturator";
    case InsertFxType::ModFx: return "Mod FX";
    case InsertFxType::DualFilter: return "Dual filter";
  }
  return "Invalid";
}

struct ReverbPreset { const char* name; float size, tone, lofi; };
constexpr std::array<ReverbPreset, 4> kReverbPresets{{
  {"Room", 0.32f, 0.58f, 0.f},
  {"Plate", 0.58f, 0.72f, 0.f},
  {"Hall", 0.84f, 0.48f, 0.f},
  {"Lo-Fi Clouds", 0.76f, 0.38f, 1.f},
}};

struct DelayPreset { const char* name; float time, feedback, width; };
constexpr std::array<DelayPreset, 4> kDelayPresets{{
  {"Slap", 0.125f, 0.18f, 0.35f},
  {"1/8D Ping", 0.375f, 0.38f, 1.0f},
  {"1/4 Stereo", 0.50f, 0.32f, 0.70f},
  {"Dub Tape", 0.625f, 0.58f, 0.85f},
}};

const char* duck_source_name(uint8_t mode) {
  switch (mode) {
    case 0: return "1/4 Beat";
    case 1: return "1/8 Beat";
    case 2: return "Kick";
    default: return "1/4 Beat";
  }
}

std::string format_duck_release(float v) {
  const char* label = v < 0.25f ? "Tight" : v < 0.5f ? "House" : v < 0.75f ? "Swell" : "Deep";
  char b[24];
  std::snprintf(b, sizeof b, "%s %d%%", label, int(std::round(v * 100.f)));
  return b;
}

const char* saturator_mode_name(uint8_t mode) {
  switch (mode) {
    case 0: return "Tape";
    case 1: return "Tube";
    case 2: return "Fold";
    default: return "Tape";
  }
}

const char* modfx_mode_name(uint8_t mode) {
  switch (mode) {
    case 0: return "Chorus";
    case 1: return "Phaser";
    case 2: return "Flanger";
    default: return "Chorus";
  }
}

std::string format_pct(float v) {
  char b[16];
  std::snprintf(b, sizeof b, "%d%%", int(std::round(v * 100.f)));
  return b;
}

std::string insert_summary(const InsertFxSettings& slot) {
  return std::string(insert_name(slot.type)) +
    (slot.type != InsertFxType::Empty && slot.bypass ? " (bypassed)" : "");
}

std::string mix_song_format(const Project& p) {
  if (has_insert_fx_settings(p)) return "Twill Move (inserts)";
  return has_mix_routing(p) ? ".twill v2 (Move)" : ".twill v1";
}


std::string destination_name(int id) {
  if (id == 0) return "Direct";
  if (id >= 1 && id <= kMixGroupCount) return "Group " + std::to_string(id);
  return "Invalid output";
}
}  // namespace

MixerView::Layout MixerView::layout() const {
  const Rect c = app_.content_rect();
  Layout l;
  // On a short or narrow screen (the RG28XX at 1.5x) the rows and labels give up some room so
  // every row still fits; the meters take what is left.
  const float avail_w = c.w / app_.u(1), avail_h = c.h / app_.u(1) - 4 - kNameH;
  const float label_units = std::min(kLabelW, avail_w * 0.125f);
  const float row_units = std::min(kRowH, std::max(20.0f, (avail_h - kMinLevelH) / kRows));
  const float level_units = std::min(kLevelH, avail_h - kRows * row_units);
  const int label_w = int(app_.u(label_units));
  l.labels = Rect{c.x, c.y, label_w, c.h};
  l.x0 = c.x + label_w;
  l.strip_w = (c.w - label_w) / std::max(1, strips());
  l.name_h = int(app_.u(kNameH));
  l.level_h = int(app_.u(level_units));
  l.row_h = int(app_.u(row_units));
  l.top = c.y + int(app_.u(4));
  return l;
}

Rect MixerView::strip_rect(const Layout& l, int strip) const {
  const Rect c = app_.content_rect();
  return Rect{l.x0 + strip * l.strip_w, c.y, l.strip_w, c.h};
}

ParamId MixerView::param_at(int strip, int row) const {
  if (is_master(strip)) {
    switch (row) {
      case kLevel: return kParamMasterLevel;
      case kPan: return kParamEqLow;
      case kChorus: return kParamEqMid;
      case kDelay: return kParamEqHigh;
      default: return kParamNone;
    }
  }
  switch (row) {
    case kLevel: return kParamLevel;
    case kPan: return kParamPan;
    case kChorus: return kParamSendChorus;
    case kDelay: return kParamSendDelay;
    case kReverb: return kParamSendReverb;
    default: return kParamNone;
  }
}

void MixerView::open_effects() {
  App& app = app_;
  strip_ = std::clamp(strip_, 0, strips() - 1);
  const InsertTarget target{is_master(strip_) ? InsertBus::Master : InsertBus::Track, InsertBack::Effects,
                            is_master(strip_) ? 0 : app.project().tracks[size_t(strip_)].mix_track_id, 0};
  std::vector<InspectorField> fields;
  fields.push_back({target.bus == InsertBus::Master ? "Master insert" : "Track insert", [this, target] {
                      const auto* fx = insert_settings(target);
                      return fx ? insert_summary(*fx) : insert_unavailable(target);
                    }, nullptr, [this, target] { open_insert(target); }});
  if (target.bus == InsertBus::Master)
    fields.push_back({"Capture music", [] { return std::string("pre-master"); }, nullptr, [&app] { app.open_music_capture(); }});
  fields.push_back({"Group routing", [] { return std::string("open"); }, nullptr, [this] { open_routing(); }});
  for (auto& f : fields) f.menu_group = "Routing";
  fields.push_back({"Reverb preset", [&app] {
    for (const auto& p : kReverbPresets) {
      if (std::fabs(app.project().mix.get(kParamReverbSize) - p.size) < 0.01f &&
          std::fabs(app.project().mix.get(kParamReverbTone) - p.tone) < 0.01f &&
          std::fabs(app.project().mix.get(kParamReverbLofi) - p.lofi) < 0.01f)
        return std::string(p.name);
    }
    return std::string("Custom");
  }, [&app](int step, bool) {
    int cur = -1;
    for (int i = 0; i < int(kReverbPresets.size()); ++i) {
      const auto& p = kReverbPresets[size_t(i)];
      if (std::fabs(app.project().mix.get(kParamReverbSize) - p.size) < 0.01f &&
          std::fabs(app.project().mix.get(kParamReverbTone) - p.tone) < 0.01f &&
          std::fabs(app.project().mix.get(kParamReverbLofi) - p.lofi) < 0.01f) { cur = i; break; }
    }
    const int n = int(kReverbPresets.size());
    const int next = cur < 0 ? (step >= 0 ? 0 : n - 1) : (cur + step + n) % n;
    const auto& p = kReverbPresets[size_t(next)];
    app.history().set_project_param(kParamReverbSize, p.size);
    app.history().set_project_param(kParamReverbTone, p.tone);
    app.history().set_project_param(kParamReverbLofi, p.lofi);
  }});
  fields.back().menu_group = "Sends FX";
  fields.push_back({"Delay preset", [&app] {
    for (const auto& p : kDelayPresets) {
      if (std::fabs(app.project().mix.get(kParamDelayTime) - p.time) < 0.01f &&
          std::fabs(app.project().mix.get(kParamDelayFeedback) - p.feedback) < 0.01f &&
          std::fabs(app.project().mix.get(kParamDelayWidth) - p.width) < 0.01f)
        return std::string(p.name);
    }
    return std::string("Custom");
  }, [&app](int step, bool) {
    int cur = -1;
    for (int i = 0; i < int(kDelayPresets.size()); ++i) {
      const auto& p = kDelayPresets[size_t(i)];
      if (std::fabs(app.project().mix.get(kParamDelayTime) - p.time) < 0.01f &&
          std::fabs(app.project().mix.get(kParamDelayFeedback) - p.feedback) < 0.01f &&
          std::fabs(app.project().mix.get(kParamDelayWidth) - p.width) < 0.01f) { cur = i; break; }
    }
    const int n = int(kDelayPresets.size());
    const int next = cur < 0 ? (step >= 0 ? 0 : n - 1) : (cur + step + n) % n;
    const auto& p = kDelayPresets[size_t(next)];
    app.history().set_project_param(kParamDelayTime, p.time);
    app.history().set_project_param(kParamDelayFeedback, p.feedback);
    app.history().set_project_param(kParamDelayWidth, p.width);
  }});
  fields.back().menu_group = "Sends FX";
  for (const ParamInfo& info : effect_params()) {
    const ParamId id = info.id;
    fields.push_back({info.name, [&app, id] { return format_param(id, app.project().mix.get(id)); },
                      [&app, id, &info](int step, bool coarse) {
                        const float span = info.max - info.min;
                        const float delta = id == kParamDelayTime ? 1.0f / (kDelayDivisions - 1)
                                            : info.integer             ? 1.0f
                                                                       : span * (coarse ? 0.1f : 0.02f);
                        app.history().set_project_param(id, app.project().mix.get(id) + step * delta);
                      }});
    fields.back().menu_group = id == kParamReverbSize || id == kParamReverbTone || id == kParamReverbLofi ||
                               id == kParamDelayTime || id == kParamDelayFeedback || id == kParamDelayWidth ||
                               id == kParamChorusRate || id == kParamChorusDepth ? "Sends FX" : "Output";
  }
  app.add_output_boost_field(fields);  // direct output shortcut; project settings expose the same control
  fields.back().menu_group = "Output";
  fields.push_back({"Main menu", [] { return std::string("Project / settings"); }, nullptr,
                   [&app] { app.open_main_menu(); }});
  fields.back().menu_group = "Routing"; // same near-top tab as insert controls and routing
  app.open_inspector("Effects", std::move(fields));
}

bool MixerView::routing_open() const {
  return app_.inspector_open() && app_.inspector_title() == kRoutingTitle;
}

bool MixerView::insert_open() const {
  return app_.inspector_open() && app_.inspector_title() == kInsertTitle;
}

void MixerView::forget_project() {
  if (routing_open() || insert_open()) app_.close_inspector();
  routing_track_id_ = 0;
  groups_focused_ = false;
  insert_ = {};
  bus_id_ = 1;
  bus_peaks_.fill(0);
}

int MixerView::track_for_mix_id(uint64_t id) const {
  if (!id) return -1;
  const auto& tracks = app_.project().tracks;
  int found = -1;
  for (size_t i = 0; i < tracks.size(); ++i) {
    if (tracks[i].mix_track_id != id) continue;
    if (found >= 0) return -1;  // never address an ambiguous target by its possibly stale index
    found = int(i);
  }
  return found;
}

void MixerView::select_routing_track(int index) {
  const auto& tracks = app_.project().tracks;
  const bool valid = index >= 0 && index < int(tracks.size());
  routing_track_id_ = valid ? tracks[size_t(index)].mix_track_id : 0;
  // Panel track selection is not an audition, an ARP target change or a transport command.
  if (valid) strip_ = index;
}

int MixerView::routing_track() const { return track_for_mix_id(routing_track_id_); }

void MixerView::change_destination(int step) {
  const int i = routing_track();
  if (i < 0) { app_.message("Choose a track first"); return; }
  const Track& t = app_.project().tracks[size_t(i)];
  if (!track_supports_mix_group(t)) {
    app_.message(t.instrument == InstrumentType::MidiOut ? "MIDI Out uses its MIDI port" : "Plugin output is Direct only");
    return;
  }
  if (t.mix_group > kMixGroupCount) { app_.message("Invalid output; edit rejected"); return; }
  if (app_.mix_transport_busy()) { app_.message("Stop playback and disarm recording to change the output", 3); return; }
  if (i >= app_.platform().max_tracks()) { app_.message("This track is not played on this device"); return; }
  const int id = std::clamp(int(t.mix_group) + step, 0, kMixGroupCount);
  if (id == t.mix_group) return;
  if (!app_.history().set_track_mix_group(i, id)) { app_.message("Output edit rejected"); return; }
  if (id) bus_id_ = id;
}

void MixerView::change_bus(BusControl control, int step, bool coarse, bool toggle) {
  const auto& before = app_.project().mix_groups[size_t(bus_id_ - 1)];
  auto next = before;
  // Both are in linear percent. Integer step arithmetic makes unity and centre reachable
  // without drift; the displayed value always describes the model, not a second UI copy.
  const int delta = (coarse ? 10 : 1) * step;
  switch (control) {
    case BusControl::Level:
      next.level = std::clamp(int(std::lround(before.level * 100)) + delta, 0,
                              int(kMixGroupMaxLevel * 100)) / 100.0f; break;
    case BusControl::Pan:
      next.pan = std::clamp(int(std::lround(before.pan * 100)) + delta, -100, 100) / 100.0f; break;
    case BusControl::Mute: next.mute = toggle ? !before.mute : step > 0; break;
    case BusControl::Solo: next.solo = toggle ? !before.solo : step > 0; break;
  }
  if (next == before) return;
  if (!app_.history().set_mix_group(bus_id_, next)) { app_.message("Group edit rejected"); return; }
}

void MixerView::open_routing(bool return_to_insert) {
  if (!return_to_insert) {
    strip_ = std::clamp(strip_, 0, strips() - 1);
    select_routing_track(is_master(strip_) ? -1 : strip_);
    const int i = routing_track();
    if (i >= 0) {
      const int id = app_.project().tracks[size_t(i)].mix_group;
      if (id > 0 && id <= kMixGroupCount) bus_id_ = id;
    }
  }
  // Discard peaks from before the inspector was opened (including a different song).
  for (int bus = 0; bus < kMixGroupCount; ++bus) app_.engine().take_group_peak(bus);
  bus_peaks_.fill(0);
  mix_redraw_us_ = app_.platform().micros();
  std::vector<InspectorField> f;
  f.push_back({"Track", [this] {
      const int i = routing_track();
      return i < 0 ? std::string("Choose track") : std::to_string(i + 1) + " " + app_.project().tracks[size_t(i)].name;
    }, [this](int step, bool) {
      const int n = int(app_.project().tracks.size()), i = routing_track();
      if (n > 0) select_routing_track(i < 0 ? (step > 0 ? 0 : n - 1) : (i + step + n) % n);
    }});
  f.push_back({"Output", [this] {
      const int i = routing_track();
      if (i < 0) return std::string("Select track");
      const Track& t = app_.project().tracks[size_t(i)];
      if (t.mix_group && (t.mix_group > kMixGroupCount || !track_supports_mix_group(t))) return std::string("Invalid output");
      if (!track_supports_mix_group(t)) return std::string(t.instrument == InstrumentType::MidiOut ? "MIDI port" : "Direct only");
      return destination_name(t.mix_group);
    }, [this](int step, bool) { change_destination(step); }});
  f.push_back({"Engine", [this] {
      return std::string(routing_track() >= app_.platform().max_tracks() ? "Track not played here" : app_.mix_snapshot_status());
    }, nullptr});
  f.push_back({"GROUP BUS", nullptr, nullptr, nullptr, true});
  f.push_back({"Edit bus", [this] { return destination_name(bus_id_); },
    [this](int step, bool) { bus_id_ = std::clamp(bus_id_ + step, 1, kMixGroupCount); }});
  const int insert_row = int(f.size());
  f.push_back({"Bus insert", [this] {
      return insert_summary(app_.project().group_inserts[size_t(bus_id_ - 1)]);
    }, nullptr, [this] { open_insert({InsertBus::Group, InsertBack::Groups, 0, bus_id_}); }});
  f.push_back({"Members", [this] {
      const auto& tracks = app_.project().tracks;
      return std::to_string(std::count_if(tracks.begin(), tracks.end(), [this](const Track& t) {
        return t.mix_group == bus_id_;
      }));
    }, nullptr});
  f.push_back({"Level", [this] {
      return std::to_string(std::lround(app_.project().mix_groups[size_t(bus_id_ - 1)].level * 100)) + "%";
    }, [this](int step, bool coarse) { change_bus(BusControl::Level, step, coarse); }});
  f.push_back({"Balance", [this] {
      const int v = int(std::lround(app_.project().mix_groups[size_t(bus_id_ - 1)].pan * 100));
      return !v ? std::string("Centre") : std::string(v < 0 ? "L " : "R ") + std::to_string(std::abs(v));
    }, [this](int step, bool coarse) { change_bus(BusControl::Pan, step, coarse); }});
  for (BusControl control : {BusControl::Mute, BusControl::Solo}) {
    f.push_back({control == BusControl::Mute ? "Mute" : "Solo", [this, control] {
        const auto& g = app_.project().mix_groups[size_t(bus_id_ - 1)];
        return std::string((control == BusControl::Mute ? g.mute : g.solo) ? "On" : "Off");
      }, [this, control](int step, bool) { change_bus(control, step, false); },
      [this, control] { change_bus(control, 0, false, true); }});
  }
  f.push_back({"Dry peak", [this] {
      if (!app_.audio_ok()) return std::string("Unavailable");
      const float peak = bus_peaks_[size_t(bus_id_ - 1)];
      if (!(peak > 0)) return std::string("-inf dBFS");
      char text[32];
      std::snprintf(text, sizeof text, "%+.1f dBFS", 20.0f * std::log10(peak));
      return std::string(text);
    }, nullptr});
  f.push_back({"Song format", [this] { return mix_song_format(app_.project()); }, nullptr});
  app_.open_inspector(kRoutingTitle, std::move(f));
  if (return_to_insert) app_.select_inspector_row(insert_row);
}

const InsertFxSettings* MixerView::insert_settings(InsertTarget target) const {
  const Project& p = app_.project();
  switch (target.bus) {
    case InsertBus::Master: return &p.master_insert;
    case InsertBus::Group:
      return target.group >= 1 && target.group <= kMixGroupCount ? &p.group_inserts[size_t(target.group - 1)] : nullptr;
    case InsertBus::Track: {
      const int i = track_for_mix_id(target.track);
      if (i < 0 || i >= app_.platform().max_tracks()) return nullptr;
      const Track& t = p.tracks[size_t(i)];
      return track_supports_insert_fx(t) ? &t.insert_fx : nullptr;
    }
  }
  return nullptr;
}

std::string MixerView::insert_unavailable(InsertTarget target) const {
  if (target.bus != InsertBus::Track) return "Unavailable";
  const int i = track_for_mix_id(target.track);
  if (i < 0) return "Track unavailable";
  if (i >= app_.platform().max_tracks()) return "Track not played here";
  return app_.project().tracks[size_t(i)].instrument == InstrumentType::MidiOut ? "MIDI Out only" : "Plugin track";
}

std::string MixerView::insert_value(InsertControl control) const {
  const auto* fx = insert_settings(insert_);
  if (!fx) return insert_unavailable(insert_);
  char b[24];
  float db = 0;
  switch (control) {
    case InsertControl::Type: return insert_name(fx->type);
    case InsertControl::Bypass: return fx->bypass ? "On" : "Off";
    case InsertControl::Low: db = fx->low_db; break;
    case InsertControl::Mid: db = fx->mid_db; break;
    case InsertControl::High: db = fx->high_db; break;
    case InsertControl::Threshold: db = fx->threshold_db; break;
    case InsertControl::Ratio:
      std::snprintf(b, sizeof b, "%.1f : 1", fx->ratio);
      return b;
    case InsertControl::BusComp:
      std::snprintf(b, sizeof b, "%u%%", unsigned(fx->bus_comp));
      return b;
    case InsertControl::BusAttack:
      if (fx->bus_attack >= kBusAttackMs.size()) return "Invalid";
      std::snprintf(b, sizeof b, "%g ms", double(kBusAttackMs[fx->bus_attack]));
      return b;
  }
  std::snprintf(b, sizeof b, "%+.1f dB", db);
  return b;
}

float MixerView::insert_reduction() const {
  const auto* fx = insert_settings(insert_);
  if (!fx || (fx->type != InsertFxType::Compressor && fx->type != InsertFxType::BusComp && fx->type != InsertFxType::Duck) || fx->bypass) return 0.f;
  switch (insert_.bus) {
    case InsertBus::Track: return app_.engine().track_insert_reduction_db(track_for_mix_id(insert_.track));
    case InsertBus::Group: return app_.engine().group_insert_reduction_db(insert_.group - 1);
    case InsertBus::Master: return app_.engine().master_insert_reduction_db();
  }
  return 0.f;
}

void MixerView::open_strip_insert() {
  strip_ = std::clamp(strip_, 0, strips() - 1);
  const bool master = is_master(strip_);
  open_insert({master ? InsertBus::Master : InsertBus::Track, InsertBack::Mixer,
               master ? 0 : app_.project().tracks[size_t(strip_)].mix_track_id, 0});
}

void MixerView::open_insert(InsertTarget target, int keep_row) {
  insert_ = target;
  const auto* fx = insert_settings(insert_);
  shown_insert_available_ = fx != nullptr;
  shown_insert_type_ = fx ? fx->type : InsertFxType::Empty;
  std::vector<InspectorField> fields;
  fields.push_back({"Target", [this] {
    switch (insert_.bus) {
      case InsertBus::Master: return std::string("Master");
      case InsertBus::Group: return destination_name(insert_.group);
      case InsertBus::Track: {
        const int i = track_for_mix_id(insert_.track);
        if (i >= 0) return std::to_string(i + 1) + " " + app_.project().tracks[size_t(i)].name;
        return std::string("Track unavailable");
      }
    }
    return std::string("Unavailable");
  }, nullptr});
  InspectorField type{"Type", [this] { return insert_value(InsertControl::Type); }, nullptr};
  if (fx) type.adjust = [this](int step, bool coarse) { change_insert(InsertControl::Type, step, coarse); };
  fields.push_back(std::move(type));
  // Near the top on a six-row screen: stored values may precede callback adoption.
  fields.push_back({"Engine", [this] {
    return insert_settings(insert_) ? std::string(app_.mix_snapshot_status()) : insert_unavailable(insert_);
  }, nullptr});

  if (fx && fx->type != InsertFxType::Empty) {
    fields.push_back({"Bypass", [this] { return insert_value(InsertControl::Bypass); },
      [this](int step, bool coarse) { change_insert(InsertControl::Bypass, step, coarse); },
      [this] { change_insert(InsertControl::Bypass, 0, false, true); }});
    const auto param = [&](const char* name, InsertControl control) {
      fields.push_back({name, [this, control] { return insert_value(control); },
        [this, control](int step, bool coarse) { change_insert(control, step, coarse); }});
    };
    if (fx->type == InsertFxType::EQ) {
      param("Low gain", InsertControl::Low);
      param("Mid gain", InsertControl::Mid);
      param("High gain", InsertControl::High);
    } else if (fx->type == InsertFxType::Compressor) {
      param("Threshold", InsertControl::Threshold);
      param("Ratio", InsertControl::Ratio);
    } else if (fx->type == InsertFxType::BusComp) {
      param("COMP", InsertControl::BusComp);
      param("ATTACK", InsertControl::BusAttack);
    } else {
      const auto apply_fx = [this](InsertFxType expected, auto mutate) {
        const auto* slot = insert_settings(insert_);
        if (!slot || !insert_fx_valid(*slot) || slot->type != expected) return;
        auto next = *slot;
        mutate(next);
        if (next == *slot) return;
        EditHistory& h = app_.history();
        const uint64_t gesture = app_.insert_adjustment_token();
        bool ok = false;
        switch (insert_.bus) {
          case InsertBus::Track: ok = h.set_track_insert_fx(track_for_mix_id(insert_.track), next, gesture); break;
          case InsertBus::Group: ok = h.set_group_insert_fx(insert_.group, next, gesture); break;
          case InsertBus::Master: ok = h.set_master_insert_fx(next, gesture); break;
        }
        if (!ok) app_.message("Insert edit rejected");
      };
      const auto pct_field = [&](const char* name, InsertFxType expected, float InsertFxSettings::* member, float lo = 0.f, float hi = 1.f) {
        fields.push_back({name, [this, member] {
          const auto* s = insert_settings(insert_);
          return s ? format_pct(s->*member) : insert_unavailable(insert_);
        }, [apply_fx, expected, member, lo, hi](int step, bool coarse) {
          apply_fx(expected, [member, lo, hi, step, coarse](InsertFxSettings& n) {
            n.*member = std::clamp(n.*member + step * (coarse ? 0.2f : 0.05f), lo, hi);
          });
        }});
      };
      if (fx->type == InsertFxType::Duck) {
        fields.push_back({"Source", [this] {
          const auto* s = insert_settings(insert_);
          return s ? std::string(duck_source_name(s->fx_mode)) : insert_unavailable(insert_);
        }, [apply_fx](int step, bool) {
          apply_fx(InsertFxType::Duck, [step](InsertFxSettings& n) {
            n.fx_mode = uint8_t(std::clamp(int(n.fx_mode) + step, 0, 2));
          });
        }});
        pct_field("Depth", InsertFxType::Duck, &InsertFxSettings::fx_a);
        fields.push_back({"Release", [this] {
          const auto* s = insert_settings(insert_);
          return s ? format_duck_release(s->fx_b) : insert_unavailable(insert_);
        }, [apply_fx](int step, bool coarse) {
          apply_fx(InsertFxType::Duck, [step, coarse](InsertFxSettings& n) {
            n.fx_b = std::clamp(n.fx_b + step * (coarse ? 0.2f : 0.05f), 0.f, 1.f);
          });
        }});
      } else if (fx->type == InsertFxType::LoFi) {
        pct_field("Bits", InsertFxType::LoFi, &InsertFxSettings::fx_a);
        pct_field("Rate", InsertFxType::LoFi, &InsertFxSettings::fx_b);
        pct_field("Tone", InsertFxType::LoFi, &InsertFxSettings::fx_c, -1.f, 1.f);
        pct_field("Mix", InsertFxType::LoFi, &InsertFxSettings::fx_mix);
      } else if (fx->type == InsertFxType::Saturator) {
        fields.push_back({"Mode", [this] {
          const auto* s = insert_settings(insert_);
          return s ? std::string(saturator_mode_name(s->fx_mode)) : insert_unavailable(insert_);
        }, [apply_fx](int step, bool) {
          apply_fx(InsertFxType::Saturator, [step](InsertFxSettings& n) {
            n.fx_mode = uint8_t(std::clamp(int(n.fx_mode) + step, 0, 2));
          });
        }});
        pct_field("Drive", InsertFxType::Saturator, &InsertFxSettings::fx_a);
        pct_field("Tone", InsertFxType::Saturator, &InsertFxSettings::fx_b);
        pct_field("Mix", InsertFxType::Saturator, &InsertFxSettings::fx_mix);
      } else if (fx->type == InsertFxType::ModFx) {
        fields.push_back({"Mode", [this] {
          const auto* s = insert_settings(insert_);
          return s ? std::string(modfx_mode_name(s->fx_mode)) : insert_unavailable(insert_);
        }, [apply_fx](int step, bool) {
          apply_fx(InsertFxType::ModFx, [step](InsertFxSettings& n) {
            n.fx_mode = uint8_t(std::clamp(int(n.fx_mode) + step, 0, 2));
          });
        }});
        pct_field("Rate", InsertFxType::ModFx, &InsertFxSettings::fx_a);
        pct_field("Depth", InsertFxType::ModFx, &InsertFxSettings::fx_b);
        pct_field("Mix", InsertFxType::ModFx, &InsertFxSettings::fx_mix);
      } else if (fx->type == InsertFxType::DualFilter) {
        pct_field("HPF", InsertFxType::DualFilter, &InsertFxSettings::fx_a);
        pct_field("LPF", InsertFxType::DualFilter, &InsertFxSettings::fx_b);
        pct_field("Tilt", InsertFxType::DualFilter, &InsertFxSettings::fx_c, -1.f, 1.f);
        pct_field("Mix", InsertFxType::DualFilter, &InsertFxSettings::fx_mix);
      }
    }
    if (fx->type == InsertFxType::Compressor || fx->type == InsertFxType::BusComp || fx->type == InsertFxType::Duck) {
      fields.push_back({"Gain reduction", [this] {
        if (const auto* current = insert_settings(insert_); current && current->bypass) return std::string("Bypassed");
        if (std::string_view(app_.mix_snapshot_status()) != "Applied") return std::string("Not ready");
        char b[24];
        std::snprintf(b, sizeof b, "%.1f dB", insert_reduction());
        return std::string(b);
      }, nullptr});
    }
    fields.push_back({"Signal", [this] {
      return std::string(insert_.bus == InsertBus::Track ? "Dry, after track fader" :
                         insert_.bus == InsertBus::Group ? "Dry, before group fader" : "Music, not preview");
    }, nullptr});
  }
  fields.push_back({"Song format", [this] { return mix_song_format(app_.project()); }, nullptr});
  fields.push_back({"Main menu", [] { return std::string("Project / settings"); }, nullptr,
                    [this] { app_.open_main_menu(); }});
  app_.open_inspector(kInsertTitle, std::move(fields));
  app_.select_inspector_row(keep_row);
  mix_redraw_us_ = app_.platform().micros();
}

void MixerView::back_from_insert(bool session_locked) {
  const auto target = insert_;
  app_.close_inspector();
  if (target.back == InsertBack::Groups) open_routing(true);
  else if (target.back == InsertBack::Effects && !session_locked) {
    const int i = target.bus == InsertBus::Master ? strips() - 1 : track_for_mix_id(target.track);
    if (i >= 0) strip_ = i;
    open_effects();
  }
}

std::vector<Hint> MixerView::insert_hints() const {
  const auto& field = app_.inspector_fields()[size_t(app_.inspector_selection())];
  std::vector<Hint> hints{{"Up/Down", "choose"}};
  if (field.adjust) hints.push_back({"L/R", "change"});
  if (field.press) hints.push_back({"A", "toggle bypass"});
  else if (field.adjust && app_.inspector_selection() >= 4 && field.label != "ATTACK") hints.push_back({"R1+", "coarse"});
  hints.push_back({"B", "back"});
  hints.push_back({"X", "close"});
  return hints;
}

void MixerView::change_insert(InsertControl control, int step, bool coarse, bool toggle) {
  const auto* slot = insert_settings(insert_);
  if (!slot || !insert_fx_valid(*slot)) { app_.message("Insert unavailable or invalid"); return; }
  const bool topology = control == InsertControl::Type || control == InsertControl::Bypass;
  if (topology && app_.mix_transport_busy()) {
    app_.message("Stop and disarm recording to change Type or Bypass", 3);
    return;
  }
  auto next = *slot;
  const auto stepped = [step, coarse](float current, float unit, int multiplier, float min, float max) {
    return std::clamp(unit * (std::round(current / unit) + (coarse ? multiplier : 1) * step), min, max);
  };
  switch (control) {
    case InsertControl::Type: {
      int t = std::clamp(int(next.type) + step, 0, int(InsertFxType::DualFilter));
      if (insert_.bus == InsertBus::Track && t == int(InsertFxType::BusComp))
        t += step >= 0 ? 1 : -1;
      t = std::clamp(t, 0, int(InsertFxType::DualFilter));
      const auto type = InsertFxType(t);
      if (type == next.type) return;
      if (type == InsertFxType::Empty) next = {};  // only explicit Empty removes the stored effect
      else {
        const bool from_empty = next.type == InsertFxType::Empty;
        next.type = type;  // preserve dormant settings, and do not turn off Bypass on type changes
        if (from_empty) {
          switch (type) {
            case InsertFxType::Duck: next.fx_mode = 0; next.fx_a = 0.6f; next.fx_b = 0.35f; break;
            case InsertFxType::LoFi: next.fx_a = 0.35f; next.fx_b = 0.35f; next.fx_c = 0.4f; next.fx_mix = 1.f; break;
            case InsertFxType::Saturator: next.fx_mode = 0; next.fx_a = 0.4f; next.fx_b = 0.75f; next.fx_mix = 1.f; break;
            case InsertFxType::ModFx: next.fx_mode = 0; next.fx_a = 0.35f; next.fx_b = 0.5f; next.fx_mix = 0.45f; break;
            case InsertFxType::DualFilter: next.fx_a = 0.f; next.fx_b = 1.f; next.fx_c = 0.f; next.fx_mix = 1.f; break;
            default: break;
          }
        }
      }
      break;
    }
    case InsertControl::Bypass:
      if (next.type == InsertFxType::Empty) return;
      next.bypass = toggle ? !next.bypass : step > 0;
      break;
    case InsertControl::Low: case InsertControl::Mid: case InsertControl::High:
      if (next.type != InsertFxType::EQ) return;  // a retained pointer gesture must not edit a stale shape
      if (control == InsertControl::Low) next.low_db = stepped(next.low_db, .5f, 6, -kInsertEqMaxDb, kInsertEqMaxDb);
      if (control == InsertControl::Mid) next.mid_db = stepped(next.mid_db, .5f, 6, -kInsertEqMaxDb, kInsertEqMaxDb);
      if (control == InsertControl::High) next.high_db = stepped(next.high_db, .5f, 6, -kInsertEqMaxDb, kInsertEqMaxDb);
      break;
    case InsertControl::Threshold:
      if (next.type != InsertFxType::Compressor) return;
      next.threshold_db = stepped(next.threshold_db, 1.f, 6, kInsertCompMinThresholdDb, kInsertCompMaxThresholdDb);
      break;
    case InsertControl::Ratio:
      if (next.type != InsertFxType::Compressor) return;
      next.ratio = stepped(next.ratio, .1f, 10, kInsertCompMinRatio, kInsertCompMaxRatio);
      break;
    case InsertControl::BusComp:
      if (next.type != InsertFxType::BusComp || insert_.bus == InsertBus::Track) return;
      next.bus_comp = uint8_t(std::clamp(int(next.bus_comp) + step * (coarse ? 10 : 1), 0, 100));
      break;
    case InsertControl::BusAttack:
      if (next.type != InsertFxType::BusComp || insert_.bus == InsertBus::Track) return;
      next.bus_attack = uint8_t(std::clamp(int(next.bus_attack)+step, 0, int(kBusAttackMs.size())-1));
      break;
  }
  if (next == *slot) return;
  EditHistory& h = app_.history();
  const uint64_t gesture = topology ? 0 : app_.insert_adjustment_token();
  bool ok = false;
  switch (insert_.bus) {
    case InsertBus::Track: ok = h.set_track_insert_fx(track_for_mix_id(insert_.track), next, gesture); break;
    case InsertBus::Group: ok = h.set_group_insert_fx(insert_.group, next, gesture); break;
    case InsertBus::Master: ok = h.set_master_insert_fx(next, gesture); break;
  }
  if (!ok) app_.message("Insert edit rejected");
}

void MixerView::tick_inspectors() {
  const auto point_to_strip = [this](int index) {
    if (index >= 0 && strip_ != index) {
      strip_ = index;
      app_.invalidate(app_.content_rect());
    }
  };
  if (insert_open()) {
    if (insert_.bus == InsertBus::Track) point_to_strip(track_for_mix_id(insert_.track));
    else if (insert_.bus == InsertBus::Master) point_to_strip(strips() - 1);
    const auto* slot = insert_settings(insert_);
    if ((slot != nullptr) != shown_insert_available_ || (slot && slot->type != shown_insert_type_))
      open_insert(insert_, app_.inspector_selection());  // type/track changes incl. Undo/Redo
  } else if (routing_open()) point_to_strip(routing_track());
  else return;

  const uint64_t now = app_.platform().micros();
  if (now - mix_redraw_us_ < 150000) return;
  mix_redraw_us_ = now;
  if (routing_open())
    for (int i = 0; i < kMixGroupCount; ++i) bus_peaks_[size_t(i)] = app_.engine().take_group_peak(i);
  app_.invalidate(app_.inspector_rect());  // meters and queue/adoption status while playing or stopped
}

bool MixerView::handle_group_focus(bool update_active_track) {
  const InputTracker& in = app_.input();
  if (!groups_focused_) {
    if (in.held(kA)) return false;
    const bool left = in.pressed_or_repeat(kLeft), right = in.pressed_or_repeat(kRight);
    if (strip_ == 0 && left) {
      groups_focused_ = true;
      app_.invalidate(app_.content_rect());
      return true;
    }
    if (!update_active_track && (left || right)) {
      // Live Session/Song allows browse-only focus. Don't change the active
      // performance target (App::set_track can release held arpeggiator notes).
      strip_ = std::clamp(strip_ + (right ? 1 : -1), 0, strips() - 1);
      if (is_master(strip_)) row_ = std::min(row_, int(kDelay));
      app_.invalidate(app_.content_rect());
      return true;
    }
    return false;
  }

  if (in.pressed(kA)) {
    open_routing();
  } else if (in.pressed_or_repeat(kRight) || in.pressed(kB)) {
    groups_focused_ = false;
    strip_ = 0;  // Track 1, or Master when the project has no tracks.
    if (is_master(strip_)) row_ = std::min(row_, int(kDelay));
    else if (update_active_track && app_.track() != strip_) app_.set_track(strip_);
    show_value();
    app_.invalidate(app_.content_rect());
  }
  return true;  // the button owns focus: no reset, audition or slider edit here
}

void MixerView::handle_input() {
  const InputTracker& in = app_.input();
  Project& p = app_.project();
  EditHistory& h = app_.history();
  const int n = strips();
  strip_ = std::min(strip_, n - 1);
  bool changed = false;

  if (in.held(kL) && in.pressed(kY)) { app_.open_music_capture(); return; }
  if (in.pressed(kX)) {
    if (in.held(kL)) open_routing();
    else if (!groups_focused_) open_effects();
    return;
  }
  if (handle_group_focus()) return;
  // Y: hear the track (as in the sound view).
  if (in.pressed(kY) && !in.held(kA) && !is_master(strip_)) app_.listen(strip_);
  if (in.pressed(kA)) {
    a_used_ = false;
    // Mute and solo switch on a press.
    if (!is_master(strip_) && (row_ == kMute || row_ == kSolo)) {
      const Track& t = p.tracks[size_t(strip_)];
      h.set_track_flags(strip_, row_ == kMute ? !t.mute : t.mute, row_ == kSolo ? !t.solo : t.solo, t.voices);
      changed = true;
    }
  }
  if (in.held(kA)) {
    const int step = in.pressed_or_repeat(kUp | kRight) ? 1 : in.pressed_or_repeat(kDown | kLeft) ? -1 : 0;
    const ParamId id = param_at(strip_, row_);
    if (step && id != kParamNone) {
      const ParamInfo* info = param_info(id);
      const float delta = step * (info->max - info->min) * (in.held(kR) ? 0.1f : 0.02f);
      if (is_master(strip_)) h.set_project_param(id, p.mix.get(id) + delta);
      else h.set_track_param(strip_, id, p.track_param(strip_, id) + delta);
      a_used_ = changed = true;
    }
  } else {
    if (in.pressed_or_repeat(kLeft) && strip_ > 0) --strip_, changed = true;
    if (in.pressed_or_repeat(kRight) && strip_ < n - 1) ++strip_, changed = true;
    const int rows = is_master(strip_) ? 4 : kNumRows;
    if (in.pressed_or_repeat(kUp)) row_ = (row_ + rows - 1) % rows, changed = true;
    if (in.pressed_or_repeat(kDown)) row_ = (row_ + 1) % rows, changed = true;
    if (row_ >= rows) row_ = rows - 1;
  }
  if (in.pressed(kB)) {
    const ParamId id = param_at(strip_, row_);
    if (id != kParamNone) {
      const float def = param_info(id)->default_value;
      if (is_master(strip_)) h.set_project_param(id, def);
      else h.set_track_param(strip_, id, def);
      changed = true;
    }
  }
  if (!is_master(strip_) && strip_ != app_.track() && changed) app_.set_track(strip_);
  if (changed) show_value();
  if (changed || in.pressed(~0u)) app_.invalidate(app_.content_rect());
}

void MixerView::show_value() {
  const ParamId id = param_at(strip_, row_);
  if (id == kParamNone) return;
  const Project& p = app_.project();
  const float v = is_master(strip_) ? p.mix.get(id) : p.track_param(strip_, id);
  app_.message(std::string(param_info(id)->name) + ": " + format_param(id, v));
}

int MixerView::row_y(const Layout& l, int row) const {
  return row == kLevel ? l.top + l.name_h : l.top + l.name_h + l.level_h + (row - 1) * l.row_h;
}

int MixerView::row_height(const Layout& l, int row) const { return row == kLevel ? l.level_h : l.row_h; }

Rect MixerView::cell_rect(int strip, int row) const {
  const Layout l = layout();
  const Rect sr = strip_rect(l, strip);
  return Rect{sr.x, row_y(l, row), sr.w, row_height(l, row)};
}

bool MixerView::cell_at(const Layout& l, int x, int y, int& strip, int& row) const {
  if (x < l.x0 || l.strip_w <= 0) return false;
  strip = (x - l.x0) / l.strip_w;
  if (strip >= strips()) return false;
  // The name selects the strip and keeps the row.
  if (y < row_y(l, kLevel)) {
    row = row_;
    return y >= l.top;
  }
  for (int r = 0; r < kNumRows; ++r)
    if (y < row_y(l, r) + row_height(l, r)) {
      row = r;
      return !is_master(strip) || r <= kDelay;
    }
  return false;
}

float MixerView::value_at(const Layout& l, int strip, int row, int x, int y) const {
  // Where the slider is drawn (see draw): the level's bar upright, the rest across.
  const ParamInfo* info = param_info(param_at(strip, row));
  const Rect sr = strip_rect(l, strip);
  float f;
  if (row == kLevel) {
    const int ly = row_y(l, kLevel) + int(app_.u(4)), lh = std::max(1, row_height(l, kLevel) - int(app_.u(22)));
    f = float(ly + lh - y) / float(lh);
  } else {
    const int cx = sr.x + int(app_.u(2.5f)), cw = std::max(1, sr.w - int(app_.u(5)));
    f = float(x - cx) / float(cw);
  }
  f = std::max(0.0f, std::min(1.0f, f));
  float v = info->min + f * (info->max - info->min);
  // Centred sliders catch at the middle.
  if (info->min < 0 && std::fabs(v) < (info->max - info->min) * 0.02f) v = 0;
  return v;
}

void MixerView::set_value(int strip, int row, float v) {
  const ParamId id = param_at(strip, row);
  if (id == kParamNone) return;
  if (is_master(strip)) app_.history().set_project_param(id, v);
  else app_.history().set_track_param(strip, id, v);
}

bool MixerView::sculpt_stick(float rx, float ry, bool shift, bool reset, std::string& x_lbl, std::string& x_val,
                             std::string& y_lbl, std::string& y_val) {
  strip_ = std::clamp(strip_, 0, strips() - 1);
  const bool mst = is_master(strip_);
  auto get_v = [&](int r) -> float {
    const ParamId id = param_at(strip_, r);
    if (id == kParamNone) return 0.5f;
    return mst ? app_.project().mix.get(id) : app_.project().track_param(strip_, id);
  };
  auto pct = [](float v) {
    char b[16];
    std::snprintf(b, sizeof b, "%d%%", int(std::round(v * 100.0f)));
    return std::string(b);
  };
  if (reset) {
    if (mst) {
      set_value(strip_, kLevel, 0.85f);
      set_value(strip_, kPan, 0.5f);
      set_value(strip_, kChorus, 0.5f);
      set_value(strip_, kDelay, 0.5f);
      x_lbl = "EQ"; x_val = "0dB"; y_lbl = "LVL"; y_val = "85%";
    } else {
      set_value(strip_, kLevel, 0.80f);
      set_value(strip_, kPan, 0.5f);
      x_lbl = "PAN"; x_val = "C"; y_lbl = "LVL"; y_val = "80%";
    }
    stick_x_acc_ = stick_y_acc_ = 0.0f;
    app_.invalidate(app_.content_rect());
    return true;
  }
  const int row_x = mst ? (shift ? kPan : kChorus) : (shift ? kDelay : kPan);
  const int row_y = mst ? (shift ? kDelay : kLevel) : (shift ? kReverb : kLevel);
  const float vx = std::clamp(get_v(row_x) + rx * 0.85f, 0.0f, 1.0f);
  const float vy = std::clamp(get_v(row_y) - ry * 0.85f, 0.0f, 1.0f);
  set_value(strip_, row_x, vx);
  set_value(strip_, row_y, vy);
  if (mst) {
    x_lbl = shift ? "LO" : "MID";
    y_lbl = shift ? "HI" : "LVL";
  } else {
    x_lbl = shift ? "DEL" : "PAN";
    y_lbl = shift ? "REV" : "LVL";
  }
  x_val = (!mst && !shift) ? (std::fabs(vx - 0.5f) < 0.04f ? "C" : (vx < 0.5f ? "L" + std::to_string(int((0.5f - vx) * 100)) : "R" + std::to_string(int((vx - 0.5f) * 100)))) : pct(vx);
  y_val = pct(vy);
  app_.invalidate(app_.content_rect());
  return true;
}

bool MixerView::pointer_routing_button(const Gesture& g) {
  if (g.kind != Gesture::Press || g.button != 1) return false;
  const auto l = layout();
  if (!Rect{l.labels.x, l.top, l.labels.w, l.name_h}.contains(g.x, g.y)) return false;
  open_routing();
  return true;
}

void MixerView::pointer(const Gesture& g) {
  const Layout l = layout();
  const Rect content = app_.content_rect();
  EditHistory& h = app_.history();
  auto end_group = [&] {
    if (pointer_group_) h.end_group();
    pointer_group_ = false;
  };
  switch (g.kind) {
    case Gesture::Press: {
      sliding_ = false;
      int s, r;
      if (!content.contains(g.x, g.y) || !cell_at(l, g.x, g.y, s, r)) return;
      groups_focused_ = false;
      strip_ = s;
      row_ = r;
      if (!is_master(s) && s != app_.track()) app_.set_track(s);
      const Project& p = app_.project();
      if (!is_master(s) && (r == kMute || r == kSolo)) {  // M and S switch at once
        if (g.button == 1) {
          const Track& t = p.tracks[size_t(s)];
          h.set_track_flags(s, r == kMute ? !t.mute : t.mute, r == kSolo ? !t.solo : t.solo, t.voices);
        }
      } else if (g.y >= row_y(l, kLevel) && param_at(s, r) != kParamNone) {
        if (g.button == 2 || g.taps == 2) {
          set_value(s, r, param_info(param_at(s, r))->default_value);
        } else if (g.button == 1) {
          if (!pointer_group_) h.begin_group();
          pointer_group_ = sliding_ = true;
          set_value(s, r, value_at(l, s, r, g.x, g.y));
        }
        show_value();
      }
      app_.invalidate(content);
      return;
    }
    case Gesture::Drag:
      if (!sliding_) return;
      set_value(strip_, row_, value_at(l, strip_, row_, g.x, g.y));
      show_value();
      app_.invalidate(content);
      return;
    case Gesture::Tap:
    case Gesture::DragEnd:
    case Gesture::Cancel:
      sliding_ = false;
      end_group();
      return;
    case Gesture::Wheel: {
      int s, r;
      if (!content.contains(g.x, g.y) || !cell_at(l, g.x, g.y, s, r) || g.y < row_y(l, kLevel)) return;
      const ParamId id = param_at(s, r);
      if (id == kParamNone) return;
      wheel_acc_ += g.wheel_y + g.wheel_x;
      const int steps = int(wheel_acc_);
      wheel_acc_ -= float(steps);
      if (!steps) return;
      groups_focused_ = false;
      strip_ = s;
      row_ = r;
      if (!is_master(s) && s != app_.track()) app_.set_track(s);
      const ParamInfo* info = param_info(id);
      const float v = is_master(s) ? app_.project().mix.get(id) : app_.project().track_param(s, id);
      set_value(s, r, v + float(steps) * (info->max - info->min) * (g.shift ? 0.1f : 0.02f));
      show_value();
      app_.invalidate(content);
      return;
    }
    case Gesture::LongPress:
    case Gesture::DragStart:
    case Gesture::Pan:
    case Gesture::Pinch:
      return;
  }
}

void MixerView::tick() {
  tick_inspectors();
  // Meters: rise at once, fall back slowly.
  const int n = int(app_.project().tracks.size());
  meters_.resize(size_t(n), 0.0f);
  const Layout l = layout();
  for (int t = 0; t < n; ++t) {
    const float peak = app_.engine().take_track_peak(t);
    const float shown = std::max(peak, meters_[size_t(t)] * 0.88f);
    if (std::fabs(shown - meters_[size_t(t)]) > 0.002f) {
      meters_[size_t(t)] = shown;
      const Rect s = strip_rect(l, t);
      app_.invalidate(Rect{s.x, l.top + l.name_h, s.w, l.level_h});
    }
  }
  // The master compressor's gain reduction, to a tenth of a dB.
  const float gr = app_.project().mix.comp_threshold > 0
                       ? std::round(app_.engine().compressor_reduction_db() * 10) / 10
                       : -1;
  if (gr != comp_shown_) {
    comp_shown_ = gr;
    const Rect s = strip_rect(l, n);
    app_.invalidate(Rect{s.x, l.top + l.name_h + l.level_h + (kReverb - 1) * l.row_h, s.w, l.row_h});
  }
  const float mp = app_.engine().take_master_peak();
  const float shown = std::max(mp, master_meter_ * 0.88f);
  if (std::fabs(shown - master_meter_) > 0.002f) {
    master_meter_ = shown;
    const Rect s = strip_rect(l, n);
    app_.invalidate(Rect{s.x, l.top + l.name_h, s.w, l.level_h});
  }
}

std::vector<Hint> MixerView::hints() const {
  const InputTracker& in = app_.input();
  if (in.held(kL)) return {{"X", "group routing"}, {"Y", "Music capture"}};
  if (groups_focused_) return {{"A", "group routing"}, {"Right", "first strip"}, {"B", "back"}};
  if (in.held(kA)) return {{"D-pad", "change"}, {"R+", "bigger steps"}};
  std::vector<Hint> result;
  if (strip_ == 0) result.push_back({"Left", "groups"});
  if (!is_master(strip_) && (row_ == kMute || row_ == kSolo)) result.push_back({"A", "switch"});
  else result.push_back({"A+D-pad", "change"});
  result.push_back({"L1+Y", "capture"});
  result.push_back({"X", "fx / insert"});
  if (param_at(strip_, row_) != kParamNone) result.push_back({"B", "reset"});
  if (!is_master(strip_)) result.push_back({"Y", "listen"});
  if (is_master(strip_) || (row_ != kMute && row_ != kSolo)) result.push_back({"Start", "play"});
  return result;
}

void MixerView::draw(Canvas& c) {
  const Theme& th = app_.theme();
  const Project& p = app_.project();
  const Layout l = layout();
  const Rect content = app_.content_rect();
  const Font& name_f = Font::get(FontFace::CondensedBold, app_.u(14));
  const Font& label_f = Font::get(FontFace::CondensedSemiBold, app_.u(13));
  const Font& small = Font::get(FontFace::CondensedSemiBold, app_.u(11));
  const Font& value_f = Font::get(FontFace::CondensedBold, app_.u(14));
  const Font& ms_f = Font::get(FontFace::SemiBold, app_.u(13));
  const float sp = app_.u(kCapsSpacing);
  const int line = std::max(1, int(app_.u(1)));
  c.fill(content, th.background);

  // Row labels on a tonal surface sheet.
  c.fill(l.labels, th.surface_low);
  const int inset = std::max(2, int(app_.u(4)));
  const Rect groups{l.labels.x + inset, l.top + inset, l.labels.w - 2 * inset, l.name_h - 2 * inset};
  c.fill_rounded(groups, groups.h * 0.5f, groups_focused_ ? th.primary : th.surface_high);
  const std::string groups_label = fit_text(label_f, "GROUPS", groups.w - 2 * inset);
  c.text(label_f, groups.x + (groups.w - label_f.measure(groups_label.c_str())) / 2,
         label_f.baseline_in(groups.y, groups.h), groups_label.c_str(),
         groups_focused_ ? th.on_primary : th.text);
  auto row_y = [&](int row) { return this->row_y(l, row); };
  auto row_h = [&](int row) { return row_height(l, row); };
  for (int row = 0; row < kNumRows; ++row) {
    const int y = row_y(row);
    const std::string name = caps(kRowNames[row]);
    c.text(label_f, l.labels.x + app_.u(8), label_f.baseline_in(y, row_h(row)), name.c_str(), th.text_secondary, sp);
  }
  c.vline(l.labels.right() - 1, content.y, content.bottom(), th.outline_var);

  const int n = strips();
  meters_.resize(p.tracks.size(), 0.0f);
  for (int s = 0; s < n; ++s) {
    const Rect sr = strip_rect(l, s);
    const bool master = is_master(s);
    const bool active_strip = (!groups_focused_ && s == strip_);
    const Rect card = sr.inset(std::max(1, int(app_.u(2))));
    c.fill_rounded(Rect{card.x, content.y + int(app_.u(4)), card.w, content.h - int(app_.u(8))}, app_.u(12),
                   active_strip ? th.surface_high : th.surface_low);
    const Color col = master ? th.primary : app_.track_colour(s);
    const int pad = int(app_.u(5));
    const auto& insert = master ? p.master_insert : p.tracks[size_t(s)].insert_fx;
    const char* badge = insert.type == InsertFxType::Empty ? "" : insert.bypass ? "BP" :
                        insert.type == InsertFxType::Duck ? "DUCK" :
                        insert.type == InsertFxType::LoFi ? "LOFI" :
                        insert.type == InsertFxType::Saturator ? "SAT" :
                        insert.type == InsertFxType::ModFx ? "MOD" :
                        insert.type == InsertFxType::DualFilter ? "FLT" :
                        insert.type == InsertFxType::EQ ? "EQ" : "CMP";
    const int badge_w = *badge ? int(std::ceil(small.measure(badge))) + int(app_.u(8)) : 0;
    const int colour_w = sr.w - 2 * pad - badge_w - (*badge ? int(app_.u(2)) : 0);
    if (colour_w > 4)
      c.fill_rounded(Rect{sr.x + pad, l.top + int(app_.u(6)), colour_w, std::max(3, int(app_.u(4)))}, app_.u(2), col);
    if (*badge) {
      const Rect bp{sr.right() - pad - badge_w, l.top + int(app_.u(3)), badge_w, int(app_.u(12))};
      draw_m3_chip(c, Font::get(FontFace::CondensedBold, app_.u(8)), bp, badge,
                   insert.bypass ? th.surface_highest : th.primary_container,
                   insert.bypass ? th.text_secondary : th.on_primary_container);
    }
    std::string name = caps(master ? "Master" : p.tracks[size_t(s)].name);
    if (!master && p.tracks[size_t(s)].mix_group) {
      const int id = p.tracks[size_t(s)].mix_group;
      name = (id > kMixGroupCount ? std::string("! ") : "G" + std::to_string(id) + " ") + name;
    }
    const Font* nf = &name_f;
    for (float size = 12; size >= 10 && nf->measure(name.c_str()) > sr.w - pad; size -= 2)
      nf = &Font::get(FontFace::CondensedBold, app_.u(size));
    while (name.size() > 1 && nf->measure(name.c_str()) > sr.w - pad) name.pop_back();
    c.text(*nf, sr.x + (sr.w - nf->measure(name.c_str())) / 2, l.top + l.name_h - int(app_.u(6)), name.c_str(), th.text);

    // Level: thick rounded fader + segmented M3E meter.
    const float lvl = master ? p.mix.master / 1.5f : p.tracks[size_t(s)].level;
    const float meter = master ? master_meter_ : meters_[size_t(s)];
    const int ly = row_y(kLevel) + int(app_.u(4)), lh = row_h(kLevel) - int(app_.u(22));
    const int fw = std::max(8, int(app_.u(10))), mw = std::max(4, int(app_.u(4)));
    const int fx = sr.x + sr.w / 2 - fw + int(app_.u(1)), mx = fx + fw + int(app_.u(4));
    c.fill_rounded(Rect{fx, ly, fw, lh}, fw * 0.5f, th.surface_highest);
    const int fh = int(lh * std::min(1.0f, lvl));
    if (fh > 1) c.fill_rounded(Rect{fx, ly + lh - fh, fw, fh}, fw * 0.5f, col);
    draw_m3_meter(c, Rect{mx, ly, mw, lh}, meter, th.success, th.warning, th.error, th.surface_highest, app_.u(1), true);
    char b[16];
    std::snprintf(b, sizeof b, "%.0f", lvl * (master ? 150 : 100));
    c.text(value_f, sr.x + (sr.w - value_f.measure(b)) / 2, ly + lh + int(app_.u(15)), b, th.text);

    // Small rows: rounded pill sliders, then pill M and S toggles.
    for (int row = kPan; row < kNumRows; ++row) {
      const int y = row_y(row);
      const Rect cell{sr.x + int(app_.u(4)), y + int(app_.u(4)), sr.w - int(app_.u(8)), l.row_h - int(app_.u(8))};
      if (master && row > kDelay) continue;
      if (!master && (row == kMute || row == kSolo)) {
        const Track& t = p.tracks[size_t(s)];
        const bool on = row == kMute ? t.mute : t.solo;
        const int bw = std::min(int(app_.u(34)), sr.w - int(app_.u(10)));
        const Rect box{sr.x + (sr.w - bw) / 2, y + int(app_.u(3)), bw, l.row_h - int(app_.u(6))};
        const Color box_col = row == kSolo && on ? th.primary : th.error;
        if (on) c.fill_rounded(box, box.h * 0.5f, box_col);
        else {
          c.fill_rounded(box, box.h * 0.5f, th.surface_highest);
          c.stroke_rounded(box, box.h * 0.5f, line, th.outline_var);
        }
        const char* txt = row == kMute ? "M" : "S";
        c.text(ms_f, box.x + (box.w - ms_f.measure(txt)) / 2, ms_f.baseline_in(box.y, box.h), txt,
               on ? (row == kSolo ? th.on_primary : Color::rgb(0x121318)) : th.text);
        continue;
      }
      const ParamId id = param_at(s, row);
      const ParamInfo* info = param_info(id);
      const float v = master ? p.mix.get(id) : p.track_param(s, id);
      const int bar_h = std::max(5, int(app_.u(6)));
      const int bar_y = master ? cell.bottom() - bar_h - int(app_.u(1)) : cell.y + (cell.h - bar_h) / 2;
      const Rect bar{cell.x, bar_y, cell.w, bar_h + int(app_.u(2))};
      const float fr = (v - info->min) / std::max(1e-5f, info->max - info->min);
      draw_m3_slider(c, bar, fr, col, th.surface_highest, th.text, app_.u(0.65f), info->min < 0);
    }
    if (master) {
      const float fits = sr.w - 2 * pad;
      bool long_names = true;  // all long or all short
      for (int row = kPan; row <= kDelay; ++row)
        long_names = long_names && small.measure(caps(kMasterRowNames[row]).c_str(), sp) <= fits;
      const char* const* names = long_names ? kMasterRowNames : kMasterRowShort;
      for (int row = kPan; row <= kDelay; ++row) {
        const std::string nm = caps(names[row]);
        c.text(small, sr.x + pad, row_y(row) + int(app_.u(3)) + small.cap_height() + int(app_.u(1)), nm.c_str(),
               th.text_secondary, sp);
      }
      // The compressor (set in the effects panel): how hard it's working.
      c.text(small, sr.x + pad, row_y(kReverb) + int(app_.u(10)), "COMP", th.text_secondary, sp);
      char gr[24];
      if (comp_shown_ < 0) std::snprintf(gr, sizeof gr, "OFF");
      else std::snprintf(gr, sizeof gr, "-%.1f dB", comp_shown_);
      if (value_f.measure(gr) > fits && comp_shown_ >= 0) std::snprintf(gr, sizeof gr, "-%.1f", comp_shown_);
      c.text(value_f, sr.x + pad, row_y(kReverb) + int(app_.u(24)), gr, comp_shown_ >= 6 ? th.warning : th.text);
    }
  }

  // The labels lie on the strips like a sheet.
  draw_shadow(c, l.labels.right(), content.y, content.h, int(app_.u(6)), false, th.shadow_strength * 3 / 4);

  // Cursor: viewfinder corners around the selected control.
  if (!groups_focused_) {
    const Rect sr = strip_rect(l, strip_);
    const int inset = int(app_.u(3));
    const Rect cur{sr.x + inset, row_y(row_) + int(app_.u(2)), sr.w - 2 * inset, row_h(row_) - int(app_.u(4))};
    draw_brackets(c, cur, th.text, app_.u(1));
  }
}

}  // namespace twill
