#!/bin/sh
# Standalone KNULLI Ports launcher. No PortMaster or system-setting changes.
set -eu
PORTS="$(CDPATH= cd -P "$(dirname "$0")" && pwd -P)"
GAME="$PORTS/twill-move"
[ -d "$GAME" ] && [ ! -L "$GAME" ] || { echo "Missing Twill Move app directory" >&2; exit 1; }
. "$GAME/twill-move-data-root.sh"
tm_data_root "$PORTS" twill-move
tm_log_check log.txt
cd "$TWILL_DATA_DIR"
app="$GAME/twill-move.aarch64"
[ -f "$app" ] && [ ! -L "$app" ] && tm_single_link "$app" || { echo "Missing or linked Twill Move binary" >&2; exit 1; }
# Buffer early GPU-init logging in memory instead of touching the FUSE card during startup.
tmp=$(mktemp -d /tmp/twill-move.XXXXXX)
finish() {
  rc=$?
  if tm_log_open log.txt 3; then cat "$tmp/log" >&3 || rc=1; else rc=1; fi
  rm -f "$tmp/log" "$tmp/twill-move.aarch64"; rmdir "$tmp"
  exit "$rc"
}
trap finish EXIT
trap 'exit 1' INT TERM HUP
exec >"$tmp/log" 2>&1
printf 'Twill Move (KNULLI); data: %s\n' "$TWILL_DATA_DIR"
export TWILL_SELECT_START_QUITS=1 TWILL_CAPTURE=1
unset TWILL_KEEP_AWAKE TWILL_SLEEP_FILE
if [ -d /var/run/battery-saver ]; then
  export TWILL_KEEP_AWAKE=/var/run/battery-saver/twill-move.pause
fi
# Some cards cannot store the executable bit. A process-private, throwaway copy
# (not a global executable path) preserves the old noexec-card workaround.
if ! tm_binary "$app"; then
  cp "$app" "$tmp/twill-move.aarch64" && chmod 700 "$tmp/twill-move.aarch64"
  app="$tmp/twill-move.aarch64"
fi
"$app" --session "$@"
