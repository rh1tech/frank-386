#!/usr/bin/env python3
"""A firmware for a board with PSRAM, from its ELF, without a board:
    tools/start_test/start.py FILE.elf
Core 0 from main_after_hardware() to the prompt of DOS, on a disk with two
floppy images and a CD. Exit code 1 if it does not come so far, or if a
malloc() has nothing: many places do not look at that, and then there are the
video sync and a black screen. Prints what the heap has left.
    tools/start_test/start.py FILE.elf --disk DIR --run "QUAKE.EXE -nosound +timedemo demo1" --keys 17:1 --seconds 90
And DIR is what C: has (30 MB), and at the prompt come these commands (more
than one: with ;). --keys: seconds after the last command, Linux's code of the
key (1: Esc, 28: Enter). Exit code 1 if core 0 faults, stops, reboots, or runs
out of its stack: with the real memory map, where one thing may run into the
next, unlike tools/fast16_test. --dump NAME: SRAM and PSRAM at the end.
--before NAME: SRAM and PSRAM begin with a dump, as after flashing or a reset;
else with chance values, by --seed. --config FILE: config.ini. --prefix:
arm-none-eabi-

Needs Unicorn (pip install unicorn). Not there: core 1, sound, peripherals
(they read as 0), init_hardware(), the caches. Interrupts: only that for the
timer of the guest, between two batches of instructions. The coprocessor for
doubles gives results, not its inner values. Address 0 is ROM, a store there
is a fault.
"""
import argparse, bisect, ctypes, math, os, random, re, struct, subprocess, sys, threading, time
from unicorn import *
from unicorn.arm_const import *
from unicorn import arm_const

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
options = argparse.ArgumentParser()
options.add_argument('elf')
for name in 'disk', 'run', 'keys', 'config', 'dump', 'before': options.add_argument('--' + name)
options.add_argument('--prefix', default='arm-none-eabi-')
options.add_argument('--seconds', type=float, default=60)
options.add_argument('--seed', type=int, default=1)
options.add_argument('--slow', type=float, default=2)        # the clock of the board: so much slower
options = options.parse_args()
elf, prefix = options.elf, options.prefix
config = open(options.config, 'rb').read() if options.config else CONFIG
commands = options.run.split(';') if options.run else []
keys = sorted([(float(at) + late, int(code), down) for at, code in (k.split(':') for k in options.keys.split(','))
        for late, down in ((0, 1), (0.1, 0))]) if options.keys else []
image = open(elf, 'rb').read()
def run(*command): return subprocess.run(command, capture_output=True, text=True, check=True).stdout.splitlines()

symbol, functions = {}, []
for line in run(prefix + 'nm', '-n', elf):
    if len(line.split()) != 3: continue
    at, kind, name = line.split()
    symbol.setdefault(name, int(at, 16) & (-2 if kind in 'tTwW' else -1))     # (the bit of Thumb; a variable may be at an odd address)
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
for at, size in ((0x18000000, 0x4000000), (0x20000000, 0x82000), (OUR, 0x100000), (0x40000000, 0xB0000), (0x400B9000, 0x10347000),
                 (0xD0000000, 0x10000), (0xE0000000, 0x100000)): uc.mem_map(at, size)

timers = ctypes.create_string_buffer(0x9000 + 4096)      # written by ticking()
timers_at = (ctypes.addressof(timers) + 4095) & ~4095
uc.mem_map_ptr(0x400B0000, 0x9000, UC_PROT_ALL, timers_at)

# What crt0 and main() do before that; the rest is what a power-on or a reset leaves
random.seed(options.seed)
for name, at, size in ('.sram', 0x20000000, 0x82000), ('.psram', 0x11000000, PSRAM):
    uc.mem_write(at, open(options.before + name, 'rb').read() if options.before else random.randbytes(size))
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
floor, top, UNUSED = symbol['__ram_4_ext_end__'], symbol['__StackTop'], b'\xEE\xFF\xC0\x5A'
for name, value in ('core0_stack_floor_runtime', floor), ('core0_stack_top_runtime', top): uc.mem_write(symbol[name], struct.pack('<I', value))
uc.mem_write(floor, UNUSED * ((top - 64 - floor) // 4))
uc.mem_write(symbol['timer_callback'], b'\x01\x20\x70\x47')       # no sound: MOVS R0,#1; BX LR

# Each entry that f16_tables() (fast32.inl) puts back for real mode is what the table begins with
if 'fast16_protected' in symbol:
    table = struct.unpack('<1024I', uc.mem_read(symbol['fast16_tables'], 4096))
    for list_of in ('fast16_protected', 'fast16_protected_end'), ('fast16_own', 'fast16_own_end'):
        begin, end = (symbol[name] for name in list_of)
        for real, own in struct.iter_unpack('<2I', bytes(uc.mem_read(begin, end - begin))):
            real, to = real - 0x20000000 & 0xFFFFFFFF, 0x20000000 + (real & 0x3FFFFF)
            if to & 0x200000: to -= 0x10200000
            for n in range((own - 0x20000000 >> 22) + 1):
                if table[(real >> 22) + n] != to:
                    sys.exit('%s: entry %x is %s, its table has %s' % (list_of[0], (real >> 22) + n, name_of(to), name_of(table[(real >> 22) + n])))

# A disk with one FAT16 partition
disk = bytearray((FIRST + SECTORS) * 512)
struct.pack_into('<BBBBBBBBII', disk, 446, 0x80, 1, 1, 0, 6, 254, 63, 4, FIRST, SECTORS)
boot = bytearray(b'\xEB\x3C\x90MSDOS5.0' + bytes(499) + b'\x55\xAA')
struct.pack_into('<HBHBHHBHHHII', boot, 11, 512, 4, 1, 2, 512, 0, 0xF8, 64, 63, 255, FIRST, SECTORS)
boot[36], boot[38], boot[43:62] = 0x80, 0x29, b'NO NAME    FAT16   '
disk[510:512] = b'\x55\xAA'
disk[FIRST * 512:(FIRST + 1) * 512] = boot
for fat in 1, 65: disk[(FIRST + fat) * 512:(FIRST + fat) * 512 + 4] = b'\xF8\xFF\xFF\xFF'

next_cluster = 2
def store(data):
    global next_cluster
    first, count = next_cluster, (len(data) + 2047) // 2048
    if (first + count) * 4 > SECTORS - 200: sys.exit('the disk is too small')
    for fat in 1, 65:
        for c in range(first, first + count): struct.pack_into('<H', disk, (FIRST + fat) * 512 + 2 * c, c + 1 if c < first + count - 1 else 0xFFFF)
    at = (FIRST + 161 + (first - 2) * 4) * 512
    disk[at:at + len(data)] = data
    next_cluster += count
    return first if count else 0
def entry(name, attribute, cluster, size):
    base, _, extension = name.upper().partition('.') if name[0] != '.' else (name, '', '')
    return struct.pack('<8s3sB10sHHHI', base.ljust(8).encode(), extension.ljust(3).encode(), attribute, bytes(10), 0, 0x5A21, cluster, size)
def folder(path, root=False):
    out = b'' if root else entry('.', 0x10, 0, 0) + entry('..', 0x10, 0, 0)
    for name in sorted(os.listdir(path)):
        file = os.path.join(path, name)
        data = folder(file) if os.path.isdir(file) else open(file, 'rb').read()
        out += entry(name, 0x10 if os.path.isdir(file) else 0x20, store(data), 0 if os.path.isdir(file) else len(data))
    return out
if options.disk:
    root = folder(options.disk, True)
    disk[(FIRST + 129) * 512:(FIRST + 129) * 512 + len(root)] = root

def at_function(name, do):
    if name in symbol: uc.hook_add(UC_HOOK_CODE, lambda *_: do(), begin=symbol[name], end=symbol[name])
def give(value=None):                                   # instead of the function
    if value is not None: uc.reg_write(R0, value)
    uc.reg_write(PC, reg(LR))
def disk_read():
    uc.mem_write(reg(R1), bytes(disk[reg(R2) * 512:(reg(R2) + reg(R3)) * 512])); give(0)
def disk_write():
    disk[reg(R2) * 512:(reg(R2) + reg(R3)) * 512] = uc.mem_read(reg(R1), reg(R3) * 512); give(0)
    if 'disk_host_wrote' in symbol: uc.mem_write(symbol['disk_host_wrote'], b'\1')
def disk_ioctl():
    answer = {1: struct.pack('<I', FIRST + SECTORS), 2: struct.pack('<H', 512), 3: struct.pack('<I', 1)}
    if reg(R1) in answer: uc.mem_write(reg(R2), answer[reg(R1)])
    give(0)
def disk_initialize():
    if 'Stat' in symbol: uc.mem_write(symbol['Stat'], bytes(4))
    give(0)
# (Below the driver's caches where the firmware has functions there)
below = '_impl' if 'disk_read_impl' in symbol and 'disk_write_impl' in symbol else ''
for name, do in (('disk_read' + below, disk_read), ('disk_write' + below, disk_write), ('disk_ioctl', disk_ioctl),
                 ('disk_status', lambda: give(0)), ('disk_initialize', disk_initialize)): at_function(name, do)

# The clock of the host, slower. (A hook for reads of the timer would make all loads and stores slow.)
now, waited, started = 1000000, 0, time.perf_counter()
def clock():
    global now
    now = max(now + 1, 1000000 + waited + int((time.perf_counter() - started) * 1e6 / options.slow))
    return now
words = [(ctypes.c_uint32.from_address(timers_at + timer + at), high) for timer in (0, 0x8000) for at, high in ((8, 1), (12, 0), (0x24, 1), (0x28, 0))]
def ticking():
    while True:
        us = clock()
        for word, high in words: word.value = us >> 32 if high else us & 0xFFFFFFFF
        time.sleep(0.00002)
threading.Thread(target=ticking, daemon=True).start()
def wait(factor):
    def do():
        global waited
        waited += reg(R0) * factor
        give()
    return do
for name, factor in (('sleep_ms', 1000), ('sleep_us', 1), ('busy_wait_ms', 1000), ('busy_wait_us', 1), ('busy_wait_us_32', 1)):
    at_function(name, wait(factor))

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
def prompt():                                           # read_line(): a command, or the end
    global there, watched, typed
    there, watched = True, False
    if not commands: return uc.emu_stop()
    line = commands.pop(0).encode()
    print('  > ' + line.decode())
    far = reg(R2)
    uc.mem_write(0x11000000 + (far >> 16) * 16 + (far & 0xFFFF) + 1, bytes([len(line)]) + line + b'\r')
    typed = now
    give()
at_function('panic', lambda: fails('panic("%s"): %s' % (text(reg(R0)), callers())))
at_function('show_error_screen', lambda: fails('error screen: %s, %s' % (text(reg(R0)), text(reg(R1)))))
at_function('read_line', prompt)
REGISTERS = [getattr(arm_const, 'UC_ARM_REG_R%d' % k) for k in range(13)] + [SP, LR, PC]
def memory(_, access, address, size, value, data):
    print('  ' + ' '.join('%s=%x' % (n, reg(r)) for n, r in zip('r0 r1 r2 r3 r4 r5 r6 r7 r8 r9 r10 r11 r12 sp lr pc'.split(), REGISTERS)))
    fails('access to %x: %s' % (address, callers()))
    return False
uc.hook_add(UC_HOOK_MEM_UNMAPPED | UC_HOOK_MEM_WRITE_PROT, memory)

# The coprocessor for doubles: what is written to it, and results from that
x, y, nearest = 0.0, 0.0, False
def double(low, high): return struct.unpack('<d', struct.pack('<II', low, high))[0]
def single(word): return struct.unpack('<f', struct.pack('<I', word))[0]
def signed(word): return word - (word >> 31 << 32)
def quotient():
    if y: return x / y
    return math.nan if x == 0 or x != x or y != y else math.copysign(math.inf, x) * math.copysign(1, y)
RESULTS = [lambda: x + y, lambda: x - y, lambda: x * y, quotient, lambda: math.sqrt(x) if x >= 0 else math.nan, lambda: x]
def result_of(k):
    try: return RESULTS[k]()
    except OverflowError: return math.inf
def bits(value, kind):
    try: return struct.pack('<' + kind, value)
    except OverflowError: return struct.pack('<f', math.copysign(math.inf, value))
def integer(is_signed):
    n = 0 if x != x else max(-2.0 ** 63, min(2.0 ** 63, x))
    n = round(n) if nearest else int(n)
    return max(-2 ** 31, min(2 ** 31 - 1, n)) if is_signed else max(0, min(2 ** 32 - 1, n))
def coprocessor(a, b):
    global x, y, nearest
    if b >> 8 & 15 not in (4, 5): return                                # the pins
    if a & 0xFE0 == 0xC40:                                              # MCRR, MRRC
        high, low, op, m = REGISTERS[a & 15], REGISTERS[b >> 12], b >> 4 & 15, b & 15
        if not a & 0x10:
            v, w = reg(low), reg(high)
            if (op, m) == (1, 0): x = double(v, w)
            elif (op, m) == (1, 1): y = double(v, w)
            elif (op, m) == (1, 2): x, y = single(v), single(w)
            elif (op, m) in ((6, 0), (7, 0)): x, y = float(signed(v) if op == 7 else v), 0.0
            elif (op, m) == (8, 0): x, y = float(v | w << 32), 0.0
        else:
            v, w = struct.unpack('<II', bits(result_of(op >> 1), 'd') if not m else bytes(8))
            uc.reg_write(low, v); uc.reg_write(high, w)
    elif b & 0x10:                                                      # MRC
        op, m, to, v = b >> 5 & 7, b & 15, b >> 12, 0
        if a >> 12 == 15: pass                                          # (is it in use? no)
        elif m == 2: v, = struct.unpack('<I', bits(result_of(op), 'f'))
        elif m == 3: v = integer(not op) & 0xFFFFFFFF
        elif op == 1: v = 0x30000000 if x != x or y != y else 0x60000000 if x == y else 0x80000000 if x < y else 0x20000000
        uc.reg_write(REGISTERS[to] if to < 15 else UC_ARM_REG_APSR_NZCV, v)
    elif a >> 4 & 15 == 8 and b >> 5 & 7 in (2, 3): nearest = b >> 5 & 7 == 3   # NTDC, NRDC
def exception(_, number, data):
    pc = reg(PC)
    if number == 17 and uc.mem_read(pc + 1, 1)[0] & 0xEC == 0xEC: coprocessor(*struct.unpack('<HH', uc.mem_read(pc, 4))); uc.reg_write(PC, pc + 4 | 1)
    else: fails('exception %d: %s' % (number, callers()))
uc.hook_add(UC_HOOK_INTR, exception)

# The timer's interrupt between two batches, and there is where the run stops to look:
# within an IT block Unicorn does not go on as it was
status, = [int(m[1]) for m in re.finditer(r'ldrb\S*\tr\d+, \[r0, #(\d+)\]', '\n'.join(run(prefix + 'objdump', '-d', '--no-show-raw-insn', '--disassemble=vga_step', elf)))] or [0]
def retrace():                                          # (the picture is core 1's) vga_state->st01: 60 times a second for 1 ms
    display, = struct.unpack('<I', uc.mem_read(symbol['vga_state'], 4))
    if display and status: uc.mem_write(display + status, b'\x09' if now % 16667 < 1000 else b'\0')
typed, looks, interrupts, stop_at = None, 0, 0, None
inside, again, last, saved = False, False, 0, []
CALLER = [R0, R1, R2, R3, UC_ARM_REG_R12, LR, UC_ARM_REG_XPSR, SP, UC_ARM_REG_FPSCR] + [getattr(arm_const, 'UC_ARM_REG_S%d' % k) for k in range(16)]
BACK = OUR + 0xF0000
uc.mem_write(BACK, b'\x00\xbf\x00\xbf')
def batch():
    global looks, inside, again, last, saved, stop_at, interrupts
    looks += 1
    if typed is not None: retrace()
    if stop_at and time.perf_counter() > stop_at:
        stop_at = None
        return uc.emu_stop()
    if again: again = False; return
    if typed is None or inside or now - last < 300 or reg(UC_ARM_REG_PRIMASK) or not uc.mem_read(symbol['core0_periodic_direct'], 1)[0]: return
    for name in 'frank_video_frame_count', 'hstx_video_frame_count':
        if name in symbol: uc.mem_write(symbol[name], struct.pack('<I', now // 16667))
    uc.mem_write(symbol['core0_audio_active'], b'\0')
    interrupts += 1
    inside, saved = True, [reg(r) for r in CALLER + [PC]]
    uc.reg_write(SP, (reg(SP) & ~7) - 104)              # as much as the exception takes
    uc.reg_write(LR, BACK | 1); uc.reg_write(PC, symbol['core0_periodic_isr'] | 1)
def back(*_):
    global inside, again, last
    inside, again, last = False, True, now
    for r, v in zip(CALLER, saved): uc.reg_write(r, v)
    uc.reg_write(PC, saved[-1] | 1)
uc.hook_add(UC_HOOK_CODE, back, begin=BACK, end=BACK)
at_function('xrip_step_cpu', batch)
at_function('xrip_irq_gate', lambda: uc.reg_write(PC, symbol['xrip_deliver_irq'] | 1))    # (by an interrupt of the NVIC)
def key():                                              # ps2kbd_get_key(&down, &code)
    if typed is None or commands or not keys or now < typed + keys[0][0] * 1e6: return give(0)
    _, code, down = keys.pop(0)
    uc.mem_write(reg(R0), struct.pack('<i', down)); uc.mem_write(reg(R1), struct.pack('<i', code))
    give(1)
at_function('ps2kbd_get_key', key)
def restart():                                          # watchdog_reboot(pc, sp, ms); Ctrl+Alt+Del: first in some seconds, then at once
    if not reg(R2): fails('restart: ' + callers())
at_function('watchdog_reboot', restart)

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
def stack_left():
    stack, k = bytes(uc.mem_read(floor, top - floor)), 0
    while stack[k:k + 4] == UNUSED: k += 4
    return k
def guest():
    state = bytes(uc.mem_read(symbol['cpu_state'], 68))
    return '%.1f M instructions, IP %08X' % (struct.unpack_from('<I', state, 64)[0] / 1e6, struct.unpack_from('<I', state)[0])
at, running = symbol['main_after_hardware'], bool(commands)
uc.reg_write(SP, top - 64)
uc.reg_write(LR, END | 1)
while not wrong:
    before, stop_at = looks, time.perf_counter() + 5
    try: uc.emu_start(at | 1, END, timeout=12000000)
    except UcError as error: wrong or fails('%s: %s' % (error, callers()))
    at = reg(PC)
    if running and there: print('  %.0f s: %s, %d interrupts, %d bytes of the stack never used' % (time.perf_counter() - started, guest(), interrupts, stack_left()), flush=True)
    if wrong: break
    if there and not commands and at == symbol['read_line']: break
    if stop_at: wrong.append('stops'); print('  core 0 stops: ' + callers())        # (no batch for 7 s)
    if time.perf_counter() - started > options.seconds:
        if not there: wrong.append('time'); print('  not at the prompt: ' + callers())
        break
if stack_left() < 64: wrong.append('stack'); print('  the stack is full')
if options.dump:
    for name, begin, size in ('.sram', 0x20000000, 0x82000), ('.psram', 0x11000000, PSRAM): open(options.dump + name, 'wb').write(uc.mem_read(begin, size))
if running:
    print('%s: %s' % (elf.split('/')[-1], 'fails' if wrong else 'runs'))
    sys.stdout.flush(); os._exit(bool(wrong))

watched, left = False, 0
while left < 512 and call('__wrap_malloc', 120): left += 1
print('%s: %s; heap %d bytes, %d left in blocks of 128' %
      (elf.split('/')[-1], 'does not start' if wrong else 'starts', symbol['__HeapLimit'] - symbol['__end__'], 128 * left))
sys.stdout.flush(); os._exit(bool(wrong))
