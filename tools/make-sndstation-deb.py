#!/usr/bin/env python3
"""Packages the sndstation build as a Debian package, twill-move_<version>_sndstation_<arch>.deb, laid out the
way sndstation apps are: the program and its start script in /usr/lib/twill-move/, the launcher's
entry in /usr/share/sndstation/apps/, the README and licences in /usr/share/doc/twill-move/.

    cmake --build --preset sndstation --target twill && tools/make-sndstation-deb.py [out-dir]

Default output folder: build/sndstation-deb/. Needs only Python 3 (no dpkg-deb), so it runs on a
Mac and on Linux alike. The SDK's licences are taken from the SDK the build found (SNDSTATION_DIR,
else the usual checkouts: see sdk_dir()). TWILL_BIN names the program when it was built elsewhere.
The package's architecture is the program's (arm64 for a handheld, amd64 for a desktop): see arch().
"""
import gzip
import hashlib
import io
import os
import re
import struct
import subprocess
import sys
import tarfile
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
# TWILL_BIN: a build elsewhere than build/sndstation (one made through another CMake project).
BIN = os.environ.get("TWILL_BIN", os.path.join(ROOT, "build", "sndstation", "twill-move"))


def sdk_dir():
    # As CMakeLists.txt finds it: SNDSTATION_DIR, else the usual checkouts.
    if os.environ.get("SNDSTATION_DIR"):
        return os.path.expanduser(os.environ["SNDSTATION_DIR"])
    for c in ["~/github_sndstation/sndstation", "~/src/sndstation", "~/sndstation", "~/SDKs/sndstation"]:
        for d in (os.path.expanduser(c), os.path.join(os.path.expanduser(c), "sndstation")):
            if os.path.exists(os.path.join(d, "include", "sndstation", "audioout.h")):
                return d
    return os.path.expanduser("~/SDKs/sndstation")


SDK = sdk_dir()
PKG = "twill-move"
MTIME = 0  # every file dated the same, so two builds of the same commit give the same package


def version():
    with open(os.path.join(ROOT, "TWILL_MOVE_VERSION"), encoding="ascii") as f:
        v = f.read().strip()
    if not re.fullmatch(r"[0-9]+(?:\.[0-9]+){2}", v):
        sys.exit("Invalid fork TWILL_MOVE_VERSION (expected MAJOR.MINOR.PATCH)")
    return v


# ELF e_machine -> Debian's name for it
ARCHES = {183: "arm64", 62: "amd64", 243: "riscv64"}


def arch():
    # Derive the architecture from the ELF, never from a caller-supplied filename.
    with open(BIN, "rb") as f:
        head = f.read(20)
    if len(head) != 20 or head[:6] != b"\x7fELF\x02\x01":
        sys.exit(f"{BIN} is not a 64-bit little-endian ELF")
    machine = int.from_bytes(head[18:20], "little")
    if machine not in ARCHES:
        sys.exit(f"{BIN}: unsupported ELF machine {machine}")
    return ARCHES[machine]


def files(lic):
    """(path in the package, source file, mode), plus the licences gathered into a temp folder."""
    subprocess.run([os.path.join(ROOT, "tools", "copy-licenses.sh"), lic], check=True)
    # The SDK is linked into the program, with the libraries it carries.
    for name, src in [("sndstation", "LICENSE"), ("nlohmann-json", "third_party/nlohmann/LICENSE.MIT"),
                      ("clap", "third_party/clap/LICENSE"), ("mdfourier", "src/mdfourier/LICENSE")]:
        path = os.path.join(SDK, src)
        if not os.path.exists(path):
            sys.exit(f"{path} is missing: set SNDSTATION_DIR to the SDK the build used")
        with open(path, "rb") as f, open(os.path.join(lic, f"LICENSE.{name}.txt"), "wb") as o:
            o.write(f.read())
    out = [
        (f"usr/lib/{PKG}/twill-move", BIN, 0o755),
        (f"usr/lib/{PKG}/twill-move-data-root.sh", os.path.join(ROOT, "packaging/common/data-root.sh"), 0o644),
        (f"usr/lib/{PKG}/twill-move.sh", os.path.join(ROOT, "packaging/sndstation/twill-move.sh"), 0o755),
        (f"usr/share/sndstation/apps/{PKG}.json", os.path.join(ROOT, "packaging/sndstation/twill-move.json"), 0o644),
        (f"usr/share/doc/{PKG}/README.md", os.path.join(ROOT, "packaging/sndstation/README.md"), 0o644),
    ]
    for name in sorted(os.listdir(lic)):
        out.append((f"usr/share/doc/{PKG}/licenses/{name}", os.path.join(lic, name), 0o644))
    # The cheat sheet (tools/make-cheatsheet.sh), when it has been built.
    pdf = os.path.join(ROOT, "build", "twill-move-cheatsheet", "Twill-Move-Cheat-Sheet.pdf")
    if os.path.exists(pdf):
        out.append((f"usr/share/doc/{PKG}/Twill-Move-Cheat-Sheet.pdf", pdf, 0o644))
    elif os.environ.get("TWILL_REQUIRE_CHEATSHEET") == "1":
        sys.exit(f"{pdf} is missing: run tools/make-cheatsheet.sh first")
    else:
        print("warning: no cheat sheet PDF (tools/make-cheatsheet.sh); packaging without it", file=sys.stderr)
    return out


def drop_run_path(elf):
    """The program without its run path. Zig records the folder of every library named by its full
    path, here the build machine's sysroot; on the device the libraries are in the system folders.
    Removes the entry from the dynamic section, as patchelf --remove-rpath does, and blanks the text."""
    b = bytearray(elf)
    if b[:4] != b"\x7fELF" or b[4] != 2 or b[5] != 1:
        sys.exit("drop_run_path: not a 64-bit little-endian ELF")
    shoff = struct.unpack_from("<Q", b, 0x28)[0]
    shentsize, shnum = struct.unpack_from("<HH", b, 0x3A)
    secs = [struct.unpack_from("<IIQQQQIIQQ", b, shoff + i * shentsize) for i in range(shnum)]
    dyn = next(s for s in secs if s[1] == 6)  # SHT_DYNAMIC
    strtab = secs[dyn[6]]
    entries = [struct.unpack_from("<qQ", b, dyn[4] + i) for i in range(0, dyn[5], 16)]
    keep = []
    for tag, val in entries:
        if tag in (15, 29):  # DT_RPATH, DT_RUNPATH
            at = strtab[4] + val
            end = b.index(0, at)
            b[at:end] = bytes(end - at)
        else:
            keep.append((tag, val))
    keep += [(0, 0)] * (len(entries) - len(keep))
    for i, (tag, val) in enumerate(keep):
        struct.pack_into("<qQ", b, dyn[4] + i * 16, tag, val)
    return bytes(b)


def tar_gz(entries):
    """entries: (path, bytes or None for a folder, mode). Owned by root, dated MTIME."""
    buf = io.BytesIO()
    with gzip.GzipFile(fileobj=buf, mode="wb", mtime=MTIME) as gz:
        with tarfile.open(fileobj=gz, mode="w", format=tarfile.GNU_FORMAT) as t:
            for path, data, mode in entries:
                info = tarfile.TarInfo("./" + path if path else ".")
                info.uid = info.gid = 0
                info.uname = info.gname = "root"
                info.mtime = MTIME
                info.mode = mode
                if data is None:
                    info.type = tarfile.DIRTYPE
                    t.addfile(info)
                else:
                    info.size = len(data)
                    t.addfile(info, io.BytesIO(data))
    return buf.getvalue()


def ar(members):
    """A Debian package's outer archive: the common ar format, short names."""
    out = bytearray(b"!<arch>\n")
    for name, data in members:
        out += f"{name:<16}{MTIME:<12}{0:<6}{0:<6}{'100644':<8}{len(data):<10}`\n".encode()
        out += data
        if len(data) % 2:
            out += b"\n"
    return bytes(out)


def main():
    if not os.path.isabs(BIN) or os.path.basename(BIN) != "twill-move" or os.path.islink(BIN):
        sys.exit("TWILL_BIN must point directly to an absolute /path/to/twill-move")
    if not os.path.isfile(BIN):
        sys.exit("Build first: cmake --preset sndstation && cmake --build --preset sndstation --target twill")
    v = version()
    a = arch()
    out_dir = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "build", "sndstation-deb")
    os.makedirs(out_dir, exist_ok=True)

    data_entries, sums, size = [("", None, 0o755)], [], 0
    folders = set()
    with tempfile.TemporaryDirectory(prefix="twill-move-licenses-") as lic:
        for path, src, mode in files(lic):
            parts = path.split("/")
            for i in range(1, len(parts)):
                d = "/".join(parts[:i])
                if d not in folders:
                    folders.add(d)
                    data_entries.append((d, None, 0o755))
            with open(src, "rb") as f:
                data = f.read()
            if src == BIN:
                data = drop_run_path(data)
            data_entries.append((path, data, mode))
            sums.append(f"{hashlib.md5(data).hexdigest()}  {path}\n")
            size += len(data)

    control = f"""Package: {PKG}
Version: {v}
Section: sound
Priority: optional
Architecture: {a}
Depends: sndstation, libc6 (>= 2.27), libsdl2-2.0-0 (>= 2.0.20), libasound2t64 | libasound2
Maintainer: Twill Move local build <build@localhost.invalid>
Installed-Size: {(size + 1023) // 1024}
Sndstation-Kind: app
Description: Piano-roll groovebox for sndstation handhelds
 Twill Move, a local fork of Twill Studio by Liminal Kid, makes songs with synths, drums and samples: eight tracks, a piano
 roll, an arranger and a mixer, all played from the handheld's buttons or a
 MIDI keyboard. Listed in the sndstation launcher once installed; songs,
 samples and renders are kept in ~/TwillMove.
"""
    control_tar = tar_gz([("", None, 0o755), ("control", control.encode(), 0o644),
                          ("md5sums", "".join(sums).encode(), 0o644)])
    deb = ar([("debian-binary", b"2.0\n"), ("control.tar.gz", control_tar),
              ("data.tar.gz", tar_gz(data_entries))])
    path = os.path.join(out_dir, f"{PKG}_{v}_sndstation_{a}.deb")
    if os.path.islink(path) or (os.path.lexists(path) and not os.path.isfile(path)):
        sys.exit(f"Refusing nonregular package destination: {path}")
    with tempfile.NamedTemporaryFile(dir=out_dir, prefix=".twill-move-deb-", delete=False) as f:
        try:
            f.write(deb)
            f.flush()
            os.replace(f.name, path)
        finally:
            if os.path.exists(f.name):
                os.unlink(f.name)
    print(f"{path}: {len(deb) // 1024} KB, {len(sums)} files")
    for line in sums:
        print("  /" + line.split("  ", 1)[1].rstrip())


if __name__ == "__main__":
    main()
