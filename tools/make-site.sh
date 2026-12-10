#!/bin/sh
# Produce build/twill-move-site/index.html, play/, and (if built) cheatsheet/.
# Build the fork web target first. This does not publish to Pages.
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
exec python3 "$ROOT/web/package.py" site "$@"
