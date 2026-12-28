#!/usr/bin/env python3
"""The start of a firmware for a board with PSRAM, from its ELF, without a board:
    tools/start_test/start.py FILE.elf [config.ini] [TOOL-PREFIX]       (arm-none-eabi-)
Core 0 from main_after_hardware() to the prompt of DOS, on an empty disk with
two floppy images and a CD. Exit code 1 if it does not come so far, or if a
malloc() has nothing: many places do not look at that, and then there are the
video sync and a black screen. Prints what the heap has left.

Needs Unicorn (pip install unicorn). Not there: core 1, interrupts, peripherals
and coprocessors (they read as 0), init_hardware(). Address 0 is ROM, a store
there is a fault.
"""
import bisect, ctypes, random, re, struct, subprocess, sys
from unicorn import *
from unicorn.arm_const import *

CONFIG = b"""[pc]
raw_sd_hdd=2
fda=disk1.img
fdb=disk2.img
cdc=game.iso
[cpu]
fpu=1
[murm-286]
pcspeaker=1
adlib=1
soundblaster=1
tandy=1
mpu401=1
dss=1
mouse=1
usb=host
usb_modem=on
"""
PSRAM, SECTORS, FIRST = 8 << 20, 65583, 63
elf = sys.argv[1]
config = open(sys.argv[2], 'rb').read() if len(sys.argv) > 2 else CONFIG
prefix = sys.argv[3] if len(sys.argv) > 3 else 'arm-none-eabi-'
image = open(elf, 'rb').read()
def run(*command): return subprocess.run(command, capture_output=True, text=True, check=True).stdout.splitlines()

symbol, functions = {}, []
for line in run(prefix + 'nm', '-n', elf):
    if len(line.split()) != 3: continue
    at, kind, name = line.split()
    symbol.setdefault(name, int(at, 16) & ~1)
    if kind in 'tTwW': functions.append((int(at, 16), name))
def name_of(address):
    k = bisect.bisect(functions, (address, '~')) - 1
    return functions[k][1] if k >= 0 else hex(address)

uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS)
uc.ctl_set_cpu_model(UC_CPU_ARM_CORTEX_M33)
R0, R1, R2, R3 = UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3
SP, LR, PC = UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_PC
reg = uc.reg_read
OUR, END = 0x30000000, 0x30080000                       # memory of this test; a return to END ends a call
psram = ctypes.create_string_buffer(PSRAM + 4096)
uc.mem_map(0, 0x8000, UC_PROT_READ | UC_PROT_EXEC)
uc.mem_map(0x10000000, 0x400000)
for at in 0x11000000, 0x15000000: uc.mem_map_ptr(at, PSRAM, UC_PROT_ALL, (ctypes.addressof(psram) + 4095) & ~4095)
for at, size in ((0x18000000, 0x1000000), (0x20000000, 0x82000), (OUR, 0x100000), (0x40000000, 0x10400000),
                 (0xD0000000, 0x10000), (0xE0000000, 0x100000)): uc.mem_map(at, size)

# What crt0 and main() do before that; the rest of the SRAM is what a power-on leaves
random.seed(1)
uc.mem_write(0x20000000, random.randbytes(0x82000))
headers, = struct.unpack_from('<I', image, 28)
segments = [struct.unpack_from('<6I', image, headers + 32 * k) for k in range(struct.unpack_from('<H', image, 44)[0])]
for kind, offset, at, load, size, _ in segments:
    if kind != 1 or not size: continue
    uc.mem_write(load, image[offset:offset + size])
    if at == symbol['__data_start__'] or 0x20080000 <= at < 0x20082000: uc.mem_write(at, image[offset:offset + size])
uc.mem_write(symbol['__bss_start__'], bytes(symbol['__bss_end__'] - symbol['__bss_start__']))
for area in '__stack_ext_area%s__', '__ram_4_ext_code%s__':
    begin = symbol[area % ('_start' if 'code' in area else '')]
    uc.mem_write(begin, bytes(uc.mem_read(symbol[area % '_source'], symbol[area % '_end'] - begin)))
uc.mem_write(0xE000ED08, struct.pack('<I', 0x10000000))         # VTOR

# A disk with one empty FAT16 partition
disk = bytearray((FIRST + SECTORS) * 512)
struct.pack_into('<BBBBBBBBII', disk, 446, 0x80, 1, 1, 0, 6, 254, 63, 4, FIRST, SECTORS)
boot = bytearray(b'\xEB\x3C\x90MSDOS5.0' + bytes(499) + b'\x55\xAA')
struct.pack_into('<HBHBHHBHHHII', boot, 11, 512, 4, 1, 2, 512, 0, 0xF8, 64, 63, 255, FIRST, SECTORS)
boot[36], boot[38], boot[43:62] = 0x80, 0x29, b'NO NAME    FAT16   '
disk[510:512] = b'\x55\xAA'
disk[FIRST * 512:(FIRST + 1) * 512] = boot
for fat in 1, 65: disk[(FIRST + fat) * 512:(FIRST + fat) * 512 + 4] = b'\xF8\xFF\xFF\xFF'

def at_function(name, do):
    if name in symbol: uc.hook_add(UC_HOOK_CODE, lambda *_: do(), begin=symbol[name], end=symbol[name])
def give(value=None):                                   # instead of the function
    if value is not None: uc.reg_write(R0, value)
    uc.reg_write(PC, reg(LR))
def disk_read():
    uc.mem_write(reg(R1), bytes(disk[reg(R2) * 512:(reg(R2) + reg(R3)) * 512])); give(0)
def disk_write():
    disk[reg(R2) * 512:(reg(R2) + reg(R3)) * 512] = uc.mem_read(reg(R1), reg(R3) * 512); give(0)
def disk_ioctl():
    answer = {1: struct.pack('<I', FIRST + SECTORS), 2: struct.pack('<H', 512), 3: struct.pack('<I', 1)}
    if reg(R1) in answer: uc.mem_write(reg(R2), answer[reg(R1)])
    give(0)
for name, do in (('disk_read', disk_read), ('disk_write', disk_write), ('disk_ioctl', disk_ioctl),
                 ('disk_status', lambda: give(0)), ('disk_initialize', lambda: give(0))): at_function(name, do)

now = 1000000                                           # us: each look at a timer takes 3
def wait(factor):
    def do():
        global now
        now += reg(R0) * factor
        give()
    return do
for name, factor in (('sleep_ms', 1000), ('sleep_us', 1), ('busy_wait_ms', 1000), ('busy_wait_us', 1), ('busy_wait_us_32', 1)):
    at_function(name, wait(factor))
def timer(_, access, address, size, value, data):
    global now
    if address & 0xFFF in (0x08, 0x0C, 0x24, 0x28):
        now += 3
        uc.mem_write(address, struct.pack('<I', now >> 32 if address & 0xFFF in (0x08, 0x24) else now & 0xFFFFFFFF))
uc.hook_add(UC_HOOK_MEM_READ, timer, begin=0x400B0000, end=0x400B8FFF)

def callers():
    found = []
    for (word,) in struct.iter_unpack('<I', uc.mem_read(reg(SP), min(1200, 0x20040000 - reg(SP) & ~3))):
        if word & 1 and 0x10000000 <= word < 0x10400000 and (not found or found[-1] != name_of(word)): found.append(name_of(word))
    return ' < '.join([name_of(reg(PC))] + found[:9])
def text(address):
    try: return bytes(uc.mem_read(address, 120)).split(b'\0')[0].decode('latin1')
    except UcError: return hex(address)
wrong, there = [], False
def fails(what):
    wrong.append(what)
    print('  ' + what)
    uc.emu_stop()
def prompt():
    global there
    there = True
    uc.emu_stop()
at_function('panic', lambda: fails('panic("%s"): %s' % (text(reg(R0)), callers())))
at_function('show_error_screen', lambda: fails('error screen: %s, %s' % (text(reg(R0)), text(reg(R1)))))
at_function('read_line', prompt)
def memory(_, access, address, size, value, data):
    fails('access to %x: %s' % (address, callers()))
    return False
uc.hook_add(UC_HOOK_MEM_UNMAPPED | UC_HOOK_MEM_WRITE_PROT, memory)
def exception(_, number, data):
    pc = reg(PC)
    if number == 17 and uc.mem_read(pc + 1, 1)[0] & 0xEC == 0xEC: uc.reg_write(PC, pc + 4 | 1)     # a coprocessor of the RP2350: the pins
    else: fails('exception %d: %s' % (number, callers()))
uc.hook_add(UC_HOOK_INTR, exception)

asked, watched = [0], True
def watch(name, bytes_asked):                           # malloc() and what it returns
    at_function(name, lambda: asked.__setitem__(0, bytes_asked()))
    def result(*_):
        if watched and not reg(R0) and asked[0]: wrong.append('malloc'); print('  malloc(%d) has nothing: %s' % (asked[0], callers()))
    for line in run(prefix + 'objdump', '-d', '--no-show-raw-insn', '--disassemble=' + name, elf):
        if m := re.match(r'([0-9a-f]+):\t(?:pop\S*\t.*pc|bx\tlr)', line.strip()): uc.hook_add(UC_HOOK_CODE, result, begin=int(m[1], 16), end=int(m[1], 16))
watch('__wrap_malloc', lambda: reg(R0))
watch('__wrap_calloc', lambda: reg(R0) * reg(R1))

def call(name, *arguments, seconds=20):
    for register, value in zip((R0, R1, R2, R3), arguments): uc.reg_write(register, value)
    uc.reg_write(SP, symbol['__StackTop'] - 64)
    uc.reg_write(LR, END | 1)
    try: uc.emu_start(symbol[name] | 1, END, timeout=seconds * 1000000)
    except UcError as error: wrong or fails('%s: %s' % (error, callers()))
    return reg(R0) if reg(PC) == END else None
def put(path, data):
    parts = path.split('/')
    for k in range(1, len(parts) + 1):
        uc.mem_write(OUR, '/'.join(parts[:k]).encode() + b'\0')
        if k < len(parts): call('f_mkdir', OUR)
    if call('f_open', OUR + 0x1000, OUR, 0x0A): sys.exit('cannot write ' + path)
    uc.mem_write(OUR + 0x10000, data)
    call('f_write', OUR + 0x1000, OUR + 0x10000, len(data), OUR + 0x800)
    call('f_close', OUR + 0x1000)

for name in 'runtime_init_install_ram_vector_table', 'runtime_init_mutex', 'runtime_init_spin_locks_reset', 'runtime_init_default_alarm_pool':
    call(name)
begin, end = symbol['__init_array_start'], symbol['__init_array_end']
for (function,) in struct.iter_unpack('<I', uc.mem_read(begin, end - begin)):   # the constructors of C++
    if name_of(function) != '_retrieve_unique_id_on_boot': symbol['constructor'] = function & ~1; call('constructor')
uc.mem_write(OUR, b'\0')
if call('f_mount', symbol['fatfs'], OUR, 1): sys.exit('no disk')
put(re.search(rb'\.config/386/[A-Z0-9]+/config\.ini', image)[0].decode(), config)
for name in 'disk1.img', 'disk2.img', 'game.iso': put('386/' + name, bytes(65536))
call('psram_set_detected_size', PSRAM)
for name in 'vga_initialized', 'audio_timer_ready': uc.mem_write(symbol[name], b'\1')
call('main_after_hardware', seconds=60)
if not there and not wrong: wrong.append('time'); print('  not at the prompt: ' + callers())

watched, left = False, 0
while left < 512 and call('__wrap_malloc', 120): left += 1
print('%s: %s; heap %d bytes, %d left in blocks of 128' %
      (elf.split('/')[-1], 'does not start' if wrong else 'starts', symbol['__HeapLimit'] - symbol['__end__'], 128 * left))
sys.exit(bool(wrong))
