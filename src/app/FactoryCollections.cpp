// Original Twill Move patch designs and scores. The only sample sources are the existing CC0
// one-shots in assets/factory/ (see its README.md and LICENSE); no multi or host paths.
#include "app/FactoryCollections.h"

#include <algorithm>
#include <cmath>
#include <cstddef>

#include "app/FactorySounds.h"

namespace twill {
namespace {

enum Role { Kit, Bass, Piano, Lead, Pluck, Pad, Keys, Atmos };
constexpr int N = kFactoryRoleCount;
const char* const titles[] = {"Late Train", "Basement", "After Rain"};
// Labels describe the engine's existing Timbre / Morph pair (Cutoff / Drive on the kit).
constexpr FactoryVoice voices[][N] = {
    {{"lt.kit", "Kit", "Night Bus", "Air", "Drive", .19f, .10f},
     {"lt.bass", "Bass", "Round Trip", "Bite", "Shape", .19f, .17f},
     {"lt.piano", "Piano", "Soft Tines", "Tine", "Feedback", .13f, .13f},
     {"lt.lead", "Lead", "Half Breath", "Vowel", "Shape", .14f, .22f},
     {"lt.pluck", "Pluck", "Ticket", "Pick", "Ring", .18f, .13f},
     {"lt.pad", "Pad", "Night Glass", "Bloom", "Register", .14f, .16f},
     {"lt.keys", "Keys", "Signal", "Sheen", "Slope", .12f, .18f},
     {"lt.atmos", "Atmos", "Rails", "Grain", "Resonance", .23f, .12f}},
    {{"bs.kit", "Kit", "Short Room", "Air", "Drive", .20f, .11f},
     {"bs.bass", "Bass", "Rubber", "Cutoff", "Shape", .10f, .15f},
     {"bs.piano", "Piano", "Cellar Stab", "Fold", "Pulse", .15f, .20f},
     {"bs.lead", "Lead", "Glass Wire", "Edge", "Feedback", .14f, .14f},
     {"bs.pluck", "Pluck", "Pulse Key", "Bend", "Pulse", .11f, .15f},
     {"bs.pad", "Pad", "Smoke", "Wave X", "Wave Y", .17f, .18f},
     {"bs.keys", "Keys", "Chrome", "Strike", "Ring", .16f, .14f},
     {"bs.atmos", "Atmos", "Dust Fall", "Density", "Scatter", .18f, .16f}},
    {{"ar.kit", "Kit", "Soft Room", "Air", "Drive", .20f, .07f},
     {"ar.bass", "Bass", "Undertow", "Body", "Slope", .12f, .13f},
     {"ar.piano", "Piano", "Felt", "Tine", "Feedback", .12f, .10f},
     {"ar.lead", "Lead", "Mist", "Wave X", "Wave Y", .14f, .12f},
     {"ar.pluck", "Pluck", "Drops", "Pick", "Ring", .19f, .16f},
     {"ar.pad", "Pad", "Canopy", "Bloom", "Register", .12f, .18f},
     {"ar.keys", "Keys", "Water Bell", "Strike", "Ring", .11f, .16f},
     {"ar.atmos", "Atmos", "Rain Bed", "Density", "Scatter", .19f, .12f}}};

struct Patch {
  int engine, poly;
  float harmonics, timbre, morph, cutoff;
  float attack, decay, sustain, release;  // seconds, seconds, amplitude, seconds
  float level, pan, chorus, delay, room;
};

// Engine 10 uses the 2:1 and 1:1 plateaus of Plaits' FM frequency table; voice dynamics
// open the index, not the ratio. String-machine registration starts at unison (no forced chord).
constexpr Patch patches[][N] = {
    {{-1, 1, 0, 0, 0, .91f, 0, .1f, 1, .03f, .69f, 0, 0, 0, .025f},
     {8, 1, .50f, .28f, .32f, .54f, .004f, .20f, .66f, .074f, .59f, 0, 0, 0, .015f},
     {10, 4, 61.f/128, .12f, .48f, .78f, .005f, .73f, .31f, .32f, .38f, -.10f, .11f, .04f, .17f},
     {11, 1, .28f, .37f, .54f, .72f, .027f, .19f, .83f, .15f, .37f, .13f, .03f, .19f, .12f},
     {19, 2, .32f, .53f, .32f, .70f, .003f, .19f, .09f, .11f, .39f, -.28f, 0, .095f, .08f},
     {6, 3, 0, .31f, .32f, .68f, .32f, .84f, .67f, .75f, .27f, .21f, .24f, .03f, .23f},
     {12, 2, .39f, .21f, .45f, .72f, .003f, .36f, .06f, .29f, .32f, .30f, .02f, .16f, .21f},
     {17, 1, .38f, .71f, .21f, .72f, .47f, .81f, .35f, .82f, .19f, -.14f, .10f, .03f, .27f}},
    {{-1, 1, 0, 0, 0, .94f, 0, .1f, 1, .03f, .74f, 0, 0, 0, .015f},
     {0, 1, .19f, .38f, .20f, .65f, .003f, .17f, .42f, .05f, .63f, 0, 0, 0, 0},
     {9, 3, .43f, .18f, .47f, .62f, .009f, .14f, .16f, .11f, .31f, -.14f, .12f, .12f, .11f},
     {10, 1, 30.f/128, .26f, .49f, .71f, .011f, .24f, .54f, .14f, .39f, .13f, .03f, .24f, .12f},
     {1, 2, .34f, .24f, .32f, .69f, .004f, .12f, .08f, .085f, .31f, -.29f, .05f, .18f, .06f},
     {13, 3, .32f, .45f, .38f, .59f, .21f, .54f, .81f, .55f, .26f, .16f, .31f, .03f, .17f},
     {20, 2, .36f, .46f, .46f, .77f, .003f, .28f, .11f, .17f, .34f, .36f, .02f, .13f, .27f},
     {18, 1, .42f, .68f, .32f, .75f, .12f, .34f, .53f, .36f, .21f, -.21f, .04f, .20f, .17f}},
    {{-1, 1, 0, 0, 0, .78f, 0, .1f, 1, .03f, .54f, 0, 0, 0, .09f},
     {12, 1, .24f, .085f, .70f, .53f, .024f, .45f, .61f, .16f, .57f, 0, 0, 0, .03f},
     {10, 4, 30.f/128, .075f, .44f, .64f, .013f, 1.2f, .18f, .57f, .40f, -.12f, .07f, .04f, .24f},
     {13, 1, .22f, .32f, .61f, .66f, .092f, .40f, .72f, .63f, .36f, .17f, .15f, .21f, .30f},
     {19, 2, .41f, .43f, .59f, .63f, .009f, .48f, .18f, .34f, .32f, -.30f, .07f, .22f, .25f},
     {6, 3, 0, .24f, .53f, .56f, .61f, 1.2f, .79f, 1.5f, .32f, .12f, .20f, .025f, .33f},
     {20, 2, .54f, .27f, .64f, .69f, .005f, .69f, .08f, .59f, .31f, .29f, .08f, .22f, .31f},
     {18, 1, .62f, .48f, .19f, .67f, .72f, 1.5f, .78f, 1.1f, .24f, -.08f, .18f, .06f, .38f}}};

void dress_kit(Track& t, int set) {
  auto& kit = t.sampler.kit;
  auto change = [&](int pitch, const char* sample) {
    kit[pitch - kKitFirstNote].sample = std::string(kFactoryFolder) + "/" + sample;
  };
  if (set == 2) change(36, "58 Kick Soft.wav");
  if (set == 1) change(39, "54 Clap 2.wav");
  if (set != 0) change(38, "55 Snare 3.wav");
  if (set == 2) change(42, "53 Closed Hat Color.wav");
  if (set != 2) change(46, "46 Open Hat Short.wav");
  change(49, "52 Cymbal Short.wav");
  kit[0].tune = set == 0 ? -1.f : set == 1 ? 1.f : -3.f;
  kit[0].decay = set == 0 ? .65f : set == 1 ? .60f : .74f;
  kit[2].send_reverb = set == 2 ? .29f : .14f;
  kit[3].send_reverb = .16f;
  kit[6].level = set == 1 ? .58f : .48f;
  kit[6].pan = -.17f;
  kit[10].pan = .19f;
  kit[10].decay = set == 2 ? .65f : .53f;
  kit[10].send_reverb = .11f;
  kit[13].level = .37f;
  // Keep GM note mapping and the factory open/closed/pedal hat choke group.
}

constexpr Tick step = kTicksPerQuarter / 4, bar = 16 * step;
struct Harmony {
  int root, chord[3], melody[4];
};
// Roots are bass pitches. The upper three voices are explicitly voiced, not a transposed block.
constexpr Harmony changes[][4] = {
    {{38, {53, 60, 64}, {69, 72, 76, 74}}, {31, {53, 59, 64}, {71, 69, 67, 64}},
     {36, {52, 59, 62}, {67, 71, 74, 76}}, {33, {55, 60, 64}, {72, 71, 69, 67}}},
    {{33, {55, 60, 64}, {76, 72, 69, 67}}, {29, {53, 57, 64}, {69, 72, 76, 77}},
     {36, {55, 60, 64}, {76, 79, 76, 72}}, {31, {55, 59, 62}, {71, 74, 69, 67}}},
    {{41, {57, 60, 64}, {72, 76, 77, 81}}, {33, {55, 60, 64}, {76, 72, 69, 67}},
     {31, {53, 58, 62}, {70, 69, 67, 65}}, {36, {53, 55, 62}, {67, 65, 64, 60}}}};

void note(Clip& c, Tick at, int pitch, Tick duration, int velocity) {
  Note n;
  n.id = c.next_note_id++;
  n.start = at;
  n.pitch = uint8_t(pitch);
  n.velocity = uint8_t(velocity);
  n.length = std::min(c.length - at, duration);
  c.notes.push_back(n);
}

void fill(Clip& c, Tick at, int set) {
  for (int i = 0; i < 6; ++i) {
    constexpr int pitches[3][6] = {{38, 48, 45, 38, 41, 44}, {36, 39, 37, 39, 38, 46}, {42, 37, 41, 44, 45, 49}};
    constexpr int times[] = {0, 4, 7, 10, 12, 14};
    note(c, at + times[i] * step, pitches[set][i], step, 67 + i * 7 - (set == 2 ? 28 : 0));
  }
}

void drums(Clip& c, int set, int b, bool chorus) {
  const Tick o = b * bar;
  auto tap = [&](int s, int pitch, int v, int lag = 0) { note(c, o + s * step + lag, pitch, step, v); };
  if (set == 2) {
    tap(0, 36, 80);
    tap(8, 38, 62, 39);
    if (b & 1) tap(11, 36, 58);
    for (int s : {2, 6, 10, 14}) tap(s, s == 14 && (b & 1) ? 46 : 42, 43 + (s % 3) * 8, 26);
    if (chorus) tap(13, 37, 47);
    return;
  }
  if (set == 1) {
    for (int s : {0, 4, 8, 12}) tap(s, 36, 113);
    for (int s : {4, 12}) tap(s, 39, 98, 9);
    for (int s : {2, 6, 10, 14}) tap(s, 46, 82);
    for (int s : {0, 4, 8, 12}) tap(s, 42, 55);
    if (chorus) for (int s : {3, 11, 15}) tap(s, 37, 53, 28);
    return;
  }
  tap(0, 36, 114);
  tap(chorus ? 6 : 7, 36, 96);
  tap(10, 36, 103);
  if (b & 1) tap(15, 36, 75);
  for (int s : {4, 12}) tap(s, 38, 99, 30);
  if (chorus) tap(12, 39, 78, 18);
  tap(9, 38, 42, 32);
  for (int s = 0; s < 16; s += 2)
    tap(s, s == 14 && (b & 1) ? 46 : 42, s % 4 ? 74 : 52, s % 4 ? 17 : 0);
}

struct Section {
  const char* caption;
  int mask;   // one bit per role
  int bars, repeats;
  bool chorus, lift, outro;
};

constexpr Section train[] = {
    {"Window",   0x84, 4, 2, false, false, false},
    {"Wheels",   0x87, 4, 2, false, false, false},
    {"Crossing", 0x97, 4, 2, false, false, false},
    {"Neon",     0xff, 4, 2, true,  false, false},
    {"Tunnel",   0xe5, 8, 1, false, false, false},
    {"Neon II",  0xff, 4, 2, true,  false, false},
    {"Last car", 0xff, 8, 1, true,  true,  false},
    {"Platform", 0xaf, 8, 1, false, false, true}};
constexpr Section club[] = {
    {"Door", 0x93, 4, 1, false, false, false}, {"Stab", 0x37, 4, 1, true, false, false},
    {"Room", 0xff, 4, 1, true, true, false}, {"Lights", 0xb5, 4, 1, false, false, true}};
constexpr Section rain[] = {
    {"Drops", 0xd4, 4, 1, false, false, false}, {"Canopy", 0xa7, 4, 1, false, false, false},
    {"Clearing", 0xff, 4, 1, true, false, false}, {"Mist", 0xe4, 4, 1, false, false, true}};

void write_part(Clip& c, int set, int role, int row, const Section& section) {
  for (int b = 0; b < section.bars; ++b) {
    const Tick o = b * bar;
    const int left = section.bars - b;
    const auto& h = changes[set][b % 4];
    const bool room = set == 1, airy = set == 2;
    const bool break_down = !set && row == 4;
    const bool solo = (!set && (row == 0 || break_down)) || (airy && row == 0);
    const bool wide = section.chorus;
    const int lift = section.lift && left <= 2 ? 12 : 0;
    const int soften = section.outro ? (b * 38 / section.bars) : 0;
    if (section.outro && ((role == Kit && b >= 2) || (role == Bass && b >= 3) ||
                          (role == Lead && b >= 4) || (role == Pad && left <= 2) ||
                          (role == Pluck && left <= 1) || (role == Keys && left <= 1))) continue;
    // A rest at the end leaves space for the delay and the slow release of the final notes.
    if (section.outro && left == 1) {
      if (role == Piano) {
        for (int pitch : changes[set][0].chord) note(c, o, pitch, 6 * step, 48);
        note(c, o, changes[set][0].root + 12, 7 * step, 58);
      }
      continue;
    }
    switch (role) {
      case Kit:
        if (break_down) {
          if (left == 1) fill(c, o, set);
        } else {
          drums(c, set, b, wide);
        }
        break;
      case Bass:
        if (room) {
          for (int s : {2, 6, 10, 14})
            note(c, o + s * step, h.root + (s == 10 && (b & 1) ? 12 : 0), step + 85, s == 2 ? 108 : 92);
          if (wide) note(c, o + 9 * step, h.root + 7, step - 35, 63);
        } else if (airy) {
          note(c, o + 28, h.root, 9 * step, 90);
          note(c, o + 11 * step, h.root + 7, 3 * step, 61);
        } else {
          note(c, o, h.root, 5 * step + 26, 106 - soften);
          note(c, o + 7 * step, h.root + (b % 2 ? 12 : 7), step + 78, 76);
          note(c, o + 10 * step + 16, h.root, 3 * step, 94 - soften);
          if (wide) note(c, o + 14 * step, h.root + 12, step + 20, 69);
        }
        break;
      case Piano: {
        const int start = room ? 2 : ((b & 1) && !airy ? 1 : 0);
        const int sustain = room ? 2 : airy || break_down ? 12 : 8;
        if (solo) note(c, o, h.root + 12, 10 * step, 78);
        for (int j = 0; j < 3; ++j) {
          const int pitch = h.chord[j] + (wide && j == 2 ? 12 : 0);
          note(c, o + start * step + j * 13, pitch, sustain * step - 36,
               81 + j * 4 - soften - (room || solo ? 0 : 8));
          if (!airy && !break_down)
            note(c, o + (room ? 11 : 10) * step + 16 + j * 8, h.chord[j], 2 * step, 62 + j * 5 - soften);
        }
        // Last eighth anticipates the next chord. Only the pickup is lightly behind the grid.
        if (!room && !section.outro && !break_down)
          note(c, o + 14 * step + 24, changes[set][(b + 1) % 4].melody[0], 2 * step - 24, 70 + b % 4);
        break;
      }
      case Lead:
        if (room) {
          note(c, o + 3 * step, h.melody[0] + lift, 3 * step, 93);
          note(c, o + 8 * step, h.melody[2] + lift, 2 * step, 83);
          note(c, o + 13 * step, h.melody[3] + lift, 2 * step, 79);
        } else if (airy) {
          note(c, o + step, h.melody[1], 8 * step, 82);
          note(c, o + 10 * step, h.melody[3], 5 * step, 68);
        } else {
          constexpr int points[] = {1, 6, 8, 13}, lengths[] = {4, 2, 4, 2}, dynamics[] = {88, 67, 101, 76};
          for (int i = 0; i < ((b % 4 == 3) ? 3 : 4); ++i)
            note(c, o + points[i] * step + (i == 0 ? 22 : 0), h.melody[i] + lift,
                 lengths[i] * step - 15, dynamics[i] - soften);
        }
        break;
      case Pluck:
        for (int i = 0; i < (airy ? 2 : 3); ++i) {
          const int s = airy ? 3 + 8 * i : room ? 1 + 5 * i : 3 + 4 * i;
          note(c, o + s * step + (i == 1 ? 24 : 0), h.chord[(b + i) % 3] + 12,
               airy ? 3 * step : step, 78 - 9 * i - soften);
        }
        break;
      case Pad:
        for (int i = 1; i <= 2; ++i)
          note(c, o + i * 22, h.chord[i], bar - 100, (airy ? 76 : 66) - soften);
        break;
      case Keys:
        if (b % 2 || airy) {
          note(c, o + 5 * step, h.melody[1] + (room ? 0 : 12), 2 * step, 71 - soften);
          note(c, o + 12 * step, h.melody[3] + (room ? 0 : 12), 3 * step, 60 - soften);
        }
        break;
      case Atmos:
        if (airy || !(b & 1)) note(c, o, h.root + (room ? 36 : 24), (airy ? 14 : 10) * step, 64 - soften);
        break;
    }
  }
  c.sort();
}

template <std::size_t Rows>
void score(Project& p, SessionFileLayout& layout, int set, const Section (&sections)[Rows]) {
  static_assert(Rows <= SessionFileLayout::kRows, "Score exceeds the Session grid");
  Tick cursor = 0;
  for (int row = 0; row < int(Rows); ++row) {
    const Section& section = sections[row];
    const Tick span = section.bars * bar;
    layout.song.push_back({row, section.repeats, section.caption});
    for (int role = 0; role < N; ++role) {
      auto& slot = layout.tracks[role][row];
      if (!(section.mask & (1 << role))) {
        // Explicitly release a departing voice; a continuing rest is a usable empty slot.
        slot.stop = row == 0 || (sections[row - 1].mask & (1 << role));
        continue;
      }
      // Separate IDs between sections, including the two choruses; the corresponding Arrangement
      // occurrence and that scene deliberately share one editable source.
      auto& c = p.add_clip(role, span);
      c.name = section.caption;
      write_part(c, set, role, row, section);
      slot.clip = c.id;
      p.tracks[role].arrangement.push_back({cursor, c.id, 0, span * section.repeats});
    }
    cursor += span * section.repeats;
  }
  p.loop_end = cursor;
  // Fill has an independent ID; never alias an arranged source into a transient Fill cell.
  auto& variation = p.add_clip(Kit, bar);
  variation.name = "Turnaround";
  variation.session_only = true;
  fill(variation, 0, set);
  variation.sort();
  layout.fill_tracks[Kit][0] = variation.id;
}
}  // namespace

const char* factory_collection_name(int collection) {
  return titles[std::clamp(collection, 0, kFactoryCollectionCount - 1)];
}

const FactoryVoice& factory_voice(int collection, int role) {
  return voices[std::clamp(collection, 0, kFactoryCollectionCount - 1)][std::clamp(role, 0, N - 1)];
}

Track factory_voice_track(int collection, int role) {
  const int set = std::clamp(collection, 0, kFactoryCollectionCount - 1);
  role = std::clamp(role, 0, N - 1);
  const Patch& v = patches[set][role];
  Track t = role == Kit ? factory_kit_track() : Track{};
  t.name = voices[set][role].name;
  t.colour = uint32_t(role);
  t.voices = v.poly;
  t.level = v.level;
  t.pan = v.pan;
  t.send_chorus = v.chorus;
  t.send_delay = v.delay;
  t.send_reverb = v.room;
  t.tone.cutoff = v.cutoff;
  t.tone.filter = role == Pad || role == Atmos ? FilterType::LowHighPass : FilterType::LowPass;
  t.tone.hp_cutoff = role == Pad ? .28f : role == Atmos ? .33f : 0.f;
  if (role == Kit) {
    dress_kit(t, set);
    t.tone.drive = set == 1 ? .05f : .02f;
    return t;
  }
  t.macro.engine = v.engine;
  t.macro.harmonics = v.harmonics;
  t.macro.timbre = v.timbre;
  t.macro.morph = v.morph;
  t.tone.amp_mode = 1;
  t.tone.attack = env_value(v.attack);
  t.tone.decay = env_value(v.decay);
  t.tone.sustain = v.sustain;
  t.tone.release = env_value(v.release);
  if (role == Piano || role == Bass || role == Pluck) {
    auto& m = t.mods[0];
    m.type = ModType::Velocity;
    m.dest = role == Piano ? kParamTimbre : kParamCutoff;
    m.depth = role == Piano ? (set == 2 ? .11f : .20f) : .14f;
  }
  if (role == Pad || role == Atmos) {
    auto& m = t.mods[0];
    m.type = ModType::Lfo;
    m.dest = role == Pad ? kParamCutoff : kParamTimbre;
    m.depth = .055f;
    m.retrigger = false;
    m.sync = true;
    m.rate = role == Pad ? 0.f : 1.f / 6.f;
  }
  return t;
}

int factory_voice_index(const Track& track) {
  // No serialization extension or name matching. Ignore the editable performance pair and
  // changed asset locations in portable copies; the other voicing attributes identify the patch.
  if (!is_kit(track) && track.instrument != InstrumentType::Macro) return -1;
  // libm may round log10 differently on a second device reading the same f32 envelope.
  const auto envelope = [](float stored, float seconds) { return std::abs(stored - env_value(seconds)) < .00001f; };
  for (int set = 0; set < kFactoryCollectionCount; ++set) {
    if (is_kit(track)) {
      const auto& k = track.sampler.kit;
      if (k[0].tune == (set == 0 ? -1.f : set == 1 ? 1.f : -3.f) &&
          k[0].decay == (set == 0 ? .65f : set == 1 ? .60f : .74f) &&
          k[6].pan == -.17f && k[10].pan == .19f && k[2].send_reverb == (set == 2 ? .29f : .14f))
        return set * N;
      continue;
    }
    for (int r = Bass; r < N; ++r) {
      const Patch& v = patches[set][r];
      if (track.macro.engine == v.engine && track.macro.harmonics == v.harmonics &&
          track.voices == v.poly && track.tone.amp_mode == 1 &&
          envelope(track.tone.attack, v.attack) && envelope(track.tone.decay, v.decay) &&
          track.tone.sustain == v.sustain && envelope(track.tone.release, v.release))
        return set * N + r;
    }
  }
  return -1;
}

Project factory_collection(int collection, bool demo, SessionFileLayout& layout) {
  const int set = std::clamp(collection, 0, kFactoryCollectionCount - 1);
  Project p;
  layout = {};
  layout.present = true;
  p.name = std::string(titles[set]) + (demo ? " Demo" : "");
  p.tempo = set == 0 ? 96.f : set == 1 ? 124.f : 78.f;
  p.key = set == 0 ? 2 : set == 1 ? 9 : 5;
  p.scale = set == 0 ? ScaleType::Dorian : set == 1 ? ScaleType::Minor : ScaleType::Major;
  p.loop = false;
  p.mix.master = .86f;
  p.mix.reverb_size = set == 2 ? .79f : set == 1 ? .39f : .57f;
  p.mix.reverb_tone = set == 2 ? .41f : .56f;
  p.mix.delay_feedback = set == 2 ? .41f : .27f;
  p.mix.delay_time = set == 1 ? .50f : .625f;
  p.tracks.reserve(N);
  for (int r = 0; r < N; ++r) p.tracks.push_back(factory_voice_track(set, r));
  if (demo) {
    if (set == 0) score(p, layout, set, train);
    else if (set == 1) score(p, layout, set, club);
    else score(p, layout, set, rain);
  }
  return p;
}
}  // namespace twill
