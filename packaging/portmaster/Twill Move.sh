#!/bin/bash
# Local PortMaster port; never uses the original port folder or pause file.
XDG_DATA_HOME=${XDG_DATA_HOME:-$HOME/.local/share}
if [[ -d /opt/system/Tools/PortMaster ]]; then controlfolder=/opt/system/Tools/PortMaster
elif [[ -d /opt/tools/PortMaster ]]; then controlfolder=/opt/tools/PortMaster
elif [[ -d $XDG_DATA_HOME/PortMaster ]]; then controlfolder="$XDG_DATA_HOME/PortMaster"
else controlfolder=/roms/ports/PortMaster; fi
source "$controlfolder/control.txt" || exit 1
if [[ -f $controlfolder/mod_${CFW_NAME}.txt ]]; then source "$controlfolder/mod_${CFW_NAME}.txt" || exit 1; fi
[[ -n ${directory:-} && ${DEVICE_ARCH:-} == aarch64 ]] || { echo "Twill Move: missing storage or unsupported CPU" >&2; exit 1; }
base="/${directory#/}"
[[ $base != / ]] || exit 1
PORTS="${base%/}/ports"
GAME="$PORTS/twill-move"
[[ -d $GAME && ! -L $GAME ]] || exit 1
. "$GAME/twill-move-data-root.sh" || exit 1
tm_data_root "$PORTS" twill-move || exit 1
BINARY=twill-move.aarch64
tm_binary "$GAME/$BINARY" || exit 1
tm_log_open log.txt 3 || exit 1
cd "$TWILL_DATA_DIR" || exit 1
exec >&3 2>&1 3>&-
get_controls
export SDL_GAMECONTROLLERCONFIG="$sdl_controllerconfig"
export TWILL_CAPTURE=1
unset TWILL_KEEP_AWAKE TWILL_SLEEP_FILE
if [[ -d /var/run/battery-saver ]]; then
  export TWILL_KEEP_AWAKE=/var/run/battery-saver/twill-move.pause
fi
$GPTOKEYB2 "$BINARY" >/dev/null 2>&1 &
pm_platform_helper "$GAME/$BINARY"
"$GAME/$BINARY" --session "$@"
rc=$?
pm_finish
exit "$rc"
