#!/bin/sh
# Builds the small sysroot the KNULLI cross build links against: the device's own SDL2 library
# and the headers from the same SDL release.
#
#   tools/make-knulli-sysroot.sh --fetch-from-device <device-address> [sysroot-dir]
#
# Default sysroot: ~/SDKs/knulli-aarch64-sysroot. Asks for the device's root password (KNULLI's default is "linux").
set -eu
if [ "${1:-}" != --fetch-from-device ]; then
  echo "Disabled by default. Only with owner approval: $0 --fetch-from-device <device-address> <new-sysroot-dir>" >&2
  exit 2
fi
shift
DEVICE="${1:?Give the device, e.g. root@192.168.0.50}"
SYSROOT="${2:-$HOME/SDKs/knulli-aarch64-sysroot}"
# This optional bootstrap contacts the specified device and public package sources.
# Never refresh, erase or overwrite a previous install or an existing toolchain.
case "$SYSROOT" in /*) :;; *) echo "Use an absolute new sysroot path." >&2; exit 2;; esac
[ ! -e "$SYSROOT" ] && [ ! -L "$SYSROOT" ] && mkdir "$SYSROOT" || {
  echo "Expected a new sysroot inside an existing parent directory: $SYSROOT" >&2; exit 2;
}
SDL_VERSION=2.32.8   # what KNULLI 20260921 ships; check with: ls /usr/lib/libSDL2-2.0.so.0.*

mkdir -p "$SYSROOT/usr/lib" "$SYSROOT/usr/include/SDL2"
LIB="libSDL2-2.0.so.0.$(echo $SDL_VERSION | awk -F. '{print $2 * 100 "." $3}')"
echo "Copying /usr/lib/$LIB from $DEVICE"
sftp -q "$DEVICE:/usr/lib/$LIB" "$SYSROOT/usr/lib/"
ln -sf "$LIB" "$SYSROOT/usr/lib/libSDL2-2.0.so.0"
ln -sf libSDL2-2.0.so.0 "$SYSROOT/usr/lib/libSDL2.so"

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
curl -sL "https://github.com/libsdl-org/SDL/releases/download/release-$SDL_VERSION/SDL2-$SDL_VERSION.tar.gz" \
  | tar xz -C "$TMP"
cp "$TMP/SDL2-$SDL_VERSION"/include/*.h "$SYSROOT/usr/include/SDL2/"
echo "Sysroot ready in $SYSROOT"
