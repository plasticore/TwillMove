#!/bin/sh
# Host-only. Supply a native build of the helper, not an ELF from a connected device.
# The fixture substitutes an inert shell script for the app and simulates missing applets.
set -eu
ROOT=$(CDPATH= cd -P "$(dirname "$0")/../.." && pwd -P)
helper=${1:-"$ROOT/build/macos/twill-move-filemeta"}
[ -x "$helper" ] || { echo "Build and pass the host's twill-move-filemeta." >&2; exit 1; }
scratch=$(mktemp -d)
base=$(CDPATH= cd -P "$scratch" && pwd -P)
trap 'chmod -R u+w "$base" 2>/dev/null || :; rm -rf "$base"' EXIT
must_fail() { if "$@" >/dev/null 2>&1; then echo "Unexpected success: $*" >&2; exit 1; fi; }

# Exercise the production launcher's exact directory switch, without touching a mount.
allowed=$(sed -n '/^case "\$PAK_DIR" in$/,/^esac$/p' "$ROOT/packaging/nextui/launch.sh")
[ -n "$allowed" ]
check_slot() { PAK_DIR="$1" /bin/sh -c "$allowed"; }
check_slot '/mnt/SDCARD/Tools/tg5040/Twill Move.pak'
check_slot '/mnt/SDCARD/Apps/TwillMove'
check_slot '/mnt/SDCARD/Tools/tg5040/Music/TwillMove0.1b.pak'
must_fail check_slot '/mnt/SDCARD/Tools/tg5040/Music/TwillMove0.1.pak'
must_fail check_slot '/mnt/SDCARD/Tools/tg3040/Music/TwillMove0.1b.pak'
must_fail check_slot '/mnt/SDCARD/Apps/Music/TwillMove0.1b.pak'

restricted="$base/path"
mkdir "$restricted" "$base/store"
for cmd in chmod date dirname mkdir mktemp rm tr; do
  ln -s "$(command -v "$cmd")" "$restricted/$cmd"
done
private="$base/twill-move-filemeta"
cp "$helper" "$private"
. "$ROOT/packaging/common/data-root.sh"
(
  PATH="$restricted"; export PATH
  must_fail command -v stat
  must_fail command -v mv
  tm_use_filemeta "$private"
  tm_data_root "$base/store" TwillMove
  tm_log_open log.txt 3
  printf 'descriptor 3\n' >&3
  exec 3>&-
  tm_log_open sdk-log.txt 4
  printf 'descriptor 4\n' >&4
  exec 4>&-
)
logs="$base/store/TwillMove"
[ "$(cat "$logs/log.txt")" = 'descriptor 3' ]
[ "$(cat "$logs/sdk-log.txt")" = 'descriptor 4' ]

# The inherited descriptor must identify the unchanged path and never a second look-up.
temp="$logs/.twill-move-log.fixture"
: >"$temp"
exec 3<>"$temp"
rm "$temp"
: >"$temp"
must_fail "$private" publish "$temp" "$logs/log.txt" <&3
exec 3>&-
rm "$temp"
[ "$(cat "$logs/log.txt")" = 'descriptor 3' ]

pak="$base/Twill Move Live Test.pak"
mkdir "$pak"
cp "$ROOT/packaging/nextui-live-test/launch.sh" "$pak/launch.sh"
cp "$private" "$pak/twill-move-filemeta.aarch64"
cat >"$pak/twill-move-live.aarch64" <<'NO_AUDIO'
#!/bin/sh
[ "$TWILL_CAPTURE" = 0 ] && [ "$TWILL_THREADS" = 0 ] &&
  [ "$PWD" -ef "$TWILL_DATA_DIR" ] || exit 1
printf '%s\n' 'inert app fixture'
NO_AUDIO
chmod +x "$pak/twill-move-live.aarch64"
PATH="$restricted" /bin/sh "$pak/launch.sh"
PATH="$restricted" /bin/sh "$pak/launch.sh"  # append to the same isolated log
log="$pak/data/live-test.log"
[ "$(grep -c 'inert app fixture' "$log")" = 2 ]
chmod a-w "$log"
must_fail env PATH="$restricted" /bin/sh "$pak/launch.sh"
chmod u+w "$log"
ln "$log" "$base/linked-log"
must_fail env PATH="$restricted" /bin/sh "$pak/launch.sh"
rm "$base/linked-log"
mv "$log" "$base/saved-log"
ln -s "$base/saved-log" "$log"
must_fail env PATH="$restricted" /bin/sh "$pak/launch.sh"
[ "$(grep -c 'inert app fixture' "$base/saved-log")" = 2 ]
rm "$log"
rm "$pak/twill-move-filemeta.aarch64"
must_fail env PATH="$restricted" /bin/sh "$pak/launch.sh"
[ ! -e "$log" ]

printf '%s\n' 'PASS: no stat/mv bootstrap, normal private FD 3/4, isolated append, pinned-inode and safe log rejection'
