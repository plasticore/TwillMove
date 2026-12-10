#!/bin/sh
# Package the local web build with fonts and licences, with index.html at
# the ZIP root. No itch account, site URL, network access or uploader is used.
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
exec python3 "$ROOT/web/package.py" standalone "$@"
