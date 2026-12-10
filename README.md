# Twill Move

A locally maintained, independent fork of Liminal Kid’s [Twill Studio](https://github.com/LiminalKid/TwillStudio)
for the TrimUI Brick Pro. The fork shares a clip model across Arrangement, Session, Piano Roll and
Step Sequencer, and adds scale-aware editing and performance tools. The stock SDL path and the
explicit serial Session path are distinct; see [BUILDING.md](BUILDING.md) for how to build or
select each one.

- **Run locally:** build target `twill`; its executable is **`twill-move`**. Builds, packages,
  preferences and project storage use the fork identity. Original projects are not migrated.
- **Project version:** the checked-in [TWILL_MOVE_VERSION](TWILL_MOVE_VERSION) is the fork’s local product baseline.
  Milestone tags and build numbers are not public releases.
- **Git policy:** see [CONTRIBUTING.md](CONTRIBUTING.md). There is no fork download, updater,
  hosted browser app or public issue tracker.
- **Upstream references:** the [Twill Studio website](https://liminalkid.github.io/TwillStudio/),
  [itch.io page](https://liminalkid.itch.io/twill-studio), [demo](https://youtu.be/x4hyt8XKBQg)
  and [KNULLI tutorial](https://youtu.be/c9Al1mPP7PQ) are for the original application, not Twill Move.

[Docs/DESIGN.md](Docs/DESIGN.md) preserves the upstream design; the original
[artwork](Docs/images/logo/) and [Arrangement screenshot](Docs/images/screenshot-arrangement.png)
are retained for attribution and reference.

## License

Twill Move, like its upstream Twill Studio, is free software: you can redistribute it and/or modify it under the terms of the GNU
General Public License, version 3 or (at your option) any later version, in `LICENSE`. It comes with
no warranty.

The factory kit's samples (`assets/factory/`) are dedicated to the public domain under CC0 1.0: use
them in anything, with or without credit. Music you make with Twill Move is yours.

## Third-party code

- Macro-oscillator DSP and Clouds' reverb from Emilie Gillet's eurorack code (MIT):
  `third_party/eurorack/`, see its README for the source commits and the naming rule for derivative
  works.
- `dr_wav` 0.14.6 and `dr_flac` 0.13.4 (public domain or MIT-0): `third_party/dr_libs/`.
- pugixml 1.14 (MIT): `third_party/pugixml/`, for sample library presets.
- Inter and Barlow Condensed fonts (SIL Open Font License 1.1): `third_party/fonts/inter/`,
  `third_party/fonts/barlow-condensed/`. `tools/mkfonts.py` turns them into `src/gfx/gen/fonts.cpp`.
