#!/usr/bin/env python3
"""Generate NEINST.EXE: what installers (Borland's, Broderbund's) take for
granted of Windows and DOS. A box tells that it all went so, or the first
step that did not (A the first):

 1 selector 0040h is the BIOS data area, writable
 2 INT 21h 3305h: the drive DOS started from; 6504h: the table of capitals
 3 mkdir: 3 without the directory above (they make it then), 5 there already
 4 an empty directory's search finds "." and ".."
 5 the errors of a path that is not there (3) and of a file (2)
 6 INT 21h 5Ch: bytes locked by one handle are not another's
 7 delete, rmdir and their errors
 8 FindResource by the type's name and the resource's own, where both are
   numbers and the names in the name table (type 15)
 9 a data segment kept as iterated (repeated) runs
10 GetTempFileName takes its 12 bytes of arguments off the stack; of a drive
   it is told to use it gives "C:~SCR0001.TMP"
11 an icon can be locked as global memory: its size, 32 x 32
12 a property set by a global atom's number keeps the atom when removed
13 LocalInit makes a heap in a global block, LocalAlloc takes from it
14 INT 21h 4408h: the disk C: is fixed; 60h: a file's whole name
15 a file INT 21h 3Ch made is read through the same handle
16 GetModuleHandle of an instance: the module's header and segment table
17 lstrlen(NULL) is 0, no error; INT 4Bh, which nobody answers, returns

    mkne_installer.py NEINST.EXE

The code (nasm -f bin), its far calls and segment 3 fixed up:

bits 16
org 0
%macro step 1
 mov byte [stepno-data],%1
%endmacro
%macro expect 1          ; carry and AX
 jnc %%no
 cmp ax,%1
 je %%yes
%%no: jmp near bad
%%yes:
%endmacro
%macro good 0
 jnc %%yes
 jmp near bad
%%yes:
%endmacro
start:
 mov dx,file-data
 mov ah,41h
 int 21h
 mov dx,dir-data
 mov ah,3ah
 int 21h
 step 1                  ; 0040h is the BIOS data, to write to as well
 mov ax,40h
 mov es,ax
 mov byte [es:40h],25h
 cmp byte [es:40h],25h
 je s2
 jmp near bad
s2: step 2               ; the drive DOS started from
 mov dx,0ffffh
 mov ax,3305h
 int 21h
 cmp dl,3
 je s2a
 jmp near bad
s2a: mov ax,6504h         ; DOS's table of capitals, its address for real mode
 mov bx,0ffffh
 mov dx,bx
 mov cx,5
 push ds
 pop es
 mov di,country-data
 int 21h
 good
 mov bx,[country+3-data]
 mov ax,2
 int 31h
 good
 mov es,ax
 mov bx,[country+1-data]
 cmp word [es:bx],128
 je s2b
 jmp near bad
s2b: mov al,[es:bx+2+20h] ; of A0h: as 6520h has it
 mov dl,0a0h
 push ax
 mov ax,6520h
 int 21h
 pop ax
 good
 cmp al,dl
 je s3
 jmp near bad
s3: step 3               ; no directory to make it in, made, there already
 mov dx,sub-data
 mov ah,39h
 int 21h
 expect 3
 mov dx,dir-data
 mov ah,39h
 int 21h
 good
 mov ah,39h
 int 21h
 expect 5
 step 4                  ; an empty directory is found by "." and ".."
 mov dx,all-data
 mov cx,10h
 mov ah,4eh
 int 21h
 good
 mov ah,2fh
 int 21h
 cmp word [es:bx+30],002eh
 je s4a
 jmp near bad
s4a: mov ah,4fh
 int 21h
 good
 cmp word [es:bx+30],2e2eh
 je s4b
 jmp near bad
s4b: mov ah,4fh
 int 21h
 expect 18
 step 5                  ; no such directory, no such file
 mov dx,suball-data
 mov ah,4eh
 int 21h
 expect 3
 mov dx,file-data
 mov ax,4300h
 int 21h
 expect 2
 mov dx,subfile-data
 mov ax,4300h
 int 21h
 expect 3
 mov ax,3d00h
 int 21h
 expect 3
 mov dx,file-data
 mov ax,3d00h
 int 21h
 expect 2
 step 6                  ; the bytes one handle has locked
 xor cx,cx
 mov ah,3ch
 int 21h
 good
 mov bp,ax
 mov ax,3d02h
 int 21h
 good
 xchg ax,bp
 mov bx,ax
 mov ax,5c00h
 call lock10
 good
 push bx
 mov bx,bp
 mov ax,5c00h
 call lock10
 expect 21h
 mov ah,3eh
 int 21h
 pop bx
 mov ah,3eh
 int 21h
 good
 step 7                  ; deleted, not there, removed, not there
 mov dx,file-data
 mov ah,41h
 int 21h
 good
 mov ah,41h
 int 21h
 expect 2
 mov dx,dir-data
 mov ah,3ah
 int 21h
 good
 mov ah,3ah
 int 21h
 expect 3
 step 8                  ; a resource by its type's name and its own
 push ds
 push ds
 push word name-data
 push ds
 push word type-data
f1: call 0:0ffffh
 or ax,ax
 jnz s8
 jmp near bad
s8: push ds
 push ds
 push word other-data
 push ds
 push word type-data
f2: call 0:0ffffh
 or ax,ax
 jz s9
 jmp near bad
s9: step 9               ; a segment kept as repeated runs
seg3: mov ax,0ffffh
 mov es,ax
 xor bx,bx
 mov cx,300
s9a: cmp word [es:bx],4241h
 jne near bad
 inc bx
 inc bx
 loop s9a
 cmp word [es:bx],4443h
 jne near bad
 cmp word [es:bx+2],0
 jne near bad
 step 10                 ; GetTempFileName takes its arguments, no more, no less
 mov bp,sp
 push byte 0
 push ds
 push word type-data
 push byte 1
 push ds
 push word 200h
f4: call 0:0ffffh
 cmp sp,bp
 jne near bad
 cmp byte [201h],':'
 jne near bad
 push word 0c3h         ; C:, forced: its current directory (no "\\" then)
 push ds
 push word type-data
 push byte 1
 push ds
 push word 200h
f4b: call 0:0ffffh
 cmp word [201h],7e3ah
 jne near bad
 step 11                 ; an icon's bits, as Delphi reads them
 push byte 0
 push byte 0
 push word 32512
f5: call 0:0ffffh        ; LoadIcon(0, IDI_APPLICATION)
 mov di,ax
 push ax
f6: call 0:0ffffh        ; LockResource
 or dx,dx
 jz near bad
 mov es,dx
 mov bx,ax
 cmp word [es:bx+4],32
 jne near bad
 cmp word [es:bx+6],32
 jne near bad
 push byte 0
 pop es
 push di
f7: call 0:0ffffh        ; GlobalUnlock
 step 12                 ; the atom of a property
 push ds
 push word atom-data
f8: call 0:0ffffh        ; GlobalAddAtom
 mov di,ax
f9: call 0:0ffffh        ; GetDesktopWindow
 mov si,ax
 push ax
 push byte 0
 push di
 push byte 1
f10: call 0:0ffffh       ; SetProp(desktop, atom, 1)
 push si
 push byte 0
 push di
f11: call 0:0ffffh       ; RemoveProp
 push ds
 push word atom-data
f12: call 0:0ffffh       ; GlobalFindAtom
 cmp ax,di
 jne near bad
 step 13                 ; a heap in a global block (OLE 2 makes them)
 push byte 2
 push byte 0
 push word 1000h
f13: call 0:0ffffh       ; GlobalAlloc
 push ax
f14: call 0:0ffffh       ; GlobalLock
 push dx
 push dx
 push word 800h
 push word 0fffh
f15: call 0:0ffffh       ; LocalInit
 pop dx
 push ds
 mov ds,dx
 push byte 0
 push byte 100
f16: call 0:0ffffh       ; LocalAlloc from DS's
 pop ds
 cmp ax,800h
 jb near bad
 cmp ax,0fffh-100
 ja near bad
 step 14                 ; the disk, a file's whole name
 mov ax,4408h
 mov bl,3
 int 21h
 good
 cmp ax,1
 jne near bad
 push ds
 pop es
 mov si,file-data
 mov di,200h
 mov ah,60h
 int 21h
 good
 cmp word [201h],':\\'
 jne near bad
 step 15                 ; written, then read back
 mov dx,dir-data
 xor cx,cx
 mov ah,3ch
 int 21h
 good
 mov bx,ax
 mov dx,title-data
 mov cx,6
 mov ah,40h
 int 21h
 good
 mov dx,200h
 mov ah,3fh
 int 21h
 good
 or ax,ax                ; at its end: nothing
 jne near bad
 xor cx,cx
 xor dx,dx
 mov ax,4200h
 int 21h
 good
 mov dx,200h
 mov cx,6
 mov ah,3fh
 int 21h
 good
 cmp ax,6
 jne near bad
 cmp word [204h],'ST'
 jne near bad
 mov ah,3eh
 int 21h
 good
 mov dx,dir-data
 mov ah,41h
 int 21h
 good
 step 16                 ; the module of an instance
 push byte 0
 push ds
f17: call 0:0ffffh       ; GetModuleHandle
 or ax,ax
 jz near bad
 mov es,ax
 cmp word [es:0],'NE'
 jne near bad
 mov bx,[es:22h]
 mov ax,[es:bx+8]        ; its first segment: this one
 mov cx,cs
 xor ax,cx
 and al,0fch
 jnz near bad
 step 17                 ; what is no error
 push byte 0
 push byte 0
f18: call 0:0ffffh       ; lstrlen
 or ax,ax
 jnz near bad
 mov ax,8102h
 xor dx,dx
 int 4bh
 mov si,fine-data
 jmp show
bad: add byte [stepno-data],'@'
 mov si,failed-data
show: push byte 0         ; MessageBox(0, si, "NEINST", MB_OK)
 push ds
 push si
 push ds
 push word title-data
 push byte 0
f3: call 0:0ffffh
 mov ax,4c00h
 int 21h
lock10: xor cx,cx
 xor dx,dx
 xor si,si
 mov di,10
 int 21h
 ret
align 16
data:
failed: db 'Not as in Windows: step '
stepno: db 0,0
fine: db 'As in Windows',0
title: db 'NEINST',0
country: times 5 db 0
dir: db 'NEINST.TMP',0
sub: db 'NEINST.TMP\\ONE\\TWO',0
all: db 'NEINST.TMP\\*.*',0
suball: db 'NEINST.TMP\\ONE\\*.*',0
file: db 'NEINST.TMP\\FILE',0
subfile: db 'NEINST.TMP\\ONE\\FILE',0
name: db 'INSTALL',0
other: db 'OTHER',0
type: db 'SCR',0
atom: db 'NEINST.ATOM',0
"""
import os
import struct
import sys

if len(sys.argv) != 2:
    raise SystemExit('usage: mkne_installer.py OUTPUT.EXE')
name = os.path.basename(sys.argv[1]).upper().encode()
CODE = bytes.fromhex(
    'ba7400b441cd21ba3400b43acd21c606180001b840008ec026c60640002526803e4000257403e90d04c60618'
    '0002baffffb80533cd2180fa037403e9f803b80465bbffff89dab905001e07bf2f00cd217303e9e1038b1e32'
    '00b80200cd317303e9d3038ec08b1e300026813f80007403e9c303268a4722b2a050b82065cd21587303e9b1'
    '0338d07403e9aa03c606180003ba3f00b439cd21730583f8037403e99403ba3400b439cd217303e98803b439'
    'cd21730583f8057403e97a03c606180004ba5200b91000b44ecd217303e96603b42fcd2126837f1e2e7403e9'
    '5803b44fcd217303e94f0326817f1e2e2e7403e94403b44fcd21730583f8127403e93603c606180005ba6100'
    'b44ecd21730583f8037403e92003ba7400b80043cd21730583f8027403e90e03ba8400b80043cd21730583f8'
    '037403e9fc02b8003dcd21730583f8037403e9ed02ba7400b8003dcd21730583f8027403e9db02c606180006'
    '31c9b43ccd217303e9cb0289c5b8023dcd217303e9bf029589c3b8005ce8d1027303e9b1025389ebb8005ce8'
    'c302730583f8217403e99e02b43ecd215bb43ecd217303e99002c606180007ba7400b441cd217303e97f02b4'
    '41cd21730583f8027403e97102ba3400b43acd217303e96502b43acd21730583f8037403e95702c606180008'
    '1e1e6898001e68a6009affff000009c07503e93d021e1e68a0001e68a6009affff000009c07403e92802c606'
    '180009b8ffff8ec031dbb92c0126813f41420f8510024343e2f326813f43440f85030226837f02000f85fa01'
    'c60618000a89e56a001e68a6006a011e6800029affff000039ec0f85dc01803e01023a0f85d30168c3001e68'
    'a6006a011e6800029affff0000813e01023a7e0f85b701c60618000b6a006a0068007f9affff000089c7509a'
    'ffff000009d20f8498018ec289c326837f04200f858b0126837f06200f8582016a0007579affff0000c60618'
    '000c1e68aa009affff000089c79affff000089c6506a00576a019affff0000566a00579affff00001e68aa00'
    '9affff000039f80f853f01c60618000d6a026a006800109affff0000509affff0000525268000868ff0f9aff'
    'ff00005a1e8eda6a006a649affff00001f3d00080f8206013d9b0f0f87ff00c60618000eb80844b303cd2173'
    '03e9ee0083f8010f85e7001e07be7400bf0002b460cd217303e9d600813e01023a5c0f85cc00c60618000fba'
    '340031c9b43ccd217303e9b90089c3ba2800b90600b440cd217303e9a800ba0002b43fcd217303e99c0009c0'
    '0f85960031c931d2b80042cd217303e98800ba0002b90600b43fcd217303e9790083f8060f857200813e0402'
    '53540f856800b43ecd217303e95f00ba3400b441cd217303e95300c6061800106a001e9affff000009c00f84'
    '40008ec026813e00004e450f853300268b1e2200268b47088cc931c824fc0f852000c6061800116a006a009a'
    'ffff000009c00f850c00b8028131d2cd4bbe1a00eb088006180040be00006a001e561e6a286a009affff0000'
    'b8004ccd2131c931d231f6bf0a00cd21c3909090')
DATA = bytes.fromhex(
    '4e6f7420617320696e2057696e646f77733a2073746570200000417320696e2057696e646f7773004e45494e'
    '53540000000000004e45494e53542e544d50004e45494e53542e544d505c4f4e455c54574f004e45494e5354'
    '2e544d505c2a2e2a004e45494e53542e544d505c4f4e455c2a2e2a004e45494e53542e544d505c46494c4500'
    '4e45494e53542e544d505c4f4e455c46494c4500494e5354414c4c004f5448455200534352004e45494e5354'
    '2e41544f4d00')
# the far calls in the code, the module (1 KERNEL, 2 USER) and ordinal of each
CALLS = [
    (0x1ed, 1,  60),               # FindResource
    (0x202, 1,  60),
    (0x24f, 1,  97),               # GetTempFileName
    (0x270, 1,  97),               # GetTempFileName
    (0x28b, 2, 174),               # LoadIcon
    (0x293, 1,  62),               # LockResource
    (0x2b8, 1,  19),               # GlobalUnlock
    (0x2c6, 2, 268),               # GlobalAddAtom
    (0x2cd, 2, 286),               # GetDesktopWindow
    (0x2da, 2,  26),               # SetProp
    (0x2e3, 2,  24),               # RemoveProp
    (0x2ec, 2, 270),               # GlobalFindAtom
    (0x303, 1,  15),               # GlobalAlloc
    (0x309, 1,  18),               # GlobalLock
    (0x316, 1,   4),               # LocalInit
    (0x323, 1,   5),               # LocalAlloc
    (0x3eb, 1,  47),               # GetModuleHandle
    (0x41f, 1,  90),               # lstrlen
    (0x447, 2,   1),               # MessageBox
]
SEG3 = 0x213                            # where segment 3's selector is loaded

b = bytearray(0xd00)
def w16(p, v): struct.pack_into('<H', b, p, v)
def w32(p, v): struct.pack_into('<I', b, p, v)
def put(p, d): b[p:p + len(d)] = d

w16(0, 0x5a4d); w16(4, 2); w16(8, 4); w16(0x0a, 0x10); w16(0x0c, 0xffff)
w16(0x10, 0x100); w16(0x18, 0x40); w32(0x3c, 0x100)
put(0x40, bytes.fromhex('0e1fb409ba0e00cd21b8014ccd21') +
    b'This program requires WINN. Run WINN ' + name + b'\r\n$')

h = 0x100
w16(h, 0x454e)
w16(h+4, 0xa5); w16(h+6, 2)             # the entry table: none
w16(h+0x0e, 2)                          # DGROUP
w16(h+0x14, 0); w16(h+0x16, 1)          # entry CS:IP
w16(h+0x18, 0x400); w16(h+0x1a, 2)      # stack SS:SP
w16(h+0x1c, 3); w16(h+0x1e, 2)          # 3 segments, 2 import modules
w16(h+0x22, 0x40); w16(h+0x24, 0x58)    # segments, resources
w16(h+0x26, 0x88)                       # resident names
w16(h+0x28, 0x92); w16(h+0x2a, 0x98); w16(h+0x32, 4)
b[h+0x36] = 2; w16(h+0x3e, 0x30a)

def segment(n, at, d, flags, size, fixups=()):
    put(at, d)
    struct.pack_into('<HHHH', b, h + 0x40 + 8 * (n - 1), at >> 4, len(d),
                     flags | (0x100 if fixups else 0), size)
    if fixups:
        w16(at + len(d), len(fixups))
        for i, rec in enumerate(fixups):
            struct.pack_into('<BBHHH', b, at + len(d) + 2 + 8 * i, *rec)

segment(1, 0x300, CODE, 0, len(CODE),
        [(3, 1, at + 1, module, n) for at, module, n in CALLS] + [(2, 0, SEG3 + 1, 3, 0)])
segment(2, 0x900, DATA, 1, 0x400)
runs = struct.pack('<HH', 300, 2) + b'AB' + struct.pack('<HH', 1, 2) + b'CD'
segment(3, 0xa00, runs, 1 | 8, 0x300)   # 602 bytes when expanded

# resources, units of 16: the name table (type 15), type 32513 number 1
names = struct.pack('<HHH', 18, 0xff01, 0x8001) + b'SCR\0INSTALL\0' + b'\0\0'
put(0xb00, names); put(0xb40, b'the script')
struct.pack_into('<HHHIHHHHI', b, h + 0x58, 4, 0x800f, 1, 0, 0xb0, 4, 0x30, 0x8001, 0)
struct.pack_into('<HHIHHHHIH', b, h + 0x6e, 0xff01, 1, 0, 0xb4, 1, 0x30, 0x8001, 0, 0)
put(h + 0x88, b'\x06NEINST\0')
w16(h + 0x92, 1); w16(h + 0x94, 8)      # the modules' names
put(h + 0x98, b'\0\x06KERNEL\x04USER')
with open(sys.argv[1], 'wb') as f:
    f.write(b)
print(name.decode() + ':', len(b), 'bytes')
