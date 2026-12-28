#!/usr/bin/env python3
"""Generate NEFAULT.EXE: KERNEL.GetVersion followed by terminal UD2,
or with --hang NEHANG.EXE: KERNEL.GetVersion followed by JMP $; or what a
program in ring 3 may not do, each a fault WINN recovers from:
  --stack  NESTACK.EXE: SP 0, then the UD2: the CPU's ring 0 stack takes
           the exception frame (pushed on the program's own, it would land
           below offset 0: the emulated CPU checks no segment limits)
  --cli    NECLI.EXE: CLI (not a fault: the task's virtual IF), then the UD2
  --out    NEOUT.EXE: the bridge's EXIT by an OUT of its own (WINN makes it
           for the program, to a device's port, not the bridge), then the UD2
  --cr0    NECR0.EXE: MOV EAX,CR0 (to leave protected mode), #GP
  --hlt    NEHLT.EXE: HLT (the CPU for ever, IF clear), #GP

The DOS MZ stub exits normally with a "requires WINN" message.
NEFAULT raises #UD after one native API call; WINN's private IDT returns to
real mode and reports exception vector 6 without a reset ("Application
Error ... an Invalid Instruction"). NEHANG never returns: WINN keeps giving
the other tasks their turns, and it ends with Windows.
"""
import os
import struct
import sys

KINDS = {
    '--hang': 'eb fe',                              # JMP $
    '--stack': '31 e4',                             # XOR SP,SP
    '--cli': 'fa',                                  # CLI
    '--out': 'ba e7 e7 b8 ff ff ef',                # MOV DX,E7E7; MOV AX,FFFF; OUT
    '--cr0': '0f 20 c0',                            # MOV EAX,CR0
    '--hlt': 'f4',                                  # HLT
}
kind = sys.argv[1] if sys.argv[1:2] and sys.argv[1] in KINDS else None
hang = kind == '--hang'
args = sys.argv[2:] if kind else sys.argv[1:]
if len(args) != 1:
    raise SystemExit('usage: mkne_fault.py [%s] OUTPUT.EXE' % '|'.join(KINDS))
name = os.path.basename(args[0]).upper().encode()
b = bytearray(0x400)
def w16(p, v): struct.pack_into('<H', b, p, v)
def w32(p, v): struct.pack_into('<I', b, p, v)

w16(0, 0x5a4d); w16(2, 0); w16(4, 2)
w16(6, 0); w16(8, 4); w16(0x0a, 0x10); w16(0x0c, 0xffff)
w16(0x0e, 0); w16(0x10, 0x100); w16(0x14, 0); w16(0x16, 0)
w16(0x18, 0x40); w32(0x3c, 0x100)
stub = bytes.fromhex('0e1fb409ba0e00cd21b8014ccd21')
message = b'This program requires WINN. Run WINN ' + name + b'\r\n$'
b[0x40:0x40 + len(stub)] = stub
b[0x40 + len(stub):0x40 + len(stub) + len(message)] = message

h = 0x100
w16(h, 0x454e)
w16(h+0x14, 0); w16(h+0x16, 1)          # entry CS:IP
w16(h+0x18, 0x100); w16(h+0x1a, 2)     # stack SS:SP
w16(h+0x1c, 2); w16(h+0x1e, 1)         # 2 segments, 2 import modules
w16(h+0x22, 0x40); w16(h+0x28, 0x50)
w16(h+0x2a, 0x54); w16(h+0x32, 4)
b[h+0x36] = 2

code = bytearray()
fixups = []
def emit(hexstr): code.extend(bytes.fromhex(hexstr))
# First enter native KERNEL.GetVersion through the existing RM API gateway,
# then raise the intentionally invalid instruction #UD inside Win16 PM, or
# loop for ever there.
reloc = len(code) + 1
emit('9a ff ff ff ff')
fixups.append((reloc, 1, 3))
emit(KINDS[kind] + ('' if hang else ' 0f 0b') if kind else '0f 0b')  # never RETF
assert len(code) < 0x40
b[0x200:0x200+len(code)] = code
w16(h+0x40, 0x20); w16(h+0x42, len(code)); w16(h+0x44, 0x100)
w16(h+0x46, 0x100)
w16(h+0x48, 0x30); w16(h+0x4a, 0x100); w16(h+0x4c, 1)
w16(h+0x4e, 0x100)
w16(h+0x50, 0); w16(h+0x52, 7)
b[h+0x54] = 6; b[h+0x55:h+0x5b] = b'KERNEL'
# No second import module
w16(0x200+len(code), len(fixups))
for i, (at, module, ordinal) in enumerate(fixups):
    struct.pack_into('<BBHHH', b, 0x200+len(code)+2+8*i,
                     3, 1, at, module, ordinal)

text = b'Win16 recovery: FAIL (should not show)'
title = b'NE fault probe'
b[0x320:0x320+len(text)+1] = text+b'\0'
b[0x380:0x380+len(title)+1] = title+b'\0'
with open(args[0], 'wb') as f:
    f.write(b)
print(name.decode() + ':', len(b), 'bytes;',
      'turns for the other tasks' if hang else
      'a fault (%s), the DOS context back' % (kind or '#UD'), 'expected')
