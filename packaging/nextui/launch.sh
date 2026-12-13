#!/bin/sh
# Same Linux firmware underneath NextUI and the TrimUI stock menu.
set -eu
PAK_LOGICAL="$(CDPATH= cd -L "$(dirname "$0")" && pwd -L)"
PAK_DIR="$(CDPATH= cd -P "$(dirname "$0")" && pwd -P)"
[ "$PAK_LOGICAL" = "$PAK_DIR" ] || { echo "Twill Move: refusing an aliased Pak directory." >&2; exit 1; }
case "$PAK_DIR" in
  /mnt/SDCARD/Roms/"TwillMoveProj (MUSIC)"/"Twill Move.pak"|\
  /mnt/SDCARD/Tools/*/"Twill Move.pak"|/mnt/SDCARD/Apps/TwillMove|/mnt/SDCARD/Tools/tg5040/Music/TwillMove0.1b.pak) :;;
  *) echo "Twill Move: run from its own NextUI Pak or stock Apps/TwillMove." >&2; exit 1;;
esac
. "$PAK_DIR/twill-move-data-root.sh"
tm_mounted_dir /mnt/SDCARD
tm_use_filemeta "$PAK_DIR/twill-move-filemeta.aarch64"
tm_binary "$PAK_DIR/twill-move.aarch64"
tm_data_root /mnt/SDCARD TwillMove
tm_log_open log.txt 3
cd "$TWILL_DATA_DIR"
exec >&3 2>&1 3>&-
printf 'Twill Move (TrimUI); data: %s\n' "$TWILL_DATA_DIR"

export LD_LIBRARY_PATH="/usr/trimui/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
P=",a:b1,b:b0,x:b3,y:b2,back:b6,start:b7,guide:b8,leftshoulder:b4,rightshoulder:b5,leftstick:b9,rightstick:b10,lefttrigger:a2,righttrigger:a5,leftx:a0,lefty:a1,rightx:a3,righty:a4,dpup:h0.1,dpright:h0.2,dpdown:h0.4,dpleft:h0.8,platform:Linux,"
export SDL_GAMECONTROLLERCONFIG="030003f05e0400008e02000014010000,TRIMUI Player1$P
030000005e0400008e02000014010000,TRIMUI Player1$P${SDL_GAMECONTROLLERCONFIG:+
$SDL_GAMECONTROLLERCONFIG}"
export TWILL_SELECT_START_QUITS=1 TWILL_CAPTURE=1
# The fork must not replace shared firmware keep-awake markers or CPU settings.
unset TWILL_KEEP_AWAKE TWILL_SLEEP_FILE
exec "$PAK_DIR/twill-move.aarch64" --session "$@"
