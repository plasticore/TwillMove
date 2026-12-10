#!/bin/sh
# Local preview only: no volume detection, copy, migration, cleanup, or eject.
set -eu
case ${1:-} in ''|--dry-run|--help) :;; *) echo "Writes to SD cards are disabled. Request specific owner approval before any installation." >&2; exit 2;; esac
printf '%s\n' 'Preview: TwillMove-KNULLI.zip contains Twill Move.sh and twill-move/. Their intended parent is roms/ports/.' \
  'No card was scanned, copied to, mounted, or ejected. Existing Twill Studio data stays untouched.'
