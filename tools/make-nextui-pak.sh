#!/bin/sh
# Build a local archive; no store, install or upload. Optional argument: full output filename.
set -eu
ROOT="$(CDPATH= cd "$(dirname "$0")/.." && pwd -P)"
. "$ROOT/tools/native-package-common.sh"
tm_begin_archive "${1:-$ROOT/build/nextui/TwillMove.pak.zip}" "TwillMove.pak.zip"
# The store expects loose files; this private archive instead has its own Pak folder.
python3 - "$ROOT/pak.json" "$ROOT/TWILL_MOVE_VERSION" <<'PYMETA'
import json, sys
from pathlib import Path
m = json.loads(Path(sys.argv[1]).read_text())
v = Path(sys.argv[2]).read_text().strip()
if (m.get("name"), m.get("version"), m.get("release_filename")) != ("Twill Move", "v"+v, "TwillMove.pak.zip") or "repo_url" in m:
    sys.exit("Update private pak.json to match the fork TWILL_MOVE_VERSION; do not set an updater URL.")
PYMETA
APP="$STAGE/Twill Move.pak"
mkdir "$APP"
cp "$ROOT/packaging/nextui/launch.sh" "$ROOT/packaging/nextui/README.md" "$ROOT/pak.json" "$APP/"
chmod 755 "$APP/launch.sh"
tm_bundle_files "$APP"
tm_bundle_filemeta "$APP"
tm_end_archive "Twill Move.pak"
