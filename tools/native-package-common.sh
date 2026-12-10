# Shared by the local AArch64 archive makers. No deployment or updater hooks.
# Caller sets ROOT, then passes an output file (not an install directory).
tm_begin_archive() {
  tm_out=$1; tm_name=$2
  [ "${tm_out##*/}" = "$tm_name" ] || { echo "Expected output named $tm_name, not $tm_out" >&2; return 1; }
  case "$tm_out" in /*) :;; *) tm_out="$PWD/$tm_out";; esac
  tm_outdir=${tm_out%/*}
  mkdir -p "$tm_outdir" || return 1
  OUT="$(CDPATH= cd -P "$tm_outdir" && pwd -P)/$tm_name"
  [ ! -L "$OUT" ] && { [ ! -e "$OUT" ] || [ -f "$OUT" ]; } || { echo "Refusing nonregular $OUT" >&2; return 1; }
  BIN="${TWILL_BIN-"$ROOT/build/knulli/twill-move"}"
  case "$BIN" in /*/twill-move) :;; *) echo "Set TWILL_BIN to an absolute path ending in /twill-move." >&2; return 1;; esac
  [ -f "$BIN" ] && [ ! -L "$BIN" ] || { echo "Build first: cmake --preset knulli && cmake --build --preset knulli --target twill" >&2; return 1; }
  # ELF magic/class/endianness + e_machine (EM_AARCH64). Never package a desktop build.
  [ "$(od -An -tx1 -N6 "$BIN" | tr -d ' \n')" = 7f454c460201 ] &&
    [ "$(od -An -tx1 -j18 -N2 "$BIN" | tr -d ' \n')" = b700 ] || {
      echo "Not a little-endian AArch64 ELF: $BIN" >&2; return 1;
    }
  TM_TMP=$(mktemp -d "$tm_outdir/.twill-move-pkg.XXXXXX") || return 1
  trap 'rm -rf "$TM_TMP"' EXIT
  STAGE="$TM_TMP/payload"; mkdir "$STAGE"
}
tm_bundle_files() {
  cp "$BIN" "$1/twill-move.aarch64"
  cp "$ROOT/packaging/common/data-root.sh" "$1/twill-move-data-root.sh"
  chmod 755 "$1/twill-move.aarch64"
  "$ROOT/tools/copy-licenses.sh" "$1/licenses"
  "$ROOT/tools/copy-cheatsheet.sh" "$1"
}
# Only the TrimUI/NextUI packages require this sibling. They may be launched on
# firmware with neither stat nor a safe no-directory-target mv option.
tm_bundle_filemeta() {
  FILEMETA="${TWILL_FILEMETA_BIN-"${BIN%/*}/twill-move-filemeta"}"
  case "$FILEMETA" in /*/twill-move-filemeta) :;; *)
    echo "Set TWILL_FILEMETA_BIN to an absolute path ending in /twill-move-filemeta." >&2; return 1;;
  esac
  [ -f "$FILEMETA" ] && [ ! -L "$FILEMETA" ] || {
    echo "Missing launcher helper; build the twill or twill-move-filemeta target first." >&2; return 1;
  }
  [ "$(od -An -tx1 -N6 "$FILEMETA" | tr -d ' \n')" = 7f454c460201 ] &&
    [ "$(od -An -tx1 -j18 -N2 "$FILEMETA" | tr -d ' \n')" = b700 ] || {
      echo "Not a little-endian AArch64 ELF: $FILEMETA" >&2; return 1;
    }
  cp "$FILEMETA" "$1/twill-move-filemeta.aarch64"
  chmod 755 "$1/twill-move-filemeta.aarch64"
}
tm_end_archive() {
  [ -z "$(find "$STAGE" -type l -print)" ] || { echo "Symlinks in package" >&2; return 1; }
  (cd "$STAGE" && zip -qrX "$TM_TMP/package.zip" "$@")
  unzip -tq "$TM_TMP/package.zip" >/dev/null
  mv -f "$TM_TMP/package.zip" "$OUT"
  printf '%s\n' "$OUT"
  unzip -l "$OUT"
}
