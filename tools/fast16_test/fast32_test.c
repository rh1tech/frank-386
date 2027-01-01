/*
 * fast32 against run_instructions(): random programs in flat 32-bit
 * protected mode, as fast16_test.c does it for real mode. See run.sh.
 *
 * Half of them run with paging, segments with a base, at CPL 3: whichever of
 * these makes fast32p_m33.S of it. And there are x87 instructions.
 *
 * With FAST16_JIT (run.sh --jit32) every jump makes a trace: each program
 * loops, runs four times, and may patch 32-bit constants of its instructions.
 *
 *   fast32_test [programs] [seed]
 */
#include <sys/mman.h>
#include <malloc.h>
#include <signal.h>
#include <ucontext.h>
#include <string.h>
#if EMULATE_LTEMS
#include <stdint.h>
uint32_t pload32(uint32_t a);
void pstore8(uint32_t a, uint8_t v);
void pstore32(uint32_t a, uint32_t v);
#endif
#include "../../src/fpu_state.h"
#define CHECK_RAM_BOARDER_ENABLED 1      /* a wild address must not reach this program */
#if F32_PAST_PAGES
#include "past_stand.h"
#endif
#include "../../src/xrip386/cpu.c"

#define RAM_SIZE 0x140000u
#define LOW 0x40000u            /* conventional memory in use, below the tables */
#define TABLES 0x90000u         /* GDT, IDT, the handler, a TSS */
#define DIRECTORY (TABLES + 0x4000u)    /* and the page tables behind it */
unsigned long phys_mem_size = RAM_SIZE;
static uint64_t pc_block[0x20000 / 8];
void *g_pc = pc_block;
static uint8_t *ram;
static unsigned now, past_begun, past_inside, near_given;
void panic(const char *format, ...) { fprintf(stderr, "panic: %s (program %u)\n", format, now); exit(2); }
void *nf_memset(void *p, int v, size_t n) { return memset(p, v, n); }
#if FAST16_JIT
timer_hw_t stub_timer;
int config_mips_limit_milli;
bool bios_xlat_can_dispatch(CPU *c, uint8_t id) { (void)c; (void)id; return false; }
bool pc_xlat_safe_out(void *o, uint16_t port, bool word) { (void)o; (void)port; (void)word; return false; }
static void *pages(void *at, size_t size)
{
    void *p = mmap(at, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | (at ? MAP_FIXED : 0), -1, 0);
    return p == MAP_FAILED ? NULL : p;
}
void *xlat_test_calloc(size_t size) { return pages(NULL, size); }
void *xlat_test_near(size_t size)       /* (a store behind its end is a fault) */
{
    static uintptr_t at = 0x00900000;
    uint8_t *p = pages((void *)at, size);
    at += (size + 0x1FFFFu) & ~0xFFFFu;
    return p ? p + (-size & 0xFF8u) : NULL;
}
#define RUNS 4
#else
#define RUNS 1
#endif
bool rp2350_bios_handler(CPU *cpu, uint8_t id) { (void)cpu; (void)id; return false; }

/* VGA memory and ports: a hash of every access in order; a read of VGA
 * memory counts at the next write, as in fast16_test.c */
static uint32_t bus_hash, last_read;
static bool bus_trace;           /* BUS=1 */
static void bus_note(uint32_t v) { if (bus_trace) printf("  bus %08x\n", v); bus_hash = (bus_hash ^ v) * 0x01000193u + 0x9e3779b9u; }
/* In half of the programs a byte written to A0000-AFFFF goes to planes, for
 * the direct writes of fast32; XRIP's are in a list. */
#include "vga_lend.h"
vga_direct_t vga_direct;
static uint8_t planes[0x40010] __attribute__((aligned(4))), expected[1u << 16], were[1u << 16];
static uint8_t lent[0x40010] __attribute__((aligned(4)));    /* the planes from C400h on: what vga.c may lend, for no direct writes */
#define PLANES(at) (vga_direct.shift && (at) >= 0x31000u ? lent : planes)
static uint32_t planes_at[1u << 16];
static unsigned n_planes;
static bool with_xrip;
static uint32_t latch;
static bool to_planes(uint32_t a, uint32_t v, unsigned bytes)
{
    if (!vga_direct.base || a - 0xA0000u >= 0x10000u) return false;
    for (unsigned k = 0; k < bytes; ++k, v >>= 8) {
        const uint32_t at = (a - 0xA0000u + k) << vga_direct.shift;
        if (with_xrip && n_planes < sizeof(were)) { were[n_planes] = PLANES(at)[at]; planes_at[n_planes++] = at; }
        PLANES(at)[at] = (uint8_t)v;
    }
    return true;
}
/* A read by one load, if vga_direct says so (chain 4; planes, with the latch) */
static bool from_planes(uint32_t a, unsigned bytes, uint32_t *v)
{
    if ((!vga_direct.linear && !vga_direct.reads) || a - 0xA0000u >= 0x10000u) return false;
    *v = 0;
    for (unsigned k = 0; k < bytes; ++k) {
        const uint32_t at = a - 0xA0000u + k;
        if (vga_direct.linear) { *v |= (uint32_t)planes[at] << 8u * k; continue; }
        memcpy(&latch, PLANES(4u * at) + 4u * at, 4);
        *v |= (latch >> vga_direct.read_shift & 0xFFu) << 8u * k;
    }
    return true;
}
#define IOMEM(bits, type) \
    type iomem_read##bits(void *o, uint32_t a) { (void)o; uint32_t v; if (from_planes(a, (bits) / 8, &v)) return (type)v; last_read = a ^ (bits) << 24; return (type)(a * 0x9e3779b1u >> 7); } \
    void iomem_write##bits(void *o, uint32_t a, type v) { (void)o; if (to_planes(a, v, (bits) / 8)) return; bus_note(last_read); bus_note(a ^ (bits) << 26); bus_note(v); }
IOMEM(8, uint8_t) IOMEM(16, uint16_t) IOMEM(32, uint32_t)
#if EMULATE_LTEMS       /* the page frame of EMS: as the VGA, not RAM (fast16_test.c) */
#define EMS_BYTES(bits, type) \
    static type ems_r##bits(uint32_t a) { return iomem_read##bits(NULL, a); } \
    static void ems_w##bits(uint32_t a, type v) { iomem_write##bits(NULL, a, v); } \
    ems_read##bits##_fn ems_mem_read##bits = ems_r##bits; ems_write##bits##_fn ems_mem_write##bits = ems_w##bits;
EMS_BYTES(8, uint8_t) EMS_BYTES(16, uint16_t) EMS_BYTES(32, uint32_t)
ems_span_ptr_fn ems_mem_span_ptr;
uint8_t ems_pages[4];
uint32_t ems_backing_linear_base;
uint32_t pload32(uint32_t a) { return VGA_WINDOW(a) || EMS_WINDOW(a) ? iomem_read32(NULL, a) : *(uint32_t *)(PC_RAM + a); }
void pstore8(uint32_t a, uint8_t v) { if (VGA_WINDOW(a) || EMS_WINDOW(a)) iomem_write8(NULL, a, v); else { guest_note_write_n(a, 1u); PC_RAM[a] = v; } }
void pstore32(uint32_t a, uint32_t v) { if (VGA_WINDOW(a) || EMS_WINDOW(a)) iomem_write32(NULL, a, v); else { guest_note_write_n(a, 4u); *(uint32_t *)(PC_RAM + a) = v; } }
#define DEVICE_AT (below(2) ? 0xA0000u : 0xD0000u)
#else
#define DEVICE_AT 0xA0000u
#endif
/* Like VBE 101h (vga.c): a copy ends with a band, here of 64 bytes, also in the
 * middle of an element. */
uint32_t pc_guest_video_write(uint32_t s, const uint8_t *data, uint32_t d, uint32_t n)
{
    if (!vga_direct.base || vga_direct.shift || d - 0xA0000u >= 0x10000u || n > 0xB0000u - d ||
        s >= phys_mem_size || n > phys_mem_size - s || (s < 0x100000u && s + n > 0xA0000u)) return 0;
    if (n > 64u - (d & 63u)) n = 64u - (d & 63u);
    for (uint32_t k = 0; k < n; ++k) to_planes(d + k, data[k], 1);
    return n;
}
uint32_t pc_guest_video_copy(uint32_t s, uint32_t d, uint32_t n) { return pc_guest_video_write(s, ram + s, d, n); }
/* A native program that waits for some ports (WINN's bridge): the CPU stops
 * right after the instruction, and the answer changes registers. The ports
 * that a trace has without the interpreter never do this. */
static void port_waits(int p)
{
    if ((p & 0x1F) == 6 && (p & ~0x1F) != 0x3C0 && (p & ~3) != 0x388) active_cpu->native_done = true;
}
static void answer(void)
{
    if (!active_cpu->native_done) return;
    bus_note(XRIP_IP); bus_note(dwordregs[regax]); bus_note(dwordregs[regdx]); bus_note(dwordregs[regsp]);
    dwordregs[regax] = dwordregs[regax] * 5u + 1u;
    active_cpu->native_done = false;
}
static u8 io_r8(void *o, int p) { (void)o; port_waits(p); bus_note(p); return (u8)(p * 37 + 5); }
static u16 io_r16(void *o, int p) { (void)o; port_waits(p); bus_note(p + 1); return (u16)(p * 1237 + 5); }
static u32 io_r32(void *o, int p) { (void)o; bus_note(p + 2); return (u32)p * 0x9e3779b1u; }
static void io_w8(void *o, int p, u8 v) { (void)o; port_waits(p); bus_note(p); bus_note(v); }
static void io_w16(void *o, int p, u16 v) { (void)o; port_waits(p); bus_note(p); bus_note(v); }
static void io_w32(void *o, int p, u32 v) { (void)o; bus_note(p); bus_note(v); }
static int read_irq(void *o) { (void)o; return 0x60; }

static uint32_t rng;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }
static uint32_t below(uint32_t n) { return rnd() % n; }

static uint8_t code[2048];
static unsigned code_len;
static void put(uint8_t b) { code[code_len++] = b; }
static void put16(uint32_t v) { put((uint8_t)v); put((uint8_t)(v >> 8)); }
static void put32(uint32_t v) { put16(v); put16(v >> 16); }
static uint32_t value32(void)
{
    static const uint32_t edge[] = { 0, 1, 2, 0x7F, 0x80, 0xFF, 0x7FFF, 0x8000, 0xFFFF, 0x10000, 0x7FFFFFFF, 0x80000000, 0x80000001, 0xFFFFFFFE, 0xFFFFFFFF };
    return rnd() & 3 ? rnd() >> (rnd() & 1 ? 0 : below(32)) : edge[below(15)];
}
static uint32_t place(void)      /* an address, mostly of RAM */
{
    switch (below(16)) {
        case 0: return below(LOW - 0x2000u) + 0x1000u;
        case 1: return below(8) ? below(LOW) : DEVICE_AT + below(0x10000u);
        case 2: return 0x13C000u + below(0x4010u);      /* the end of memory */
        case 3: return below(4) ? 0x100000u + below(0x100u) : 0xFFF00u + below(0x200u);
        default: return 0x101000u + below(0x3A000u);
    }
}
/* bases: what t0's registers and MOV r32, imm32 give */
static void modrm(int field, bool memory_only)
{
    uint8_t m = (uint8_t)rnd();
    if (field >= 0) m = (uint8_t)((m & 0xC7) | field << 3);
    if (memory_only && m >= 0xC0) m -= 0x40;
    put(m);
    if (m >= 0xC0) return;
    bool absolute = (m & 0xC7) == 5;
    if ((m & 7) == 4) {
        const uint8_t s = (uint8_t)(rnd() & (below(3) ? 0x3F : 0xFF));
        put(s);
        absolute = m < 0x40 && (s & 7) == 5;
    }
    if (m >> 6 == 1) put((uint8_t)rnd());
    else if (absolute) put32(place());
    else if (m >> 6 == 2) put32(below(4) ? (uint32_t)((int32_t)rnd() >> 18) : place());
}

struct jump { unsigned at, size, insn; };
static struct jump jumps[128];
static unsigned n_jumps, starts[256], n_insns;
static bool shifts;             /* AF is not compared: nothing may store it */
static void jump_field(unsigned size)
{
    jumps[n_jumps++] = (struct jump){ code_len, size, n_insns };
    for (unsigned k = 0; k < (size == 1 ? 1u : 4u); ++k) put(0);
}
static void target(void) { jump_field(5); }     /* the address of a later instruction */
/* Constants at the end of instructions, and stores into them */
static unsigned soft_at[64], n_soft, soft_writes[16], soft_less[16], n_soft_writes, loop_soft, loop_writes;     /* less: the displacement of the store */
static unsigned same[8], same_next[8], n_same;      /* its own bytes read and written */
static uint32_t code_ip;        /* the offset of code[0] */
static bool soft_place[64], soft_write_place[16];       /* it is an address; the value written is one */
static bool soft[sizeof(code)];
static void soft32(uint32_t v, bool address)
{
    if (RUNS > 1 && n_soft < 64 && !below(4)) { soft_place[n_soft] = address; soft_at[n_soft++] = code_len; }
    put32(v);
}
static bool same_code(const uint8_t *now_there)
{
    for (unsigned k = 0; k < code_len; ++k)
        if (now_there[k] != code[k] && !soft[k]) return false;
    return true;
}

/* ---- the other half: an offset is no address of memory ---- */
static bool paged, paging;      /* fast32p_m33.S is for this program; CR0.PG */
static uint32_t base;           /* of its segments */
static unsigned level;          /* CPL */
static uint32_t *entry_of(uint32_t linear)
{
    return (uint32_t *)(ram + (((uint32_t *)(ram + DIRECTORY))[linear >> 22] & 0xFFFFF000u)) + (linear >> 12 & 1023u);
}
static uint32_t memory(uint32_t offset)         /* offset of its segments -> physical */
{
    const uint32_t linear = base + offset;
    return paging ? (*entry_of(linear) & 0xFFFFF000u) | (linear & 0xFFFu) : linear;
}
static void poke(uint32_t offset, const uint8_t *from, unsigned n) { while (n--) ram[memory(offset++)] = *from++; }
static void peek(uint32_t offset, uint8_t *to, unsigned n) { while (n--) *to++ = ram[memory(offset++)]; }
static void map(uint32_t linear, uint32_t entry)
{
    static uint32_t tables;     /* that are there */
    uint32_t *const directory = (uint32_t *)(ram + DIRECTORY);
    if (!linear && !entry) { memset(directory, 0, 0x8000); tables = 0; return; }
    if (!(directory[linear >> 22] & 1u)) directory[linear >> 22] = (DIRECTORY + 0x1000u * ++tables) | 7u;
    *entry_of(linear) = entry;
}
static bool tables;             /* this program mostly has table_reads(), and long runs of pages for that */
/* Runs of pages, some for reading or for the system only, some not there */
static void address_space(uint32_t ip)
{
    static const uint32_t bases[] = { 0x10000000u, 0x10000000u, 0x00400000u, 0xFFFFF000u, 0x3FF000u, 0x10000010u, 0x12340u };
    paging = below(6) != 0;
    level = shifts || below(2) ? 0 : 3;         /* (HLT is an exception at 3, that stores AF) */
    base = !paging ? 0x1000u * below(8) + 16u * below(2) : below(5) ? bases[below(7)] : 0;
    if (!paging && !base) base = 0x1000;
    const uint32_t flat[2] = { 0x0000FFFFu | base << 16, (base >> 16 & 0xFFu) | (base & 0xFF000000u) | 0x00CF0000u | level << 13 };
    const uint32_t other = base + 0x1000u * below(4) + 4u * below(64);
    uint32_t gdt[8] = { flat[0], flat[1] | 0x9B00u, flat[0], flat[1] | 0x9300u,
                        0x0000FFFFu | other << 16, (other >> 16 & 0xFFu) | (other & 0xFF000000u) | 0x00CFF300u,
                        0x00000067u | (TABLES + 0x1800u) << 16, (TABLES + 0x1800u) >> 16 | 0x8B00u };
    memcpy(ram + TABLES + 0x38, gdt, sizeof(gdt));
    if (!paging) return;
    map(0, 0);
    uint32_t to = 0, left = 0, rights = 0;
    for (uint32_t offset = 0; offset < RAM_SIZE; offset += 0x1000u) {
        const uint32_t page = offset >> 12;
        if (page > LOW >> 12 && page < 0xA0) continue;
        if (page >= 0xA0 && page < 0xB0) {
            if (below(40)) map(base + offset, offset | 7u);
            continue;
        }
        const uint32_t end = to < 0x40 ? 0x40 : 0x140;
        if (!left || to == end) {
            left = tables ? 20 + below(60) : below(3) ? 1 + below(60) : 1 + below(4);
            to = below(3) ? 0x100 + below(tables ? 8 : 0x40) : 1 + below(tables ? 8 : 0x3F);
            rights = (below(24) ? 1u : 0) | (below(12) ? 2u : 0) | (below(24) ? 4u : 0) | (rnd() & 0x60u);
        }
        const bool here = offset + 0xFFFu >= ip - 0x1000u && offset <= ip + 0x1000u;    /* the code itself */
        map(base + offset, to++ << 12 | (here ? (rights & 0x62u) | 5u : rights));
        --left;
    }
    for (uint32_t at = TABLES; at < TABLES + 0x4000u; at += 0x1000u) map(at, at | 3u);
}

static uint8_t any(const uint8_t *list, unsigned n) { return list[below(n)]; }
#define ANY(...) any((const uint8_t[]){ __VA_ARGS__ }, sizeof((const uint8_t[]){ __VA_ARGS__ }))

/* A copy to the screen that starts anywhere: it may end with a band. */
static void copy_to_screen(void)
{
    put(0xBE); put32(0x101000u + below(0x30000u));
    put(0xBF); put32(0xA0000u + below(0xFF00u));
    put(0xB9); put32(1u + below(60u));
    put(0xFC); put(0xF3);
    if (!below(3)) put(0x66);
    put(below(4) ? 0xA5 : 0xA4);
}
/* A block within memory, most often within a page each; sometimes over itself, sometimes nothing */
static void block_in_memory(void)
{
    const uint32_t from = 0x101000u + below(0x30000u), to = below(4) ? 0x101000u + below(0x30000u) : from + below(80u) - 40u;
    put(0xBE); put32(from);
    put(0xBF); put32(to);
    put(0xB9); put32(below(8) ? below(70u) : below(2) ? 0 : below(1500u));
    if (below(20)) put(0xFC); else put(0xFD);
    put(0xF3);
    if (!below(8)) put(0x66);
    put(ANY(0xA4, 0xA5, 0xA5, 0xAA, 0xAB, 0xAB));
    put(0xFC);
}
/* What only f32_step() runs, but for what instruction() has of that */
static void rare_instruction(void)
{
    const uint8_t r = ANY(0, 1, 2, 3, 5, 6, 7), selector = below(2) ? 0x20 : 0x10;
    switch (below(5)) {
        case 0: put(0x0F); put(ANY(0xA0, 0xA8)); return;    /* PUSH FS, GS */
        case 1: put(0x6A); put(selector); put(0x0F); put(ANY(0xA1, 0xA9)); return;
        case 2: put(0x6A); put(selector); put((uint8_t)(0x58 | r)); put(0x8E);      /* MOV sreg */
            put((uint8_t)(0xC0 | (selector == 0x20 ? ANY(0, 4, 5) : ANY(0, 2, 3, 4, 5)) << 3 | r)); return;
        case 3: put(0x66); put(0x0F); put(ANY(0xA0, 0xA8)); put(0x66); put(0x0F); put(ANY(0xA1, 0xA9)); return;
        default: if (shifts) return; put(0x66); put(0x9C); put(0x66); put(0x9D); return;
    }
}
static bool with_fpu;
/* Most of the others soon have NaNs or registers that are no floats: here
 * the operands are numbers of a usual size (CALM), and most instructions
 * are of the x87. */
static bool calm_fpu;
#define CALM 0x139000u          /* 32 floats, 16 integers, 4 control words, 8 doubles, 8 long doubles (16 bytes each), 4 64-bit integers */
static void x87_operand(uint8_t op, uint8_t group, uint32_t at)
{
    if (below(4)) { put(op); put((uint8_t)(group << 3 | 5)); put32(at); return; }
    const uint8_t base = ANY(0, 1, 2, 3, 6, 7), index = ANY(0, 1, 2, 3, 6, 7);
    const int8_t d = (int8_t)rnd();
    const bool indexed = base != index && !below(3);
    put((uint8_t)(0xB8 | base)); put32(at - (uint32_t)d - (indexed ? 24u : 0u));
    if (indexed) { put((uint8_t)(0xB8 | index)); put32(3u); }
    put(op);
    if (indexed) { put((uint8_t)(0x44 | group << 3)); put((uint8_t)(3 << 6 | index << 3 | base)); }
    else put((uint8_t)(0x40 | group << 3 | base));
    put((uint8_t)d);
}
static void calm_x87(void)
{
    const uint32_t number = CALM + 4u * below(32), integer = CALM + 128u + 4u * below(16);
    const uint32_t real = CALM + 200u + 8u * below(8), wide = CALM + 264u + 16u * below(8), large = CALM + 392u + 8u * below(4);
    const uint8_t sti = below(3) ? (uint8_t)below(4) : (uint8_t)below(8), what = ANY(0, 1, 4, 5, 6, 7);
#define ABSOLUTE_OPERAND(op, group, at) x87_operand(op, (uint8_t)(group), at)
    if (!below(4)) switch (below(12)) {
        case 0: case 1: ABSOLUTE_OPERAND(0xDD, 0, real); return;
        case 2: ABSOLUTE_OPERAND(0xDD, ANY(2, 3), real); return;
        case 3: ABSOLUTE_OPERAND(0xDC, below(8), real); return;
        case 4: case 5: ABSOLUTE_OPERAND(0xDA, below(8), integer); return;
        case 6: ABSOLUTE_OPERAND(0xDE, below(8), integer); return;
        case 7: ABSOLUTE_OPERAND(0xDB, 5, wide); return;
        case 8: ABSOLUTE_OPERAND(0xDB, 7, wide); return;
        case 9: ABSOLUTE_OPERAND(0xDF, ANY(0, 5), large); return;
        case 10: ABSOLUTE_OPERAND(0xDF, ANY(3, 7), large); return;
        default: put(0xDA); put(0xE9); return;
    }
    switch (below(20)) {
        case 0: case 1: case 2: ABSOLUTE_OPERAND(0xD9, 0, number); return;
        case 3: ABSOLUTE_OPERAND(0xD9, ANY(2, 3, 3), number); return;
        case 4: case 5: case 6: ABSOLUTE_OPERAND(0xD8, what, number); return;
        case 7: ABSOLUTE_OPERAND(0xDB, 0, integer); return;
        case 8: ABSOLUTE_OPERAND(0xDB, ANY(2, 3), integer); return;
        case 9: put(0xD9); put((uint8_t)(0xC0 | sti)); return;
        case 10: case 11: put(0xD9); put((uint8_t)(0xC8 | sti)); return;
        case 12: case 13: put(0xD8); put((uint8_t)(0xC0 | what << 3 | sti)); return;
        case 14: put(ANY(0xDC, 0xDE)); put((uint8_t)(0xC0 | what << 3 | sti)); return;
        case 15: put(0xDD); put((uint8_t)(0xD0 | (below(2) << 3) | sti)); return;
        case 16: put(0xD9); put(ANY(0xE0, 0xE1, 0xE8, 0xEE)); return;
        case 17:
            if (below(4)) { put(0xD8); put((uint8_t)(0xD0 | (below(2) << 3) | sti)); } else { put(ANY(0xDE, 0xDA)); put(code[code_len - 1] == 0xDE ? 0xD9 : 0xE9); }
            return;
        case 18: put(0xDF); put(0xE0); return;
        default: ABSOLUTE_OPERAND(0xD9, 5, CALM + 192u + 2u * below(4)); return;
    }
}
static void x87(void)
{
    if (calm_fpu && below(12)) { calm_x87(); return; }
    if (!below(30)) put(0x66);
    if (!below(40)) put(0x26);
    if (!below(40)) { put(0x9B); return; }
    if (!below(30)) { put(0xD9); modrm(5, true); return; }                     /* FLDCW */
    if (!below(3)) {                                                    /* what is frequent */
        switch (below(6)) {
            case 0: put(0xD9); put((uint8_t)(0xC0 | below(16))); return;
            case 1: put(0xD8); modrm(-1, false); return;
            case 2: put(0xDE); put((uint8_t)(0xC0 | below(64))); return;
            case 3: put(0xDB); modrm(ANY(0, 2, 3), true); return;
            case 4: put(0xD9); modrm(ANY(0, 2, 3, 5, 7), true); return;
            default: put(0xDF); put(0xE0); return;
        }
    }
    const uint8_t op = (uint8_t)(0xD8 | below(8));
    const uint32_t from = code_len + 1;
    put(op); modrm(-1, false);
    if (shifts && code[from] >= 0xC0 && (op == 0xDA || op == 0xDB || op == 0xDF)) code[from] = 0xE0;    /* (no #UD, that stores AF) */
    else if (shifts && code[from] >= 0xC0) code[from] &= 0xDF;
}
/* MOV DX, a port of the display, of the AdLib, or beside them; IN or OUT */
static void port(void)
{
    static const uint16_t beside[] = { 0x3BF, 0x3E0, 0x387, 0x38C, 0x3E6, 0x386, 0x13C5 };
    const bool half = rnd() & 1;                /* the rest of EDX stays */
    if (half) put(0x66);
    put(0xBA); put16((uint16_t)(below(3) ? 0x3C0u + below(0x20) : below(2) ? 0x388u + below(4) : beside[below(7)]));
    if (!half) put16(rnd());
    if (!below(4)) put(0x66);
    put((uint8_t)(0xEC | (rnd() & 3)));
}
/* DIV or IDIV by a register that mostly has a quotient */
static void division(void)
{
    const uint8_t r = ANY(1, 3, 5, 6, 7);
    const uint32_t by = !below(12) ? 0xFFFFFFFFu : value32() | 1u;
    const bool sign = rnd() & 1;
    put((uint8_t)(0xB8 | r)); put32(by);
    if (below(3)) { put(0xB8); put32(rnd() >> below(32)); }
    if (sign && below(4)) put(0x99);
    else { put(0xBA); put32(below(3) ? 0 : (sign && by >> 31 ? 0u - by : by) >> (2 + below(20))); }
    put(0xF7); put((uint8_t)(0xF0 | sign << 3 | r));
}
static void instruction(void)
{
    if (with_fpu && (calm_fpu ? below(4) != 0 : !below(3))) { x87(); return; }
    if (!below(100)) { copy_to_screen(); return; }
#ifdef TEST_BLOCKS                                  /* (many of them) */
    if (!below(3)) { block_in_memory(); return; }
#endif
    if (!below(60)) { block_in_memory(); return; }
    if (!below(40)) { rare_instruction(); return; }
    if (!below(40)) { port(); return; }
    if (!below(40)) { division(); return; }
    if (!below(14)) {                           /* transfers through a register or memory */
        const unsigned r = ANY(0, 1, 2, 3, 5, 6, 7);
        const uint32_t at = 0x101000u + below(0x3A000u);
        switch (below(6)) {
            case 0: put((uint8_t)(0xB8 | r)); target(); put(0xFF); put((uint8_t)(0xD0 | r)); return;
            case 1: put((uint8_t)(0xB8 | r)); target(); put(0xFF); put((uint8_t)(0xE0 | r)); return;
            case 2: case 3: put(0xC7); put(0x05); put32(at); target();
                put(0xFF); put(rnd() & 1 ? 0x15 : 0x25); put32(at); return;
            case 4: put(0x68); target(); put(0xC2); put16(below(100) * 4); return;
            default: put(0x68); target(); put(0xC3); return;
        }
    }
    if (RUNS > 1 && !below(16) && n_soft_writes + 2u <= 16) {   /* by a register, and a trace begins between that and the store */
        const unsigned to = ANY(0, 1, 2, 3, 6, 7), via = to < 4u ? (to + 1u + below(3)) & 3u : below(4), d = below(2) ? 0 : 1u + below(100);
        for (unsigned k = 1u + below(2); k; --k) {          /* another one, by the flags */
            put((uint8_t)(0xB8 | to));
            soft_write_place[n_soft_writes] = false;
            soft_less[n_soft_writes] = d;
            soft_writes[n_soft_writes++] = code_len;
            put32(0);
            if (k > 1u) { put((uint8_t)(0x70 | below(16))); put(5); }
        }
        put((uint8_t)(0xB8 | via)); put32(code_ip + code_len + 6u);
        put(0xFF); put((uint8_t)(0xE0 | via));
        put(0x89); put((uint8_t)((d ? 0x40 : 0) | below(8) << 3 | to));
        if (d) put((uint8_t)d);
        return;
    }
    if (RUNS > 1 && !below(12) && n_soft_writes < 16) {
        soft_less[n_soft_writes] = 0;
        const bool address = soft_write_place[n_soft_writes] = rnd() & 1;
        if (address) { put(0xC7); put(0x05); soft_writes[n_soft_writes++] = code_len; put32(0); put32(place()); }
        else { put(0x89); put((uint8_t)(0x05 | below(8) << 3)); soft_writes[n_soft_writes++] = code_len; put32(0); }
        return;
    }
    if (RUNS > 1 && !below(24) && n_same < 8) {
        const uint8_t wide = (uint8_t)(rnd() & 1), half = wide && !below(3);
        if (half) put(0x66);
        put((uint8_t)(0xA0 | wide)); same[n_same] = code_len; put32(0);
        if (half) put(0x66);
        put((uint8_t)(0xA2 | wide)); same_next[n_same] = code_len - same[n_same]; put32(0);
        n_same++;
        return;
    }
    if (!below(3)) {                            /* a good pointer again */
        put((uint8_t)(0xB8 | ANY(0, 1, 2, 3, 5, 6, 7))); soft32(below(4) ? place() : below(0x400), false); return;
    }
    if (!below(9)) put(ANY(0x26, 0x2E, 0x36, 0x3E));
    if (!below(80)) put(ANY(0x64, 0x65, 0xF0));
    const bool w = !below(5);
    if (w) put(0x66);
    for (;;) {
        const uint8_t op = (uint8_t)rnd();
        switch (op) {
            case 0x00: case 0x01: case 0x02: case 0x03: case 0x08: case 0x09: case 0x0A: case 0x0B:
            case 0x10: case 0x11: case 0x12: case 0x13: case 0x18: case 0x19: case 0x1A: case 0x1B:
            case 0x20: case 0x21: case 0x22: case 0x23: case 0x28: case 0x29: case 0x2A: case 0x2B:
            case 0x30: case 0x31: case 0x32: case 0x33: case 0x38: case 0x39: case 0x3A: case 0x3B:
            case 0x84: case 0x85: case 0x86: case 0x87: case 0x88: case 0x89: case 0x8A: case 0x8B:
                put(op);
                if (RUNS > 1 && !below(12)) { put((uint8_t)(0x80 | (rnd() & 0x3B))); soft32(place(), true); return; }
                modrm(-1, false); return;
            case 0x04: case 0x0C: case 0x14: case 0x1C: case 0x24: case 0x2C: case 0x34: case 0x3C: case 0xA8:
            case 0x6A: case 0xB0: case 0xB1: case 0xB2: case 0xB3: case 0xB4: case 0xB5: case 0xB6: case 0xB7:
                put(op); put((uint8_t)rnd()); return;
            case 0x05: case 0x0D: case 0x15: case 0x1D: case 0x25: case 0x2D: case 0x35: case 0x3D: case 0xA9:
            case 0x68: case 0xB8: case 0xB9: case 0xBA: case 0xBB: case 0xBD: case 0xBE: case 0xBF:
                put(op); if (w) put16(value32()); else soft32(value32(), false); return;
            case 0xA0: case 0xA1: case 0xA2: case 0xA3: put(op); soft32(place(), true); return;
            case 0x06: case 0x0E: case 0x16: case 0x1E:
            case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46: case 0x47:
            case 0x48: case 0x49: case 0x4A: case 0x4B: case 0x4C: case 0x4D: case 0x4E: case 0x4F:
            case 0x50: case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57:
            case 0x58: case 0x59: case 0x5A: case 0x5B: case 0x5D: case 0x5E: case 0x5F:
            case 0x60: case 0x61: case 0x90: case 0x91: case 0x92: case 0x93: case 0x95:
            case 0x96: case 0x97: case 0x98: case 0x99: case 0xD7: case 0xF5: case 0xF8:
            case 0xF9: case 0xFA: case 0xFB: case 0xFC: case 0xFD:
                put(op); return;
            case 0xEC: case 0xED: case 0xEE: case 0xEF: put(op); return;
            case 0x1F: case 0x07: case 0x17:    /* POP sreg */
                if (w) continue;
                put(0x6A); put(op == 0x07 && below(2) ? 0x20 : 0x10); put(op); return;
            case 0x9C: if (shifts || w) continue; put(op); return;
            case 0x9D: if (shifts || w) continue; put(0x68); put32(rnd() & 0x0ED5u); put(op); return;
            case 0x9E: case 0x9F: if (shifts) continue; put(op); return;
            case 0x69: put(op); modrm(-1, false); if (w) put16(value32()); else put32(value32()); return;
            case 0x6B: case 0x80: case 0x83: put(op); modrm(-1, false); put((uint8_t)rnd()); return;
            case 0x81: put(op); modrm(-1, false); if (w) put16(value32()); else soft32(value32(), false); return;
            case 0x8C: put(op); modrm((int)below(4), false); return;
            case 0x8D: put(op); modrm(-1, true); return;
            case 0x8F: put(op); modrm(0, false); return;
            case 0xA4: case 0xA5: case 0xA6: case 0xA7: case 0xAA: case 0xAB: case 0xAC: case 0xAD: case 0xAE: case 0xAF:
                if (w) { code_len--; }
                if (below(4)) {
                    const uint32_t to = place();
                    put(0xBF); put32(to);
                    put(0xBE); put32(below(3) ? place() : to + below(17) - 8u);
                }
                if (below(2)) {
                    put(0xB9); put32(below(3) ? below(24) : below(1500));
                    if (w && rnd() & 1) { put(0x66); put(rnd() & 1 ? 0xF2 : 0xF3); }
                    else { put(rnd() & 1 ? 0xF2 : 0xF3); if (w) put(0x66); }
                } else if (w) {
                    put(0x66);
                }
                put(op); return;
            case 0xC0: case 0xC1:
                if (!shifts) continue;
                put(op); modrm(-1, false); put((uint8_t)(rnd() & 0x3F)); return;
            case 0xD0: case 0xD1: case 0xD2: case 0xD3:
                if (!shifts) continue;
                put(op); modrm(-1, false); return;
            case 0xC6: put(op); modrm(0, false); put((uint8_t)rnd()); return;
            case 0xC7: put(op); modrm(0, false); if (w) put16(value32()); else soft32(value32(), false); return;
            case 0xC8: if (w) continue; put(op); put16(below(200)); put((uint8_t)(below(3) ? 0 : below(4))); return;
            case 0xC9: if (w) continue; put(0x89); put(0xE5); put(op); return;
            case 0xF6: case 0xF7: {
                const int f = (int)below(8);
                if (f >= 6 && shifts) continue;     /* #DE stores the flags */
                if (f == 4 && !shifts) continue;    /* MUL: AF too */
                if (f >= 6 && op == 0xF7 && !w && below(3)) {     /* a quotient that fits */
                    if (f == 7 && rnd() & 1) put(0x99);
                    else { put(0xBA); put32(value32() >> below(32)); }
                }
                put(op); modrm(f, false);
                if (f < 2) { put((uint8_t)rnd()); if (op & 1) { put((uint8_t)rnd()); if (!w) put16(rnd()); } }
                return;
            }
            case 0xFE: put(op); modrm((int)below(2), false); return;
            case 0xFF: put(op); modrm(ANY(0, 1, 6), false); return;
            case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75: case 0x76: case 0x77:
            case 0x78: case 0x79: case 0x7A: case 0x7B: case 0x7C: case 0x7D: case 0x7E: case 0x7F:
            case 0xE0: case 0xE1: case 0xE2: case 0xE3: case 0xEB:
                if (w) continue;
                put(op); jump_field(1); return;
            case 0xE8: case 0xE9: if (w) continue; put(op); jump_field(4); return;
            case 0x0F: {
                const uint8_t second = (uint8_t)(0x80 | (rnd() & 0x3F));
                if (second < 0x90) {
                    if (w) continue;
                    put(op); put(second); jump_field(4); return;
                }
                if (second < 0xA0) { put(op); put(second); modrm(0, false); return; }
                switch (second) {
                    case 0xA4: case 0xAC: if (!shifts) continue; put(op); put(second); modrm(-1, false); put((uint8_t)rnd()); return;
                    case 0xA5: case 0xAD: if (!shifts) continue;
                    case 0xAF: case 0xB6: case 0xB7: case 0xBE: case 0xBF: case 0xA3: case 0xAB: case 0xB3: case 0xBB: case 0xBC: case 0xBD:
                        put(op); put(second); modrm(-1, false); return;
                    case 0xBA: put(op); put(second); modrm((int)(4 + below(4)), false); put((uint8_t)rnd()); return;
                    case 0xA0: case 0xA8: if (w) continue; put(op); put(second); return;
                    default: continue;
                }
            }
            case 0xE4: case 0xE5: case 0xE6: case 0xE7: put(op); put((uint8_t)rnd()); return;
            case 0xCD: if (shifts || w) continue; put(op); put((uint8_t)rnd()); return;
            case 0xF4: if (below(20)) continue; put(op); return;
            default: continue;
        }
    }
}

#if FAST16_JIT
/* A loop as functions that draw have them: pointers that stay, or whose low
 * byte is looked up, or that go on; stores to the VGA; loads between DEC and
 * JNZ */
static void begin(void) { starts[n_insns++] = code_len; }
static void near_address(int field, unsigned base)      /* [base + disp8] */
{
    const uint8_t d = below(3) ? (uint8_t)rnd() : 0;
    put((uint8_t)((d || base == 5 ? 0x40 : 0) | field << 3 | base));
    if (d || base == 5) put(d);
}
static void loop_load(const uint8_t *pointer, const uint8_t *value)
{
    const unsigned base = pointer[below(4)], to = value[below(3)], index = value[below(3)];
    begin();
    switch (below(6)) {
        case 0: put(0x8A); put((uint8_t)(0x04 | below(8) << 3)); put((uint8_t)((base == 5 ? 3 : base) | index << 3)); return;
        case 1: put(0x0F); put(ANY(0xB6, 0xB7, 0xBE, 0xBF)); near_address((int)to, base); return;
        case 2: put(0x8B); near_address((int)to, base); return;
        case 3: put(0x66); put(0x8B); near_address((int)to, base); return;
        default: put(0x8A); near_address((int)below(8), base); return;
    }
}
/* A port or a division; the results go to memory, the registers stay */
static void loop_helper(uint32_t counter)
{
    const uint32_t to = 0x13B100u + 8u * below(16);
    for (uint8_t r = 0; r < 3; ++r) { begin(); put(0x50 + r); }
    begin(); put(0xA1); put32(counter);
    begin(); put(0x69); put(0xC0); put32(rnd() | 1u);
    begin();
    if (rnd() & 1) port();
    else {
        const uint32_t by = !below(8) ? 1u : rnd() >> below(31) | 1u;
        const bool sign = rnd() & 1;
        put(0xB9); put32(sign && rnd() & 1 ? 0u - by : by);
        begin();
        if (sign && rnd() & 1) put(0x99);
        else { put(0xBA); put32((sign && rnd() & 1 ? ~0u : 0u) ^ (below(3) ? by >> (2 + below(20)) : 0u)); }
        begin(); put(0xF7); put((uint8_t)(0xF1 | sign << 3));
    }
    begin(); put(0xA3); put32(to);
    begin(); put(0x89); put(0x15); put32(to + 4u);
    for (uint8_t r = 3; r--;) { begin(); put(0x58 + r); }
}
/* Tables by a register whose bytes change: small_number(). It may be no small one, or become that. */
static void table_reads(unsigned g)
{
    const uint32_t table = below(4) ? 0x100000u + below(0x2C000u) : 0x1000u + below(LOW - 0x2000u);
    if (!below(6)) { begin(); put(0x81); put((uint8_t)(0xE0 | g)); put32(0xFFFFu); }
    for (unsigned n = 2 + below(4); n--;) {
        if (below(4)) { begin(); put(0x8A); put((uint8_t)(0xC0 | (g | below(2) << 2) << 3 | below(8))); }
        begin();
        switch (below(8)) {
            case 0: put(0x0F); put(ANY(0xB6, 0xB7, 0xBE, 0xBF)); put((uint8_t)(0x80 | ((g + 1u) & 3u) << 3 | g)); break;
            case 1: put(0x8B); put((uint8_t)(0x80 | ((g + 2u) & 3u) << 3 | g)); break;
            case 2: put(0x88); put((uint8_t)(0x80 | below(8) << 3 | g)); break;
            default: put(0x8A); put((uint8_t)(0x80 | below(8) << 3 | g)); break;
        }
        put32(table);
    }
    if (!below(5)) { begin(); put(0x81); put((uint8_t)(0xC0 | g)); put32(0x1000u << below(5)); }
}
/* A step of two halves by a carry, as inner loops go through textures: ADD,
 * loads, SBB r, r or ADC, a table by that borrow */
static void carry_steps(unsigned p, unsigned v, unsigned w, unsigned c)
{
    const uint32_t table = below(4) ? 0x100000u + below(0x2C000u) : 0x1000u + below(LOW - 0x2000u);
    begin(); put(ANY(0x01, 0x01, 0x29, 0x39, 0x03, 0x85)); put((uint8_t)(0xC0 | w << 3 | v));
    for (unsigned n = below(3); n--;) { begin(); put(0x8A); near_address((int)(c < 4u ? c | below(2) << 2 : 0), p); }
    if (below(4)) { begin(); put(ANY(0x19, 0x1B)); put((uint8_t)(0xC0 | c << 3 | c)); }
    if (!below(4)) { begin(); put(0x8B); put((uint8_t)(0x05 | w << 3)); put32(table); }
    if (!below(4)) { begin(); put(ANY(0x01, 0x29)); put((uint8_t)(0xC0 | v << 3 | w)); }
    if (below(3)) {                                     /* ADC, SBB or ADD v, [table + c * 4], or MOV */
        begin(); put(ANY(0x13, 0x13, 0x1B, 0x03, 0x8B)); put((uint8_t)(0x04 | v << 3)); put((uint8_t)(below(4) << 6 | c << 3 | 5)); put32(table + below(12));
    }
    if (!below(3)) { begin(); put(ANY(0x13, 0x1B)); put((uint8_t)(0x05 | w << 3)); put32(table + 4u * below(4)); }
    if (!below(3)) { begin(); put(ANY(0x11, 0x19)); put((uint8_t)(0xC0 | v << 3 | w)); }
    if (!below(4)) { begin(); put(ANY(0x40, 0x48) | c); }
}
static void a_frame(void)               /* PUSH EBP; MOV EBP, ESP; ... LEAVE */
{
    begin(); put(0x55);
    begin(); put(0x89); put(0xE5);
    while (!below(3)) { begin(); put((uint8_t)(0x50 | below(8))); }
    begin(); put(0xC9);
}
/* Loads between an instruction that sets flags and one that reads them, by a
 * pointer that goes from page to page */
static void flags_across(const uint8_t *pointer, const uint8_t *value)
{
    const unsigned p = pointer[below(4)], v = value[below(3)], w = value[below(3)];
    if (below(4)) { begin(); put(0x81); put((uint8_t)(0xC0 | p)); put32(0x40u << below(8)); }
    begin(); put((uint8_t)(below(8) << 3 | (below(2) ? 1 : 3))); put((uint8_t)(0xC0 | v << 3 | w));
    for (unsigned n = 1 + below(2); n--;) {
        begin();
        if (below(2)) put(0x8B); else { put(0x0F); put(ANY(0xB6, 0xB7, 0xBE, 0xBF)); }
        near_address(value[below(3)], n ? pointer[below(4)] : p);
    }
    switch (below(3)) {
        case 0: begin(); put(0x0F); put((uint8_t)(0x90 | below(16))); put((uint8_t)(0xC0 | below(4))); break;
        case 1: begin(); put(ANY(0x11, 0x19)); put((uint8_t)(0xC0 | v << 3 | w)); break;
        default: begin(); put((uint8_t)(0x70 | below(16))); put(1); begin(); put((uint8_t)(0x40 | v)); break;
    }
}
/* Constants that are patched, in a loop: by a program before it, or by the
 * loop itself, each turn, in all the ways there are */
static void loop_constant(unsigned v)
{
    begin();
    switch (below(4)) {
        case 0: put(0x81); put((uint8_t)(0xC0 | below(8) << 3 | v)); break;
        case 1: put((uint8_t)(0xB8 | v)); break;
        case 2: put(0x69); put((uint8_t)(0xC0 | v << 3 | v)); break;
        default: put(0x8D); put((uint8_t)(0x80 | v << 3 | v)); break;
    }
    if (n_soft < 64) { soft_place[n_soft] = false; soft_at[n_soft++] = code_len; }
    put32(rnd());
}
static void loop_patch(unsigned v, unsigned w)
{
    if (n_soft_writes >= 16) return;
    const unsigned way = below(5);
    const uint32_t pointer = 0x13B1C0u + 4u * below(8);
    if (way == 4) { begin(); put(0xC7); put(0x05); put32(pointer); }    /* by a pointer in memory: a slow store */
    else if (way == 3) { begin(); put(0x57); begin(); put(0xBF); }           /* by STOSD: a helper */
    else if (way == 2) { begin(); put((uint8_t)(0xB8 | v)); }           /* by a register */
    else { begin(); put(0x89); put((uint8_t)(0x05 | w << 3)); }
    soft_write_place[n_soft_writes] = false;
    soft_less[n_soft_writes] = 0;
    soft_writes[n_soft_writes++] = code_len;
    put32(0);
    if (way == 3) { begin(); put(0xAB); begin(); put(0x5F); return; }
    if (way == 4) { begin(); put(0x8B); put((uint8_t)(0x05 | v << 3)); put32(pointer); }
    if (way == 4 && below(3)) { begin(); put(0x89); put((uint8_t)(0x04 | w << 3)); put((uint8_t)(0x05 | v << 3)); put32(0); }  /* [v * 1]: no trace knows it */
    else if (way >= 2) { begin(); put(0x89); if (v == 5) { put((uint8_t)(0x45 | w << 3)); put(0); } else put((uint8_t)(w << 3 | v)); }
}
static void a_loop(bool constants)
{
    uint8_t seven[7] = { 0, 1, 2, 3, 5, 6, 7 };           /* four pointers, three values */
    for (unsigned k = 0; k < 7; ++k) { const unsigned j = below(7); const uint8_t x = seven[k]; seven[k] = seven[j]; seven[j] = x; }
    const uint8_t *const pointer = seven, *const value = seven + 4;
    const uint32_t counter = 0x13B000u + 4u * below(64);
    begin(); put(0xC7); put(0x05); put32(counter); put32(constants ? 60 + below(240) : 2 + below(90));
    for (unsigned k = 0; k < 7; ++k) {
        begin();
        put((uint8_t)(0xB8 | seven[k]));
        put32(k >= 4 ? below(0x400) : below(3) ? place() : DEVICE_AT + below(below(4) ? 0xF000u : 0x10000u));
    }
    const unsigned head = code_len, patched = constants ? 2 : below(4);
    for (unsigned n = 1 + below(constants ? 5 : 10); n--;) {
        const unsigned p = pointer[below(4)], v = value[below(3)], w = value[below(3)];
        const bool half = !below(4);
        if (constants && below(4)) {                /* short: one trace */
            if (below(3)) loop_constant(v); else loop_patch(v, w);
            continue;
        }
        if (!below(3)) { loop_load(pointer, value); continue; }
        if (!below(8)) { loop_helper(counter); continue; }
        if (!below(8)) { const unsigned c = value[below(3)]; carry_steps(p, v, w, c); continue; }
        if (!below(16)) { a_frame(); continue; }
        if (!below(8)) { flags_across(pointer, value); continue; }
        if (patched) {
            if (!below(3)) { loop_constant(v); continue; }
            if (patched > 1u && !below(5)) { loop_patch(v, w); continue; }
        }
        if (tables ? below(4) : !below(12)) { table_reads(value[n % 3u] < 4 ? value[n % 3u] : below(4)); continue; }
        begin();
        switch (below(14)) {
            case 0: put(0x88); near_address((int)below(8), p); break;
            case 1: case 2: if (half) put(0x66); put(0x89); near_address((int)v, p); break;
            case 3: put(ANY(0xC6)); near_address(0, p); put((uint8_t)rnd()); break;
            case 4: if (half) put(0x66); put(0xC7); near_address(0, p); if (half) put16(rnd()); else put32(rnd()); break;
            case 5: case 6: put(0x83); put((uint8_t)(0xC0 | p)); put(ANY(1, 2, 4, 0x50, 0x7F, 0xFF, 0xB0)); break;
            case 7: put(0x81); put((uint8_t)(0xC0 | p)); put32(ANY(0xA0, 0x40) << below(4)); break;
            case 8: put((uint8_t)(0x40 | below(2) << 3 | (below(2) ? p : v))); break;
            case 9: put(0x81); put((uint8_t)(0xE0 | v)); put32(below(4) ? (uint32_t)ANY(0x7F, 0xFF, 0x3F) << below(2) * 4 : ~0u << ANY(0, 1, 8, 16, 20, 31)); break;
            case 10: put(0x8A); put((uint8_t)(0xC0 | rnd())); break;
            case 11: put((uint8_t)(below(8) << 3 | 3)); put((uint8_t)(0xC0 | v << 3 | w)); break;
            case 12: put((uint8_t)(below(8) << 3 | (below(2) ? 1 : 3))); near_address((int)v, p); break;
            default: put((uint8_t)(0x50 | p)); begin(); put((uint8_t)(0x58 | v)); break;
        }
    }
    if (!below(4)) {                                    /* DEC leaves the carry of the last one for the way out */
        const unsigned p = pointer[below(4)], c = value[0], v = value[1], w = value[2];
        begin(); put(0x39); put((uint8_t)(0xC0 | v << 3 | w));
        if (below(2)) { begin(); put(0x19); put((uint8_t)(0xC0 | c << 3 | c)); }
        begin(); put(ANY(0x13, 0x1B)); if (below(3)) near_address((int)v, p); else { put((uint8_t)(0x05 | v << 3)); put32(0x100000u + below(0x2C000u)); }
        if (below(2)) { begin(); put((uint8_t)(0x48 | c)); }
    }
    begin(); put(0xFF); put(0x0D); put32(counter);
    for (unsigned n = below(4); n--;) loop_load(pointer, value);
    begin(); put(0x0F); put(0x85); put32(head - (code_len + 4u));
}
#endif

static unsigned long fast_ran, slow_ran;
struct state { uint32_t gpr[8]; uint32_t flags, ip; uint16_t seg[6]; uint32_t base[6]; uint32_t hash, fault_at, ring; uint8_t x87[256]; };
static CPU *cpu;
static uint8_t *before, *after;
static uint32_t cr0_bits;

static size_t fpu_bytes;
static void set(const struct state *t)
{
    x86_flags.value = 2;
    set_cr0(cr0 & ~(CR0_PG | 0xCu));
    cr2 = 0;
    cr3 = DIRECTORY;
    set_cr0(cr0 | CR0_PE | (paging ? CR0_PG : 0) | cr0_bits);   /* (a triple fault or V86 mode before) */
    gdtr.base = TABLES; gdtr.limit = 0x57;
    tr_selector = 0x50;
    tr = (table_register_t){ TABLES + 0x1800, 0x67 };
    idtr.base = TABLES + 0x800; idtr.limit = 0x7FF;
    a20_enabled = 1;
    cpu->intr = false;
    memcpy(cpu->gprx, t->gpr, sizeof(t->gpr));
    x86_flags.value = t->flags;
    flags_op = 0;
    XRIP_IP = t->ip;
    cpl = level;
    segregs[regcs] = t->seg[regcs];
    segment_base[regcs] = paged ? base : 0;
    set_code32(1);
    for (int k = 0; k < 6; ++k)
        if (k != regcs) load_segment_protected((uint8_t)k, t->seg[k]);
    memcpy(cpu->fpu, t->x87, fpu_bytes);
    cpu->i286_irq_shadow = cpu->native_done = false;
    pending_trap = halted = false;
    bus_hash = last_read = 0;
}
static void get(struct state *t)
{
    memcpy(t->gpr, cpu->gprx, sizeof(t->gpr));
    t->flags = flags_now()->value;
    t->ip = XRIP_IP;
    memcpy(t->seg, segregs, sizeof(segregs));
    memcpy(t->base, segment_base, sizeof(t->base));
    t->hash = bus_hash;
    t->fault_at = cr2;
    t->ring = cpl;
    memcpy(t->x87, cpu->fpu, fpu_bytes);
    uint8_t *const st = t->x87 + (FPU_F + 32 + 7) / 8 * 8, *const raw = st + 64, *const tags = raw + 96;      /* struct FPU */
    for (unsigned k = 0; k < 8; ++k) {
        memset(raw + 12 * k + 10, 0, 2);            /* padding */
        if (!(tags[1] >> k & 1)) memset(st + 8 * k, 0, 8);      /* only a copy of raw */
    }
    tags[0] = 0;
}
static void show(const char *name, const struct state *t)
{
    printf("%s:", name);
    for (int k = 0; k < 8; ++k) printf(" %08x", t->gpr[k]);
    printf(" fl %05x ip %08x bus %08x", t->flags, t->ip, t->hash);
    if (t->fault_at) printf(" cr2 %08x", t->fault_at);
    if (t->ring) printf(" cpl %u", t->ring);
    if (t->seg[regss] != 0x10) printf(" ss %02x (%x)", t->seg[regss], t->base[regss]);
    if (t->seg[reges] != 0x10) printf(" es %02x (%x)", t->seg[reges], t->base[reges]);
    printf("\n");
    if (!with_fpu) return;
    const uint32_t *const f = (const uint32_t *)t->x87;
    printf("       cw %04x sw %04x top %x wide %02x mode %x:", *(uint16_t *)(t->x87 + FPU_CW), *(uint16_t *)(t->x87 + FPU_SW),
           t->x87[FPU_TOP], t->x87[FPU_WIDE], f[FPU_MODE / 4]);
    for (int k = 0; k < 8; ++k) printf(" %08x", f[FPU_F / 4 + k]);
    for (unsigned k = 0; k < 8; ++k)                /* (struct FPU: st, rawst) */
        if (t->x87[FPU_WIDE] >> k & 1) printf(" %u: %08x%08x", k, f[(FPU_F + 39) / 8 * 2 + 1 + 2 * k], f[(FPU_F + 39) / 8 * 2 + 2 * k]);
    printf("\n");
}
static void show_code(uint32_t ip)
{
    for (unsigned k = 0; k <= n_insns; ++k) {
        printf("  %06x:", ip + starts[k]);
        for (unsigned i = starts[k]; i < (k < n_insns ? starts[k + 1] : code_len); ++i) printf(" %02x", code[i]);
        printf("\n");
    }
}
static unsigned halted_by;
static bool stray;              /* it left its code: not compared */
static void run(bool fast, unsigned steps, uint32_t from)
{
    void *context[5];
    fault_point = context;
    if (__builtin_setjmp(context)) { if (!fast) halted_by = fault_vector; deliver_fault(); }
    while (!halted && steps--) {
        if (fast) run_guest(1 + below(200));
        else {
            run_instructions(1);
            if (XRIP_IP - from > code_len && XRIP_IP - (TABLES + 0x1000) > 1) { stray = true; return; }
        }
        answer();
    }
}

static void other_stack(struct state *t)            /* another stack segment */
{
    static const uint8_t selector[] = { 0x18, 0x18, 0x20, 0x20, 0x28, 0x30 };
    t->seg[regss] = selector[below(6)];
    t->gpr[4] = below(8) ? 0x800u + below(0x800u) * 4u : below(2) ? below(0x40u) : 0xFFC0u + below(0x40u);
    if (!below(8) && t->seg[regss] != 0x20) t->gpr[4] |= rnd() << 16;
    else if (t->seg[regss] == 0x20) t->gpr[4] += 0x4000u;
}
static int program(uint32_t seed)
{
    now = seed;
    rng = seed * 2654435761u + 1u;
    for (int k = 0; k < 4; ++k) rnd();
    shifts = rnd() & 1;
    struct state t, x, f;
    memset(&t, 0, sizeof(t)); memset(&x, 0, sizeof(x)); memset(&f, 0, sizeof(f));
    for (int k = 0; k < 8; ++k) t.gpr[k] = below(4) ? place() : value32();
    t.gpr[4] = below(8) ? 0x120000u + (rnd() & 0xFFFC) : 0x20000u + below(0x10000u);
    t.flags = (rnd() & 0x0CD5u) | 0x0202u;
    paged = getenv("PAGED") ? atoi(getenv("PAGED")) : seed >> 6 & 1;
    paging = false;
    base = level = 0;
    for (int k = 0; k < 6; ++k) t.seg[k] = k == regcs ? 8 : 0x10;
    if (!paged && !below(3)) {
        other_stack(&t);
        if (rnd() & 1) t.gpr[5] = t.gpr[4] + below(0x100u);
    }
    if (!paged && !below(4)) t.seg[reges] = (uint16_t)ANY(0x18, 0x20, 0x28, 0x30);      /* what an interrupt handler gets */
    t.ip = below(8) ? 0x102000u + below(0x30000u) : 0x2000u + below(0x30000u);

#if FAST16_JIT
    tables = !below(6);
#endif
    if (paged) {
        address_space(t.ip);
        for (int k = 0; k < 6; ++k) t.seg[k] = (k == regcs ? 0x38 : 0x40) | level;
        if (!below(4)) t.seg[reges] = 0x48 | level;
        if (level && below(4)) t.flags |= 0x3000u;  /* IOPL */
        if (!below(6)) t.gpr[4] = (t.gpr[4] & ~0xFFFu) + 4u * below(8);
    }
    with_fpu = below(3) != 0;
    calm_fpu = with_fpu && below(2);
    cr0_bits = below(20) ? 0 : ANY(4, 8);
    memset(t.x87, 0, sizeof(t.x87));
    if (with_fpu) {                                 /* as setcw() */
        uint32_t *const f = (uint32_t *)t.x87;
        const uint32_t cw = 0x7Fu | (calm_fpu ? 3u * !below(3) : below(5) ? 0 : 1u + below(3)) << 8 | below(4) << 10;
        *(uint16_t *)(t.x87 + FPU_CW) = (uint16_t)cw;
        t.x87[FPU_WIDE + 1] = cw >> 8 & 3u;
        f[FPU_MODE / 4] = (cw >> 10 & 1u) << 23 | (cw >> 11 & 1u) << 22 | (cw & 0x300u ? 0 : FPU_INEXACT);
        t.x87[FPU_TOP] = below(8);
        t.x87[FPU_TOP + 1] = cw >> 10 & 3u;
        for (int k = 0; k < 8; ++k) {
            const float v = (float)((int32_t)rnd() >> below(31)) / (float)(1u << below(20));
            memcpy(&f[FPU_F / 4 + k], &v, 4);
            if (!calm_fpu && !below(24)) f[FPU_F / 4 + k] = below(3) ? rnd() : below(2) ? 0x80000000u : 0x7F800000u;
        }
    }

    for (int k = 0; k < 8; ++k)                     /* next to the code */
        if (!below(24)) t.gpr[k] = below(2) ? t.ip - 4u - below(0x80u) : t.ip + 0x80u + below(0x200u);

    code_ip = t.ip;
    code_len = n_jumps = n_insns = n_soft = n_soft_writes = n_same = 0;
    memset(soft, 0, sizeof(soft));
    const unsigned count = 1 + below(24);
#if FAST16_JIT
    starts[n_insns++] = 0;                          /* a jump: the head of a trace */
    put(0xEB); put(0);
    const bool constants = !below(3);
    loop_soft = loop_writes = 0;
    if (tables || !below(2)) a_loop(constants);
    if (constants) { loop_soft = n_soft; loop_writes = n_soft_writes; }      /* these are for those */
#endif
    while (n_insns < count) {
        starts[n_insns] = code_len;
        instruction();
        n_insns++;
    }
    starts[n_insns] = code_len;
#if FAST16_JIT
    /* DEC BYTE [counter]; JNZ the first instruction: the paths change */
    const unsigned times = below(4) ? 2 + below(8) : 1;
    put(0xFE); put(0x0D); put32(t.ip + code_len + 11);
    put(0x0F); put(0x85); put32(2u - (code_len + 4u));
#endif
    put(0xF4);
    for (unsigned k = 0; k < n_same; ++k) {
        const uint32_t to = t.ip + below(code_len - 3u);
        memcpy(code + same[k], &to, 4);
        memcpy(code + same[k] + same_next[k], &to, 4);
    }
    for (unsigned k = 0; k < n_soft_writes; ++k) {
        const unsigned s = k < loop_writes && loop_soft ? below(loop_soft) : n_soft ? below(n_soft) : 0;
        const bool fits = n_soft && (soft_write_place[k] || !soft_place[s]);
        const uint32_t at = fits ? soft_at[s] : code_len + 4u + 4u * k, to = t.ip + at - soft_less[k];
        memcpy(code + soft_writes[k], &to, 4);
        if (fits) memset(soft + at, 1, 4);
    }
    for (unsigned k = 0; k < n_jumps; ++k) {        /* forward, to an instruction */
        const struct jump *j = &jumps[k];
        const unsigned to = starts[j->insn + 1 + below(n_insns - j->insn)];
        uint32_t d = to - (j->at + (j->size == 1 ? 1 : 4));
        if (j->size == 5) d = t.ip + to;
        if (j->size == 1) code[j->at] = d > 127 ? 0 : (uint8_t)d;
        else memcpy(code + j->at, &d, 4);
    }
    uint8_t keep[sizeof(code) + 1];
    peek(t.ip, keep, code_len + 1);
    poke(t.ip, code, code_len);
#if FAST16_JIT
    ram[memory(t.ip + code_len)] = (uint8_t)times;
#endif
    if (calm_fpu) {
        union { float f[106]; uint32_t w[106]; uint16_t h[212]; double d[53]; } data;
        for (unsigned k = 0; k < 32; ++k) data.f[k] = (float)((int32_t)rnd() >> below(24)) / (float)(1u << below(16));
        for (unsigned k = 0; k < 32; k += 1u + below(24)) data.w[k] = (rnd() & 0x807FFFFFu) | (below(2) ? 20u + below(40) : 200u + below(50)) << 23;
        for (unsigned k = 32; k < 48; ++k) data.w[k] = (uint32_t)((int32_t)rnd() >> (4u + below(20)));
        for (unsigned k = 96; k < 104; ++k) data.h[k] = (uint16_t)(0x7Fu | (below(3) ? 0 : 0x300u) | (below(3) ? 0 : below(4)) << 10);
        for (unsigned k = 25; k < 33; ++k) {
            data.d[k] = below(8) ? data.f[k - 25u] : (double)data.f[k - 25u] * 1.1;
            if (!below(24)) data.h[4u * k + 3u] = below(2) ? 0x8000u : (uint16_t)rnd();
            if (!below(24)) data.w[2u * k] = below(2) ? 0 : rnd();
        }
        for (unsigned k = 0; k < 8; ++k) {          /* (long double is a double here) */
            uint16_t *const h = &data.h[132u + 8u * k];
            uint32_t bits;
            memcpy(&bits, &data.f[8u + k], 4);
            const uint32_t e = bits >> 23 & 255u, top = e ? 0x80000000u | bits << 8 : 0u;
            h[0] = h[1] = 0;
            if (!below(10)) h[1] = (uint16_t)rnd();
            h[2] = (uint16_t)top | (below(16) ? 0 : 0x10u); h[3] = (uint16_t)(top >> 16);
            h[4] = (uint16_t)((bits >> 31) << 15 | (e ? e + 16256u : 0u));
            if (!below(24)) h[4] = (uint16_t)rnd();
            h[5] = h[6] = h[7] = 0;
        }
        for (unsigned k = 0; k < 4; ++k) {
            const int64_t v = below(4) ? (int32_t)data.w[32u + k] : (int64_t)rnd() * (int32_t)rnd();
            memcpy(&data.w[98u + 2u * k], &v, 8);
        }
        poke(CALM, (const uint8_t *)&data, sizeof(data));
    }
    memcpy(before, ram, RAM_SIZE);
    if (getenv("SHOW")) { show("start ", &t); show_code(t.ip); }
    const struct state t0 = t;
    vga_direct.base = rnd() & 1 ? planes : NULL;
    vga_direct.shift = rnd() & 2;
    vga_direct.linear = vga_direct.shift || !vga_direct.base ? 0 : (uintptr_t)planes - 0xA0000u;
    vga_direct.planar = vga_direct.shift && vga_direct.base ? (uintptr_t)planes - 0x280000u : 0;
    const uint32_t mix = seed * 2654435769u;
    vga_direct.reads = vga_direct.shift && mix >> 28 & 3u ? (uintptr_t)planes - 0x280000u : 0;
    vga_direct.latch = &latch;
    vga_direct.read_shift = (uint8_t)(mix >> 30) * 8u;
    latch = mix;
    bool written = true, ended = true;
    int bad = 0;
#if FAST16_JIT
    if (!below(64)) jit32_flush();      /* (else the traces of other programs stay in the arena) */
#if VGA_LENDS
    const uint32_t other = seed * 2246822519u;
    if (!(other >> 26)) {               /* another room for the traces */
        static const uint32_t rooms[] = { 0, 0x1000, JIT32_BIG, JIT32_BIG + 0x1400, VGA_LENT_BYTES, 0xF000, VGA_LENT_BYTES, JIT32_BIG };
        vga_lend_room = rooms[other >> 20 & 7u];
    }
    stub_timer.timerawl += 1u << 21;    /* (longer than ROOM_WAIT_MAX) */
    vga_lent_look = true;
#endif
#endif
    for (unsigned r = 0; r < RUNS && ended && !bad; ++r) {
    t = t0;
    if (r & 1) {
        for (int k = 0; k < 8; ++k) if (k != 4) t.gpr[k] = below(4) ? place() : value32();
        t.flags = (rnd() & 0x0CD5u) | 0x0202u;
    }
    if (!paged && r % 4u == 2u && !(mix >> 22 & 3u)) other_stack(&t);     /* the traces are for that of t0 */

    set(&t);
    stray = false;
    halted_by = 0;
    n_planes = 0;
    const uint32_t latch0 = latch;
    with_xrip = true;
    run(false, 20000, t.ip);
    with_xrip = false;
    for (unsigned k = 0; k < n_planes; ++k) expected[k] = PLANES(planes_at[k])[planes_at[k]];
    /* what was there: it may be read */
    for (unsigned k = n_planes; k--;) PLANES(planes_at[k])[planes_at[k]] = were[k];
    const uint32_t latch_expected = latch;
    latch = latch0;
    /* A program that changed its own code is not compared (fast16_test.c). */
    static uint8_t there[sizeof(code)];
    peek(t.ip, there, code_len);
    ended = halted && !stray && n_planes < sizeof(were) && same_code(there) && !(shifts && halted_by);    /* (that stored AF) */
    get(&x);
    memcpy(after, ram, RAM_SIZE);
    memcpy(ram, before, RAM_SIZE);
    if (ended) {
#if FAST16_JIT
        if (written) for (unsigned k = 0; k < code_len; ++k) jit32_note_write(memory(t.ip + k), 1);
#endif
        set(&t);
        const unsigned long r0 = retired, f0 = fast16_retired;
#if F32_PAST_PAGES                                  /* some memory is past the cache; or fast32p finds some */
        if (paging && below(4)) {
            static const uint8_t parts[3][2] = { { 0, 0x4F }, { 0x50, 0x9F }, { 0x100 - 0xA0, 0x140 - 0xA0 } };  /* (no VGA) */
            const unsigned n = 1u + below(2), first = below(4u - n);
            for (unsigned k = 0; k < n; ++k) {
                const uint8_t *const p = parts[first + k];
                const uint32_t from = p[0] + below(p[1] - p[0]), most = p[1] - from, other = first + k == 2u ? 0xA0u : 0u;
                const uint32_t many = 1u + below(below(2) && most > 4u ? 4u : most);
                past_range[k].lo = (from + other) << 12;
                past_range[k].hi = (from + other + many) << 12;
            }
            if (past_touched) past_settle();
            past_end();
            if (below(2)) near_leaves();
            else {                                  /* and a run is in SRAM, where none of them is */
                near_leaves();
                for (unsigned i = 8u; i; --i) {
                    const uint32_t many = 1u + below(16), lo = below(3) ? 1u + below(0x9Fu - many) : 0x100u + below(0x40u - many), hi = lo + many;
                    bool may = true;
                    for (unsigned k = 0; k < n; ++k) may = may && (hi < past_range[k].lo >> 12 || lo > past_range[k].hi >> 12);
                    if (!may) continue;
                    near_run.lo = lo << 12;
                    near_run.hi = hi << 12;
                    near_run.by = 0x20040000u - ((uint32_t)(uintptr_t)fast_memory + near_run.lo);
                    near_given++;
                    break;
                }
            }
            past_begun += past_begin(n);
        }
#endif
        run(true, 5000, t.ip);
        fast_ran += fast16_retired - f0;
        slow_ran += retired - r0 - (fast16_retired - f0);
        get(&f);
        peek(t.ip, there, code_len);
        written = memcmp(there, code, code_len) != 0;
        if (paging)                                 /* the accessed and dirty bits come early */
            for (uint32_t *p = (uint32_t *)(ram + DIRECTORY), *q = (uint32_t *)(after + DIRECTORY), *const end = p + 0x2000; p != end; ++p, ++q) {
                if (*q & ~*p & 0x60u) { printf("page table: %08x, xrip %08x\n", *p, *q); break; }
                *p = *q;
            }
        uint32_t mask = shifts ? ~0x10u : ~0u;
#if FAST16_JIT
        if (paged && halted_by) {                   /* a trace does not store flags that nothing reads */
            mask &= ~0x8D5u;
            const uint32_t stack = x.base[regss] + x.gpr[4] + (halted_by == 8 || halted_by > 9 ? 12u : 8u);     /* (an error code) */
            for (unsigned k = 0; k < 4; ++k) {
                const uint32_t linear = stack + k;
                if (paging && !(((uint32_t *)(ram + DIRECTORY))[linear >> 22] & 1u)) break;
                const uint32_t at = (paging ? *entry_of(linear) & 0xFFFFF000u : linear & 0xFFFFF000u) | (linear & 0xFFFu);
                if (at >= RAM_SIZE) break;
                const uint8_t keep = (uint8_t)(mask >> 8 * k);
                after[at] &= keep; ram[at] &= keep;
            }
        }
#endif
        x.flags &= mask; f.flags &= mask;
        bool memory = memcmp(after, ram, RAM_SIZE) != 0;
        if (latch != latch_expected) { if (!memory) printf("latch: xrip %08x fast32 %08x\n", latch_expected, latch); memory = true; }
        for (unsigned k = 0; k < n_planes; ++k)
            if (PLANES(planes_at[k])[planes_at[k]] != expected[k]) {
                if (!memory) printf("planes: [%05x] xrip %02x fast32 %02x\n", planes_at[k], expected[k], PLANES(planes_at[k])[planes_at[k]]);
                memory = true;
            }
        if (memcmp(&x, &f, sizeof(x)) || memory || !halted) {
            bad = 1;
            for (unsigned k = 0; k < fpu_bytes; ++k)
                if (x.x87[k] != f.x87[k]) printf("FPU, byte %u: xrip %02x fast32 %02x\n", k, x.x87[k], f.x87[k]);
#if FAST16_JIT
            if (getenv("TRACES")) jit32_dump(getenv("TRACES"));
#endif
            printf("program %u, run %u, differs%s%s\n", seed, r, memory ? " (memory)" : "", halted ? "" : " (no end)");
            show("start ", &t); show("xrip  ", &x); show("fast32", &f);
            if (halted_by) printf("(xrip: exception %u)\n", halted_by);
            show_code(t.ip);
            if (memory)
                for (uint32_t i = 0, n = 0; i < RAM_SIZE && n < 8; ++i)
                    if (after[i] != ram[i]) { printf("  [%06x] xrip %02x fast32 %02x\n", i, after[i], ram[i]); ++n; }
        }
        memcpy(ram, before, RAM_SIZE);
    }
    }
    poke(t.ip, keep, code_len + 1);
    return bad ? -1 : ended;
}

static void crash(int signal, siginfo_t *info, void *context)
{
#if F32_PAST_PAGES
    if (signal == SIGSEGV && past_stand_trap(&((ucontext_t *)context)->uc_mcontext, (uint32_t)(uintptr_t)info->si_addr)) return;
    if (signal == SIGSEGV && past_stand_fault((uint32_t)(uintptr_t)info->si_addr)) {
        if (past_touched && f32p_running) {                         /* C has a way there that does not know of these pages */
            const mcontext_t *const m = &((ucontext_t *)context)->uc_mcontext;
            if (!past_inside++) fprintf(stderr, "program %u: %p from %lx, lr %lx\n", now, info->si_addr, m->arm_pc, m->arm_lr);
        }
        return;
    }
#endif
    const mcontext_t *const m = &((ucontext_t *)context)->uc_mcontext;
    fprintf(stderr, "signal %d, address %p, at %lx, lr %lx\n", signal, info->si_addr, m->arm_pc, m->arm_lr);
#if FAST16_JIT
    if (getenv("TRACES")) jit32_dump(getenv("TRACES"));
#endif
    printf("program %u\n", now); show_code(0);
    panic("crash");
}
#if F32_PAST_CACHE
/* f32_fill() and f32_copy() alone: any address, length and overlap */
static bool block_test(void)
{
    enum { SIZE = 4096 };
    static uint8_t want[SIZE];
    uint8_t *const is = ram + 0x10000;
    for (unsigned turn = 0; turn < 200000u; ++turn) {
        const uint32_t bytes = 1u + rnd() % (turn & 7u ? 300u : 1500u), v = rnd();
        const uint32_t d = rnd() % (SIZE - bytes);
        uint32_t s = rnd() % (SIZE - bytes);
        if (turn & 8u) s = (d & ~7u) + rnd() % 64u;                     /* near it */
        if (s + bytes > SIZE || (d > s && d < s + bytes)) continue;     /* (nobody calls it for these) */
        if (!(turn & 1023u)) for (unsigned k = 0; k < SIZE; ++k) is[k] = (uint8_t)rnd();
        memcpy(want, is, SIZE);
        if (turn & 16u) {
            for (uint32_t k = 0; k < bytes; ++k) want[d + k] = (uint8_t)(v >> 8u * (k & 3u));
            f32_fill(is + d, v, bytes);
        } else {
            memmove(want + d, is + s, bytes);
            f32_copy(is + d, is + s, bytes, turn & 32u);
        }
        if (!memcmp(want, is, SIZE)) continue;
        printf("%s of %u bytes from %x to %x differs\n", turn & 16u ? "fill" : "copy", bytes, s, d);
        return false;
    }
    return true;
}
#endif

#if FAST16_JIT
/* Of any size, what the traces have of their own and what is lent: the tables
 * and banks stay in them (use_room(); a store behind a block is a fault) */
static void placement(void)
{
    enum { MOST = 26624 };
    uint8_t *const own = xlat_test_near(MOST), *const lent = xlat_test_near(0x40000);
    static const uint32_t sizes[] = { 0x10000, 0x14000, 0x2A798, 0x40000 };
    for (uint32_t size = 2048; size <= MOST; size += 8)
        for (unsigned k = 0; k < sizeof(sizes) / sizeof(*sizes); ++k) {
            jit32_start(own + MOST - size, size, k & 1u);
            jit32_move(lent + 0x40000 - sizes[k], sizes[k]);
            jit32_move(own + MOST - size, size);
        }
    jit32_stop();
}
#endif
int main(int argc, char **argv)
{
    const struct sigaction to_crash = { .sa_sigaction = crash, .sa_flags = SA_SIGINFO };
    sigaction(SIGSEGV, &to_crash, NULL);
    sigaction(SIGILL, &to_crash, NULL);
    setvbuf(stdout, NULL, _IOLBF, 0);
#if F32_PAST_PAGES
    ram = past_stand_memory(RAM_SIZE + 0x1000);
#else
    ram = mmap((void *)0x11000000, RAM_SIZE + 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
#endif
    if (ram != (uint8_t *)0x11000000) { perror("mmap"); return 2; }
    before = malloc(RAM_SIZE); after = malloc(RAM_SIZE);
    CPU_CB *cb;
    cpu = cpu_new(3, &cb);
    cpu->cb.io_read8 = io_r8; cpu->cb.io_read16 = io_r16; cpu->cb.io_read32 = io_r32;
    cpu->cb.io_write8 = io_w8; cpu->cb.io_write16 = io_w16; cpu->cb.io_write32 = io_w32;
    cpu->cb.pic_read_irq = read_irq;
    active_cpu = cpu;
    xrip_bind_memory();
    a20_enabled = 1;
    bus_trace = getenv("BUS") != NULL;
    cpu->fpu = fpu_new();
    fpu_bytes = malloc_usable_size(cpu->fpu);
    if (fpu_bytes > sizeof(((struct state *)0)->x87)) return 2;
#if FAST16_JIT
    xlat_policy = XLAT_POLICY_FASTER;
#endif
    const unsigned n = argc > 1 ? (unsigned)atoi(argv[1]) : 20000, seed = argc > 2 ? (unsigned)atoi(argv[2]) : 1;
    for (uint32_t k = 0, v = 1; k < sizeof(planes); ++k, v = v * 69069u + 1u) planes[k] = (uint8_t)(v >> 24), lent[k] = (uint8_t)(v >> 16);
    rng = 12345;
    for (uint32_t i = 0; i < RAM_SIZE; i += 4) {
        uint32_t v = rnd();
        if (v % 5u == 1) v = (uint32_t)((int32_t)v >> 12);          /* a small number */
        else if (v % 5u == 2) { const float f = (float)((int32_t)v >> 8) / 256.0f; memcpy(&v, &f, 4); }
        memcpy(ram + i, &v, 4);
    }
#if F32_PAST_CACHE
    if (!block_test()) return 1;
    past_stand_blocks = 0;
#endif
    /* GDT: 8 code, 10h data, flat; every vector: HLT */
    /* and for the stack: 16-bit at 21230h, 32-bit at 104560h, 16-bit at 0, 16-bit at 110000h */
    static const uint32_t gdt[] = { 0, 0, 0x0000FFFF, 0x00CF9B00, 0x0000FFFF, 0x00CF9300, 0x1230FFFF, 0x00009302,
                                    0x4560FFFF, 0x00CF9310, 0x0000FFFF, 0x00009300, 0x0000FFFF, 0x00009311 };
    memcpy(ram + TABLES, gdt, sizeof(gdt));
    for (unsigned v = 0; v < 256; ++v) {
        const uint32_t gate[2] = { 0x00080000u | (TABLES + 0x1000), (TABLES & 0xFFFF0000u) | 0x8E00u };
        memcpy(ram + TABLES + 0x800 + 8 * v, gate, 8);
    }
    ram[TABLES + 0x1000] = 0xF4;
    static const uint32_t tss[26] = { 0, TABLES + 0x2FF0, 0x10, [25] = 0x68u << 16 };   /* no I/O map */
    memcpy(ram + TABLES + 0x1800, tss, sizeof(tss));
    set_cr0(cr0 | CR0_PE);
    unsigned ran = 0, failed = 0;
    for (unsigned k = 0; k < n && failed < 5; ++k) {
        const int r = program(seed + k);
        ran += r > 0; failed += r < 0;
    }
    printf("fast32: %u programs, %u compared, %u differ; %lu instructions in the loop, %lu left to XRIP\n",
           n, ran, failed, fast_ran, slow_ran);
    printf("from the shelf: %lu, evicted %lu, made %lu\n", (unsigned long)jit32_stats.shelved, (unsigned long)jit32_stats.evicted, (unsigned long)jit32_stats.traces);
#if F32_PAST_PAGES
    printf("exceptions of traces: %lu\n", past_stand_traps);
    printf("in SRAM: %u by the test, %u in all, %u left, %u touched within fast32p\n", near_given, near_stats.begun, near_stats.left, near_stats.inside);
    printf("past the cache: %u sets of pages by the test, %u by fast32p; %u touched, %u of them within fast32p; %u pieces moved; %u accesses timed; %u blocks\n",
           past_begun, past_stats.begun - past_begun, past_stats.touched, past_inside, past_stats.moved, past_stats.timed, past_stand_blocks / 2u);
#endif
#if FAST16_JIT
    printf("traces: %u of %u, %u instructions; %u links, %u killed, %u evicted, %u compactions, %u flushes\n", jit32_stats.traces,
           jit32_stats.attempts, jit32_stats.insns, jit32_stats.links, jit32_stats.killed, jit32_stats.evicted,
           jit32_stats.compactions, jit32_stats.flushes);
#if VGA_LENDS
    extern unsigned lent_codes;
    printf("display memory: lent %u times, %u of them with a copy of the code\n", vga_lends, lent_codes);
#endif
#endif
#if FAST16_JIT
    placement();
#endif
    return failed != 0;
}
