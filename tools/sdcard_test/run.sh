#!/usr/bin/env bash
# drivers/sdcard/sdcard.c on the host, against a card made of C (sdcard_test.c).
#   tools/sdcard_test/run.sh [steps] [seed]
set -euo pipefail
cd "$(dirname "$0")/../.."
out="${TMPDIR:-/tmp}/sdcard_test"
${CC:-cc} -std=gnu11 -O1 -g -Wall -Wno-unused-function -fsanitize=address,undefined -Itools/sdcard_test/stub -Idrivers/sdcard -Idrivers/fatfs -Isrc \
    tools/sdcard_test/sdcard_test.c drivers/sdcard/sdcard.c -o "$out"
"$out" "$@"
