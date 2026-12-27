#!/usr/bin/env python3
"""The memory map of a stand program for cycle_model.so.
    regions.py FIRMWARE.elf PROGRAM.elf HARNESS.c [SOURCES] [-DLENT_CODE_TEST] > map
A function is where the firmware has it (SRAM or flash); a function the
firmware lacks is in flash; the functions of HARNESS.c and of libc take no
time. nm: arm-none-eabi-nm or arm-linux-gnueabihf-nm in PATH."""
import re, subprocess, sys

NM = 'arm-linux-gnueabihf-nm'

def functions(elf):
    for line in subprocess.run([NM, '-S', elf], capture_output=True, text=True, check=True).stdout.splitlines():
        f = line.split()
        if len(f) == 4 and f[2] in 'tTwW':
            yield int(f[0], 16) & ~1, int(f[1], 16), f[3]

def base(name):
    return re.split(r'\.(?:constprop|isra|part|lto_priv|cold)', name)[0]

firmware, program, harness = sys.argv[1:4]
def lent_text(elf):
    at = [int(l.split()[0], 16) for l in subprocess.run([NM, elf], capture_output=True, text=True).stdout.splitlines() if l.endswith('_lent_text')]
    return (min(at), max(at)) if at else (0, 0)
# src/xrip386/lent_code.h: in SRAM when a game shows 64 KB, but a program with LENT_CODE_TEST has that copy itself
lent = lent_text(firmware) if '-DLENT_CODE_TEST' not in sys.argv else (0, 0)
where = {}
for at, size, name in functions(firmware):
    where.setdefault(base(name), 's' if at >> 28 == 2 or lent[0] <= at < lent[1] else 'f')
own = set(re.findall(r'^[A-Za-z_][\w \*]*?\b(\w+)\([^;]*$', open(harness).read(), re.M))
sources = set(re.findall(r'^[A-Za-z_][\w \*\(\)]*?\b(\w+)\([^;]*$', ''.join(
    open(f, errors='replace').read() for f in sys.argv[4:] if f != '-DLENT_CODE_TEST'), re.M))
labels = sorted((int(l.split()[0], 16) & ~1, l.split()[2]) for l in     # parts of fast16_run
                subprocess.run([NM, program], capture_output=True, text=True).stdout.splitlines() if re.search(r' f(16|32)j_', l))
for (at, name), (end, _) in zip(labels, labels[1:]):
    print('s %x %x' % (at, end), name)
for at, size, name in functions(program):
    b = base(name)
    if not size:
        continue
    kind = 'h' if b in own else where.get(b) or ('s' if b in ('fast32_run', 'f16_protected_op', 'f16_protected_ff') else
                                                 'f' if b in sources or b == 'fast32_cold' else None)
    if kind:
        print(kind, '%x %x' % (at, at + size), name)
symbols = dict((l.split()[-1], l.split()[0]) for l in
               subprocess.run([NM, program], capture_output=True, text=True).stdout.splitlines() if len(l.split()) == 3)
print('t', symbols['stub_timer'])
if 'profile_starts' in symbols: print('r', symbols['profile_starts'])
print('d 11000000 11800000')       # guest memory
print('d 12000000 13000000')       # the translator's state and L2
for l in subprocess.run([NM, '-S', program], capture_output=True, text=True).stdout.splitlines():
    f = l.split()
    if f[-1] in ('jit16_psram', 'fast32_table_66') and len(f) == 4: print('d %x %x' % (int(f[0], 16), int(f[0], 16) + int(f[1], 16)))
print('l 13000000 14000000')       # L1
print('l 900000 a00000')           # the traces of fast16
