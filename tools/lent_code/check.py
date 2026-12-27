#!/usr/bin/env python3
"""The block of src/xrip386/lent_code.h in a firmware or a test:
    tools/lent_code/check.py FILE.elf [TOOL-PREFIX]        (arm-none-eabi-)
Relative branches out of it (they would go wrong in the copy: lend_code() makes
none), and addresses of the block in itself (from there it goes on in flash)."""
import re, subprocess, sys

elf, prefix = sys.argv[1], sys.argv[2] if len(sys.argv) > 2 else 'arm-none-eabi-'
def run(*command): return subprocess.run(command, capture_output=True, text=True, check=True).stdout.splitlines()
symbols = [line.split() for line in run(prefix + 'nm', elf)]
where = {s[2]: int(s[0], 16) for s in symbols if len(s) == 3}
if '__start_lent_text' not in where: sys.exit(elf + ': no such block')
begin, end = where['__start_lent_text'], where['__stop_lent_text']
bad, function, sizes, at, low = {}, '?', {}, None, {}
for line in run(prefix + 'objdump', '-d', '--start-address=%d' % begin, '--stop-address=%d' % end, elf):
    if m := re.match(r'([0-9a-f]+) <(.+)>:', line):
        if at is not None: sizes[function] = int(m[1], 16) - at
        function, at, low = m[2], int(m[1], 16), {}
    elif m := re.search(r'\t(b\w*(?:\.[nw])?|cbn?z)\t(?:\w+, )?([0-9a-f]+) <(.+)>', line):
        if not begin <= int(m[2], 16) < end: bad[function, 'a branch to ' + m[3]] = 1
    elif m := re.search(r'\t\.word\t0x([0-9a-f]+)', line):
        if begin <= int(m[1], 16) < end: bad[function, 'the address ' + m[1]] = 1
    elif m := re.search(r'\tmovw\t(\w+), #(\d+)', line): low[m[1]] = int(m[2])
    elif (m := re.search(r'\tmovt\t(\w+), #(\d+)', line)) and m[1] in low:
        if begin <= (int(m[2]) << 16 | low[m[1]]) < end: bad[function, 'the address %x' % (int(m[2]) << 16 | low[m[1]])] = 1
if at is not None: sizes[function] = end - at
for name, what in sorted(bad): print('%s: %s' % (name, what))
print('%d bytes, %d functions, %d mistakes' % (end - begin, len(sizes), len(bad)))
if '-s' in sys.argv: print(' '.join('%s:%d' % (n, s) for n, s in sorted(sizes.items(), key=lambda x: -x[1])))
sys.exit(bool(bad))
