#!/bin/sh
# Build a local archive; no store, install or upload. Optional argument: full output filename.
set -eu
ROOT="$(CDPATH= cd "$(dirname "$0")/.." && pwd -P)"
. "$ROOT/tools/native-package-common.sh"
tm_begin_archive "${1:-$ROOT/build/muos/TwillMove-muOS.muxapp}" "TwillMove-muOS.muxapp"
PKG="$ROOT/packaging/muos"
APP="$STAGE/Twill Move"
mkdir -p "$APP/glyph"
cp "$PKG/mux_launch.sh" "$PKG/mux_lang.ini" "$PKG/README.txt" "$APP/"
cp "$PKG/twill.png" "$APP/glyph/twill-move.png"
chmod 755 "$APP/mux_launch.sh"
tm_bundle_files "$APP"
tm_end_archive "Twill Move"
