# Building the firmware

How to build murm386 on a PC. What the files are for and which one a board needs: [Builds](README.md#builds) in the README.

## Toolchain

| Tool | Version |
|---|---|
| Pico SDK, with TinyUSB | 2.3.1 |
| Arm GNU toolchain (`arm-none-eabi-gcc`) | 14.2.Rel1 |
| picotool | 2.3.1 |
| CMake | 3.13 or newer |
| Ninja | any |

These are the versions in `CMakeLists.txt` and those the releases are built with. Others may work.

**Windows:** the Raspberry Pi Pico extension for VS Code installs all of it. `CMakeLists.txt` finds it by `%USERPROFILE%/.pico-sdk/cmake/pico-vscode.cmake`. Start `build.bat` from the terminal of VS Code, or another one where `cmake` and the toolchain are on the PATH; it looks for Ninja in `%USERPROFILE%\.pico-sdk\ninja`, too.

**Linux, macOS, WSL:** the same extension, or your own SDK:

```sh
export PICO_SDK_PATH=/path/to/pico-sdk
```

## One firmware

```sh
./build.sh -M2 --no-paging            # for M2 with QSPI PSRAM
./build.sh -M1                        # for M1, with paging
./build.sh -M2 --no-paging --emm      # with EMS
```

Windows takes the same options: `build.bat -M2 --no-paging`.

| Option | Meaning | Default |
|---|---|---|
| `-b`, `--board` or `-M1 -M2 -PC -Z2 -C2` | the board | `M1` |
| `--no-paging` | guest RAM in QSPI PSRAM, no paging | with paging |
| `--no-xlat` | with `--no-paging`: without the translator from x86 to ARM | with it |
| `--pio` | M2, PC, C2: video by PIO instead of HSTX | HSTX at 504 MHz |
| `--emm` | 2 MB of EMS | without |
| `-c`, `--clock` or `-252 -378 -504` | clock of the RP2350, MHz | `504` |
| `-p`, `--psram` | highest clock of the PSRAM, MHz | `66` |
| `--vga`, `--hdmi` | one output only, no detection | detected |
| `--debug`, `--diag` | `DEBUG_ENABLED`, `DIAG_ENABLED` | off |
| `--build-type` | CMake build type | `Release` |
| `--build-dir` | build directory | `build` |
| `-j`, `--jobs` | parallel jobs | all |
| `--clean` | delete the build directory first | Windows: always |

Video by HSTX needs 504 MHz: with another clock M2, PC and C2 are built with PIO, as M1 and Z2 always are. What the two can do: [Builds](README.md#builds). Clocks are defaults: `cpu_freq` (not with HSTX), `psram_freq` and `flash_freq` in `config.ini` override them.

A build directory that Visual Studio/MSBuild made is made anew, as the scripts use Ninja.

The firmware is written to `bin/<build type>/`, for example `bin/Release/m2p2p-386-HSTX-504MHz-1.6V-P66-v1.47-jit32.uf2`.

## All of them

```sh
./build_all.sh
```

or `build_all.bat`: five boards, each with and without paging, each with and without EMS, and M2, PC and C2 with HSTX and with PIO, 32 files. Further options go to every build, `./build_all.sh -p 133` for example, except `--emm` and `--pio`. Every variant has its own directory in `build/all/`, so that none takes options from another one's CMake cache.

Video adapter, video output and sound output are selected when the firmware runs, not when it is built.

## CMake without the scripts

```sh
cmake -G Ninja -S . -B build -DCMAKE_BUILD_TYPE=Release -DBOARD=M2 -DNO_PAGING=ON -DEMM=OFF -DCPU_SPEED=504 -DPSRAM_SPEED=66
cmake --build build --parallel
```

`NO_PAGING` is `ON` here if it is not given; the scripts say `OFF` without `--no-paging`.

More options:

| Option | Meaning |
|---|---|
| `M2P2_HSTX_AUDIO=OFF` | M2, PC, C2: video by PIO |
| `FAST16_STATS=ON` | counters for the command `JITMODE` ([docs/JIT-commands.md](docs/JIT-commands.md)) |
| `MIDI_GM_DLS=ON` | General MIDI from a wavetable on the SD card ([README](README.md#general-midi-wavetable)) |
| `PIN_CLOCKS=ON` | the clocks of the build, not those of `config.ini` |
| `XLAT_LOG=ON` | log of the translator, `386/xlat.log` on the card |

`PROFILE_ENABLED`, `SUBSYS_PROFILE`, `CODE_PROFILE`, `PC_SAMPLE`, `BB_PROFILE`, `FAST_FETCH`, `DISK_CACHE` and `CONTROL_STACK` are for development; `CMakeLists.txt` describes them.

## Native EZ applications without QSPI PSRAM

The firmware with paging (`NO_PAGING=OFF`) can execute EZ XIP images with paged guest RAM.
The loader programs the image's code and read-only data into spare Flash after
the firmware and places writable data, BSS and the ARM stack in SRAM. A normal
exit releases the Flash reservation. Identical sectors are reused on the next
load, and resident programs keep their allocations.

Build the host converter and the example `TESTXIP.EXE` with the Pico SDK
configured for app builds.

```sh
cmake -S apps/elf2ez -B build-elf2ez -DELF2EZ_HOST=ON
cmake --build build-elf2ez --config Release
cmake -S apps/test -B build-test-xip -DNATIVE_DOS_EZ_XIP=ON
cmake --build build-test-xip --config Release
```

The example is written to `apps/compiled/fdos/test/TESTXIP.EXE`.

For other apps, enable `NATIVE_DOS_EZ_XIP`, build the relocatable ARM ELF and
pass it to the rebuilt `elf2ez --xip -o APP.EXE`. Use `dos_phys_*` for pageable
DOS structures. `dos_alloc_low()` provides stable shared DOS buffers when the
page cache has room. Writable image data, the ARM stack and native `malloc()`
still need to fit in the available SRAM.

## Where the page cache is

The video adapter selected with Win+F11 (`video=` in `config.ini`) decides where the firmware with paging keeps its pages of 1 KiB:

| Runtime profile | VRAM | Paging cache placement |
|---|---:|---|
| `HERCULES` | 64 KiB | `gfx_buffer + 136K`, 120 KiB / 120 pages |
| `TGA` | 128 KiB | `gfx_buffer + 136K`, 120 KiB / 120 pages |
| `MCGA` | 64 KiB | `gfx_buffer + 64K`, 192 KiB / 192 pages |
| `EGA128` | 128 KiB | `gfx_buffer + 128K`, 128 KiB / 128 pages |
| `EGA256` | 256 KiB | `RAM_4_EXT`, 40 KiB / 40 pages |
| `VGA128` | 128 KiB | `gfx_buffer + 128K`, 128 KiB / 128 pages |
| `VGA256` | 256 KiB | `RAM_4_EXT`, 40 KiB / 40 pages |

`HERCULES` takes 128 KiB of SRAM: its 64 KiB are planes 0 and 1, and the character generator is in plane 2. `TGA` has its eight pages of 16 KiB there, one after the other. The 8 KiB behind them hold the code that only the selected one of these two profiles runs (`HERCULES_CODE` and `TGA_CODE` in `src/video_profile.h`, sections `.hercules_code` and `.tga_code`, the latter with the 8×8 font): both are linked for that address, stay in flash and are copied when the profile is selected, so the other profiles and the heap do not pay for them.

`EGA256` uses the same 256 KiB physical SRAM layout as `VGA256`, but exposes EGA BIOS/INT 10h/BDA capabilities rather than VGA/VBE capabilities. `VGA512` is `VGA256` plus 262 KiB of PSRAM for VBE 101h and is not available while paging is active.

The profile must be loaded from `config.ini` before the paging layout is configured. The paging implementation lives in `src/ega128_paging.c`; SD-backed paging uses `tmp/pagefile.sys`, and supported boards can use their PSRAM paging backend when available.
