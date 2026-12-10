#!/bin/sh
# Builds the cheat sheet in build/twill-move-cheatsheet from Docs/cheatsheet/cheatsheet.html: index.html with
# fresh screenshots of the demo song (twill_screens) and its fonts, and Twill-Move-Cheat-Sheet.pdf,
# one US Letter landscape page printed by a headless Chrome or Chromium. The packages include the
# PDF, and tools/make-site.sh puts the folder on the website as cheatsheet/.
#
#     tools/make-cheatsheet.sh [folder with twill_screens, default build/macos]
#
# CHROME names the browser if it isn't found (google-chrome, chromium, Chrome on a Mac); CHROME_FLAGS
# adds to its options (CI: --no-sandbox).
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
BIN=${1:-$ROOT/build/macos}
OUT=$ROOT/build/twill-move-cheatsheet
PDF=Twill-Move-Cheat-Sheet.pdf
VERSION=$(cat "$ROOT/TWILL_MOVE_VERSION")
printf '%s\n' "$VERSION" | grep -Eq '^[0-9]+[.][0-9]+[.][0-9]+$' || { echo "invalid fork TWILL_MOVE_VERSION" >&2; exit 1; }
[ -x "$BIN/twill_screens" ] || { echo "$BIN/twill_screens is missing: build it first (needs zlib)" >&2; exit 1; }

if [ -z "${CHROME:-}" ]; then
  for c in google-chrome google-chrome-stable chromium chromium-browser \
           "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome"; do
    if command -v "$c" >/dev/null 2>&1 || [ -x "$c" ]; then CHROME=$c; break; fi
  done
fi
[ -n "${CHROME:-}" ] || { echo "no Chrome or Chromium found: set CHROME" >&2; exit 1; }

[ ! -L "$ROOT/build" ] && [ ! -L "$OUT" ] || { echo "refusing a symlinked output" >&2; exit 1; }
if [ -e "$OUT" ] && { [ -L "$OUT/.twill-move-generated-cheatsheet" ] || [ ! -f "$OUT/.twill-move-generated-cheatsheet" ]; }; then
  echo "refusing to replace unrelated output: $OUT" >&2; exit 1
fi
mkdir -p "$ROOT/build"
DEST=$OUT
STAGE=$(mktemp -d "$ROOT/build/.twill-move-sheet.XXXXXX")
OUT=$STAGE/new
trap 'rm -rf "$STAGE"' EXIT
mkdir -p "$OUT/screens" "$OUT/fonts"
"$BIN/twill_screens" "$OUT/screens" >/dev/null
F="$ROOT/third_party/fonts"
cp "$F/barlow-condensed/BarlowCondensed-Bold.ttf" "$F/barlow-condensed/BarlowCondensed-SemiBold.ttf" \
   "$F/inter/Inter-Regular.ttf" "$F/inter/Inter-SemiBold.ttf" "$OUT/fonts/"
cp "$F/barlow-condensed/OFL.txt" "$OUT/fonts/LICENSE-Barlow-Condensed.txt"
cp "$F/inter/LICENSE.txt" "$OUT/fonts/LICENSE-Inter.txt"
cp "$ROOT/site/favicon.png" "$OUT/"
sed -e "s/@VERSION@/$VERSION/g" -e "s#@FONTS@#fonts#g" -e "s#@FAVICON@#favicon.png#g" \
  "$ROOT/Docs/cheatsheet/cheatsheet.html" > "$OUT/index.html"

# A profile of its own, so a browser already open isn't disturbed.
PROFILE=$(mktemp -d)
"$CHROME" ${CHROME_FLAGS:-} --headless --disable-gpu --no-first-run --user-data-dir="$PROFILE" --no-pdf-header-footer \
  --print-to-pdf="$OUT/$PDF" "file://$OUT/index.html" >/dev/null 2>&1 || true
rm -rf "${PROFILE:?}"
[ -s "$OUT/$PDF" ] || { echo "the browser made no PDF" >&2; exit 1; }
# One page: a second means the sheet has grown too long for the paper. Chrome compresses its page
# objects, so they are counted in the PDF's unpacked streams.
PAGES=$(python3 - "$OUT/$PDF" <<'PY'
import re, sys, zlib
data = open(sys.argv[1], "rb").read()
parts = [data]
for m in re.finditer(rb"stream\r?\n(.*?)endstream", data, re.S):
    try:
        parts.append(zlib.decompress(m.group(1)))
    except zlib.error:
        pass
print(sum(len(re.findall(rb"/Type\s*/Page(?![s\w])", p)) for p in parts))
PY
)
[ "$PAGES" = 1 ] || { echo "the PDF has $PAGES pages, not 1: trim the cheat sheet" >&2; exit 1; }
touch "$OUT/.twill-move-generated-cheatsheet"
if [ -d "$DEST" ]; then mv "$DEST" "$STAGE/old"; fi
if ! mv "$OUT" "$DEST"; then
  [ ! -d "$STAGE/old" ] || mv "$STAGE/old" "$DEST"
  exit 1
fi
echo "built $DEST (version $VERSION): index.html and $PDF"
