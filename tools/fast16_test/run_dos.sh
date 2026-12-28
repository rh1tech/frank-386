#!/usr/bin/env bash
# A real-mode DOS program on the CPU core of the firmware, on this machine
# (dos_run.c: just enough DOS, BIOS, EMS, PIT and mode 13h).
#   tools/fast16_test/run_dos.sh --xrip ARGS     the full interpreter, native
#   tools/fast16_test/run_dos.sh --fast16 ARGS   fast16, under qemu-arm
#   tools/fast16_test/run_dos.sh --jit ARGS      with the translator (-p 0, 1, 2)
# For example Doom8088 in DIR, a screenshot before it leaves mode 13h:
#   run_dos.sh --jit -p 1 -s last.ppm -d DIR D213_286.EXE -nosound -timedemo demo1
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
src="$here/../../src"
kind="${1:-}"; shift || true
out="${TMPDIR:-/tmp}/dos_run$kind"
common=(-g -O2 -w -DNO_PAGING -I"$here/stub" -I"$src")
arm=(arm-linux-gnueabihf-gcc -mthumb -march=armv7ve+fp -mtune=cortex-m33 -static -no-pie -fno-pie
     -fno-stack-protector -DFAST16=1 "${common[@]}" "$here/dos_run.c" "$src/xrip386/fast16_m33.S")
case "$kind" in
    --xrip) gcc "${common[@]}" "$here/dos_run.c" -o "$out"; exec "$out" -x "$@" ;;
    --fast16) "${arm[@]}" -Wl,-z,noexecstack -o "$out"; exec qemu-arm "$out" "$@" ;;
    --jit) "${arm[@]}" -DXLAT=1 -DXLAT_HOST_TEST -DXLAT_ARENA_SIZE=524288u -DXLAT_SRAM_ARENA_SIZE=54912u -DFAST16_JIT=1 -DFAST32=1 -DJIT32_TEST_ARENA=36728u \
               -DXLAT_SLICE_US=400u -DXLAT_TRACES=1 -DXLAT_HLE=1 -I"$src/fdos/xlat" "$src"/fdos/xlat/*.c "$src"/xrip386/fast*_jit.c "$src"/xrip386/fast32*_m33.S \
               "$src/fpu.c" -lm -Wl,-z,noexecstack -o "$out"; exec qemu-arm "$out" "$@" ;;
    *) sed -n '2,9p' "$0"; exit 2 ;;
esac
