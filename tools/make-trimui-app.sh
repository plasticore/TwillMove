#!/bin/sh
# Build a local archive; no store, install or upload. Optional argument: full output filename.
set -eu
ROOT="$(CDPATH= cd "$(dirname "$0")/.." && pwd -P)"
. "$ROOT/tools/native-package-common.sh"
tm_begin_archive "${1:-$ROOT/build/trimui/TwillMove-TrimUI.zip}" "TwillMove-TrimUI.zip"
APP="$STAGE/Apps/TwillMove"
mkdir -p "$APP"
cp "$ROOT/packaging/trimui/config.json" "$ROOT/packaging/trimui/icon.png" "$APP/"
cp "$ROOT/packaging/nextui/launch.sh" "$ROOT/packaging/nextui/README.md" "$APP/"
chmod 755 "$APP/launch.sh"
tm_bundle_files "$APP"
tm_bundle_filemeta "$APP"
tm_end_archive Apps
