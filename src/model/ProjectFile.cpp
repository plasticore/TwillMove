#include "model/ProjectFile.h"
#include "model/Session.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace twill {

namespace {

constexpr uint16_t kProjVersion = 10, kProjVersionWithScaleLock = 11, kProjVersionWithPerformanceMapping = 12;
constexpr uint16_t kTrakVersion = 14, kTrakVersionWithPerformanceArp = 15, kTrakVersionWithGrain = 16;
constexpr uint16_t kClipVersion = 2, kClipVersionWithMutedNotes = 3;
constexpr uint16_t kSongVersion = 1;
constexpr size_t kInsertFxFileBytes = 2 + 5 * 4;
bool has_bus_comp(const Project& p) {
  return uses_bus_comp(p.master_insert) ||
         std::any_of(p.group_inserts.begin(), p.group_inserts.end(), uses_bus_comp);
}
bool has_creative_fx(const Project& p) {
  return uses_creative_fx(p.master_insert) ||
         std::any_of(p.group_inserts.begin(), p.group_inserts.end(), uses_creative_fx) ||
         std::any_of(p.tracks.begin(), p.tracks.end(), [](const Track& t) { return uses_creative_fx(t.insert_fx); });
}
constexpr size_t route_payload_size(int tracks, bool inserts, bool bus_comp) {
  return size_t(4 + kMixGroupCount * 9 + tracks) +
         (inserts ? kInsertFxFileBytes * size_t(tracks + kMixGroupCount + 1) : 0) +
         (bus_comp ? 2 * (kMixGroupCount + 1) : 0);
}

class Writer {
 public:
  void u8(uint8_t v) { b_.push_back(v); }
  void u16(uint16_t v) { put(&v, 2); }
  void u32(uint32_t v) { put(&v, 4); }
  void i32(int32_t v) { put(&v, 4); }
  void f32(float v) { put(&v, 4); }
  void str(const std::string& s) {
    u16(uint16_t(std::min<size_t>(s.size(), 0xffff)));
    put(s.data(), std::min<size_t>(s.size(), 0xffff));
  }
  void tag(const char* t) { put(t, 4); }
#if TWILL_PLUGINS
  void raw(const std::vector<uint8_t>& v) {
    u32(uint32_t(v.size()));
    put(v.data(), v.size());
  }
#endif
  // Starts a chunk; returns where its size goes, for end_chunk().
  size_t begin_chunk(const char* t) {
    tag(t);
    u32(0);
    return b_.size();
  }
  void end_chunk(size_t start) {
    uint32_t size = uint32_t(b_.size() - start);
    std::memcpy(&b_[start - 4], &size, 4);
  }
  std::vector<uint8_t> take() { return std::move(b_); }

 private:
  void put(const void* p, size_t n) {  // little-endian: every target we build for is
    const uint8_t* c = static_cast<const uint8_t*>(p);
    b_.insert(b_.end(), c, c + n);
  }
  std::vector<uint8_t> b_;
};

class Reader {
 public:
  Reader(const uint8_t* d, size_t n) : d_(d), end_(n) {}
  bool ok() const { return ok_; }
  size_t pos() const { return pos_; }
  size_t end() const { return end_; }
  void set_end(size_t e) { end_ = e; }
  void seek(size_t p) { pos_ = p; }
  bool at_end() const { return pos_ >= end_; }

  uint8_t u8() { uint8_t v = 0; get(&v, 1); return v; }
  uint16_t u16() { uint16_t v = 0; get(&v, 2); return v; }
  uint32_t u32() { uint32_t v = 0; get(&v, 4); return v; }
  int32_t i32() { int32_t v = 0; get(&v, 4); return v; }
  float f32() { float v = 0; get(&v, 4); return v; }
  std::string str(size_t limit = 0xffff) {
    uint16_t n = u16();
    if (!ok_ || n > limit || size_t(n) > end_ - pos_) return fail(), std::string();
    std::string s(reinterpret_cast<const char*>(d_ + pos_), n);
    pos_ += n;
    return s;
  }
  bool tag(char out[4]) { return get(out, 4); }
#if TWILL_PLUGINS
  std::vector<uint8_t> raw() {
    const uint32_t n = u32();
    if (!ok_ || pos_ + n > end_) return fail(), std::vector<uint8_t>();
    std::vector<uint8_t> v(d_ + pos_, d_ + pos_ + n);
    pos_ += n;
    return v;
  }
#endif

 private:
  bool get(void* out, size_t n) {
    if (!ok_ || pos_ + n > end_) return fail();
    std::memcpy(out, d_ + pos_, n);
    pos_ += n;
    return true;
  }
  bool fail() { ok_ = false; return false; }
  const uint8_t* d_;
  size_t pos_ = 0, end_;
  bool ok_ = true;
};

void write_insert_fx(Writer& w, const InsertFxSettings& fx) {
  w.u8(uint8_t(fx.type));
  w.u8(fx.bypass);
  for (const float v : {fx.low_db, fx.mid_db, fx.high_db, fx.threshold_db, fx.ratio}) w.f32(v);
}

bool read_insert_fx(Reader& r, InsertFxSettings& fx) {
  fx.type = InsertFxType(r.u8());
  const uint8_t bypass = r.u8();
  fx.bypass = bypass == 1;
  for (float* v : {&fx.low_db, &fx.mid_db, &fx.high_db, &fx.threshold_db, &fx.ratio}) *v = r.f32();
  return r.ok() && bypass <= 1 && insert_fx_valid(fx);
}

bool grain_param(ParamId id) {
  return id == kParamGrainPosition || id == kParamGrainSize || id == kParamGrainDensity;
}

bool grain_clip_data(const Project& p) {
  for (const auto& clip : p.clips) {
    for (const auto& lane : clip.lanes) if (grain_param(lane.param)) return true;
    for (const auto& note : clip.notes)
      for (int i = 0; i < note.num_locks; ++i) if (grain_param(note.locks[i].id)) return true;
  }
  return false;
}

bool has_kit_fx(const Track& t) {
  for (const KitSlot& k : t.sampler.kit) {
    if (k.filter != 0.f || k.drive != 0.f || k.start != 0.f) return true;
  }
  return false;
}

bool valid_kit_fx(const Track& t) {
  auto in_range = [](float v, float lo, float hi) { return std::isfinite(v) && v >= lo && v <= hi; };
  for (const KitSlot& k : t.sampler.kit) {
    if (!in_range(k.filter, -1.f, 1.f) || !in_range(k.drive, 0.f, 1.f) || !in_range(k.start, 0.f, 0.9f))
      return false;
  }
  return true;
}

bool has_sampler_fx(const Track& t) {
  const auto& sm = t.sampler;
  return sm.fit_bars != 0 || sm.grain_spray != 0.f || sm.grain_scatter != 0.f || sm.grain_spread != 0.f;
}

bool valid_sampler_fx(const Track& t) {
  auto in_range = [](float v, float lo, float hi) { return std::isfinite(v) && v >= lo && v <= hi; };
  const auto& sm = t.sampler;
  return sm.fit_bars <= 4 && in_range(sm.grain_spray, 0.f, 1.f) && in_range(sm.grain_scatter, 0.f, 1.f) &&
         in_range(sm.grain_spread, 0.f, 1.f);
}

bool valid_matrix(const Matrix& m) {
  auto range = [](float v, float lo, float hi) { return v >= lo && v <= hi; };
  if (!range(m.amp_curve, -1, 1)) return false;
  for (int i = 0; i < kMatrixMacros; i++) {
    if (m.names[i].empty() || m.names[i].size() > 14 || !range(m.macro[i], -1, 1)) return false;
    for (unsigned char ch : m.names[i])
      if (ch < 32 || ch > 126) return false;
  }
  for (int i = 0; i < 2; i++) {
    const auto& e = m.env[i];
    if (e.mode > 2 || !range(e.attack, .001f, 10) || !range(e.decay, .001f, 10) || !range(e.sustain, 0, 1) ||
        !range(e.release, .001f, 10) || !range(e.curve, -1, 1))
      return false;
  }
  for (const auto& l : m.lfo)
    if (l.shape > 7 || l.sync > 15 || !range(l.hz, .05f, 20) || !range(l.phase, 0, 1) || !range(l.delay, 0, 10) ||
        !range(l.fade, 0, 10) || !range(l.width, .01f, .99f) || !range(l.smooth, 0, 1))
      return false;
  for (const auto& r : m.routes) {
    if (r.source >= MCount || !range(r.depth, -1, 1)) return false;
    const auto d = r.dest;
    if (!((d >= 2 && d <= 6) || d == 10 || (d >= 20 && d <= 24) || (d >= 31 && d <= 33) || (d >= 41 && d <= 43) ||
          d == 49 || d == 100 || d == 101 || (d >= MXMix && d <= MXDepth)))
      return false;
    if ((d == MXRate || d == MXDepth) && (r.source < MMacro1 || r.source > MMacro4)) return false;
  }
  return true;
}

void write_matrix(Writer& w, const Matrix& m, uint16_t version) {
  w.f32(m.amp_curve);
  w.u8(m.amp_restart);
  for (int i = 0; i < 2; i++) {
    w.str(m.names[i]);
    w.f32(m.macro[i]);
    const auto& e = m.env[i];
    for (float x : {e.attack, e.decay, e.sustain, e.release, e.curve}) w.f32(x);
    w.u8(e.mode);
    w.u8(e.retrigger);
  }
  for (const auto& l : m.lfo) {
    for (float x : {l.hz, l.phase, l.delay, l.fade, l.width, l.smooth}) w.f32(x);
    w.u8(l.shape);
    w.u8(l.sync);
    w.u8(l.retrigger);
    w.u8(l.unipolar);
  }
  for (const auto& a : m.routes) {
    w.u8(a.source);
    w.u16(a.dest);
    w.f32(a.depth);
    w.u8(a.bypass);
  }
  if (version >= 2) {
    for (int i = 2; i < kMatrixMacros; ++i) {
      w.str(m.names[i]);
      w.f32(m.macro[i]);
    }
  }
}

bool read_matrix(Reader& r, Matrix& m, uint16_t version) {
  bool valid = true;
  auto flag = [&]() {
    auto n = r.u8();
    valid &= n <= 1;
    return n != 0;
  };
  m.amp_curve = r.f32();
  m.amp_restart = flag();
  for (int i = 0; i < 2; i++) {
    m.names[i] = r.str(14);
    m.macro[i] = r.f32();
    auto& e = m.env[i];
    for (auto x : {&e.attack, &e.decay, &e.sustain, &e.release, &e.curve}) *x = r.f32();
    e.mode = r.u8();
    e.retrigger = flag();
  }
  for (auto& l : m.lfo) {
    for (auto x : {&l.hz, &l.phase, &l.delay, &l.fade, &l.width, &l.smooth}) *x = r.f32();
    l.shape = r.u8();
    l.sync = r.u8();
    l.retrigger = flag();
    l.unipolar = flag();
  }
  for (auto& a : m.routes) {
    a.source = r.u8();
    a.dest = r.u16();
    a.depth = r.f32();
    a.bypass = flag();
  }
  if (version >= 2) {
    for (int i = 2; i < kMatrixMacros; ++i) {
      m.names[i] = r.str(14);
      m.macro[i] = r.f32();
    }
  } else {
    m.names[2] = "Macro 3";
    m.names[3] = "Macro 4";
    m.macro[2] = 0.f;
    m.macro[3] = 0.f;
  }
  return valid && r.ok() && r.at_end() && valid_matrix(m);
}
}  // namespace

std::vector<uint8_t> save_project(const Project& p) {
  return save_project(p, nullptr);
}

std::vector<uint8_t> save_project(const Project& p, const SessionFileLayout* session) {
  if (!valid_mix_routing(p) || !valid_insert_fx(p) || !valid_actions(p.actions) ||
      (session && (!session->valid_song(p) || !session->valid_fill(p)))) return {};
  const bool fill_layout = session && session->has_fill();
  const bool inserts = has_insert_fx_settings(p);
  const bool mix_layout = inserts || has_mix_routing(p);
  auto grain_tail = [](const Track& t) {
    const auto& sm = t.sampler;
    const SamplerSettings defaults;
    for (const auto& mod : t.mods) if (grain_param(mod.dest)) return true;
    return sm.mode == SamplerMode::Grain || sm.grain_position != defaults.grain_position ||
        sm.grain_size != defaults.grain_size || sm.grain_density != defaults.grain_density;
  };
  const bool has_grain = grain_clip_data(p) || std::any_of(p.tracks.begin(), p.tracks.end(), grain_tail);
  Writer w;
  w.tag("TWIL");
  w.u32(has_grain ? kProjectFormatGrain : !p.actions.empty() ? kProjectFormatActions : fill_layout ? kProjectFormatFill : mix_layout ? kProjectFormatRouting : kProjectFormatLegacy);

  if (has_grain) {
    const size_t g = w.begin_chunk("GRNE");
    w.u16(1);
    w.u8((fill_layout ? 1 : 0) | (mix_layout ? 2 : 0) | (!p.actions.empty() ? 4 : 0));
    w.end_chunk(g);
  }
  size_t c = w.begin_chunk("PROJ");
  // Opt in only to tails the song actually needs. Legacy files and sound presets keep their
  // old bytes until the project uses a new setting.
  const bool custom_axes = p.performance_axes != PerformanceMapping{};
  const uint16_t version = custom_axes ? kProjVersionWithPerformanceMapping :
                           p.scale_lock ? kProjVersionWithScaleLock : kProjVersion;
  w.u16(version);
  w.str(p.name);
  w.f32(p.tempo);
  w.u8(uint8_t(p.time_sig_num));
  w.u8(uint8_t(p.time_sig_den));
  w.u8(p.loop);
  w.i32(p.loop_start);
  w.i32(p.loop_end);
  w.u32(p.next_clip_id);
  w.u8(uint8_t(p.key));    // version 2
  w.u8(uint8_t(p.scale));  // version 2
  const MixSettings& m = p.mix;  // version 3
  for (float v : {m.master, m.eq_low, m.eq_mid, m.eq_high, m.reverb_size, m.reverb_tone, m.delay_time,
                  m.delay_feedback, m.chorus_rate, m.chorus_depth})
    w.f32(v);
  w.u8(uint8_t(p.midi_clock));  // version 4 (was on/off; 2, follow, came later)
  w.f32(p.mix.comp_threshold);  // version 5
  w.f32(p.mix.comp_ratio);
  w.f32(p.mix.comp_release);
  w.u8(p.mix.limiter);  // version 6
  w.u8(p.mix.reverb_lofi);  // version 7
  w.f32(p.mix.delay_width);  // version 8
  w.u8(uint8_t(p.swing));  // version 10
  w.u8(uint8_t(p.swing_grid));
  if (version >= kProjVersionWithScaleLock) w.u8(p.scale_lock ? 1 : 0);
  if (custom_axes)
    for (int axis = 0; axis < kPerformanceAxisCount; ++axis) w.u8(uint8_t(p.performance_axes.target(axis)));
  w.end_chunk(c);

  for (const Track& t : p.tracks) {
    if (!perf_arp_valid(t.performance_arp)) return {};  // never publish a truncated/invalid enum as a default
    const bool custom_arp = t.performance_arp != PerfArpSettings{};
    const bool custom_grain = grain_tail(t);
    if (custom_grain) for (float v : {t.sampler.grain_position, t.sampler.grain_size, t.sampler.grain_density})
      if (!std::isfinite(v) || v < 0 || v > 1) return {};
    c = w.begin_chunk("TRAK");
    w.u16(custom_grain ? kTrakVersionWithGrain : custom_arp ? kTrakVersionWithPerformanceArp : kTrakVersion);
    w.str(t.name);
    w.u32(t.colour);
    w.u8(uint8_t(t.instrument));
    w.u8(uint8_t(t.voices));
    w.f32(t.level);
    w.f32(t.pan);
    w.u8(t.mute);
    w.u8(t.solo);
    const MacroSettings& m = t.macro;
    w.u8(uint8_t(m.engine));
    for (float v : {m.harmonics, m.timbre, m.morph, m.decay, m.lpg_colour, m.fm_amount,
                    m.timbre_amount, m.morph_amount})
      w.f32(v);
    w.u8(uint8_t(m.output));
    w.u32(uint32_t(t.arrangement.size()));
    for (const Placement& pl : t.arrangement) {
      w.i32(pl.start);
      w.u32(pl.clip_id);
      w.i32(pl.offset);
      w.i32(pl.length);
    }
    // Version 2: sampler, tone, sends.
    const SamplerSettings& sm = t.sampler;
    w.u8(uint8_t(sm.mode));
    w.str(sm.sample);
    w.u8(uint8_t(sm.root));
    for (float v : {sm.fine, sm.start, sm.end, sm.loop_start, sm.loop_end}) w.f32(v);
    w.u8(uint8_t(sm.loop));
    w.u8(sm.reverse);
    w.u8(uint8_t(sm.slices));
    w.u8(kKitSlots);
    for (const KitSlot& k : sm.kit) {
      w.str(k.sample);
      for (float v : {k.tune, k.level, k.pan}) w.f32(v);
      w.u8(uint8_t(k.choke));
    }
    const ToneSettings& tn = t.tone;
    w.u8(uint8_t(tn.filter));
    for (float v : {tn.cutoff, tn.resonance, tn.drive, tn.attack, tn.decay, tn.sustain, tn.release}) w.f32(v);
    w.u8(uint8_t(tn.amp_mode));
    for (float v : {t.send_chorus, t.send_delay, t.send_reverb}) w.f32(v);
    // Version 3: modulators.
    w.u8(kModulators);
    for (const Modulator& m : t.mods) {
      w.u8(uint8_t(m.type));
      w.u16(m.dest);
      for (float v : {m.depth, m.rate, m.attack, m.decay}) w.f32(v);
      w.u8(uint8_t(m.shape));
      w.u8(m.sync);
    }
    w.u8(uint8_t(t.midi_channel));  // version 4
    w.u8(uint8_t(t.midi_cc[0]));    // version 5
    w.u8(uint8_t(t.midi_cc[1]));
    w.u8(t.sampler.slice_transients);  // version 6
    for (const Modulator& m : t.mods) w.u8(m.retrigger);  // version 7
    for (const KitSlot& k : t.sampler.kit) w.f32(k.decay);  // version 8
    w.u8(uint8_t(t.macro.arp_rate));                        // version 9
    w.str(t.sampler.preset);                                 // version 10
    w.f32(t.tone.hp_cutoff);                                 // version 11
    for (const KitSlot& k : t.sampler.kit)                   // version 12
      for (float v : {k.send_chorus, k.send_delay, k.send_reverb}) w.f32(v);
    w.i32(t.timing_ms);                                      // version 13
    w.u8(t.swing == kSwingSong ? 255 : uint8_t(t.swing));  // version 14: 255 the song's
    if (custom_arp || custom_grain) {
      // Version 15: only the five authored defaults. No play state, latch, owners or receipts.
      const auto& a = t.performance_arp;
      w.u8(uint8_t(a.mode));
      w.u8(uint8_t(a.rate));
      w.u8(uint8_t(a.gate_percent));
      w.u8(uint8_t(a.pattern));
      w.u8(uint8_t(a.chord));
    }
    if (custom_grain) for (float v : {sm.grain_position, sm.grain_size, sm.grain_density}) w.f32(v);
    w.end_chunk(c);
  }
#if TWILL_PLUGINS
  // Plugin tracks: a chunk of their own (PLUG), which a build without plugins skips as it skips
  // any chunk it doesn't know, playing the track as MIDI out. Version 1.
  for (size_t i = 0; i < p.tracks.size(); ++i) {
    const PluginSettings& pl = p.tracks[i].plugin;
    if (pl.id.empty() && p.tracks[i].instrument != InstrumentType::Plugin) continue;
    c = w.begin_chunk("PLUG");
    w.u16(1);
    w.u8(uint8_t(i));
    w.str(pl.id);
    w.str(pl.path);
    w.str(pl.name);
    w.u32(pl.slot);
    w.raw(pl.state);
    w.end_chunk(c);
  }
#endif

  // Optional, file-order track index. Omit for legacy tracks, keeping their bytes unchanged.
  for (size_t i = 0; i < p.tracks.size(); ++i) {
    const auto& m = p.tracks[i].matrix;
    if (m == Matrix{}) continue;
    if (i >= kMaxTracks || !valid_matrix(m)) return {};
    c = w.begin_chunk("MMTX");
    const uint16_t mv = m.uses_extended_macros() ? 2 : 1;
    w.u16(mv);
    w.u16(uint16_t(i));
    write_matrix(w, m, mv);
    w.end_chunk(c);
  }
  for (size_t i = 0; i < p.tracks.size(); ++i) {
    if (!has_kit_fx(p.tracks[i])) continue;
    if (i >= kMaxTracks || !valid_kit_fx(p.tracks[i])) return {};
    c = w.begin_chunk("KTFX");
    w.u16(1);
    w.u16(uint16_t(i));
    for (const KitSlot& k : p.tracks[i].sampler.kit) {
      w.f32(k.filter);
      w.f32(k.drive);
      w.f32(k.start);
    }
    w.end_chunk(c);
  }
  for (size_t i = 0; i < p.tracks.size(); ++i) {
    if (!has_sampler_fx(p.tracks[i])) continue;
    if (i >= kMaxTracks || !valid_sampler_fx(p.tracks[i])) return {};
    const auto& sm = p.tracks[i].sampler;
    c = w.begin_chunk("SMFX");
    w.u16(1);
    w.u16(uint16_t(i));
    w.u8(sm.fit_bars);
    w.f32(sm.grain_spray);
    w.f32(sm.grain_scatter);
    w.f32(sm.grain_spread);
    w.end_chunk(c);
  }
  for (const Clip& cl : p.clips) {
    // One payload per Clip ID. An old reader skips SCLP but sees shared Arrangement clips as usual.
    const bool standalone = cl.session_only && std::none_of(p.tracks.begin(), p.tracks.end(), [&](const Track& track) {
          return std::any_of(track.arrangement.begin(), track.arrangement.end(),
                             [&](const Placement& placement) { return placement.clip_id == cl.id; });
        });
    if (standalone && !(session && (session->present || fill_layout))) continue;
    c = w.begin_chunk(standalone ? "SCLP" : "CLIP");
    const bool has_muted_notes = std::any_of(cl.notes.begin(), cl.notes.end(),
                                             [](const Note& note) { return !note.enabled; });
    w.u16(has_muted_notes ? kClipVersionWithMutedNotes : kClipVersion);
    w.u32(cl.id);
    w.u8(uint8_t(cl.track));
    w.str(cl.name);
    w.i32(cl.length);
    w.u32(cl.next_note_id);
    w.u32(uint32_t(cl.notes.size()));
    for (const Note& n : cl.notes) {
      w.u32(n.id);
      w.i32(n.start);
      w.i32(n.length);
      w.u8(n.pitch);
      w.u8(n.velocity);
      w.u8(n.enabled ? n.probability : 0);  // older readers also keep disabled triggers silent
      w.u8(n.glide);
      w.u8(n.num_locks);
      for (int i = 0; i < n.num_locks; ++i) {
        w.u16(n.locks[i].id);
        w.f32(n.locks[i].value);
      }
    }
    // Version 2: automation lanes.
    w.u8(uint8_t(std::min<size_t>(cl.lanes.size(), kMaxLanesPerClip)));
    for (size_t li = 0; li < cl.lanes.size() && li < size_t(kMaxLanesPerClip); ++li) {
      const Lane& lane = cl.lanes[li];
      w.u16(lane.param);
      w.u32(uint32_t(lane.points.size()));
      for (const LanePoint& pt : lane.points) {
        w.i32(pt.tick);
        w.f32(pt.value);
      }
    }
    // V3 appends a disabled-trigger bitmap, in serialized note order. The note and lane records
    // themselves stay readable by older versions. Unchanged clips keep their original byte layout.
    if (has_muted_notes) {
      for (size_t i = 0; i < cl.notes.size(); i += 8) {
        uint8_t mask = 0;
        for (size_t bit = 0; bit < 8 && i + bit < cl.notes.size(); ++bit)
          if (!cl.notes[i + bit].enabled) mask |= uint8_t(1u << bit);
        w.u8(mask);
      }
      // The legacy record above is silent. Keep the original chance for a later re-enable.
      for (const Note& n : cl.notes) if (!n.enabled) w.u8(n.probability);
    }
    w.end_chunk(c);
  }
  if (session && (session->present || fill_layout)) {
    c = w.begin_chunk("SESS");
    w.u16(1);
    const size_t count = std::min(p.tracks.size(), session->tracks.size());
    w.u8(uint8_t(count));
    w.u8(SessionFileLayout::kRows);
    for (size_t i = 0; i < count; ++i) {
      for (const SessionSlot& slot : session->tracks[i]) {
        w.u32(slot.clip);
        w.u8(slot.stop);
      }
    }
    w.end_chunk(c);
    if (!session->song.empty()) {
      c = w.begin_chunk("SONG");
      w.u16(kSongVersion);
      w.u8(uint8_t(session->song.size()));
      for (const auto& s : session->song) {
        w.u8(uint8_t(s.row));
        w.u8(uint8_t(s.repeats));
        w.str(s.caption);
      }
      w.end_chunk(c);
    }
  }
  if (fill_layout) {
    c = w.begin_chunk("FILL");
    w.u16(1);
    w.u8(uint8_t(p.tracks.size()));
    for (uint8_t bars : session->fill_bars) w.u8(bars);
    for (size_t t = 0; t < p.tracks.size(); ++t)
      for (ClipId id : session->fill_tracks[t]) w.u32(id);
    w.end_chunk(c);
  }
  if (mix_layout) {
    c = w.begin_chunk("ROUT");
    const bool bus_comp = has_bus_comp(p);
    w.u16(bus_comp ? kMixRoutingChunkWithBusComp : inserts ? kMixRoutingChunkVersionWithInserts : kMixRoutingChunkVersion);
    w.u8(kMixGroupCount);
    w.u8(uint8_t(p.tracks.size()));
    for (const auto& group : p.mix_groups) {
      w.f32(group.level);
      w.f32(group.pan);
      w.u8(uint8_t(unsigned(group.mute) | (unsigned(group.solo) << 1)));
    }
    for (const auto& t : p.tracks) w.u8(t.mix_group);
    if (inserts) {
      for (const auto& t : p.tracks) write_insert_fx(w, t.insert_fx);
      for (const auto& fx : p.group_inserts) write_insert_fx(w, fx);
      write_insert_fx(w, p.master_insert);
      if (bus_comp) {
        const auto write_bus = [&w](const InsertFxSettings& s) { w.u8(s.bus_comp); w.u8(s.bus_attack); };
        for (const auto& fx : p.group_inserts) write_bus(fx);
        write_bus(p.master_insert);
      }
    }
    w.end_chunk(c);
  }
  if (has_creative_fx(p)) {
    c = w.begin_chunk("IFX2");
    w.u16(1);
    w.u16(uint16_t(p.tracks.size()));
    auto write_fx2 = [&](const InsertFxSettings& fx) {
      w.u8(fx.fx_mode);
      for (float v : {fx.fx_a, fx.fx_b, fx.fx_c, fx.fx_mix}) w.f32(v);
    };
    for (const Track& t : p.tracks) write_fx2(t.insert_fx);
    for (const InsertFxSettings& fx : p.group_inserts) write_fx2(fx);
    write_fx2(p.master_insert);
    w.end_chunk(c);
  }
  if (!p.actions.empty()) {
    c = w.begin_chunk("ACTN");
    w.u16(1);
    w.u16(uint16_t(p.actions.size()));
    // Format 4 can also carry the formerly mandatory FILL / ROUT chunks.
    // Declare them explicitly to detect a lost chunk instead of silently dropping it.
    w.u8((fill_layout ? 1 : 0) | (mix_layout ? 2 : 0));
    for (const auto& a : p.actions) {
      w.i32(a.start); w.i32(a.end);
      w.u8(uint8_t(a.filter)); w.u8(a.muted_groups); w.u8(a.releasing);
    }
    w.end_chunk(c);
  }
  return w.take();
}

std::vector<uint8_t> save_sound(const Track& t, const std::string& name) {
  Project p;
  p.name = name;
  Track s;
  copy_sound(t, s);
  s.name = name;
  p.tracks.push_back(s);
  return save_project(p);
}

bool load_sound(const uint8_t* data, size_t size, Track& out, std::string& error) {
  Project p;
  if (!load_project(data, size, p, error)) return false;
  if (p.tracks.empty() || !has_sound_preset(p.tracks[0])) {
    error = "no sound in it";
    return false;
  }
  Track t;
  // A preset changes the instrument, not the target's authored music or mixer state,
  // even if a whole project carrying TRAK v15/ROUT was passed as a sound.
  t.performance_arp = out.performance_arp;
  t.mix_group = out.mix_group;
  t.insert_fx = out.insert_fx;
  t.mix_track_id = out.mix_track_id;
  t.mix_source_reset = out.mix_source_reset;
  copy_sound(p.tracks[0], t);
  t.name = p.tracks[0].name;
  out = t;
  return true;
}

bool load_project(const uint8_t* data, size_t size, Project& out, std::string& error) {
  return load_project(data, size, out, error, nullptr);
}

bool load_project(const uint8_t* data, size_t size, Project& out, std::string& error, SessionFileLayout* session) {
  Reader r(data, size);
  char tag[4];
  // "FLUO": files from before the app was renamed (Fluorescent), the same format.
  if (!r.tag(tag) || (std::memcmp(tag, "TWIL", 4) != 0 && std::memcmp(tag, "FLUO", 4) != 0)) {
    error = "not a project file";
    return false;
  }
  const uint32_t format = r.u32();
  if (!r.ok() || (format != kProjectFormatLegacy &&
      ((format != kProjectFormatRouting && format != kProjectFormatFill && format != kProjectFormatActions && format != kProjectFormatGrain) ||
       std::memcmp(tag, "TWIL", 4) != 0))) {
    error = "project file is from a newer version of the app";
    return false;
  }
  if (format >= kProjectFormatFill && !session) {
    // Follow the established Arrangement-only projection (see SONG), but validate every
    // authored Fill reference first. Portable resource verification also uses this API.
    SessionFileLayout checked;
    Project projected;
    if (!load_project(data, size, projected, error, &checked)) return false;
    auto& clips = projected.clips;
    clips.erase(std::remove_if(clips.begin(), clips.end(),
                               [](const Clip& c) { return c.session_only; }), clips.end());
    out = std::move(projected);
    return true;
  }

  Project p;
  p.tracks.clear();
  bool have_proj = false;
  SessionFileLayout loaded;
  int layout_tracks = 0;
  bool have_standalone = false;
  bool have_song = false;
  int action_features = -1;
  bool matrix_seen[kMaxTracks]{};
  bool ktfx_seen[kMaxTracks] = {};
  bool smfx_seen[kMaxTracks] = {};
  bool have_grain_tail = false;
  int grain_features = -1;
  int fill_tracks = -1;
  int route_tracks = -1;  // ROUT need not follow TRAK; bind its file-order IDs only after all tracks exist.
  std::array<uint8_t, kMaxTracks> routes{};
  std::array<InsertFxSettings, kMaxTracks> track_inserts{};
  bool routing_with_inserts = false, routing_with_bus_comp = false;
  bool ifx2_seen = false;
  int ifx2_tracks = -1;
  struct CreativeFxPayload {
    uint8_t fx_mode = 0;
    float fx_a = 0.5f, fx_b = 0.5f, fx_c = 0.f, fx_mix = 1.f;
  };
  std::array<CreativeFxPayload, kMaxTracks> track_ifx2{};
  std::array<CreativeFxPayload, kMixGroupCount> group_ifx2{};
  CreativeFxPayload master_ifx2{};
  uint16_t proj_version = 0;
#if TWILL_PLUGINS
  std::vector<std::pair<size_t, PluginSettings>> plugs;  // PLUG chunks, put on their tracks at the end
#endif
  while (r.ok() && !r.at_end()) {
    if (!r.tag(tag)) break;
    uint32_t len = r.u32();
    const size_t start = r.pos(), file_end = r.end();
    if (!r.ok() || size_t(len) > file_end - start) {
      error = "project file is truncated";
      return false;
    }
    const size_t stop = start + len;
    r.set_end(stop);  // fields past a chunk's end read as failures, not as the next chunk

    if (std::memcmp(tag, "GRNE", 4) == 0) {
      if (format != kProjectFormatGrain || grain_features >= 0 || len != 3 || r.u16() != 1) {
        error = "invalid grain project requirements";
        return false;
      }
      grain_features = r.u8();
    } else if (std::memcmp(tag, "PROJ", 4) == 0) {
      const uint16_t version = r.u16();  // each version appends fields to the previous one
      proj_version = version;
      p.name = r.str();
      p.tempo = r.f32();
      {
        // A file from elsewhere can say anything; bars must stay a whole number of ticks.
        const int num = r.u8(), den = r.u8();
        p.set_time_signature(num, den);
      }
      p.loop = r.u8() != 0;
      p.loop_start = r.i32();
      p.loop_end = r.i32();
      p.next_clip_id = r.u32();
      if (version >= 2) {
        p.key = r.u8() % 12;
        uint8_t sc = r.u8();
        p.scale = sc < uint8_t(ScaleType::kCount) ? ScaleType(sc) : ScaleType::Chromatic;
      }
      if (version >= 3) {
        MixSettings& m = p.mix;
        for (float* v : {&m.master, &m.eq_low, &m.eq_mid, &m.eq_high, &m.reverb_size, &m.reverb_tone,
                         &m.delay_time, &m.delay_feedback, &m.chorus_rate, &m.chorus_depth})
          *v = r.f32();
      }
      if (version >= 4) p.midi_clock = MidiClock(std::min<uint8_t>(r.u8(), 2));
      if (version >= 5)
        for (float* v : {&p.mix.comp_threshold, &p.mix.comp_ratio, &p.mix.comp_release}) *v = r.f32();
      if (version >= 6) p.mix.limiter = r.u8() != 0;
      if (version >= 7) p.mix.reverb_lofi = r.u8() != 0;
      p.mix.delay_width = version >= 8 ? std::max(0.0f, std::min(1.0f, r.f32())) : 1.0f;
      if (version >= 10) {
        p.swing = std::max(kSwingStraight, std::min(kSwingMax, int(r.u8())));
        p.swing_grid = r.u8() == 1 ? SwingGrid::Eighths : SwingGrid::Sixteenths;
      }
      p.scale_lock = version >= kProjVersionWithScaleLock && r.u8() != 0;
      p.performance_axes = PerformanceMapping{};
      if (version >= kProjVersionWithPerformanceMapping) {
        // Unknown future assignments are Off, not an unrelated sound. For malformed duplicates
        // keep the first axis only. Never load a mapping that applies two live values to one target.
        for (int axis = 0; axis < kPerformanceAxisCount; ++axis) p.performance_axes.assign(axis, PerformanceTarget::Off);
        std::array<bool, kPerformanceTargetCount> seen{};
        for (int axis = 0; axis < kPerformanceAxisCount; ++axis) {
          const uint8_t raw = r.u8();
          if (!raw || raw >= kPerformanceTargetCount || seen[raw]) continue;
          seen[raw] = true;
          p.performance_axes.assign(axis, PerformanceTarget(raw));
        }
      }
      have_proj = true;
    } else if (std::memcmp(tag, "ACTN", 4) == 0) {
      const auto version = r.u16();
      const int count = r.u16();
      const int features = r.u8();
      if (!r.ok() || (format != kProjectFormatActions && format != kProjectFormatGrain) || action_features >= 0 || version != 1 ||
          count < 1 || count > kMaxActions || (features & ~3) || len != size_t(5 + count * 11)) {
        error = "invalid or unsupported Arrangement actions";
        return false;
      }
      action_features = features;
      p.actions.resize(size_t(count));
      for (auto& a : p.actions) {
        a.start = r.i32(); a.end = r.i32();
        a.filter = PerformanceFilter(r.u8()); a.muted_groups = r.u8();
        const int release = r.u8();
        if (release > 1) { error = "invalid action transition"; return false; }
        a.releasing = release != 0;
      }
      if (!r.ok() || !valid_actions(p.actions)) { error = "invalid Arrangement action range or state"; return false; }
    } else if (std::memcmp(tag, "ROUT", 4) == 0) {
      const auto version = r.u16();
      const int groups = r.u8(), tracks = r.u8();
      const bool inserts = version >= kMixRoutingChunkVersionWithInserts;
      routing_with_bus_comp = version == kMixRoutingChunkWithBusComp;
      if (!r.ok() || format == kProjectFormatLegacy || route_tracks >= 0 ||
          !supported_mix_routing_chunk(version) || groups != kMixGroupCount || tracks > kMaxTracks ||
          len != route_payload_size(tracks, inserts, routing_with_bus_comp)) {
        error = "invalid or unsupported mix routing layout";
        return false;
      }
      route_tracks = tracks;
      for (auto& group : p.mix_groups) {
        group.level = r.f32();
        group.pan = r.f32();
        const uint8_t flags = r.u8();
        if ((flags & ~3u) || !mix_group_valid(group)) {
          error = "invalid mix group settings";
          return false;
        }
        group.mute = flags & 1u;
        group.solo = flags & 2u;
      }
      for (int i = 0; i < tracks; ++i) routes[size_t(i)] = r.u8();
      routing_with_inserts = inserts;
      if (inserts) {
        for (int i = 0; i < tracks; ++i) {
          if (read_insert_fx(r, track_inserts[size_t(i)])) continue;
          error = "invalid track insert settings";
          return false;
        }
        for (auto& fx : p.group_inserts) {
          if (read_insert_fx(r, fx)) continue;
          error = "invalid group insert settings";
          return false;
        }
        if (!read_insert_fx(r, p.master_insert)) {
          error = "invalid master insert settings";
          return false;
        }
        if (routing_with_bus_comp) {
          const auto read_bus = [&r](InsertFxSettings& s) { s.bus_comp = r.u8(); s.bus_attack = r.u8(); };
          for (auto& fx : p.group_inserts) read_bus(fx);
          read_bus(p.master_insert);
        }
      }
    } else if (std::memcmp(tag, "IFX2", 4) == 0) {
      const auto version = r.u16();
      const auto tracks = r.u16();
      if (!r.ok() || version != 1 || ifx2_seen || tracks > kMaxTracks) {
        error = "invalid or unsupported IFX2 chunk";
        return false;
      }
      const size_t expected = 4u + size_t(tracks + kMixGroupCount + 1) * 17u;
      if (len != expected) {
        error = "invalid IFX2 chunk length";
        return false;
      }
      auto read_fx2 = [&r](CreativeFxPayload& fx) {
        fx.fx_mode = r.u8();
        for (float* v : {&fx.fx_a, &fx.fx_b, &fx.fx_c, &fx.fx_mix}) *v = r.f32();
      };
      for (int i = 0; i < tracks; ++i) read_fx2(track_ifx2[size_t(i)]);
      for (int g = 0; g < kMixGroupCount; ++g) read_fx2(group_ifx2[size_t(g)]);
      read_fx2(master_ifx2);
      if (!r.ok() || !r.at_end()) {
        error = "invalid IFX2 chunk payload";
        return false;
      }
      ifx2_seen = true;
      ifx2_tracks = tracks;
    } else if (std::memcmp(tag, "TRAK", 4) == 0) {
      if (format != kProjectFormatLegacy && p.tracks.size() >= size_t(kMaxTracks)) {
        error = "too many tracks in routed project";
        return false;
      }
      Track t;
      const uint16_t version = r.u16();
      t.name = r.str();
      t.colour = r.u32();
      if (t.colour > 7) t.colour = uint32_t(p.tracks.size() % 8);  // older files: an unused RGB value
#if TWILL_PLUGINS
      t.instrument = InstrumentType(std::min<uint8_t>(r.u8(), 3));
#else
      t.instrument = InstrumentType(std::min<uint8_t>(r.u8(), 2));
#endif
      t.voices = r.u8();
      t.level = r.f32();
      t.pan = r.f32();
      t.mute = r.u8() != 0;
      t.solo = r.u8() != 0;
      MacroSettings& m = t.macro;
      m.engine = r.u8();
      for (float* v : {&m.harmonics, &m.timbre, &m.morph, &m.decay, &m.lpg_colour, &m.fm_amount,
                       &m.timbre_amount, &m.morph_amount})
        *v = r.f32();
      m.output = MacroOutput(std::min<uint8_t>(r.u8(), 4));
      uint32_t n = r.u32();
      for (uint32_t i = 0; i < n && r.ok(); ++i) {
        Placement pl;
        pl.start = r.i32();
        pl.clip_id = r.u32();
        pl.offset = r.i32();
        pl.length = r.i32();
        t.arrangement.push_back(pl);
      }
      if (version >= 2) {
        SamplerSettings& sm = t.sampler;
        const uint8_t sampler_mode = r.u8();
        if (format == kProjectFormatGrain && (sampler_mode > 4 ||
            (sampler_mode == 4 && version != kTrakVersionWithGrain))) {
          error = "invalid grain sampler mode";
          return false;
        }
        sm.mode = SamplerMode(std::min<uint8_t>(sampler_mode, format == kProjectFormatGrain ? 4 : 3));
        sm.sample = r.str();
        sm.root = r.u8() & 127;
        for (float* v : {&sm.fine, &sm.start, &sm.end, &sm.loop_start, &sm.loop_end}) *v = r.f32();
        sm.loop = LoopMode(std::min<uint8_t>(r.u8(), 2));
        sm.reverse = r.u8() != 0;
        sm.slices = std::max<int>(2, r.u8());
        const int slots = r.u8();
        for (int i = 0; i < slots && r.ok(); ++i) {
          KitSlot k;
          k.sample = r.str();
          for (float* v : {&k.tune, &k.level, &k.pan}) *v = r.f32();
          k.choke = r.u8();
          if (i < kKitSlots) sm.kit[i] = k;
        }
        ToneSettings& tn = t.tone;
        tn.filter = FilterType(std::min<uint8_t>(r.u8(), 5));
        for (float* v : {&tn.cutoff, &tn.resonance, &tn.drive, &tn.attack, &tn.decay, &tn.sustain, &tn.release})
          *v = r.f32();
        tn.amp_mode = r.u8() ? 1 : 0;
        for (float* v : {&t.send_chorus, &t.send_delay, &t.send_reverb}) *v = r.f32();
      }
      if (version >= 3) {
        const int n = r.u8();
        for (int i = 0; i < n && r.ok(); ++i) {
          Modulator m;
          m.type = ModType(std::min<uint8_t>(r.u8(), 4));
          m.dest = ParamId(r.u16());
          for (float* v : {&m.depth, &m.rate, &m.attack, &m.decay}) *v = r.f32();
          m.shape = LfoShape(std::min<uint8_t>(r.u8(), 4));
          m.sync = r.u8() != 0;
          if (i < kModulators) t.mods[i] = m;
        }
      }
      if (version >= 4) t.midi_channel = r.u8() & 15;
      if (version >= 5)
        for (int& cc : t.midi_cc) cc = r.u8() & 127;
      if (version >= 6) t.sampler.slice_transients = r.u8() != 0;
      if (version >= 7)
        for (Modulator& m : t.mods) m.retrigger = r.u8() != 0;
      if (version >= 8)
        for (KitSlot& k : t.sampler.kit) k.decay = std::max(0.0f, std::min(1.0f, r.f32()));
      if (version >= 9) t.macro.arp_rate = ArpRate(std::min<uint8_t>(r.u8(), kNumArpRates - 1));
      if (version >= 10) t.sampler.preset = r.str();
      if (version >= 11) t.tone.hp_cutoff = std::max(0.0f, std::min(1.0f, r.f32()));
      if (version >= 12)
        for (KitSlot& k : t.sampler.kit)
          for (float* v : {&k.send_chorus, &k.send_delay, &k.send_reverb}) *v = std::max(0.0f, std::min(1.0f, r.f32()));
      if (version >= 13) t.timing_ms = std::max(-kTimingMs, std::min(kTimingMs, int(r.i32())));
      if (version >= 14) {
        const int s = r.u8();
        t.swing = s == 255 ? kSwingSong : std::max(kSwingStraight, std::min(kSwingMax, s));
      }
      if (version >= kTrakVersionWithPerformanceArp) {
        auto& a = t.performance_arp;
        a.mode = PerfArpMode(r.u8());
        a.rate = PerfArpRate(r.u8());
        a.gate_percent = r.u8();
        a.pattern = PerfArpPattern(r.u8());
        a.chord = PerfArpChord(r.u8());
        if (!r.ok() || !perf_arp_valid(a)) {
          error = "invalid or truncated track arpeggiator settings";
          return false;  // leave caller's existing project untouched
        }
      }
      if (format == kProjectFormatGrain && (version < 14 || version > kTrakVersionWithGrain)) {
        error = "unsupported grain track version";
        return false;
      }
      if (version == kTrakVersionWithGrain) {
        if (format != kProjectFormatGrain) { error = "missing grain project format"; return false; }
        for (float* v : {&t.sampler.grain_position, &t.sampler.grain_size, &t.sampler.grain_density}) {
          *v = r.f32();
          if (!r.ok() || !std::isfinite(*v) || *v < 0 || *v > 1) { error = "invalid grain settings"; return false; }
        }
        have_grain_tail = true;
      }
      if (r.ok() && p.tracks.size() < size_t(kMaxTracks)) p.tracks.push_back(std::move(t));
    } else if (std::memcmp(tag, "MMTX", 4) == 0) {
      auto version = r.u16(), index = r.u16();
      if ((version != 1 && version != 2) || index >= p.tracks.size() || index >= kMaxTracks || matrix_seen[index] ||
          !read_matrix(r, p.tracks[index].matrix, version)) {
        error = "Invalid modulation matrix";
        return false;
      }
      matrix_seen[index] = true;
    } else if (std::memcmp(tag, "KTFX", 4) == 0) {
      auto version = r.u16(), index = r.u16();
      if (version != 1 || index >= p.tracks.size() || index >= kMaxTracks || ktfx_seen[index]) {
        error = "Invalid kit slot FX";
        return false;
      }
      for (KitSlot& k : p.tracks[index].sampler.kit) {
        k.filter = r.f32();
        k.drive = r.f32();
        k.start = r.f32();
      }
      if (!r.ok() || !r.at_end() || !valid_kit_fx(p.tracks[index])) {
        error = "Invalid kit slot FX";
        return false;
      }
      ktfx_seen[index] = true;
    } else if (std::memcmp(tag, "SMFX", 4) == 0) {
      auto version = r.u16(), index = r.u16();
      if (version != 1 || index >= p.tracks.size() || index >= kMaxTracks || smfx_seen[index]) {
        error = "Invalid sampler FX";
        return false;
      }
      auto& sm = p.tracks[index].sampler;
      sm.fit_bars = r.u8();
      sm.grain_spray = r.f32();
      sm.grain_scatter = r.f32();
      sm.grain_spread = r.f32();
      if (!r.ok() || !r.at_end() || !valid_sampler_fx(p.tracks[index])) {
        error = "Invalid sampler FX";
        return false;
      }
      smfx_seen[index] = true;
    } else if (std::memcmp(tag, "CLIP", 4) == 0 || (session && std::memcmp(tag, "SCLP", 4) == 0)) {
      Clip cl;
      cl.session_only = std::memcmp(tag, "SCLP", 4) == 0;
      have_standalone |= cl.session_only;
      const uint16_t version = r.u16();
      cl.id = r.u32();
      cl.track = r.u8();
      cl.name = r.str();
      cl.length = r.i32();
      cl.next_note_id = r.u32();
      uint32_t n = r.u32();
      for (uint32_t i = 0; i < n && r.ok(); ++i) {
        Note note;
        note.id = r.u32();
        note.start = r.i32();
        note.length = r.i32();
        note.pitch = r.u8();
        note.velocity = r.u8();
        note.probability = r.u8();
        note.glide = r.u8() != 0;
        // Read every stored lock, keeping as many as this build supports.
        const int stored = r.u8();
        for (int k = 0; k < stored && r.ok(); ++k) {
          ParamLock lock{ParamId(r.u16()), 0};
          lock.value = r.f32();
          if (k < kMaxLocksPerNote) note.locks[note.num_locks++] = lock;
        }
        cl.notes.push_back(note);
      }
      if (version >= 2) {
        const int lanes = r.u8();
        for (int li = 0; li < lanes && r.ok(); ++li) {
          Lane lane;
          lane.param = ParamId(r.u16());
          const bool performance = performance_target(lane.param) != PerformanceTarget::Off;
          const uint32_t pts = r.u32();
          for (uint32_t k = 0; k < pts && r.ok(); ++k) {
            LanePoint pt;
            pt.tick = r.i32();
            pt.value = r.f32();
            if (performance) pt.value = performance_value(pt.value);
            lane.points.push_back(pt);
          }
          if (li < kMaxLanesPerClip) cl.lanes.push_back(std::move(lane));
        }
      }
      if (version >= kClipVersionWithMutedNotes) {
        for (size_t i = 0; i < cl.notes.size() && r.ok(); i += 8) {
          const uint8_t mask = r.u8();
          for (size_t bit = 0; bit < 8 && i + bit < cl.notes.size(); ++bit)
            cl.notes[i + bit].enabled = (mask & (1u << bit)) == 0;
        }
        for (Note& note : cl.notes) if (!note.enabled && r.ok()) note.probability = r.u8();
      }
      if (r.ok()) p.clips.push_back(std::move(cl));
    } else if (session && std::memcmp(tag, "SESS", 4) == 0) {
      const uint16_t version = r.u16();
      layout_tracks = r.u8();
      const int rows = r.u8();
      if (loaded.present || version != 1 || layout_tracks > kMaxTracks || rows != SessionFileLayout::kRows) {
        error = "invalid or unsupported Session layout";
        return false;
      }
      loaded.present = true;
      for (int i = 0; i < layout_tracks; ++i) for (auto& slot : loaded.tracks[size_t(i)]) {
        slot.clip = r.u32();
        const int stop_bit = r.u8();
        if (stop_bit > 1 || (slot.clip && stop_bit)) {
          error = "invalid Session slot";
          return false;
        }
        slot.stop = stop_bit != 0;
      }
    } else if (std::memcmp(tag, "FILL", 4) == 0) {
      const uint16_t version = r.u16();
      const int tracks = r.u8();
      if (!r.ok() || format < kProjectFormatFill || fill_tracks >= 0 ||
          version != 1 || tracks > kMaxTracks ||
          len != size_t(3 + kFillRows + 4 * kFillRows * tracks)) {
        error = "invalid or unsupported Fill layout";
        return false;
      }
      fill_tracks = tracks;
      for (uint8_t& bars : loaded.fill_bars) bars = r.u8();
      for (int t = 0; t < tracks; ++t)
        for (ClipId& id : loaded.fill_tracks[t]) id = r.u32();
    } else if (std::memcmp(tag, "SONG", 4) == 0) {
      if (!session) {
        // The Arrangement-only API historically skips SCLP/SESS. Preserve this for
        // old files, but validate a new chain and its references before projecting it.
        SessionFileLayout checked;
        Project projected;
        if (!load_project(data, size, projected, error, &checked)) return false;
        auto& clips = projected.clips;
        clips.erase(std::remove_if(clips.begin(), clips.end(),
                                  [](const Clip& c) { return c.session_only; }), clips.end());
        out = std::move(projected);
        return true;
      }
      const uint16_t version = r.u16();
      const int count = r.u8();
      if (have_song || version != kSongVersion || count < 1 || count > kMaxSongSections) {
        error = "invalid or unsupported Song chain";
        return false;
      }
      have_song = true;
      loaded.song.reserve(size_t(count));
      for (int i = 0; i < count; ++i) {
        SongFileSection s;
        s.row = r.u8();
        s.repeats = r.u8();
        s.caption = r.str(kMaxSongCaptionBytes);
        if (!r.ok() || !s.valid()) {
          error = "invalid Song section";
          return false;
        }
        loaded.song.push_back(std::move(s));
      }
      if (!r.at_end()) {
        error = "unexpected data in Song chain";
        return false;
      }
    }
#if TWILL_PLUGINS
    else if (std::memcmp(tag, "PLUG", 4) == 0) {
      r.u16();  // version 1
      const size_t track = r.u8();
      PluginSettings pl;
      pl.id = r.str();
      pl.path = r.str();
      pl.name = r.str();
      pl.slot = r.u32();
      pl.state = r.raw();
      if (r.ok()) plugs.emplace_back(track, std::move(pl));
    }
#endif
    // Unknown chunks, and anything newer at the end of a known one, are skipped.
    if (!r.ok()) {
      error = "project file is damaged";
      return false;
    }
    r.set_end(file_end);
    r.seek(stop);
  }
  if (!r.ok()) {
    error = "project file is truncated";
    return false;
  }
  if (!have_proj) {
    error = "project file has no project settings";
    return false;
  }
  if (format == kProjectFormatGrain && ((!have_grain_tail && !grain_clip_data(p)) ||
      grain_features != ((fill_tracks >= 0 ? 1 : 0) | (route_tracks >= 0 ? 2 : 0) |
                         (action_features >= 0 ? 4 : 0)))) {
    error = "missing grain settings or required project features";
    return false;
  }
  if ((format == kProjectFormatActions || (format == kProjectFormatGrain && action_features >= 0)) &&
      action_features != ((fill_tracks >= 0 ? 1 : 0) | (route_tracks >= 0 ? 2 : 0))) {
    error = "missing Arrangement actions or required project features";
    return false;
  }
  if (ifx2_seen && route_tracks < 0) {
    error = "IFX2 chunk requires ROUT chunk";
    return false;
  }
  if (format == kProjectFormatRouting || route_tracks >= 0) {
    if (route_tracks != int(p.tracks.size())) {
      error = "missing mix routing layout or track count mismatch";
      return false;
    }
    for (size_t i = 0; i < p.tracks.size(); ++i) {
      p.tracks[i].mix_group = routes[i];
      p.tracks[i].insert_fx = track_inserts[i];
    }
    if (ifx2_seen) {
      if (ifx2_tracks != int(p.tracks.size())) {
        error = "IFX2 track count mismatch";
        return false;
      }
      auto apply_fx2 = [](InsertFxSettings& dst, const CreativeFxPayload& src) {
        dst.fx_mode = src.fx_mode;
        dst.fx_a = src.fx_a;
        dst.fx_b = src.fx_b;
        dst.fx_c = src.fx_c;
        dst.fx_mix = src.fx_mix;
      };
      for (size_t i = 0; i < p.tracks.size(); ++i) apply_fx2(p.tracks[i].insert_fx, track_ifx2[i]);
      for (size_t g = 0; g < p.group_inserts.size(); ++g) apply_fx2(p.group_inserts[g], group_ifx2[g]);
      apply_fx2(p.master_insert, master_ifx2);
    }
    if (!valid_mix_routing(p) || !valid_insert_fx(p)) {
      error = "invalid track mixer routing or insert destination";
      return false;
    }
    if (routing_with_bus_comp != has_bus_comp(p) || routing_with_inserts != has_insert_fx_settings(p) ||
        (!routing_with_inserts && !has_mix_routing(p))) {
      error = "empty routing or insert feature";
      return false;
    }
  }
  if (proj_version < 9) {  // seven delay times then, 1/16 to 1/2: the same times among today's nine
    auto move = [](float v) { return float(std::max(0, std::min(6, int(v * 6 + 0.5f))) + 1) / (kDelayDivisions - 1); };
    p.mix.delay_time = move(p.mix.delay_time);
    for (Clip& cl : p.clips)
      for (Lane& lane : cl.lanes)
        if (lane.param == kParamDelayTime)
          for (LanePoint& pt : lane.points) pt.value = move(pt.value);
  }
#if TWILL_PLUGINS
  for (auto& [track, pl] : plugs)
    if (track < p.tracks.size()) p.tracks[track].plugin = std::move(pl);
#endif
  if (session) {
    if ((format == kProjectFormatFill || fill_tracks >= 0) && (!loaded.present || fill_tracks != int(p.tracks.size()) ||
                                       !loaded.has_fill() || !loaded.valid_fill(p))) {
      error = "Fill layout or Clip references do not match this project";
      return false;
    }
    if (((have_standalone || have_song) && !loaded.present) ||
        (loaded.present && size_t(layout_tracks) != p.tracks.size())) {
      error = "Session layout does not match the project's tracks";
      return false;
    }
    for (int i = 0; i < layout_tracks; ++i) for (const auto& slot : loaded.tracks[size_t(i)]) {
      if (!slot.clip) continue;
      const Clip* clip = p.find_clip(slot.clip);
      if (!clip || clip->loopLengthTicks() <= 0 || std::count_if(p.clips.begin(), p.clips.end(),
          [&](const Clip& c) { return c.id == slot.clip; }) != 1) {
        error = "invalid Session clip reference";
        return false;
      }
    }
    *session = std::move(loaded);
  }
  out = std::move(p);
  return true;
}

}  // namespace twill
