#!/bin/sh
# Deliberately standalone: test Paks use their own binary, data and append-only log.
set -eu
logical=$(CDPATH= cd -L "$(dirname "$0")" && pwd -L)
pak=$(CDPATH= cd -P "$(dirname "$0")" && pwd -P)
[ "$logical" = "$pak" ] || { echo "Refusing an aliased Live Test Pak" >&2; exit 1; }
case "${pak##*/}" in
  'Twill Move Live Test.pak') other='Twill Move V1A Isolation Test.pak';;
  'Twill Move V1A Isolation Test.pak') other='Twill Move Live Test.pak';;
  *) echo "Twill Move: wrong Live Test Pak directory" >&2; exit 1;;
esac
case "$(printf '%s/' "$pak" | LC_ALL=C tr '[:upper:]' '[:lower:]')" in
  */twillstudio/*|*/twill-studio/*|*/twill\ studio/*|*/twill\ studio.pak/*|*/ports/twill/*|*/apps/twill/*|*/fluorescent/*)
    echo "Upstream directory is not a Live Test Pak" >&2; exit 1;;
esac
data="$pak/data"; log="$data/live-test.log"; bin="$pak/twill-move-live.aarch64"
filemeta="$pak/twill-move-filemeta.aarch64"
if [ -e "$filemeta" ] || [ -L "$filemeta" ]; then
  [ -f "$filemeta" ] && [ ! -L "$filemeta" ] && [ -x "$filemeta" ] &&
    [ "$("$filemeta" metadata links "$filemeta")" = 1 ] ||
    { echo "Twill Move: invalid Live Test metadata helper" >&2; exit 1; }
else filemeta=; fi
single_link() {
  if [ -n "$filemeta" ]; then n=$("$filemeta" metadata links "$1") || return 1
  else n=$(stat -c %h "$1" 2>/dev/null || stat -f %l "$1" 2>/dev/null) || return 1; fi
  [ "$n" = 1 ]
}
writable() {
  [ -w "$1" ] || return 1
  if [ -n "$filemeta" ]; then m=$("$filemeta" metadata mode "$1") || return 1
  else m=$(stat -c %a "$1" 2>/dev/null || stat -f %Lp "$1" 2>/dev/null) || return 1; fi
  case "$m" in ''|*[!0-7]*) return 1;; esac
  [ $((0$m & 0222)) -ne 0 ]
}
inode() {
  if [ -n "$filemeta" ]; then "$filemeta" metadata inode "$1"
  else stat -L -c '%d:%i' "$1" 2>/dev/null || stat -L -f '%d:%i' "$1" 2>/dev/null; fi
}
[ ! -L "$data" ] && [ ! -L "$log" ] && [ ! -L "$bin" ] && [ -f "$bin" ] && single_link "$bin" ||
  { echo "Twill Move: missing or unsafe Live Test binary (verify the Pak's metadata helper)" >&2; exit 1; }
# Both named Pak slots must stay independent, including a reverse alias from the
# old/production root back into this one. Never redirect an existing log target.
for old in "${pak%/*}/$other/data" /mnt/SDCARD/TwillStudio /mnt/SDCARD/TwillMove; do
  if [ -L "$old" ] && [ ! -d "$old" ]; then exit 1; fi
  [ -d "$old" ] || continue
  real=$(CDPATH= cd -P "$old" && pwd -P) || exit 1
  case "$data/" in "$real/"*) exit 1;; esac
  case "$real/" in "$data/"*) exit 1;; esac
  if [ -d "$data" ] && [ "$data" -ef "$old" ]; then exit 1; fi
done
[ -d "$data" ] || { writable "$pak" && mkdir "$data"; }
writable "$data" || exit 1
[ "$(CDPATH= cd -P "$data" && pwd -P)" = "$data" ] || exit 1
if [ -e "$log" ]; then [ -f "$log" ] && single_link "$log" && writable "$log" || exit 1
else (set -C; : >"$log") || exit 1; fi
if [ ! -x "$bin" ]; then chmod +x "$bin" || exit 1; fi
cd "$data"
# Keep append semantics while binding output to the checked inode, not a second
# later pathname lookup. No app/log output before the descriptor check.
expected=$(inode "$log") || exit 1
exec 3>>"$log"
if [ -n "$filemeta" ]; then actual=$("$filemeta" match "$log" <&3) || exit 1
elif [ -e /proc/self/fd/3 ]; then actual=$(inode /proc/self/fd/3) || exit 1
else actual=$(stat -f '%d:%i' <&3) || exit 1; fi  # BSD stat with no filename uses fstat(stdin).
[ ! -L "$log" ] && single_link "$log" && [ "$actual" = "$expected" ] || exit 1
exec >&3 2>&1 3>&-
printf 'Twill Move Live Test · %s\n' "$(date)"
export TWILL_DATA_DIR="$data"
export TWILL_THREADS=0 TWILL_CAPTURE=0 TWILL_SELECT_START_QUITS=1
unset TWILL_KEEP_AWAKE TWILL_SLEEP_FILE
export LD_LIBRARY_PATH="/usr/trimui/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
P=",a:b1,b:b0,x:b3,y:b2,back:b6,start:b7,guide:b8,leftshoulder:b4,rightshoulder:b5,leftstick:b9,rightstick:b10,lefttrigger:a2,righttrigger:a5,leftx:a0,lefty:a1,rightx:a3,righty:a4,dpup:h0.1,dpright:h0.2,dpdown:h0.4,dpleft:h0.8,platform:Linux,"
export SDL_GAMECONTROLLERCONFIG="030003f05e0400008e02000014010000,TRIMUI Player1$P
030000005e0400008e02000014010000,TRIMUI Player1$P${SDL_GAMECONTROLLERCONFIG:+
$SDL_GAMECONTROLLERCONFIG}"
exec "$bin" "$@"
