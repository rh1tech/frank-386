#!/usr/bin/env bash
# drivers/usbhid/usbhost_guard.c and TinyUSB's host driver on the host, against
# devices that miss ACKs (usb_test.c).
#   PICO_SDK_PATH=... tools/usb_test/run.sh [seconds of USB] [seed]
set -euo pipefail
cd "$(dirname "$0")/../.."
sdk="${PICO_SDK_PATH:?}"; out="${TMPDIR:-/tmp}/usb_test"
${CC:-cc} -std=gnu11 -O1 -g -Wall -Wno-unused-function -Wno-int-to-pointer-cast -Itools/usb_test/stub -Idrivers/usbhid \
    -I"$sdk"/src/rp2350/hardware_regs/include -I"$sdk"/src/rp2350/hardware_structs/include -I"$sdk"/src/rp2_common/hardware_base/include \
    -I"$sdk"/lib/tinyusb/src -DPICO_RP2350=1 -DPICO_NO_HARDWARE=0 -DNDEBUG -Wl,--wrap=hw_endpoint_xfer_start \
    tools/usb_test/usb_test.c drivers/usbhid/usbhost_guard.c "$sdk"/lib/tinyusb/src/portable/raspberrypi/rp2040/{hcd_rp2040,rp2040_usb}.c -o "$out"
"$out" "$@"
