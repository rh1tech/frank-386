#!/usr/bin/env bash
set -euo pipefail

# Build one murm386/FRANK RP2350 firmware variant (XRIP only).

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR"

BOARD="M1"
CPU_SPEED="504"
PSRAM_SPEED="66"
BUILD_TYPE="Release"
BUILD_DIR="$SCRIPT_DIR/build"
JOBS=""
CLEAN=0
FORCE_HDMI="OFF"
FORCE_VGA="OFF"
DEBUG="OFF"
DIAG="OFF"
EMM="OFF"
NO_PAGING="OFF"
XLAT="ON"
PIO="OFF"

usage() {
    cat <<'USAGE'
Usage: ./build.sh [options]

CPU target: 386 (XRIP only)

Main options:
  -b, --board M1|M2|PC|Z2|C2       Board variant (default: M1)
  -c, --clock MHz                   RP2350 clock (default: 504)
  -p, --psram MHz                   QSPI PSRAM max clock (default: 66)
      --hdmi                        Force HDMI output
      --vga                         Force VGA output
      --pio                         M2, PC, C2: video by PIO instead of HSTX
      --debug                       Enable DEBUG_ENABLED
      --diag                        Enable DIAG_ENABLED
      --emm                         Enable EMM
      --no-paging                   Disable guest-RAM paging
      --no-xlat                     With --no-paging: leave out the x86 -> ARM translator
      --build-type TYPE             CMake build type (default: Release)
      --build-dir DIR               Build directory (default: ./build)
  -j, --jobs N                      Parallel build jobs
      --clean                       Remove the selected build directory first
  -h, --help                        Show this help

Short forms:
  -M1 -M2 -PC -Z2 -C2
  -252 -378 -504

Examples:
  ./build.sh -M1 -504 -p 66 --clean
  ./build.sh -M2 --hdmi
  ./build.sh -M2 --no-paging
  ./build.sh -M2 --no-paging --pio
USAGE
}

need_arg() {
    if [[ $# -lt 2 || -z "$2" ]]; then
        echo "Missing argument for $1" >&2
        exit 2
    fi
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        -b|--board) need_arg "$@"; BOARD="${2^^}"; shift 2 ;;
        -c|--clock) need_arg "$@"; CPU_SPEED="$2"; shift 2 ;;
        -p|--psram) need_arg "$@"; PSRAM_SPEED="$2"; shift 2 ;;
        --build-type) need_arg "$@"; BUILD_TYPE="$2"; shift 2 ;;
        --build-dir) need_arg "$@"; BUILD_DIR="$2"; shift 2 ;;
        -j|--jobs) need_arg "$@"; JOBS="$2"; shift 2 ;;

        -M1|-M2|-PC|-Z2|-C2) BOARD="${1#-}"; shift ;;
        -252|-378|-504) CPU_SPEED="${1#-}"; shift ;;

        --hdmi) FORCE_HDMI="ON"; FORCE_VGA="OFF"; shift ;;
        --vga) FORCE_VGA="ON"; FORCE_HDMI="OFF"; shift ;;
        --debug) DEBUG="ON"; shift ;;
        --diag) DIAG="ON"; shift ;;
        --emm) EMM="ON"; shift ;;
        --no-paging) NO_PAGING="ON"; shift ;;
        --xlat) XLAT="ON"; shift ;;             # the default
        --no-xlat) XLAT="OFF"; shift ;;
        --pio) PIO="ON"; shift ;;
        --clean|-clean) CLEAN=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) echo "Unknown option: $1" >&2; usage >&2; exit 2 ;;
    esac
done

case "$BOARD" in M1|M2|PC|Z2|C2) ;; *) echo "Invalid board: $BOARD" >&2; exit 2 ;; esac
[[ "$NO_PAGING" == "ON" ]] || XLAT="OFF"
# HSTX has the video pins of these boards, and needs 504 MHz
HSTX="OFF"
case "$BOARD" in M2|PC|C2) [[ "$PIO" == "ON" || "$CPU_SPEED" != "504" ]] || HSTX="ON" ;; esac

if [[ $CLEAN -eq 1 ]]; then
    rm -rf "$BUILD_DIR"
fi

# Keep a build directory tied to the generator selected by these scripts.
# Older versions of build.sh/build.bat let CMake pick Visual Studio on Windows;
# such a cache cannot be reused with Ninja.
if [[ -f "$BUILD_DIR/CMakeCache.txt" ]] &&
   ! grep -q '^CMAKE_GENERATOR:INTERNAL=Ninja$' "$BUILD_DIR/CMakeCache.txt"; then
    echo "Build directory uses a non-Ninja CMake generator; recreating: $BUILD_DIR"
    rm -rf "$BUILD_DIR"
fi
mkdir -p "$BUILD_DIR"

CMAKE_ARGS=(
    -G Ninja
    -S "$SCRIPT_DIR"
    -B "$BUILD_DIR"
    "-DCMAKE_BUILD_TYPE=$BUILD_TYPE"
    "-DBOARD=$BOARD"
    "-DCPU_SPEED=$CPU_SPEED"
    "-DPSRAM_SPEED=$PSRAM_SPEED"
    "-DFORCE_HDMI=$FORCE_HDMI"
    "-DFORCE_VGA=$FORCE_VGA"
    "-DDEBUG_ENABLED=$DEBUG"
    "-DDIAG_ENABLED=$DIAG"
    "-DEMM=$EMM"
    "-DNO_PAGING=$NO_PAGING"
    "-DXLAT=$XLAT"
    "-DM2P2_HSTX_AUDIO=$HSTX"
)

printf 'murm386 build\n'
printf '  CPU target : 386 (XRIP)\n'
printf '  Board      : %s\n' "$BOARD"
printf '  RP2350     : %s MHz\n' "$CPU_SPEED"
printf '  PSRAM max  : %s MHz\n' "$PSRAM_SPEED"
printf '  EMM        : %s\n' "$EMM"
printf '  NO_PAGING  : %s\n' "$NO_PAGING"
printf '  XLAT       : %s\n' "$XLAT"
printf '  HSTX       : %s\n' "$HSTX"
printf '  Build type : %s\n' "$BUILD_TYPE"
printf '  Build dir  : %s\n\n' "$BUILD_DIR"

cmake "${CMAKE_ARGS[@]}"
if [[ -n "$JOBS" ]]; then
    cmake --build "$BUILD_DIR" --config "$BUILD_TYPE" --parallel "$JOBS"
else
    cmake --build "$BUILD_DIR" --config "$BUILD_TYPE" --parallel
fi
