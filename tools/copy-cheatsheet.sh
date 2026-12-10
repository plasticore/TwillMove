#!/bin/sh
# Copy only the fork-generated PDF into a local package. No upstream fallback.
set -eu
ROOT=$(CDPATH= cd "$(dirname "$0")/.." && pwd -P)
DIR="$ROOT/build/twill-move-cheatsheet"
PDF="$DIR/Twill-Move-Cheat-Sheet.pdf"
if [ -e "$PDF" ] || [ -L "$PDF" ]; then
  [ ! -L "$ROOT/build" ] && [ ! -L "$DIR" ] && [ ! -L "$PDF" ] &&
    [ -f "$PDF" ] && [ -f "$DIR/.twill-move-generated-cheatsheet" ] &&
    [ -z "$(find "$PDF" -links +1 -print)" ] ||
    { echo "Refusing an unowned or linked quick reference: $PDF" >&2; exit 1; }
  cp "$PDF" "$1/"
elif [ "${TWILL_REQUIRE_CHEATSHEET:-0}" = 1 ]; then
  echo "$PDF is missing: run tools/make-cheatsheet.sh first" >&2
  exit 1
else
  echo "Optional Twill Move quick reference not built; packaging without it." >&2
fi
