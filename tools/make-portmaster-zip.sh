#!/bin/sh
# Build a local archive; no store, install or upload. Optional argument: full output filename.
set -eu
ROOT="$(CDPATH= cd "$(dirname "$0")/.." && pwd -P)"
. "$ROOT/tools/native-package-common.sh"
tm_begin_archive "${1:-$ROOT/build/portmaster/twill-move.zip}" "twill-move.zip"
PKG="$ROOT/packaging/portmaster"
GAME="$STAGE/twill-move"
mkdir "$GAME"
cp "$PKG/Twill Move.sh" "$STAGE/"
chmod 755 "$STAGE/Twill Move.sh"
for f in port.json gameinfo.xml README.md testing_thread.txt; do cp "$PKG/twill-move/$f" "$GAME/"; done
# Use the unlettered swatch, not the upstream-branded cover or historical screenshot.
cp "$ROOT/packaging/trimui/icon.png" "$GAME/icon.png"
tm_bundle_files "$GAME"
tm_end_archive twill-move "Twill Move.sh"
