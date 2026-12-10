#!/bin/sh
# Host-only fixtures: never launch a program, touch a mount, or access a device.
set -eu
ROOT=$(CDPATH= cd -P "$(dirname "$0")/../.." && pwd -P)
. "$ROOT/packaging/common/data-root.sh"
raw=$(mktemp -d); base=$(CDPATH= cd -P "$raw" && pwd -P)
trap 'chmod -R u+w "$base" 2>/dev/null || :; rm -rf "$base"' EXIT
must_fail() { if "$@" >/dev/null 2>&1; then echo "Unexpected success: $*" >&2; exit 1; fi; }
mkdir "$base/store" "$base/store/TwillStudio"
old="$base/store/TwillStudio"; printf 'old canary\n' >"$old/log.txt"
must_fail tm_data_root '' TwillMove
must_fail tm_data_root "$base/missing" TwillMove
[ ! -e "$base/missing" ]
must_fail tm_mounted_dir "$base/store"
ln -s "$old" "$base/store/TwillMove"; must_fail tm_data_root "$base/store" TwillMove
rm "$base/store/TwillMove"
tm_data_root "$base/store" TwillMove
ln -s "$old/log.txt" "$TWILL_DATA_DIR/log.txt"; must_fail tm_log_open log.txt 3
rm "$TWILL_DATA_DIR/log.txt"
ln "$old/log.txt" "$TWILL_DATA_DIR/log.txt"; must_fail tm_log_open log.txt 3
rm "$TWILL_DATA_DIR/log.txt"
ln -s "$old" "$base/alias"; must_fail tm_data_root "$base/alias" TwillMove
ln -s "$TWILL_DATA_DIR" "$base/store/twill-studio"; must_fail tm_data_root "$base/store" TwillMove
rm "$base/store/twill-studio"
chmod a-w "$TWILL_DATA_DIR"; must_fail tm_data_root "$base/store" TwillMove
chmod u+w "$TWILL_DATA_DIR"
tm_log_open log.txt 3; printf 'new log\n' >&3; exec 3>&-
[ "$(cat "$TWILL_DATA_DIR/log.txt")" = 'new log' ]
[ "$(cat "$old/log.txt")" = 'old canary' ]
[ "$(ls -A "$old")" = log.txt ]
printf '%s\n' 'PASS: missing/unmounted/read-only/aliased roots, symlink/hardlink logs, new-only logging'
