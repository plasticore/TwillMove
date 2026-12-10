#!/bin/sh
set -eu
DIR=$(CDPATH= cd -P "$(dirname "$0")" && pwd -P)
. "$DIR/twill-move-data-root.sh"
tm_binary "$DIR/twill-move"
# The sndstation SDK, not SDL's ALSA stream, owns output within a launcher session.
if [ "${SNDSTATION_SESSION:-0}" = 1 ]; then unset AUDIODEV; fi
export TWILL_CAPTURE=1
unset TWILL_KEEP_AWAKE TWILL_SLEEP_FILE
if [ "${TWILL_DATA_DIR+x}" = x ]; then
  # The runtime validates explicitly supplied absolute overrides. Do not create
  # anything or open a logfile at a caller-supplied path before that check.
  case "$TWILL_DATA_DIR" in /*) :;; *) tm_error "TWILL_DATA_DIR must be absolute"; exit 1;; esac
  exec "$DIR/twill-move" "$@"
fi
tm_data_root "${HOME:-}" TwillMove
tm_log_check log.txt
tm_log_check sdk-log.txt
tm_log_open log.txt 3
tm_log_open sdk-log.txt 4
exec "$DIR/twill-move" "$@" 2>&3 1>&4 3>&- 4>&-
