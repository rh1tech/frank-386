#!/usr/bin/env bash
# pm32_mpu.c's exceptions for the traces of fast32p (pm32_mpu_traps()) on an
# emulated Cortex-M33: arm-none-eabi-gcc and qemu-system-arm. Once as it is on
# the board, and once with memory at one of the addresses that must have none:
# it has to refuse then.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
xlat="$here/../../src/fdos/xlat"
out="${TMPDIR:-/tmp}/mpu_trap_test"
mkdir -p "$out"
# (there is no SIO to ask for the core, and the SRAM for the vectors is elsewhere)
sed -e 's/REG32(0xd0000000u)/0u/' -e 's/vtor<0x20000000u/vtor<0x30000000u/' -e 's/vtor>0x20082000u/vtor>0x30082000u/' \
    "$xlat/pm32_mpu.c" > "$out/refuses.c"
# (the board has memory at 80000000h)
sed -e 's/0x80000000u, 0x90000000u/0x90000000u/' "$out/refuses.c" > "$out/traps.c"
status=0
for kind in traps refuses; do
    want=0; [[ $kind != traps ]] || want=1
    arm-none-eabi-gcc -mcpu=cortex-m33 -mthumb -mfloat-abi=softfp -mfpu=fpv5-sp-d16 -O2 -Wall -DXLAT_MPU=1 -DWANT=$want \
        -I"$xlat" -nostdlib -ffreestanding -T "$here/link.ld" -Wl,-e,start "$here/test.c" "$out/$kind.c" -lgcc -o "$out/$kind.elf"
    timeout 20 qemu-system-arm -M mps2-an505 -cpu cortex-m33 -nographic -semihosting-config enable=on,target=native \
        -kernel "$out/$kind.elf" > "$out/$kind.txt" 2>&1 || true
    grep -q "^all is well" "$out/$kind.txt" && echo "$kind: ok" || { echo "$kind: FAILED"; cat "$out/$kind.txt"; status=1; }
done
exit $status
