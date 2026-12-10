#!/bin/sh
# Standalone NextUI test. All application writes stay inside this Pak.
set -eu
pak=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
data="$pak/data"
mkdir -p "$data"
cd "$data"
exec >> "$data/live-test.log" 2>&1
printf 'Twill Move Live Test · %s\n' "$(date)"
export TWILL_DATA_DIR="$data"
export TWILL_THREADS=0 TWILL_CAPTURE=0 TWILL_SELECT_START_QUITS=1
unset TWILL_KEEP_AWAKE TWILL_SLEEP_FILE
export LD_LIBRARY_PATH="/usr/trimui/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
chmod +x "$pak/twill-move-live.aarch64"
exec "$pak/twill-move-live.aarch64" "$@"
