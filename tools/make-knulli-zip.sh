#!/bin/sh
# Build a local archive; no store, install or upload. Optional argument: full output filename.
set -eu
ROOT="$(CDPATH= cd "$(dirname "$0")/.." && pwd -P)"
. "$ROOT/tools/native-package-common.sh"
tm_begin_archive "${1:-$ROOT/build/knulli-zip/TwillMove-KNULLI.zip}" "TwillMove-KNULLI.zip"
GAME="$STAGE/twill-move"
mkdir "$GAME"
cp "$ROOT/packaging/knulli/Twill Move.sh" "$STAGE/"
cp "$ROOT/packaging/knulli/README.txt" "$GAME/"
chmod 755 "$STAGE/Twill Move.sh"
tm_bundle_files "$GAME"
tm_end_archive "Twill Move.sh" twill-move
