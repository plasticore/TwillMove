# Twill Move v1.0.0

**Standalone Handheld Groovebox & Music Workstation** (GPL-3.0)

[English](README.md) | [简体中文](README_ZH.md) · [Operation Manual (EN)](Docs/MANUAL_EN.md) | [操作手册（中文）](Docs/MANUAL_ZH.md) · [Build Guide](BUILDING.md) | [Releases](https://github.com/plasticore/TwillMove/releases)

---

## Visual Showcase

| Session View | Play View |
| --- | --- |
| ![Session View](Docs/images/screenshot-session.png) | ![Play View](Docs/images/screenshot-play.png) |
| **Performance Macro (PERF MACRO)** | **Synth Engine (Analog / Hyper saw)** |
| ![Performance Macro](Docs/images/screenshot-perf-macro.png) | ![Synth Engine](Docs/images/screenshot-synth.png) |

---

## What's New & Core Capabilities in v1.0.0

### 26 Categorized Synth Engines (5 Categories)
Organized into five browseable categories with **Stereo / Wide** voice output and a **24 dB/oct LP filter (`LowPass24`)**:
- **Analog** — led by native stereo `Hyper saw`, plus Virtual Analog, Swarm, and more
- **FM & Harm** — led by native stereo `4-op FM` (4 algorithms), plus 2-op / 6-op FM, Additive, and Wave terrain
- **Keys & Chord**
- **Phys & Vocal**
- **Drums & Noise**

### Handheld-First Parameter Caps & 4-Macro System
Strictly scoped, zero-scroll `SOUND` tabs keep every parameter reachable on a handheld screen while preserving the full **Mod Matrix**:
- `OSC`: ≤ 6 parameters
- `FILTER`: 4 parameters
- `ENV`: 4 parameters per stage
- `LFO`: 4 parameters
- `MACRO`: 4 named Macros (`M1`–`M4`)

### Dual Hall Stick Expressive Control
In `PLAY` mode on **TrimUI Brick Pro**, the dual Hall sticks directly control the 4 Macros live. Press **`L1 + R1`** (**Commit/Latch**) to lock or unlock macro positions mid-performance.

### 5 Sampler Modes & Non-Destructive BPM Warp
- **`Single`**, **`Slice`** (transient or grid), **`Kit`** (per-slot Start / DJ Filter / Drive), **`Multi`**, and **`Grain`** (direct `Spray` / `Scatter` / `Spread` controls with full `Keep last` & `ARP` support)
- **`Fit bars`** auto-repitch and offline WSOLA **`Warp copy`** (saves a non-destructive WAV to `samples/Warped/` with 1-step undo)

### 5 Ready-to-Play Factory Collections (40 Voices)
- **Late Train**
- **Basement**
- **After Rain**
- **Night Drive** (Synthwave)
- **Tape Dust** (Lo-Fi)

Each collection ships with curated **Demo** and **Starter** templates.

### Full Mixer, One-Click Sidechain & Creative FX
- **Stereo Inserts** per track, group, and master: `EQ`, `Compressor`, `BusComp`, `Duck` (`1/4`, `1/8`, Kick sidechain), `LoFi`, `Saturator` (`Tape` / `Tube` / `Fold`), `ModFx` (`Chorus` / `Phaser` / `Flanger`), `DualFilter`
- **Send FX**: stylized Reverb & Delay send presets

### Live Performance Suite
- **8-key scale/chord pads** with **Voice-Leading Chord ARP** (`Lead maj`, `Lead min`, `Lead M7`, `Lead m7`)
- **`Keep last`** retrospective phrase capture
- **6 Punch-in FX** in **`PERF MACRO`** (`R2 + Y`): `High Pass`, `Low Pass`, `Stutter`, `Tape Stop`, `Half Time`, `Wash`
- **Perform Action Timeline Recording** (`R1 + X` **`REC FX`**) with 1-step undo & Arrangement WAV export
- **Fill Scenes**, **Song mode**, **Tape** loop recorder, **Bounce**, and **Music Capture**

---

## Quick Install on TrimUI Brick Pro (NextUI)

1. Download `TwillMove.pak.zip` from [GitHub Releases](https://github.com/plasticore/TwillMove/releases).
2. Unzip it to:
   - `/mnt/SDCARD/Roms/TwillMoveProj (MUSIC)/Twill Move.pak/`
   - *(or)* `/mnt/SDCARD/Tools/tg5040/Twill Move.pak/`
3. User projects, samples, and exports are stored safely outside the `.pak` at `/mnt/SDCARD/TwillMove/`.

> **Audio Engine:** 48 kHz internal DSP with selectable **Low (512)** or **Safe (1024)** audio buffer.

---

## Hardware Performance

Measured on **TrimUI Brick Pro** (Allwinner A133P Cortex-A53 @ 1.8 GHz, 1024×768):
- **Demo song with effects:** ~**31.1%** single-core average CPU (**29.2%** median)
- **UI frame time:** ~**2.5 ms** (60 fps budget = 16.6 ms)

---

## Build from Source

Quick desktop build and test (macOS / Linux):

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

For ARM64 handheld cross-compilation instructions, see [BUILDING.md](BUILDING.md).

---

## Documentation Index

- [Operation Manual (English)](Docs/MANUAL_EN.md)
- [操作手册（简体中文）](Docs/MANUAL_ZH.md)
- [Menu Reference](Docs/RIFFTUCK_MENUS.md)
- [Grain Sampler Guide](Docs/GRAIN_SAMPLER.md)
- [Design Notes](Docs/DESIGN.md)
- [Build Guide](BUILDING.md)

---

## Upstream Credits, Third-Party Licenses & License

Twill Move is released under the **GNU General Public License v3.0** ([LICENSE](LICENSE)).

- **Upstream project:** [Liminal Kid / Twill Studio](https://github.com/LiminalKid/TwillStudio)
- **Mutable Instruments `eurorack` / Plaits & `stmlib`:** MIT License
- **pugixml:** MIT License
- **dr_libs:** Public Domain / MIT-0
- **Inter & Barlow Condensed fonts:** SIL Open Font License 1.1
- **Factory samples:** CC0 1.0 Universal
