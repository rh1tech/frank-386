# murm286/386 RP2350 "PC" firmware

RP2350-based PC/AT-compatible firmware with 286 and 386-class x86 cores, native FreeDOS kernel integration, VGA/HDMI output, SD/USB storage, PS/2/USB input and multiple audio backends.

Version **1.18.0** restores the 386 core to the Windows release build path. See [WHATS_NEW.md](WHATS_NEW.md) for the short overview and [RELEASE_NOTES-1.18.0.md](RELEASE_NOTES-1.18.0.md) for detailed release notes.

## Current status

The firmware is actively developed around the RP2350 and currently targets these board profiles:

- **M1** — Murmulator/FRANK M1 pinout
- **M2** — Murmulator/FRANK M2 pinout
- **PC** — Olimex PICO-PC profile
- **Z2** — Waveshare RP2350-PiZero profile
- **C2** — FRANK Core 2 profile

The authoritative GPIO map is `src/board_config.h`. Board-specific Pico SDK headers are in `boards/`.

## CPU and DOS

- Supported CPU targets: **286** (`CPU_TARGET=286`), **386** (`CPU_TARGET=386`, i386/486/586), and **386_XRIP** (`CPU_TARGET=386_XRIP`, pico-286 386). Both 386 builds use `386/` on the SD card.
- Both Windows and Unix build wrappers support 286 and 386 CPU targets.
- The DOS environment uses the RP2350 port of the FreeDOS kernel in `src/fdos/`.
- The native command shell is FCOM (`src/fdos/fcom/`).
- `WIFI` in the shell connects DOS programs to the network through a USB modem (ESP32 with ZiModem): it starts a packet driver at INT 60h, for mTCP and others. `/T` sets the clock from the Internet; the variable `TZ` is the time zone, `SET TZ=EET-2EEST` for example. `WIFI /?` shows the parameters; the modem has to be set to COM1 in the settings (Win+F11).
- `PING` and `WGET` in the shell use the same modem without any DOS program: `WGET https://host/path` downloads a file. HTTPS is up to the modem, which does not check the server's certificate. `PING /?` and `WGET /?` show the parameters.
- `WEB` is a text browser in the shell, also through this modem: `WEB https://host/path`, or `WEB` with words to search for. It shows text, links, tables and forms, in Russian too, and saves files. There are no pictures, scripts and logins. Tab, Shift+Tab or the left and right arrows go to the next link or field and to the one before; a text field takes letters at once. Backspace goes back to the last page, F8 forward again. The mouse works, too (Win+F11 turns it on): links, fields and what the first and the last line offer. F1 shows the keys.
- WinWeb (`WINWEB.EXE`) is a graphical browser for WINN, the native Windows: pictures (GIF, PNG, JPEG, SVG), tables, forms, cookies, bookmarks, frames, style sheets (CSS) and scripts (JavaScript). The last three can be turned off in its View menu: pages come faster then. F6 goes to the address, Tab to the links and fields of the page, F1 shows the keys. It is in the group Accessories of the Program Manager. The JavaScript engine is QuickJS-ng (`src/quickjs`, MIT license); it is in the firmware, for other programs too.
- `JITMODE` and `JITMEM` in the shell control the translation of x86 code to ARM code and its memory (`docs/JIT-commands.md`): `JITMEM 0` gives the memory to a game that wants more XMS, `JITMODE` shows what ran the last program.
- BIOS and DOS services are integrated into the firmware; the project is no longer the old “SeaBIOS + external VGA BIOS” layout described by earlier versions of this README.

## Video profiles

Every firmware contains all the video profiles; there is no build option for them. Win+F11 selects the guest-visible adapter profile and stores it in `.config/386/config.ini`; the change takes effect after restart.

| Runtime profile | Guest video RAM | Notes |
|---|---:|---|
| `HERCULES` | 64 KiB | Hercules Graphics Card and MDA text, monochrome; also `HGC`, `MDA` |
| `TGA` | 128 KiB | Tandy 1000: CGA with 16 colors in 320×200; also `TANDY` |
| `MCGA` | 64 KiB | MCGA capabilities |
| `EGA128` | 128 KiB | EGA, 128 KiB |
| `EGA256` | 256 KiB | EGA capabilities with the 256 KiB physical layout |
| `VGA128` | 128 KiB | VGA, 128 KiB |
| `VGA256` | 256 KiB | VGA/VBE 1.2, 256 KiB (default) |
| `VGA512` | 512 KiB | VGA/VBE 1.2, direct QSPI guest RAM only |

`VGA512` adds VBE 101h (640×480, 256 colors); every other mode is the same as with `VGA256`. The first 256 KiB of video RAM are SRAM, the rest takes 262 KiB of PSRAM out of the shared native/XMS pool from boot on. No other profile takes PSRAM. The profile needs guest RAM in QSPI PSRAM: with guest-RAM paging Win+F11 does not offer it, and a stored `VGA512` works as `VGA256`. PIO HDMI shows every second pixel of 101h, as for VBE 100h.

`HERCULES` has a 6845 at 3B4h, the registers 3B8h, 3BAh and 3BFh, 80×25 text in cells of 9×14 dots (720×350) and 720×348 graphics with two pages (B0000, B8000). There are no color ports, no memory at A0000 and no EGA/VGA BIOS functions; INT 10h has mode 07h only, which the modes 00h–03h give as well. Text and graphics are shown dot for dot, in the middle of a physical 720×480 output: 31.5 kHz / 60.0 Hz on HDMI, 31.1 kHz / 59.4 Hz on VGA. The OSD stays in 640×480, so the monitor resynchronizes when it opens and closes.

`TGA` is the video of the Tandy 1000: the CGA registers 3D4h, 3D8h and 3D9h, the video array at 3DAh/3DEh with its 16 palette registers, and the page register 3DFh. To the modes 00h–06h of the CGA it adds 08h (160×200, 16 colors), 09h (320×200, 16 colors) and 0Ah (640×200, 4 colors); characters are 8×8 in all of them. INT 10h AH=05h with AL=80h–83h sets the pages, AH=10h with AL=00h–02h the palette. The video RAM is separate from the 640 KiB: one page of 16 or 32 KiB is at B8000, and programs that write to the video pages through conventional RAM do not work. In this profile the machine identifies itself as a Tandy 1000 (F000:FFFE is FFh, F000:C000 is 21h) and the Tandy sound chip is always on. 640×200 in 16 colors (Tandy 1000 SL/TL) is not there.

When a program asks the BIOS for a video mode that the adapter does not have and does not set another graphics mode within a second, the guest is paused and a notice names the mode and, if there is one, the profile that has it. The same happens when a program finds no suitable VBE mode, sets none and still switches VBE banks (Heroes of Might and Magic). Any key closes it, otherwise it goes away after 5 seconds.

Physical output is VGA or HDMI depending on the board and runtime/forced output selection. `--vga` and `--hdmi` in the build scripts force one path where the board supports it.

### Guest RAM backends

The production build has two memory-model classes:

- `NO_PAGING=OFF` — normal paging firmware;
- `NO_PAGING=ON` — separate direct-QSPI guest-RAM firmware, named with the `-np` suffix. The video profile does not change its SRAM layout.

In the paging firmware, with a profile of 64/128 KiB VRAM, the unused tail of the 256 KiB `gfx_buffer` is used as the guest paging cache: MCGA gets 192 KiB / 192 pages, while EGA128 and VGA128 get 128 KiB / 128 pages. HERCULES and TGA get 120 KiB / 120 pages: the other 8 KiB hold the code of the profile, which stays in flash with every other one. EGA256 and VGA256 use the dedicated 40 KiB `RAM_4_EXT` cache (40 pages). The selected `video=` profile is loaded before this memory layout is configured.

The paging implementation lives in `src/ega128_paging.c`. SD-backed paging uses `tmp/pagefile.sys`; supported hardware can use its PSRAM paging backend when available. A page is 1 KiB: idle, Volkov Commander takes 46 KB in pages of 2 KiB, more than the smallest cache has, and 28 KB in pages of 1 KiB. The page to replace is one that was not used since the cache was last gone through, if possible one that need not be written. The page file is made anew at each start from 8 MB of free clusters in a row (without them paging does not start) and its FAT chain is checked to be one piece; after that its sectors are used directly, and FatFs writes nothing for it. DOS sees the same card by sectors: if it deletes `tmp/pagefile.sys`, its writes to those sectors fail until the next start.

Without PSRAM the CPU finds a cached page of the first megabyte and the HMA in a table (`src/ega128_paging.h`), and the interpreter does `REP MOVS` and `REP STOS` by blocks (`src/xrip386/rep_string.inl`). The blocks also work when this firmware has found QSPI PSRAM. `tools/fast16_test/run.sh --paging` compares both with the interpreter that takes one element at a time.

Real-mode code runs in `fast16` (`src/xrip386/fast16_m33.S`) here, too: `main()` copies it into `RAM_4_EXT`, below the core 0 stack, in one of two variants. With PSRAM it is that of the `NO_PAGING` firmware, for every profile; without PSRAM it is `fast16p` on the pages of the cache, for the profiles whose cache is not in `RAM_4_EXT` (MCGA, EGA128, VGA128, TGA, Hercules). That leaves 24 KB of the 52 KB of core 0 stack that they had. EGA256 and VGA256 without PSRAM stay with the interpreter. A mix of 16-bit code takes 25 ARM instructions per instruction on pages and 22 with PSRAM, where the interpreter takes 172 on pages. CMake: `-DFAST16=OFF` leaves it out.

## EMM (for -emm.uf2 only)

EMM (Expanded Memory Manager) is the software driver used to manage EMS (Expanded Memory Specification) in DOS.

The LTEMM driver in `config.sys` must be loaded with `/P:D000` for the `-emm` firmware variant. Example:
```text
DEVICEHIGH=C:\LTEMM.EXE /P:D000
```

## Audio

Supported firmware audio backends are:

- **I2S**
- **PWM**

The emulated PC audio devices include PC speaker, AdLib/OPL, Sound Blaster-compatible paths, Tandy, Covox and Disney Sound Source support.

Backend availability follows the board pinout at runtime: M1/M2/Z2 can select PWM or I2S, `PC` is PWM-only, and `C2` is I2S-only.

### General MIDI wavetable

Build with `-DMIDI_GM_DLS=ON` and enable MPU-401. At boot the firmware looks
for a packed GMWB v4 bank named `gm_bank_22050.bin`, `gm_bank.bin` or
`gm_bank_44100.bin`. Search starts in the active board and CPU configuration
directories, then checks shared `.config`, Speccy and PC-286 directories,
`/286`, `/xt` and the SD root. The first valid bank that fits wins.

The firmware reuses the packed bank directly and reserves only its rounded
size in PSRAM. The full 3.06 MiB bank needs at least 8 MiB of PSRAM.
The built-in synth is the fallback when no usable bank is found. To create a
bank from a local DLS file, use the [pico-286 packer](https://github.com/xrip/pico-286/blob/efe313e63010df52b478279dae849965607e85a7/BUILDING.md#optional-gmdls-midi-on-rp2350-and-win32).
The wavetable engine is adapted from pico-286 under its MIT license.

## Input

Depending on board capabilities:

- PS/2 keyboard and mouse;
- USB HID host keyboard/mouse;
- NES/SNES-style gamepad support.

USB host/device role is a runtime configuration; there is no longer a build-time `USB_HID_ENABLED` switch in the normal build scripts.

## SD card layout

Builds use the CPU target as their data directory. For example, a 286 build uses:

```text
SD root/
└── .config/
    └── 386/config.ini
└── 386/
    └── disk images ...
└── tmp/
    └── pagefile.sys      # created/used by SD paging when needed
```

`config.ini` is optional; the firmware can start with defaults and the runtime settings/disk manager can create or update configuration.

## Building

The recommended entry points are:

- Linux/macOS/WSL: `./build.sh`
- Windows: `build.bat`
- Windows 286+386 release matrix: `build_all.bat`
- Unix 286+386 release matrix: `build_all.sh`

Examples:

```sh
./build.sh -M1 -504 -p 66 --clean
./build.sh -M2 --hdmi
./build.sh -M2 --no-paging
./build_all.sh
build.bat -M1 -504 -p 66 --clean
build_all.bat
```

Both `build.sh` and `build.bat` default to 286 and accept `--cpu 286|386` (or `-286` / `-386`). Both `build_all` wrappers default to `all` (286 and 386); an optional first argument `286`, `386` or `all` selects the release matrix. For each CPU target it builds both `EMM=OFF` and `EMM=ON` variants and, for each board/EMM combination, one paging firmware plus one `--no-paging` firmware: **20 builds per CPU target, 40 for `all`**. Audio output is runtime-selected and does not multiply the build matrix.

The single-build wrappers default to paging enabled. `--no-paging` selects the separate direct-QSPI memory model.

See [README-host-build.md](README-host-build.md) for toolchain setup, script options, build matrix and output locations.

## Output names

CMake encodes the important build parameters in the firmware name. Typical output looks like:

```text
m1p2-386-504MHz-1.6V-P66-v1.18.uf2
```

Outputs are written under:

```text
bin/<CMAKE_BUILD_TYPE>/
```

## Runtime controls

At power-on, the physical video output can be overridden before video autodetection starts. Hold **V** on a PS/2 or USB keyboard, or **SELECT+B** on the NES/SNES-style gamepad, to force VGA. Hold **H**, or **SELECT+A**, to force HDMI. When either override is detected, normal VGA/HDMI pin autodetection is skipped for that boot. Compile-time `--vga` / `--hdmi` forced builds keep their explicit build-time selection.

The **VGA/HDMI** item at the bottom of the Win+F11 Hardware setup menu controls the persistent boot selection. **Autodetect** is the default and removes both marker files. **VGA** creates `/.config/286/force_vga`; **HDMI** creates `/.config/286/force_dvi`. Selecting either forced output removes the opposite marker. The marker files are updated immediately when the value is changed; no Apply or restart is requested by this setting itself. The selected physical output is used on the next boot.


On M2P2 HSTX builds, VGA and HDMI share GPIO12–19. VGA uses an RGB222 resistor DAC: GPIO12/13 blue, GPIO14/15 green, GPIO16/17 red, GPIO18 HSYNC, GPIO19 VSYNC. Connect the VGA monitor before power-on for autodetection, or force VGA at boot. HSTX VGA runs at 640×480/60 Hz and uses four PWM steps per pixel for 13 intensity levels per color channel. VGA uses the board's local audio output. HSTX HDMI continues to offer VBE 102h (800×600) and LPCM audio.

### Physical audio output

The physical audio backend is selected at runtime; separate I2S and PWM firmware builds are no longer required. On boards that provide both backends, **Autodetect** is the default and probes the audio pins at startup. The Win+F11 **Audio output** item selects `Autodetect / PWM / I2S` using the same early sticky-marker mechanism as video: **PWM** creates `/.config/286/force_pwm`, **I2S** creates `/.config/286/force_i2s`, and **Autodetect** removes both files. Selecting either forced output removes the opposite marker. Marker files are updated immediately; no Apply or restart is requested by this setting itself. The selected physical backend is used on the next boot. PC hardware is PWM-only and C2 is I2S-only, so those boards show their fixed backend.

For automatic detection on dual-backend boards the firmware first drives the probe pins low for 50 ms to discharge residual RC-filter charge, then uses the same `testPins()` electrical-link test used by video detection. A probe that still reads HIGH under pull-down is treated as external back-feed and falls back to PWM. The selected backend is initialized after `config.ini` has been loaded.
The Win+F11 **NumPad Mouse** item turns the numeric keypad into a mouse for machines without a real one: 8/2/4/6 (and 5 as down) move the cursor, 7/9/1/3 move diagonally, keypad Enter is the left button and keypad 0 the right one. A short press moves one mickey; a held key speeds up, and the common **Mouse speed** scaler applies. It works only while the guest's NumLock is off, so NumLock gives the keypad digits back without opening the menu. It is not exclusive with a PS/2, USB or NES mouse. The INT 33h driver is installed at boot, so if no mouse was enabled, save with Enter and restart once.

The project contains the on-screen settings and disk-management UI. Current key bindings are implemented in `src/main.c`; consult that source when changing input mappings so documentation does not drift from code again.

```text
Win+F10 - Toggle USB HOST/DEVICE mode and reboot
Win+F11 - Hardware setup
Win+F12 - Attached disks / USB-device setup
Ctrl+Alt+Del - soft reset
```

In USB DEVICE mode the board shows one drive to the PC, and the Disk Manager highlights its row. It is the first there is of: the SD card if the **SD-CARD** row says `First`, FDD-0, FDD-1, the hard disk images ATA0-0 to ATA1-1, the SD card if the row says `Last`. CD-ROM drives and their images are never shown. If nothing is left to show, the SD card is switched on as `Last`.


## TODO: guest-RAM paging speed

- [x] Table of cached pages for the CPU, `REP MOVS` and `REP STOS` by blocks.
- [x] Time both on a board (M2P2, 504 MHz, `VGA512` in `config.ini`), with and without PSRAM: SI 10.6 and 9.4, CheckIt 1.1 3034 and 2529 Dhrystones, 1500K and 1146K Whetstones.
- [x] Pages of 1 KiB: file managers and menus read the SD card all the time with 20 pages of 2 KiB.
- [x] Time the pages of 1 KiB on a board (M2P2, 504 MHz, `MCGA` without PSRAM): CheckIt 1.1 2677 Dhrystones and 1188K Whetstones, 2529 and 1116K with pages of 2 KiB.
- [x] `fast16` for the paging firmware, with a table of its own, where `RAM_4_EXT` is free.
- [x] Time `fast16` in the paging firmware on a board (M2P2, 504 MHz), `VGA512` with PSRAM and `MCGA` without it: SI 65.3 and 58.2, CheckIt 3 14412 and 14732 Dhrystones, 2161K and 1951K Whetstones. (CheckIt 1.1 takes only four timer ticks now: 22758 Dhrystones for both.)
- [x] Doom286 (`-timedemo demo1`) without PSRAM (`MCGA`): 3.87 fps, 2.22 before the items below that are done up to XMS moves; with PSRAM (`VGA512`) 15.1. It uses 317 KB in a frame, and the cache has 192: 275 commands to read and 82 to write.
- [x] The number of dirty pages that are passed for a clean one follows the program (2 to 12): 287 commands to read and 39 to write for a frame of Doom286, as before for the compiler, Volkov Commander and CheckIt.
- [x] Time Doom286 with this on a board without PSRAM (`MCGA`, M2P2, 504 MHz): 4.41 fps.
- [x] The SD card in High Speed: 50.4 MHz at a CPU clock of 504, or 42; it was `clk_sys` / 16, 31.5 MHz. Card and driver check the CRC of commands and data, repeat what was wrong, and go to a slower clock after a few errors; a card that takes none of this runs as before. The start screen shows the speed. Boards C2 and Z2 have the hardware SPI, and nothing changes there.
- [x] Time the card on a board (M2P2, 504 MHz): 50.4 MHz, 84 us for a sector in a row of them, 133 before.
- [ ] Time Doom286 with this on a board without PSRAM (`MCGA`): 5.1 to 5.2 fps are expected.
- [ ] `fast16` for EGA256 and VGA256 without PSRAM: it takes 28 KB, and their page cache has the only 40 KB.
- [x] A better page to replace than the next in turn, which may be one in use (a second chance, and a few dirty pages passed for a clean one: to prefer clean ones at any price reads far more on a trace of Volkov Commander).
- [x] Commands to the SD card on traces, before and after: Volkov Commander in 40 KB (`VGA256`) 4760 and 2864, the Open Watcom C compiler under DOS/32A in 192 KB (`MCGA`) 277.8K and 99.4K with FAT32 clusters of 4 KB, 250.2K and 99.4K with 16 KB.
- [x] XMS moves by blocks; pages that a file or an XMS move overwrites as a whole are not read in first.
- [ ] Time Volkov Commander and CheckIt with this on a board without PSRAM (`VGA256`).

## Source layout

```text
src/                 emulator, BIOS, platform and DOS integration
src/fdos/           native FreeDOS kernel port and FCOM
apps/                native applications and API examples
drivers/             video, audio, SD, PSRAM, PS/2, USB HID, gamepad
boards/              RP2350 board definitions used by Pico SDK
slave/               FRANK Core 2 slave firmware sources
```

## Upstream

The x86 emulator is derived from Tiny386 by Chunhui He and has since accumulated substantial RP2350-specific CPU, memory, BIOS, DOS, video and peripheral work.
