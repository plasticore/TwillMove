# Building Twill Move locally

Twill Move is a local fork of Twill Studio. These steps build the fork: its main CMake target is
`twill`, and its executable is **`twill-move`**. An older executable named `twill` left in a reused
build directory is not the fork output. Use a clean build directory when changing branches. CMake
and all package makers use the root `TWILL_MOVE_VERSION`; that local baseline is not a public release.

## Desktop and offline checks

Requirements: CMake 3.20 or newer, Ninja, a C++17 compiler and SDL2 development files (Homebrew SDL2
on macOS). The provided macOS preset uses SDL2 and produces a command-line executable, not a .app.

```sh
cmake --preset macos
cmake --build --preset macos
ctest --test-dir build/macos --output-on-failure
```

For ordinary use, `./build/macos/twill-move` starts the desktop editor. Normal desktop storage is an
SDL preferences directory for `TwillMove`, not the upstream `Twill Studio` directory. The native macOS and Linux SDL
Session path is opt-in: pass `--session` **and** an absolute dedicated data root. A clean local
development run can use a new directory each time:

```sh
data=$(mktemp -d "${TMPDIR:-/tmp}/twill-move.XXXXXX")
TWILL_DATA_DIR="$data" ./build/macos/twill-move --session
```

For headless CI, use `SDL_AUDIODRIVER=dummy SDL_VIDEODRIVER=dummy` and a fresh `TWILL_DATA_DIR`;
`twill_tests` and the macOS Session tests do not require hardware. The bounded screenshot hook
`TWILL_SCREENSHOT=frame.ppm` exits after capturing into that data directory; an absolute screenshot
path is allowed only within the same root. Do not enable capture, run an
interactive preview, or launch a handheld package as part of a normal build. For explicit macOS
offline evidence and Session tests:

```sh
cmake -S . -B build/twill-move-check -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DTWILL_M0_TESTS=ON -DTWILL_M1_DEMO=ON
cmake --build build/twill-move-check
ctest --test-dir build/twill-move-check --output-on-failure
```

Optional tools: `twill_bench` measures drawing without a display; `twill_macro_lab` renders and
benchmarks the synth engines; `twill_screens` builds when zlib is available. Do not update golden
files as part of a routine check. The keyboard layout is arrows, X/Z/S/A for handheld A/B/X/Y,
Q/W for L1/R1, 1/2 for L2/R2, Return/Space for Start, Tab for Select and Escape for Menu.

## Handheld targets: build in the checkout; do not deploy

The KNULLI preset requires Zig and a pre-provisioned AArch64 sysroot containing matching SDL2 headers
and library. Set `TWILL_SYSROOT` if not at its default. No connected device is required to build.
The sndstation preset additionally needs its matching sysroot and a checkout of the sndstation SDK
(with its required submodules); set `SNDSTATION_DIR` for the SDK. See `cmake/toolchains/`. The SDK
uses C++20 internally. Keep SDK and source paths local; do not treat device copying or package
publication as part of the compile step.

```sh
cmake --preset knulli
cmake --build --preset knulli --target twill   # build/knulli/twill-move
# OR: use the sndstation toolchain + SDK
cmake --preset sndstation
cmake --build --preset sndstation --target twill  # build/sndstation/twill-move
```

Run these local archive makers only for the corresponding built binary. They do not publish or
install. Normal Linux SDL launchers use the dedicated data root and explicit `--session`; bare desktop
invocation still opens the original SDL arrangement path. The **regular** package is distinct from the
deliberately separate NextUI Live Test Pak, which has its own entry point. Web and sndstation do not
use this native Session opt-in.

| Target | Local tool | Local output |
| --- | --- | --- |
| KNULLI | `tools/make-knulli-zip.sh` | `build/knulli-zip/TwillMove-KNULLI.zip` |
| muOS | `tools/make-muos-app.sh` | `build/muos/TwillMove-muOS.muxapp` |
| PortMaster | `tools/make-portmaster-zip.sh` | `build/portmaster/twill-move.zip` |
| NextUI | `tools/make-nextui-pak.sh` | `build/nextui/TwillMove.pak.zip`, containing `Twill Move.pak/` |
| NextUI Live Test (isolated) | `tools/make-nextui-live-test-pak.sh` | `build/nextui-live-test/TwillMove-LiveTest.pak.zip` |
| TrimUI Stock | `tools/make-trimui-app.sh` | `build/trimui/TwillMove-TrimUI.zip`, containing `Apps/TwillMove/` |
| sndstation | `tools/make-sndstation-deb.py` | `build/sndstation-deb/twill-move_<version>_sndstation_<arch>.deb` |

The NextUI and TrimUI archive makers bundle the `twill-move-filemeta` companion from the same
build directory. It supplies the filesystem checks missing from older versions of TrimUI BusyBox.
An override, `TWILL_FILEMETA_BIN`, must also point to an AArch64 build of that tool. For the isolated
Live Test add `-DTWILL_SESSION_TEST_PAK=ON` to a separate AArch64 CMake configure, then set
`TWILL_BIN` to its `twill-move` when making the Live Test archive.

On KNULLI/PortMaster, the launchers use the fork’s `ports/twill-move/` directory. NextUI, TrimUI
Stock and muOS explicitly use `TwillMove/` on the card; sndstation defaults to `$HOME/TwillMove/`.
The Live Test Pak has its own `data/`. None should fall back to, search or migrate upstream user data.
Projects, sounds, kits, samples and renders remain under the chosen root. An authorized isolated Pak
installation is not permission to deploy other builds.

## Local browser build

Use Emscripten with its SDL2 port and Python 3. If working offline, the Emscripten sysroot and SDL2
port cache must already exist. The browser app target is still `twill`; its files are named
`twill-move.html`, `twill-move.js` and `twill-move.wasm`.

```sh
emcmake cmake -S . -B build/twill-move-web -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/twill-move-web --target twill
tools/make-site.sh
python3 -m http.server --bind 127.0.0.1 --directory build/twill-move-site 8000
```

For the locally generated landing page, open `http://127.0.0.1:8000/`. Raw build HTML can also be
served directly from its build directory. WebAssembly needs an HTTP server rather than a file URL.
There is no public URL for this fork. The packaging tool stamps the JS and WASM URLs by build content.
`tools/make-itch.sh` makes **only** the local, self-contained `build/twill-move-web-itch.zip`; it
doesn't upload it to itch.io or open an upstream page.

Browser projects persist in the `/twill-move` IDBFS mount; theme uses `twill-move-theme`. They
remain separate from the upstream app on the **same** origin. Different origins (including ports)
have separate browser storage; clearing site data may erase saved projects. If the fork database
cannot be loaded, the app will not start with a new empty store.

## Optional quick reference

`tools/make-cheatsheet.sh build/macos` generates the core editor reference from
`Docs/cheatsheet/cheatsheet.html`, using `twill_screens` and a headless Chrome or Chromium with its
own temporary profile. Output: `build/twill-move-cheatsheet/index.html` and
`Twill-Move-Cheat-Sheet.pdf`. A local package can require it with `TWILL_REQUIRE_CHEATSHEET=1`;
otherwise it is optional. The local site omits the optional link when the PDF has not been built.

## No release or publishing pipeline

No branch push, tag or pull request triggers a workflow. No workflow creates a release, uploads
a build, deploys Pages, publishes to itch.io or submits a Pak/port. The optional native build workflow
requires a manual dispatch on a private repository with `TWILL_MOVE_PRIVATE_CI=true`. It has read-only
repository access and retains no artifacts. Pages is disabled. See [CONTRIBUTING.md](CONTRIBUTING.md)
for local branches, milestone tags and upstream attribution.
