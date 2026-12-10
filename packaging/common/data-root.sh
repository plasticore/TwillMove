# Twill Move launcher helpers. Source from the app package. No writes when sourced.
tm_error() { printf 'Twill Move: %s\n' "$*" >&2; return 1; }

# Selected explicitly by the TrimUI/NextUI launcher, never by inherited input.
# Other native packages keep their normal GNU/BSD tool path.
TM_FILEMETA=
tm_use_filemeta() {
  if [ -e "$1" ] || [ -L "$1" ]; then
    [ -f "$1" ] && [ ! -L "$1" ] && [ -x "$1" ] &&
      [ "$("$1" metadata links "$1")" = 1 ] || { tm_error "invalid metadata helper: $1"; return 1; }
    TM_FILEMETA="$1"
  fi
}

# All packaging paths are fixed, absolute Linux paths (no symlink components or ..).
# Compare the physical and lexical directory names; refuse to turn a missing mount
# into a new directory on the firmware's root filesystem.
tm_existing_dir() {
  case $1 in ''|/|*/|*//*|*/./*|*/.|*/../*|*/..) return 1;; /*) :;; *) return 1;; esac
  [ -d "$1" ] && [ ! -L "$1" ] && [ "$(CDPATH= cd -P "$1" && pwd -P)" = "$1" ]
}
tm_single_link() {
  if [ -n "$TM_FILEMETA" ]; then tm_n=$("$TM_FILEMETA" metadata links "$1") || return 1
  else tm_n=$(stat -c %h "$1" 2>/dev/null || stat -f %l "$1" 2>/dev/null) || return 1; fi
  [ "$tm_n" = 1 ]
}
tm_writable() {
  [ -w "$1" ] || return 1
  if [ -n "$TM_FILEMETA" ]; then tm_mode=$("$TM_FILEMETA" metadata mode "$1") || return 1
  else tm_mode=$(stat -c %a "$1" 2>/dev/null || stat -f %Lp "$1" 2>/dev/null) || return 1; fi
  case "$tm_mode" in ''|*[!0-7]*) return 1;; esac
  [ $((0$tm_mode & 0222)) -ne 0 ]
}
tm_outside_legacy() {
  # Include the reverse case: an old root is itself a link into the proposed new one.
  # Compare canonical path components, not string prefixes (TwillMove != TwillMove2).
  tm_candidate=$1; shift
  for tm_old in "$@"; do
    if [ -L "$tm_old" ] && [ ! -d "$tm_old" ]; then return 1; fi
    [ -d "$tm_old" ] || continue
    tm_real=$(CDPATH= cd -P "$tm_old" && pwd -P) || return 1
    case "$tm_candidate/" in "$tm_real/"*) return 1;; esac
    case "$tm_real/" in "$tm_candidate/"*) return 1;; esac
    if [ -d "$tm_candidate" ] && [ "$tm_candidate" -ef "$tm_old" ]; then return 1; fi
  done
}
tm_mounted_dir() {
  tm_existing_dir "$1" || { tm_error "missing or aliased storage: $1"; return 1; }
  if command -v mountpoint >/dev/null 2>&1 && mountpoint -q "$1"; then return 0; fi
  # /proc/self/mountinfo field 5 is the mountpoint; spaces are encoded as \040.
  if [ -r /proc/self/mountinfo ] && awk -v p="$1"     '{ d=$5; gsub(/\\040/, " ", d); if (d == p) found=1 } END{exit !found}' /proc/self/mountinfo; then return 0; fi
  tm_error "storage is not mounted at $1"
}
tm_data_root() {
  # $1 is an existing absolute parent; $2 is one package-owned component.
  tm_existing_dir "$1" || { tm_error "invalid data parent: $1"; return 1; }
  case "$2" in TwillMove|twill-move|data) :;; *) tm_error "invalid data namespace"; return 1;; esac
  tm_path="$1/$2"
  case "$(printf '%s/' "$tm_path" | LC_ALL=C tr '[:upper:]' '[:lower:]')" in
    */twillstudio/*|*/twill-studio/*|*/twill\ studio/*|*/twill\ studio.pak/*|*/ports/twill/*|*/apps/twill/*|*/fluorescent/*)
      tm_error "upstream data parent rejected: $tm_path"; return 1;;
  esac
  tm_outside_legacy "$tm_path" "$1/TwillStudio" "$1/Twill Studio" "$1/twill-studio" \
    "$1/twill" "$1/fluorescent" "$1/ports/twill" || { tm_error "overlaps original data: $tm_path"; return 1; }
  if [ ! -d "$tm_path" ]; then
    tm_writable "$1" || { tm_error "read-only data parent: $1"; return 1; }
    [ ! -L "$tm_path" ] && mkdir "$tm_path" || { tm_error "cannot create $tm_path"; return 1; }
  fi
  tm_existing_dir "$tm_path" && tm_writable "$tm_path" || { tm_error "unusable data root: $tm_path"; return 1; }
  TWILL_DATA_DIR="$tm_path"; export TWILL_DATA_DIR
}

tm_log_check() {
  # Atomically replace a regular old log with a newly owned file, never truncate
  # a symlink or hard link to an original user's log. No path supplied by callers.
  case $1 in log.txt|sdk-log.txt) :;; *) tm_error "invalid log name"; return 1;; esac
  tm_dest="$TWILL_DATA_DIR/$1"
  [ ! -L "$tm_dest" ] && { [ ! -e "$tm_dest" ] || { [ -f "$tm_dest" ] && tm_single_link "$tm_dest" && tm_writable "$tm_dest"; }; } || {
    tm_error "refusing linked, nonregular or read-only log: $tm_dest"; return 1;
  }
}
tm_log_open() {
  # Open the private replacement *before* publishing it: ongoing output uses
  # this FD, never a second redirection through a potentially changed pathname.
  tm_log_check "$1" || return 1
  case "$2" in 3|4) :;; *) return 1;; esac
  tm_tmp=$(mktemp "$TWILL_DATA_DIR/.twill-move-log.XXXXXX") || return 1
  # No truncation at this lookup. The native helper compares the actual opened
  # file with the current temp and final inode before we write a byte to the FD.
  case "$2" in 3) exec 3<>"$tm_tmp";; 4) exec 4<>"$tm_tmp";; esac
  if [ -n "$TM_FILEMETA" ]; then
    case "$2" in
      3) if "$TM_FILEMETA" publish "$tm_tmp" "$tm_dest" <&3; then return 0; fi;;
      4) if "$TM_FILEMETA" publish "$tm_tmp" "$tm_dest" <&4; then return 0; fi;;
    esac
  else
    # This full-tool fallback is used by older packages and other platforms.
    # Never substitute plain mv, which can move inside a destination directory.
    if mv -fT "$tm_tmp" "$tm_dest" 2>/dev/null; then return 0; fi
    case "$(uname -s)" in Darwin|*BSD)
      if mv -fh "$tm_tmp" "$tm_dest"; then return 0; fi;;
    esac
  fi
  case "$2" in 3) exec 3>&-;; 4) exec 4>&-;; esac
  rm -f "$tm_tmp"
  tm_error "cannot atomically publish private log: $tm_dest"
}
tm_binary() {
  [ -f "$1" ] && [ ! -L "$1" ] && tm_single_link "$1" || { tm_error "missing or linked program: $1"; return 1; }
  if [ ! -x "$1" ]; then
    chmod +x "$1" 2>/dev/null || return 1
  fi
  [ -x "$1" ]
}
