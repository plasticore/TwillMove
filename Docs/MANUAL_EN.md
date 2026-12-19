# Twill Move v1.0.0 — Operation Manual

[中文操作手册](MANUAL_ZH.md) | [README](../README.md)

**Twill Move** is a standalone groovebox, synthesizer, sampler, and live performance workstation designed for the **TrimUI Brick Pro (TG4040 / NextUI)**. It unifies Arrangement, Session, Piano Roll (SEQ), Sound, and Mixer workflows around a shared clip model, with handheld-friendly controls, Dual Hall Stick expression, an 8-key voice-leading arpeggiator, granular synthesis, and real-time punch-in performance FX.

---

## Table of Contents

1. [Welcome & Quick Start (First 5 Minutes)](#1-welcome--quick-start-first-5-minutes)
2. [Installation, Hardware & Storage Layout](#2-installation-hardware--storage-layout)
3. [Global Controls & Menu Navigation](#3-global-controls--menu-navigation)
4. [View 1: Arrangement](#4-view-1-arrangement)
5. [View 2: Session](#5-view-2-session)
6. [View 3: Piano Roll (SEQ)](#6-view-3-piano-roll-seq)
7. [View 4: Sound (Instrument, Macros & Mod Matrix)](#7-view-4-sound-instrument-macros--mod-matrix)
8. [View 5: Mixer, Sidechain & Effects](#8-view-5-mixer-sidechain--effects)
9. [Play Mode, Dual Hall Sticks, Keep Last & 8-Key Voice-Leading ARP](#9-play-mode-dual-hall-sticks-keep-last--8-key-voice-leading-arp)
10. [PERF MACRO: 6 Punch-in FX & Perform Action Timeline Recording](#10-perf-macro-6-punch-in-fx--perform-action-timeline-recording)
11. [MIDI, Audio Settings, Project Format & Troubleshooting](#11-midi-audio-settings-project-format--troubleshooting)

---

## 1. Welcome & Quick Start (First 5 Minutes)

Twill Move ships with **5 Factory Collections** so you can hear the full engine immediately or start from a clean template:

| Collection | Character |
| --- | --- |
| **Late Train** | Warm, rolling nocturnal groove |
| **Basement** | Punchy, gritty underground rhythms |
| **After Rain** | Atmospheric textures and melodic space |
| **Night Drive** | Driving synthwave / electronic pulse |
| **Tape Dust** | Dusty, lo-fi saturated beats and chords |

### First 5-Minute Walkthrough

1. **Launch Twill Move** from your NextUI Music folder.
2. **Open the Main Menu** (`X` → **Main menu**, or **Song** tab) and browse the 5 Factory Collections.
3. **Audition Demo vs Starter**:
   - **Demo**: Loads a finished multi-track showcase project so you can explore Arrangement, Session, Mixer, and `PERF MACRO` right away.
   - **Starter**: Loads the same curated sound palette and routing with blank clips so you can write immediately.
4. **Press `Start`** to toggle playback. Use **`L2` / `R2`** to switch between the 5 main views: **Arrangement**, **Session**, **SEQ (Piano Roll)**, **Sound**, and **Mixer**.
5. **Play live pads**: Press **`L1 + Y`** to open **Play Mode** and play notes or drums directly on the handheld buttons and Dual Hall Sticks.
6. **Save your work**: Open **`X` → Main menu → Song → Save**, or press **`Select + Start`** / **`Menu + Start`** to save and exit cleanly. Twill Move also writes an automatic recovery snapshot (`autosave.twill`) every 3 seconds.

---

## 2. Installation, Hardware & Storage Layout

### Install Path (TrimUI Brick Pro / TG4040 / NextUI)

Copy the `.pak` bundle into your SD card's NextUI ROMs directory:

```text
/mnt/SDCARD/Roms/TwillMoveProj (MUSIC)/Twill Move.pak/
```

### User Data Root

All projects, samples, exports, and settings live under:

```text
/mnt/SDCARD/TwillMove/
├── samples/            # Imported audio & recorded WAV/AIFF/FLAC files
│   └── Warped/         # Offline WSOLA time-stretched copies created by Warp copy
├── projects/           # Saved .twill project files
├── exports/            # Rendered WAV mixes and stems
├── settings.txt        # Persistent audio, UI, and MIDI preferences
└── autosave.twill      # Automatic recovery snapshot (updated every 3 seconds)
```

### Audio Engine Specifications

| Setting | Options / Spec | Notes |
| --- | --- | --- |
| **Sample Rate** | 48 kHz | Fixed internal processing rate |
| **Audio Buffer** | `Low` (512 frames) / `Safe` (1024 frames) | Choose `Low` for tight live pad response, `Safe` for complex projects |
| **Output Boost** | 0 – 12 dB | Live headphone/speaker gain only; does not alter exported WAV levels |
| **Autosave** | Every 3 seconds | Written to `autosave.twill` in the data root |

---

## 3. Global Controls & Menu Navigation

Twill Move keeps every primary action reachable without a keyboard or touchscreen.

| Button / Chord | Action |
| --- | --- |
| **`L2` / `R2`** | Switch main views (outside menus) or switch tabs (inside tabbed menus) |
| **`Select + Left / Right`** | Previous / next track |
| **`Select + B` / `Select + A`** | Undo / Redo |
| **`Start`** | Play / Stop transport (or launch selected scene in Session) |
| **`L1 + Start`** | **Keep Last** (retrospective phrase capture in Play Mode) |
| **`R1 + Start`** | Stop all clips / panic stop |
| **`X`** | Open context menu for the current selection |
| **`Select + X`** or **`Menu`** | Open screen settings / Main menu |
| **`R1 + Left / Right`** | Coarse parameter adjustment |
| **`Select + Start`** or **`Menu + Start`** | Save project and exit |
| **Left Stick** | D-pad emulation for cursor/menu navigation (outside Play Mode stick modulation) |

### Context & Tabbed Menus

- Press **`X`** from any view to open a context menu focused on the currently selected bar, clip, cell, note, track, or effect.
- Menus with **10 or fewer rows** stay flat. Larger categorized menus automatically split into **tabs**—use **`L2` / `R2`** to switch tabs, with independent cursor position and scrolling per tab.
- **`A`** opens or confirms. **`B`** backs out without moving your workspace cursor. **`X`** dismisses the inspector.
- The shared **Main menu** contains 5 tabs: **Song**, **Music**, **MIDI**, **Settings**, and **Help**. Save, WAV mixdown, and stem export live under **Song**.

---

## 4. View 1: Arrangement

Arrangement is the linear timeline view for structuring full tracks across bars and lanes.

- **Timeline Navigation**: Use the **D-pad** to move across bars and tracks. Use **`Select + Left / Right`** to step tracks and zoom/page controls to view longer arrangements.
- **Clip Operations**: Place, duplicate, move, and trim clips directly on the timeline. Use **`X`** on a bar, clip, or track for context actions, track settings (**Track / Synth / Mixer** tabs), and access to **Main menu**.
- **Loop Repeats**: Hold **`A + Y + Left / Right`** to extend or adjust clip loop repeats along the timeline.
- **Sections**: Press **`L1 + X`** to manage arrangement sections and markers.
- **Clipboard**: Press **`R1 + X`** to open clipboard actions, or use **`Select + Y` / `R1`** copy/paste shortcuts for fast phrase assembly.
- **Song & Action Playback**: Arrangement plays back both timeline clips and any recorded **Perform Actions** (live FX/Mute gestures captured from `PERF MACRO`).
- **Arrangement WAV Export**: Open **`X` → Main menu → Song** to bounce the Arrangement to a stereo WAV mix or individual track stems in `exports/`.

---

## 5. View 2: Session

Session is the clip-launching grid for jamming, improvising ideas, and building song sections.

- **Clip Grid & Scenes**: Rows are **scenes**; columns are **tracks**.
- **Creating & Editing Clips**: Press **`A`** on an empty cell to create a clip (using the configured default length), or on an existing clip to open it in the editor. Open **`X`** on a cell to **Edit clip**, **Copy clip**, **Duplicate**, **Make independent**, **Bounce**, or **Remove reference** (removing a reference does not delete the underlying clip).
- **Clearing Clips**: `STOP` provides explicit clear/replace actions for cells.
- **Queuing & Launching**:
  - **`L1`**: Queue the selected clip on the launch grid.
  - **`R1 + R2`**: Immediate launch (bypasses launch quantization).
  - **`Start`**: Launch the selected scene.
  - **`R1 + Start`**: Stop all playing clips.
  - **`R1 + L1`**: Next-bar mute toggle.
- **Launch & Default Lengths**: Open **`X` → Launch & defaults**. **Launch** quantization (`1 / 2 / 4 bars`) and **New clip** default length (`1 / 2 / 4 / 8 / 16 bars`) are independent settings.
- **Fill Scenes**: Open **`Session X → Edit Fill Scenes`** to configure momentary drum/transition fill scenes triggered from `PERF MACRO`.
- **Song Arranger**: Open **`Session X → Song`** to chain scenes into a structured song playback order.

---

## 6. View 3: Piano Roll (SEQ)

SEQ is the precision note, step, and automation editor.

- **Note Entry & Editing**: Move the cursor with the D-pad and use **`A`** to enter or select notes. Edit note **length**, **pitch**, **octave**, and **fine timing**.
- **Box Selection**: Hold **`Y + D-pad`** to draw a selection box over multiple notes; press **`Y + A`** to confirm/act on the selection.
- **Scale Settings**: Press **`L1 + Y`** to configure root key and scale locking.
- **Trigger Toggle**: Press **`L1 + X`** to toggle note/step triggers.
- **Snap Grid**: Adjust grid snapping from the SEQ context menu (**`X`**) to move between coarse bars/beats and fine subdivisions.
- **Velocity & Automation Lanes**: Press **`Select + Down / Up`** to switch between the note grid, velocity lane, and parameter automation lanes.
- **Context Menu (`X`)**: Categorized into **Clip**, **Notes**, and **Automation** (plus **Timing** and **P-Locks**), and **ARP** controls/take/track defaults.
- **Drum Kit Lane Workflow**: On `Kit` tracks, use **`Y`** to cycle drum hits per step, pin favorite pads for quick editing, and **`R1 + Y`** for kit lane shortcuts.

---

## 7. View 4: Sound (Instrument, Macros & Mod Matrix)

Sound organizes synthesis, sampling, macros, and modulation into **5 zero-scroll tabs**: **`OSC`**, **`FILTER`**, **`ENV`**, **`MACRO`**, and **`MATRIX`**.

### Zero-Scroll Parameter Caps

To keep every page readable on the handheld display without scrolling:
- **`OSC`**: ≤ 6 parameters
- **`FILTER`**: ≤ 4 parameters
- **`ENV`**: ≤ 4 parameters per ADSR, ≤ 4 parameters per LFO
- Other parameter groups: ≤ 4 parameters each

### Engine Picker (26 Synth Engines)

The synth engine picker groups **26 engines** across **5 categories**:

1. **Analog** — classic subtractive oscillators including **`Hyper saw`**
2. **FM & Harm** — harmonic & FM synthesis including **`4-op FM`** with **4 algorithms**
3. **Keys & Chord** — electric piano, organ, and chordal engines
4. **Phys & Vocal** — physical modeling and formant/vocal engines
5. **Drums & Noise** — synthesized percussion and noise generators

Output modes support **Stereo / Wide** imaging. The **`FILTER`** tab provides **6 filter types**, including **`LowPass24`**.

### 5 Sampler Modes

Switch any track into one of 5 sampler modes (supports decoded 48 kHz WAV/AIFF/FLAC and recorded audio):

| Mode | Description |
| --- | --- |
| **`Single`** | One-shot or pitched chromatic playback of a single sample |
| **`Slice`** | Automatic **grid** or **transient** slicing across pads/notes |
| **`Kit`** | Multi-pad drum/instrument kit with per-slot **Start**, **DJ Filter**, and **Drive** |
| **`Multi`** | Multi-zone sample mapping across the keyboard range |
| **`Grain`** | Bounded 4-grain-per-note granular engine (Hann window, up to 3 held notes/track) with **`Position`**, **`Size`** (10–390 ms), **`Density`** (2–80 grains/s), **`Spray`**, **`Scatter`**, **`Spread`**, and **Reverse** |

### Fit Bars & Warp Copy

- **`Fit bars`** (`Off / 1/2 / 1 / 2 / 4 bars`): Live auto-repitch to fit a loop neatly to the project tempo.
- **`Warp copy`**: Press **`A`** on `Warp copy` to run an offline **WSOLA time-stretch** and save a tempo-matched copy into `samples/Warped/`. The original sample is never modified, and the action supports single-step **Undo** (`Select + B`).

### 4 Named Macros & Mod Matrix

- **`MACRO` tab**: 4 named macros (**`M1–M4`**) that can control multiple synth, sampler, or filter targets simultaneously and are directly mapped to the Dual Hall Sticks in Play Mode.
- **`MATRIX` tab**: Route any modulation source—**`Envelope`**, **`LFO`**, **`Velocity`**, **`KeyTrack`**, or **`Macro 1–4`**—to destination parameters with bipolar depth.

### Sampling, Bounce & Capture

- **Tape Recorder**: **`Sound (sampler) > Tape`** records external or internal audio into a sample slot.
- **Bounce**: **`Clip menu > Bounce`** renders a clip directly to audio.
- **Music Capture**: **`Mixer L1 + Y`** captures live mix output into a new sample.

---

## 8. View 5: Mixer, Sidechain & Effects

Mixer provides console-style level, routing, and effects control.

- **Track Strips**: Adjust per-track volume, pan, mute, solo, and send levels.
- **Group A / B Routing**: Press **`L1 + X`** to assign tracks to **Group A** or **Group B** (also used by `PERF MACRO` live group mutes).
- **Master Strip**: Final bus level, limiting, and master inserts.
- **8 Insert FX** (per track/group/master, with individual bypass):
  1. **`EQ`**
  2. **`Compressor`**
  3. **`BusComp`**
  4. **`Duck`** — rhythmic sidechain ducker (`1/4`, `1/8`, or **`Kick` sidechain** trigger)
  5. **`LoFi`**
  6. **`Saturator`** — `Tape`, `Tube`, and `Fold` modes
  7. **`ModFx`** — `Chorus`, `Phaser`, and `Flanger` modes
  8. **`DualFilter`**
- **`Sends FX`**: Shared stereo **Reverb** and **Delay** return buses with selectable presets.
- **Mixer Context Menu (`X`)**: Organized into **Routing / insert controls**, **Sends FX**, and **Output**.

---

## 9. Play Mode, Dual Hall Sticks, Keep Last & 8-Key Voice-Leading ARP

Press **`L1 + Y`** to open **Play Mode**, turning the TrimUI Brick Pro into an expressive instrument.

### 8-Pad Layout

| Hand | Buttons | Pads |
| --- | --- | --- |
| **Left (D-pad / B)** | `Down`, `B`, `Left`, `Right` | **Pads 1–4** |
| **Right (Face / Up)** | `Y`, `A`, `Up`, `X` | **Pads 5–8** |

- **Velocity**: Tap **`L2`** to toggle soft / normal velocity. Hold **`L2`** for **accent (127)**.
- **Octave / Bank**: **`R1 + Up / Down`** shifts the playing octave or drum bank.
- **Recording**: **`L1 + A`** arms/disarms live **REC**. **`R1 + L2`** toggles **REC quantize**.

### Dual Hall Sticks & Commit/Latch

- **Left & Right Hall Sticks** control real-time expression—defaulting to **`M1–M4`**, or assignable to **Mod Wheel**, **Pitch Bend**, or **Macro 1–4**.
- **`L1 + R1` (Commit / Latch)**: Holds the current stick modulation position so you can release the sticks and keep playing or tweaking other controls.

### Keep Last (`L1 + Start`)

Played an improvised phrase without arming REC? Press **`L1 + Start`** to capture your most recent performance into the clip retrospectively. Supported on **Macro synth**, **Single**, **Grain**, and **Kit** tracks.

### Arpeggiator & 8-Key Voice-Leading Chords

Access the Arpeggiator control layer with **`L1 + B`** (press **`Y`** to toggle **Latch**):

- **ARP Modes**: `Up`, `Down`, `UpDown`, `Random`, `Pattern`
- **Rates**: `1/8`, `1/16`, `1/32`
- **Chord Modes**: `Off`, `Major`, `Minor`, **`Lead maj`**, **`Lead min`**, **`Lead M7`**, **`Lead m7`**
  - **How Voice-Leading Works**: Traditional chord modes jump all voices up or down in parallel. The **`Lead`** modes automatically invert each chord across the **8 handheld keys** to minimize voice movement between adjacent scale degrees, giving you smooth, musical progressions with single-finger presses.
- **Supported Engines**: Macro synth, `Single` sampler, and `Grain` sampler.

---

## 10. PERF MACRO: 6 Punch-in FX & Perform Action Timeline Recording

Press **`R2 + Y`** in **Session**, **Play**, or **Arrangement** to enter **`PERF MACRO`**, a momentary live-performance overlay that leaves your underlying clip data untouched.

### Left Hand (D-pad) — Routing & Fills

| D-pad | Action |
| --- | --- |
| **`Up`** | Solo current track |
| **`Down`** | Mute **Group A** |
| **`Left`** | Mute **Group B** |
| **`Right`** | Trigger **Fill** scene |

### Right Hand (Face Buttons) — 6 Punch-in FX

Tap **`R1`** to toggle between **Bank 1 (`FX 1/2`)** and **Bank 2 (`FX 2/2`)**:

| Button | Bank 1 (`FX 1/2`) | Bank 2 (`FX 2/2`) |
| --- | --- | --- |
| **`Y`** | **`HIGH PASS`** | **`HALF TIME`** |
| **`A`** | **`LOW PASS`** | **`WASH`** |
| **`X`** | **`STUTTER`** (1/16 beat repeat) | **`STUTTER`** (1/16 beat repeat) |
| **`B`** | **`TAPE STOP`** | **`TAPE STOP`** |

### Timeline Action Recording (`R1 + X` → `REC FX`)

While the **Arrangement** is playing:

1. Open `PERF MACRO` (**`R2 + Y`**).
2. Press **`R1 + X`** to toggle **`REC FX`** recording on.
3. Perform any combination of Punch-in FX and Group A/B mutes in real time.
4. Press **`R1 + X`** again (or close `PERF MACRO`) to commit the take.

- Recorded gestures are automatically merged with any existing timeline actions (handling overlaps and loops cleanly, up to 1,024 actions).
- Press **`Select + B`** for a single-step **Undo** of the entire recorded FX pass.
- Committed actions automatically **replay during Arrangement playback** and are included in **Arrangement WAV export**.

---

## 11. MIDI, Audio Settings, Project Format & Troubleshooting

### USB / Host MIDI & Clock Sync

Open **`X` → Main menu → MIDI** to configure:
- USB/host MIDI input and output routing for external controllers or synths.
- MIDI clock sync mode for locking tempo with external hardware or a DAW.

### Project Format (`.twill`) & Compatibility

- Projects are stored as `.twill` files in `/mnt/SDCARD/TwillMove/projects/`.
- Older `.twill` projects open seamlessly and keep their original format when saved without newer features.
- Projects that use **Grain sampler** settings, automation, or P-Locks are saved using **TWIL format 5** so older versions will not silently overwrite Grain data as a plain Sampler.

### Buffer Tuning, Backup & Recovery

- **Audio crackles or dropouts?** Switch the audio buffer in **Main menu → Settings** from `Low` (512) to `Safe` (1024).
- **Lost power before saving?** Restart Twill Move and recover from `/mnt/SDCARD/TwillMove/autosave.twill` (updated every 3 seconds).
- **Backing up your work**: Copy `/mnt/SDCARD/TwillMove/` (`projects/`, `samples/`, `exports/`, and `settings.txt`) to your computer periodically.

### Quick FAQ

- **Why is my exported WAV quieter than my speaker/headphone volume?**  
  Output Boost (0–12 dB) only amplifies the live monitoring output on the handheld. Exports reflect the true Master bus level.
- **Does `Warp copy` overwrite my original sample?**  
  No. It writes a new time-stretched file into `samples/Warped/` and can be undone with **`Select + B`**.
- **Can I use `PERF MACRO` without altering my clips?**  
  Yes. It is a live momentary overlay. Gestures are only written to the timeline if you explicitly enable **`REC FX`** (`R1 + X`) while Arrangement is playing.
- **Where are the demo projects?**  
  Open **Main menu → Song** to load any of the 5 Factory Collections (`Late Train`, `Basement`, `After Rain`, `Night Drive`, `Tape Dust`) in **Demo** or **Starter** mode.
