#!/bin/sh
# HELP: Twill Move groovebox. Songs stay in TwillMove/ on the first SD card.
# ICON: twill-move
# GRID: Twill Move
. /opt/muos/script/var/func.sh || exit 1
APP_DIR="$(CDPATH= cd -P "${1:-$(dirname "$0")}" && pwd -P)" || exit 1
[ "${APP_DIR##*/}" = "Twill Move" ] || { echo "Wrong Twill Move package directory" >&2; exit 1; }
. "$APP_DIR/twill-move-data-root.sh" || exit 1
SD1="$(GET_VAR "device" "storage/rom/mount")" || exit 1
tm_mounted_dir "$SD1" || exit 1
APP_BIN=twill-move.aarch64
tm_binary "$APP_DIR/$APP_BIN" || exit 1
tm_data_root "$SD1" TwillMove || exit 1
tm_log_open log.txt 3 || exit 1
cd "$TWILL_DATA_DIR" || exit 1
exec >&3 2>&1 3>&-
printf 'Twill Move (muOS); data: %s\n' "$TWILL_DATA_DIR"
# 'retro' uses the button labels as printed. No card scan or PortMaster/CWD fallback.
SETUP_APP "$APP_BIN" retro
export TWILL_SELECT_START_QUITS=1 TWILL_CAPTURE=1
# muOS's idle_game_inhibit and idle_sleep_inhibit are shared, not owned by us.
# Observe the native sleep signal without creating a marker or changing CPU policy.
unset TWILL_KEEP_AWAKE TWILL_SLEEP_FILE
if [ -d /run/muos ]; then export TWILL_SLEEP_FILE=/run/muos/quiet_wake; fi
exec "$APP_DIR/$APP_BIN" --session
