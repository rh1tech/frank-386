# The built programs

Everything the builds of `apps/` and `tools/` write for the board's disk is
here and nowhere else, laid out as it is copied there. The places are in
`apps/api/ez-publish.cmake`; intermediate files stay in the build
directories, the firmware goes to `bin/`.

A release has most of it as one archive for the root of the disk, with
instructions: `tools/programs_zip/make.py` makes it. There WINN is the
directory `WINN`, beside an installed Windows, and `OVERWIN.BAT` does what is
said below.

| Directory | On the disk | Contents |
|-----------|-------------|----------|
| `win31x/` | the Windows directory (`C:\WINDOWS`) | native Windows: `win.com`, `winn.exe`, the applications, the start-up logos, sample `.INI` files |
| `win31x/SYSTEM/` | its `SYSTEM` | the native DLLs and display drivers |
| `fdos/` | a directory of PATH | DOS programs: `AUSTAT`, `DHRY16`, the commander `fdc` with `fdlua` and `fdmedia`; `FDAUTO.BAT` and `fdconfig.sys` are samples for the root directory |
| `fdos/gcc/` | `C:\GCC` | compilers: `gcc.com`, `CC1.EXE`, `tcc.com`, `fkas.com`, `elf2ez.com`, `INCLUDE/` (GCC_INCLUDE) |
| `fdos/tiny/` | any | TINY and its data, `TINY.BIN` |
| `fdos/test/` | any | test programs |
| `games/doom/`, `games/duke3d/` | the game's directory | native Doom and Duke Nukem 3D |
| `games/ufo/` | UFO: Enemy Unknown's directory | native GEOSCAPE and TACTICAL, in the original's `UFOEXE` and `UFO2EXE`; keep the original programs as `.ORG` first (`apps/geoscape`, `apps/tactical`) |

## Copying `win31x` over an installed Windows 3.x

- It replaces `WIN.COM`, `CALC`, `CLOCK`, `CONTROL`, `NOTEPAD`, `PROGMAN`,
  `TASKMAN`, `WINFILE`, `WINHELP` and `WINMINE.EXE` and, in `SYSTEM`,
  `COMMDLG.DLL`, `DDEML.DLL`, `LZEXPAND.DLL`, `MMSYSTEM.DLL`, `OLECLI.DLL`,
  `OLESVR.DLL` and `VER.DLL`.
  Keep a copy of them if Microsoft's Windows is to start from there again.
- `SYSTEM.INI` and `WIN.INI` are samples: over an installed Windows keep its
  own and take the lines needed, or its settings are lost.
- `PROGMAN.INI` too: WINN's Program Manager (and `PROG98.EXE`, the shell in
  the style of Windows 95: `[boot] shell=prog98.exe`) keeps the groups in it as text,
  `[Group1]` and so on, not in `.GRP` files. Add these sections to the
  installed one; without any, it makes one group of the programs it finds
  in the Windows directory.
- The DLLs and drivers used to be beside `winn.exe`. Delete those copies
  from the Windows directory: those in `SYSTEM` are used first.
