#!/usr/bin/env python3
"""qspi_short_reads() and qspi_flash_reads() (drivers/psram/psram_init.c) of a
firmware ELF against a model of the flash chip and of the RP2350's QMI: is each
read one that the chip understands, and is that so again after a write?
  python3 -I tools/flash_reads/test.py firmware.elf [prefix of nm]
Needs the module unicorn."""
import random, struct, subprocess, sys
from unicorn import Uc, UC_ARCH_ARM, UC_MODE_THUMB, UC_MODE_MCLASS, UC_HOOK_MEM_READ, UC_PROT_ALL
from unicorn.arm_const import *

elf = sys.argv[1]
nm = subprocess.run([(sys.argv[2] if len(sys.argv) > 2 else 'arm-none-eabi-') + 'nm', elf], capture_output=True, text=True, check=True).stdout
symbol = {l.split()[2]: int(l.split()[0], 16) & ~1 for l in nm.splitlines() if len(l.split()) == 3}
image = open(elf, 'rb').read()
M0, UNCACHED, END = 0x400D000C, 0x14000000, 0x30000000      # QMI: timing, rfmt, rcmd of window 0
QUAD, PREFIX = 0x2A8 | 2 << 14 | 4 << 16, 1 << 12           # as the boot ROM sets them (mode 3, varm_generic_flash.c)

class Chip:
    """takes: a chip that goes on without commands after a read with mode Axh"""
    def __init__(self, takes, rfmt=QUAD | PREFIX, rcmd=0xEB, spoils=0):
        self.takes, self.waits, self.spoils, self.short, self.long, self.bad = takes, True, spoils, 0, 0, []
        uc = self.uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS)
        uc.ctl_set_cpu_model(UC_CPU_ARM_CORTEX_M33)
        uc.mem_map(0x10000000, 0x400000)
        uc.mem_map(0x20000000, 0x82000)
        uc.mem_map(0x400D0000, 0x1000)
        uc.mem_map(END, 0x1000)
        headers, = struct.unpack_from('<I', image, 28)
        for k in range(struct.unpack_from('<H', image, 44)[0]):
            kind, offset, at, load, size, _ = struct.unpack_from('<6I', image, headers + 32 * k)
            if kind == 1 and size:
                uc.mem_write(load, image[offset:offset + size])
                uc.mem_write(at, image[offset:offset + size])
        area = symbol['__stack_ext_area__']
        uc.mem_write(area, bytes(uc.mem_read(symbol['__stack_ext_area_source__'], symbol['__stack_ext_area_end__'] - area)))
        self.flash = bytes(uc.mem_read(0x10000000, 0x400000))
        uc.mem_write(M0, struct.pack('<3I', 0x60007305, rfmt, rcmd))
        uc.mmio_map(UNCACHED, 0x400000, self.read, None, None, None)
    def registers(self): return struct.unpack('<3I', self.uc.mem_read(M0, 12))
    def read(self, uc, at, size, _):
        timing, rfmt, rcmd = self.registers()
        command, mode = rfmt & PREFIX, rcmd >> 8 & 255
        right = struct.unpack_from('<I', self.flash, at)[0]
        if rfmt & ~PREFIX != QUAD or rcmd & 255 != 0xEB: self.bad.append('format %x, %x' % (rfmt, rcmd))
        if command:
            self.long += 1
            if not self.waits: self.bad.append('a command that the chip takes for an address, at %x' % at)
        else:
            self.short += 1
            if self.waits:              # it takes the lines IO0 of address and mode for a command
                bits = 0
                for nibble in '%06x%02x' % (at, mode): bits = bits << 1 | int(nibble, 16) & 1
                if bits: self.bad.append('command %02x from address %x' % (bits, at))
                return 0xFFFFFFFF
        self.waits = not (self.takes and mode >> 4 & 3 == 2)
        if self.spoils and self.short == self.spoils: return right ^ 0x10
        return right
    def call(self, name, *arguments):
        uc = self.uc
        for k, value in enumerate(arguments): uc.reg_write(UC_ARM_REG_R0 + k, value)
        uc.reg_write(UC_ARM_REG_SP, 0x20081F00)
        uc.reg_write(UC_ARM_REG_LR, END | 1)
        uc.emu_start(symbol[name] | 1, END, count=1000000)
        assert uc.reg_read(UC_ARM_REG_PC) == END, 'no end'
        return uc.reg_read(UC_ARM_REG_R0) & 255
    def anywhere(self):                 # the program goes on: from cached addresses, with these registers
        for _ in range(100):
            at = random.randrange(0, 0x100000) & ~3
            if self.read(self.uc, at, 4, None) != struct.unpack_from('<I', self.flash, at)[0]: return False
        return True

random.seed(1)
failed = 0
def check(what, chip, good, short):
    global failed
    good = good and not chip.bad and chip.anywhere() and bool(chip.registers()[1] & PREFIX) != short
    failed += not good
    print('%-62s %s%s' % (what, 'ok' if good else 'WRONG', ''.join('\n    ' + x for x in chip.bad[:4])))
chip = Chip(True)
check('a chip that reads on', chip, chip.call('qspi_short_reads') == 1 and chip.long == 65 and chip.short > 2000, True)
kept = chip.registers()
chip.waits = True                       # the ROM has ended that, the SDK has its own registers there
chip.uc.mem_write(M0, struct.pack('<3I', 0x60007203, QUAD | PREFIX, 0xEB))
chip.call('qspi_flash_reads', kept[0], kept[2], kept[1])
check('  and after a write', chip, chip.registers() == kept, True)
chip = Chip(False)
check('one that needs its command each time', chip, chip.call('qspi_short_reads') == 0, False)
check('  its registers are as they were', chip, chip.registers()[1:] == (QUAD | PREFIX, 0xEB), False)
chip = Chip(True, spoils=700)
check('one wrong bit on the way', chip, chip.call('qspi_short_reads') == 0, False)
chip = Chip(True, rfmt=0x1000 | 0x155, rcmd=0x03)
ok = chip.call('qspi_short_reads') == 0 and not chip.short + chip.long and chip.registers()[1:] == (0x1155, 0x03)
print('%-62s %s' % ('the ROM reads with 03h: left alone', 'ok' if ok else 'WRONG'))
sys.exit(failed > 0 or not ok)
