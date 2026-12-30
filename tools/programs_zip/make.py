#!/usr/bin/env python3
"""
make.py VERSION TAG TCC_SDK OUT.zip - the programs of apps/compiled for a
release, laid out as on the disk: python3 make.py v1.47 v.1.47 build/TCC x.zip

TCC_SDK is the directory TCC of a build of apps/tcc (cmake --build ... --target
tcc_sdk). Names of 8.3 characters are in capital letters, so that DOS has them
as they are; text files get CR LF. The groups in WINN\\PROGMAN.INI have only
programs that are here; PROGMAN3.INI has those of Windows 3.1, too, for OVERWIN.
Left out: programs for tests (AUSTAT, DHRY16, TEST), TINY (its package names no
license) and the user's own FDAUTO.BAT and fdconfig.sys.
"""
import os
import re
import sys
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
TREES = [   # on the disk, in the repository
    ("WINN", "apps/compiled/win31x"),
    ("GCC", "apps/compiled/fdos/gcc"),
    ("NATIVE/DOOM", "apps/compiled/games/doom"),
    ("NATIVE/DUKE3D", "apps/compiled/games/duke3d"),
    ("NATIVE/UFO", "apps/compiled/games/ufo"),
]
FILES = [
    ("MURM386.TXT", HERE + "/MURM386.TXT"),
    ("MURM386R.TXT", HERE + "/MURM386R.TXT"),
    ("FDC/FDC.COM", "apps/compiled/fdos/fdc.com"),
    ("FDC/FDLUA.COM", "apps/compiled/fdos/fdlua.com"),
    ("FDC/FDMEDIA.COM", "apps/compiled/fdos/fdmedia.com"),
    ("WINN/OVERWIN.BAT", HERE + "/OVERWIN.BAT"),
    ("NATIVE/UFO/PUTINTO.BAT", HERE + "/PUTINTO.BAT"),
    ("LICENSES/SOURCES.TXT", HERE + "/SOURCES.TXT"),
    ("LICENSES/MURM386.TXT", "LICENSE"),
    ("LICENSES/GPL-2.TXT", "apps/doom/gpl-2.0.txt"),
    ("LICENSES/GPL-3.TXT", "apps/fkas/LICENSE"),
    ("LICENSES/LGPL-21.TXT", "apps/tcc/COPYING"),
    ("LICENSES/DOOM.TXT", "apps/doom/DOOMLIC.TXT"),
]
SHORT = re.compile(r"[A-Za-z0-9_\-~]{1,8}(\.[A-Za-z0-9_\-~]{1,3})?")
TEXT = (".TXT", ".BAT", ".INI", ".H", ".C", ".S", ".RSP")


def own_programs(ini, have):
    """The [GroupN] sections without the programs that are not here."""
    out, n = [], 0
    for line in ini.decode("ascii").split("\n"):
        m = re.match(r"Item\d+=(.*,(.*))", line)
        if line.startswith("["):
            n = 0
        if m and m.group(2).strip().upper() not in have:
            continue
        if m:
            n += 1
            line = "Item%d=%s" % (n, m.group(1))
        out.append(line)
    return "\n".join(out).encode("ascii")


def main():
    version, tag, sdk, out = sys.argv[1:]
    files = [(name, os.path.join(ROOT, path)) for name, path in FILES]
    for place, tree in TREES + [("TCC", os.path.abspath(sdk))]:
        top = os.path.join(ROOT, tree)
        for d, _, names in os.walk(top):
            for n in names:
                rel = os.path.relpath(os.path.join(d, n), top).replace(os.sep, "/")
                files.append((place + "/" + rel, os.path.join(d, n)))
    done = {}
    for name, path in files:
        if not name.startswith("TCC/"):      # TinyCC looks its files up by these names
            name = "/".join(p.upper() if SHORT.fullmatch(p) else p for p in name.split("/"))
        with open(path, "rb") as f:
            data = f.read()
        if name.upper().endswith(TEXT) and b"\0" not in data:
            data = data.replace(b"\r\n", b"\n")
            if path.startswith(HERE):
                data = data.replace(b"@VERSION@", version.encode()).replace(b"@TAG@", tag.encode())
            if name == "MURM386R.TXT":
                data = b"\xef\xbb\xbf" + data        # Notepad of older Windows
            data = data.replace(b"\n", b"\r\n")
        assert name.upper() not in done, name
        done[name.upper()] = (name, data)
    groups = done["WINN/PROGMAN.INI"][1]
    have = {n[5:] for n in done if n.startswith("WINN/")}
    done["WINN/PROGMAN3.INI"] = ("WINN/PROGMAN3.INI", groups)
    done["WINN/PROGMAN.INI"] = ("WINN/PROGMAN.INI",
                                own_programs(groups.replace(b"\r\n", b"\n"), have).replace(b"\n", b"\r\n"))
    # OVERWIN's list of what it replaces: FOR of the shell in v1.47 takes only the
    # first item of a list and loses its place when the command looks for files.
    keep = "\r\n".join("IF EXIST %%1\\%s COPY /Y %%1\\%s %%1\\MSWIN%s" % (n, n, "\\SYSTEM" if "\\" in n else "")
                       for n in sorted(x[5:].replace("/", "\\") for x in done if x.startswith("WINN/"))
                       if n.endswith((".EXE", ".DLL", ".DRV")) or n in ("WIN.COM", "WIN.INI", "PROGMAN.INI"))
    name, bat = done["WINN/OVERWIN.BAT"]
    assert bat.count(b"@KEEP@") == 1
    done["WINN/OVERWIN.BAT"] = (name, bat.replace(b"@KEEP@", keep.encode("ascii")))
    with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for key in sorted(done):
            name, data = done[key]
            info = zipfile.ZipInfo(name, (2026, 12, 30, 0, 0, 0))
            info.compress_type = zipfile.ZIP_DEFLATED
            info.external_attr = 0o644 << 16
            z.writestr(info, data)
    print("%d files, %d bytes" % (len(done), sum(len(d) for _, d in done.values())))


if __name__ == "__main__":
    main()
