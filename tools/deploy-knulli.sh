#!/bin/sh
# Local preview only. Never opens SSH/SFTP, mounts storage, or writes to a device.
set -eu
case ${1:-} in ''|--dry-run|--help) :;; *) echo "Live deployment is disabled; explicit owner approval and a separate install step are required." >&2; exit 2;; esac
cat <<'PLAN'
Local package: build/knulli-zip/TwillMove-KNULLI.zip
Hypothetical destinations:
  /userdata/roms/ports/Twill Move.sh
  /userdata/roms/ports/twill-move/
No device was contacted. No files were installed or changed.
PLAN
