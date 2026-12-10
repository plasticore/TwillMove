#!/bin/sh
# Local archive for the serial, isolated test build. Never installs or starts it.
set -eu
ROOT="$(CDPATH= cd "$(dirname "$0")/.." && pwd -P)"
. "$ROOT/tools/native-package-common.sh"
TWILL_BIN="${TWILL_BIN-"$ROOT/build/nextui-live-test/twill-move"}"
tm_begin_archive "${1:-$ROOT/build/nextui-live-test/TwillMove-LiveTest.pak.zip}" "TwillMove-LiveTest.pak.zip"
# The normal binary keeps real audio/MIDI/capture. It must not be repackaged as an isolated test.
grep -Fxq 'TWILL_SESSION_TEST_PAK:BOOL=ON' "${BIN%/*}/CMakeCache.txt" || {
  echo "Use a separate AArch64 build configured with TWILL_SESSION_TEST_PAK=ON." >&2; exit 1;
}
APP="$STAGE/Twill Move Live Test.pak"
mkdir "$APP"
cp "$ROOT/packaging/nextui-live-test/launch.sh" "$ROOT/packaging/nextui-live-test/README.md" "$APP/"
cp "$BIN" "$APP/twill-move-live.aarch64"
chmod 755 "$APP/launch.sh" "$APP/twill-move-live.aarch64"
tm_bundle_filemeta "$APP"
"$ROOT/tools/copy-licenses.sh" "$APP/licenses"
tm_end_archive "Twill Move Live Test.pak"
