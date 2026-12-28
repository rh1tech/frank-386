#!/usr/bin/env bash
# drivers/sdcard/sdcard.c on the host, with either bus, against a card made of C (sdcard_test.c).
#   tools/sdcard_test/run.sh [steps] [seed]
set -euo pipefail
cd "$(dirname "$0")/../.."
for bus in "" "-DSDCARD_PIO=1 drivers/sdcard/pio_spi.c"; do
    out="${TMPDIR:-/tmp}/sdcard_test${bus:+_pio}"
    ${CC:-cc} -std=gnu11 -O1 -g -Wall -Wno-unused-function -fsanitize=address,undefined -Itools/sdcard_test/stub -Idrivers/sdcard -Idrivers/fatfs -Isrc \
        tools/sdcard_test/sdcard_test.c drivers/sdcard/sdcard.c $bus -o "$out"
    echo "$out:"
    "$out" "$@"
done
