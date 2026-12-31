# murm386: a PC on the RP2350

Firmware that turns an RP2350 board into a PC/AT-compatible computer: a 386 with a native BIOS and FreeDOS 7.1 kernel, VGA or HDMI output, disks on the SD card or a USB drive, PS/2 and USB input, Sound Blaster and AdLib. It also has WINN, a native implementation of the Windows 3.x API.

Current version: **1.52**. What is new: [CHANGELOG.md](CHANGELOG.md). Files: [Releases](https://github.com/DnCraptor/murm386/releases). More documentation: [wiki](https://github.com/DnCraptor/murm386/wiki/Overview) and `docs/`.

## Builds

One `.uf2` file for each board, with or without paging, with or without EMS, and for M2, PC and C2 with video by HSTX or by PIO: 32 files.

| Prefix | Board | Chip | Video | Sound (HDMI: files with `HSTX`) |
|---|---|---|---|---|
| `m1p2` | Murmulator 1.x, FRANK M1 pinout | RP2350 | VGA, HDMI | I2S, PWM |
| `m2p2` | Murmulator 2.0, FRANK M2 pinout | RP2350 | VGA, HDMI | I2S, PWM, HDMI |
| `PCp2` | Olimex RP2040-PICO-PC with a Pico 2, Olimex RP2350pc | RP2350 | HDMI (RP2350pc: files with `HSTX` only) | HDMI; PWM on the PICO-PC |
| `z0p2` | Waveshare RP2350-PiZero | RP2350B | HDMI | I2S, PWM |
| `c2p2` | FRANK Core 2 | RP2350B | HDMI | I2S, HDMI |

VGA or HDMI and the sound output are detected at the start or selected in the settings (Win+F11), so there are no separate files for them.

The name of a file, for example `m2p2p-386-HSTX-504MHz-1.6V-P66-v1.52-emm-jit32.uf2`:

| Part | Meaning |
|---|---|
| `m2p2` | the board, see above |
| **`p`** after the board | **needs QSPI PSRAM** and has no paging: the fastest one. Without the `p`: the firmware with paging, for boards **without PSRAM**, too |
| `386` | the processor |
| `HSTX` | M2, PC, C2: VGA and HDMI by the HSTX block of the RP2350. Without it: by PIO, the only way on M1 and Z2, see below |
| `504MHz-1.6V-P66` | clock and voltage of the RP2350, 66 MHz as the safe clock of the PSRAM. The firmware finds a faster one at the start, up to 133 MHz; `config.ini` can limit it |
| `v1.52` | the version |
| `emm` | with 2 MB of EMS, see [EMM](#emm-for--emmuf2-only). Slower than without: take it only for programs that need EMS |
| `jit32` | with the translator from x86 to ARM, always together with `p` |

Which one to take:

- the board has QSPI PSRAM: the file with **`p`**, `m2p2p-386-HSTX-…-jit32.uf2` for M2;
- it has none: the file without `p`, `m2p2-386-HSTX-….uf2` for M2. The memory of the PC is then in a swap file on the SD card (on M1 also in SPI PSRAM).

Without QSPI PSRAM the files with `p` stop at the start and say so. The start screen shows how much PSRAM was found.

The files with `p` take 2.06 MB of flash. The usual 4 MB of an RP2350 board are enough; a board with only 2 MB takes the files without `p`.

M2, PC and C2 have files with `HSTX` and without. Take the one with it; the other one is for a monitor that does not like it, or for another clock:

| | with `HSTX` | without (PIO) |
|---|---|---|
| Clock (`cpu_freq`) | 504 MHz only | VGA 252 to 564 MHz, HDMI 504 to 564 |
| Sound through the HDMI cable | yes | no |
| 640×400 and 640×480 with 256 colors on HDMI | every pixel | every second pixel |
| Colors on VGA | 13 levels of each color | 4 levels and dithering |
| 800×600 on VGA | 60 Hz | 60 or 72 Hz |
| Olimex RP2350pc | yes | no picture: its HDMI pins are in another order |

The authoritative GPIO map is `src/board_config.h`. Board-specific Pico SDK headers are in `boards/`.

## Programs for the disk

GCC, TinyCC, WINN (the native Windows), Frank DEV Commander and native Doom, Duke Nukem 3D and UFO: Enemy Unknown are not in the firmware. They are files for the disk, in one archive with the release: `murm386-v1.52-programs.zip`.

1. Unpack it to the root of the SD card, which is the disk C: of the PC. That gives `C:\WINN`, `C:\GCC`, `C:\TCC`, `C:\FDC` and `C:\NATIVE`; nothing else on the card changes.
2. Add three lines to `AUTOEXEC.BAT` (`FDAUTO.BAT`, if there is one) and `FILES=60` to `CONFIG.SYS`, as `MURM386.TXT` in the archive says.
3. `CD \WINN` and `WIN` start Windows; `GCC -O2 HELLO.C -o HELLO.ELF` compiles; `FDC` is the commander.

`MURM386.TXT` (in Russian `MURM386R.TXT`) and the [wiki](https://github.com/DnCraptor/murm386/wiki/Installing-Programs) have all of it: WINN beside or over an installed Windows 3.x, what the games need, licenses. The archive is made of [apps/compiled](apps/compiled) by [tools/programs_zip](tools/programs_zip).

## CPU and DOS

- The processor is a 386, with an 80387 if it is switched on in the settings (Win+F11).
- Four things run its code: `fast16` and `fast32`, interpreters in ARM assembly for 16-bit and 32-bit code (`src/xrip386/fast16_m33.S`, `fast32_m33.S`), short pieces of ARM code they make of what runs often (*traces*), and XRIP, the interpreter in C for the rest (`src/xrip386/cpu.c`). The firmware with paging has `fast16` and XRIP. `docs/FDOS-JIT-architecture.md` (in Russian) describes them.
- The DOS environment uses the RP2350 port of the FreeDOS kernel in `src/fdos/`.
- The native command shell is FCOM (`src/fdos/fcom/`).
- `WIFI` in the shell connects DOS programs to the network through a USB modem (ESP32 with ZiModem): it starts a packet driver at INT 60h, for mTCP and others. `/T` sets the clock from the Internet; the variable `TZ` is the time zone, `SET TZ=EET-2EEST` for example. `WIFI /?` shows the parameters; the modem has to be set to COM1 in the settings (Win+F11).
- `PING` and `WGET` in the shell use the same modem without any DOS program: `WGET https://host/path` downloads a file. HTTPS is up to the modem, which does not check the server's certificate. `PING /?` and `WGET /?` show the parameters.
- `WEB` is a text browser in the shell, also through this modem: `WEB https://host/path`, or `WEB` with words to search for. It shows text, links, tables and forms, in Russian too, and saves files. There are no pictures, scripts and logins. Tab, Shift+Tab or the left and right arrows go to the next link or field and to the one before; a text field takes letters at once. Backspace goes back to the last page, F8 forward again. The mouse works, too (Win+F11 turns it on): links, fields and what the first and the last line offer. F1 shows the keys.
- WinWeb (`WINWEB.EXE`) is a graphical browser for WINN, the native Windows: pictures (GIF, PNG, JPEG, SVG), tables, forms, cookies, bookmarks, frames, style sheets (CSS) and scripts (JavaScript). The last three can be turned off in its View menu: pages come faster then. F6 goes to the address, Tab to the links and fields of the page, F1 shows the keys. It is in the group Accessories of the Program Manager. The JavaScript engine is QuickJS-ng (`src/quickjs`, MIT license); it is in the firmware, for other programs too.
- `JITMODE` and `JITMEM` in the shell control the translation of x86 code to ARM code and its memory (`docs/JIT-commands.md`): `JITMEM 0` gives the memory to a game that wants more XMS, `JITMODE` shows what ran the last program.
- BIOS and DOS services are integrated into the firmware.

## Video profiles

Every firmware contains all the video profiles; there is no build option for them. Win+F11 selects the guest-visible adapter profile and stores it in `config.ini`; the change takes effect after restart.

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

There are two kinds of firmware (see [Builds](#builds)):

- `NO_PAGING=ON` — guest RAM in QSPI PSRAM, addressed directly; **`p`** after the board in the name;
- `NO_PAGING=OFF` — guest-RAM paging, for boards without QSPI PSRAM. When it finds PSRAM it uses that directly, too.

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

The sound goes out by I2S (a TDA1387), PWM or, in the files with `HSTX`, by the HDMI cable; an AY-3-8910 or AY8930 on the audio pins can play the AY music. The emulated PC audio devices include PC speaker, AdLib/OPL, Sound Blaster-compatible paths, Tandy, Covox and Disney Sound Source support.

The board decides what there is to choose from: PWM and I2S on M1, M2 and Z2, PWM on PC, I2S on C2. The codec of the Olimex RP2350pc has no driver: its sound is on HDMI only, to be selected in the settings.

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
- USB keyboard, mouse and gamepads, also behind a hub;
- NES/SNES gamepads.

The USB port is a HOST for these, or a DEVICE that shows a disk to a PC: Win+F10 switches.

## SD card layout

```text
SD root/
├── .config/386/<BOARD>/      # M1, M2, PC, Z2 or C2
│   ├── config.ini            # the settings
│   └── force_vga ...         # see "Runtime controls"
├── 386/                      # disk images
└── tmp/pagefile.sys          # made by the firmware with paging when it needs it
```

All of it is optional: without `config.ini` the firmware starts with defaults, and the settings (Win+F11) and the disk manager (Win+F12) write it. The card itself is the hard disk of the PC.

The clocks are in the section `[murm-286]` of `config.ini` (`[murm386]` is read, too). At each start the firmware tries how fast PSRAM and flash read without a fault, up to 133 and 100 MHz; much of the speed depends on that. This is `Auto` in Win+F11. **PSRAM Max Freq** and **Flash Max Freq** set another limit, for which these are the lines:

```ini
[murm-286]
cpu_freq=504
psram_max_freq=133
flash_max_freq=100
```

If the memory test of the BIOS finds a fault, the limit of the PSRAM becomes 66 MHz. If the first start with `Auto` does not come to DOS, the next one sets both limits to 66 and says so (`clocks.txt` beside `config.ini` is the note for that). If the board does not start all the same, hold **Del** at power-on for the safe setup and set both to 66 MHz there, or write `psram_max_freq=66` and `flash_max_freq=66` into the file on a PC. To delete the lines does not help: it means `Auto`.

`psram_freq` and `flash_freq` of the versions before 1.52 are not read any more.

## Building

```sh
./build.sh -M2 --no-paging      # Linux, macOS, WSL; build.bat on Windows
./build.sh -M1                  # with paging
./build_all.sh                  # all 32 files; build_all.bat on Windows
```

See [README-host-build.md](README-host-build.md) for the toolchain, all options and direct CMake use. The files are written to `bin/<CMAKE_BUILD_TYPE>/`; their names are explained in [Builds](#builds).

## Runtime controls

```text
Win+F10       USB HOST or DEVICE, restarts the board
Win+F11       hardware setup
Win+F12       disks, and what is shown to a PC in USB DEVICE mode
Ctrl+Alt+Del  soft reset
```

At power-on these keys can be held on a PS/2 or USB keyboard: **V** for VGA, **H** for HDMI, **Del** for the safe setup. On a NES/SNES gamepad **SELECT+B** is VGA and **SELECT+A** HDMI. The output is then not detected for that start. Files built with `--vga` or `--hdmi` keep to that output.

The item **VGA/HDMI** at the bottom of the settings (Win+F11) selects the output for every start. **Autodetect** is the default; **VGA** creates the file `force_vga` in `.config/386/<BOARD>/`, **HDMI** the file `force_dvi`, and Autodetect removes both. The files are written at once, the output changes with the next start.

In the files with `HSTX`, VGA and HDMI share GPIO12–19. VGA uses an RGB222 resistor DAC: GPIO12/13 blue, GPIO14/15 green, GPIO16/17 red, GPIO18 HSYNC, GPIO19 VSYNC. Connect the VGA monitor before power-on for autodetection, or force VGA at boot. HSTX VGA runs at 640×480/60 Hz and uses four PWM steps per pixel for 13 intensity levels per color channel. VGA uses the board's local audio output. HSTX HDMI continues to offer VBE 102h (800×600) and LPCM audio.

### Physical audio output

On boards with both I2S and PWM, **Autodetect** is the default and probes the audio pins at the start. The item **Audio output** in the settings creates a file in `.config/386/<BOARD>/` in the same way: `force_pwm`, `force_i2s`, `force_hdmi_audio` (files with `HSTX`), `force_hway` for an AY-3-8910 or `force_hway8930` for an AY8930; Autodetect removes them. It takes effect with the next start.

For automatic detection on dual-backend boards the firmware first drives the probe pins low for 50 ms to discharge residual RC-filter charge, then uses the same `testPins()` electrical-link test used by video detection. A probe that still reads HIGH under pull-down is treated as external back-feed and falls back to PWM. The selected backend is initialized after `config.ini` has been loaded.
The Win+F11 **NumPad Mouse** item turns the numeric keypad into a mouse for machines without a real one: 8/2/4/6 (and 5 as down) move the cursor, 7/9/1/3 move diagonally, keypad Enter is the left button and keypad 0 the right one. A short press moves one mickey; a held key speeds up, and the common **Mouse speed** scaler applies. It works only while the guest's NumLock is off, so NumLock gives the keypad digits back without opening the menu. It is not exclusive with a PS/2, USB or NES mouse. The INT 33h driver is installed at boot, so if no mouse was enabled, save with Enter and restart once.

In USB DEVICE mode the board shows one drive to the PC, and the Disk Manager highlights its row. It is the first there is of: the SD card if the **SD-CARD** row says `First`, FDD-0, FDD-1, the hard disk images ATA0-0 to ATA1-1, the SD card if the row says `Last`. CD-ROM drives and their images are never shown. If nothing is left to show, the SD card is switched on as `Last`.


## TODO

### Not run on a board yet

This version was made and tried on M2, mostly without paging. For M1, PC, Z2 and C2, and for the `emm` files, there are no reports yet; in an emulator of the RP2350 all of them start to the DOS prompt. Video by HSTX is new on PC and C2; for the RP2350pc it follows the schematic of Olimex.

### Olimex RP2350pc

- [ ] A picture in the files without `HSTX`: the PIO driver writes six data pins in a row (`drivers/hdmi/hdmi.c:1662`), and here the clock is between them (GPIO14 and 15).
- [ ] Sound without HDMI: the board has a codec at GPIO23 and GPIO28 to 31, and no driver for it (`drivers/audio/audio.c:322`).

### Guest-RAM paging speed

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

The project began with Tiny386 by Chunhui He; the interpreter XRIP comes from pico-286. Both have changed much since.
