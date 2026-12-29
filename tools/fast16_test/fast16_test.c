/*
 * fast16 against run_instructions(): random real-mode programs, run by the
 * full interpreter alone and by run_guest() (fast16 with the interpreter as
 * its fallback), then registers, flags, segments, memory and the VGA write
 * log are compared. See run.sh.
 * With FAST16_JIT (run.sh --jit) every jump makes a trace: each program runs
 * four times, twice from other registers, through the traces of the runs
 * before.
 * Without NO_PAGING (run.sh --paging) it is the other firmware: paging_test.h.
 *
 *   fast16_test [programs] [seed]
 *   fast16_test --irq            interrupts between batches
 *   fast16_test --flags [programs] [seed]   shifts in memory and registers, and what reads each of their flags
 *   fast16_test --compares [programs] [seed]   CMPS, SCAS: what they find, where they end, their flags
 *   fast16_test --native [cases] [seed]     INTs of protected mode that a native handler takes without the host
 *   fast16_test --when [programs] [seed]    one that waits comes after the instruction it comes after in XRIP
 *   fast16_test --bench=x|f      ARM instructions are counted by run.sh
 */
#ifndef FAST16_JIT
#define FAST16_JIT 0
#endif
#include <sys/mman.h>
#include <malloc.h>
#include <string.h>
#if EMULATE_LTEMS
#include <stdint.h>
uint32_t pload32(uint32_t a);
void pstore8(uint32_t a, uint8_t v);
void pstore32(uint32_t a, uint32_t v);
#endif
#include "../../src/fpu_state.h"
#include "../../src/xrip386/cpu.c"
#ifndef NO_PAGING
#include "paging_test.h"
#endif

/* ---- the machine around the CPU ---- */
#define RAM_SIZE 0x200000u
#define LOW_USED 0x40000u       /* what a program reaches, saved and compared; */
#define ALL_USED 0xA0000u       /* with CS near the end of conventional memory: all of it */
#define UPPER_USED 0x110000u    /* with segments in upper memory */
unsigned long phys_mem_size = RAM_SIZE;
static uint64_t pc_block[0x20000 / 8];
void *g_pc = pc_block;
static unsigned now;            /* the program */
void panic(const char *format, ...) { fprintf(stderr, "panic: %s (program %u)\n", format, now); exit(2); }
void *nf_memset(void *p, int v, size_t n) { return memset(p, v, n); }
#ifdef NO_PAGING
uint32_t pc_guest_video_copy(uint32_t s, uint32_t d, uint32_t n) { (void)s; (void)d; (void)n; return 0; }
uint32_t pc_guest_video_write(uint32_t s, const uint8_t *p, uint32_t d, uint32_t n) { (void)s; (void)p; (void)d; (void)n; return 0; }
#else
void *dos_api_memcpy(void *d, const void *s, size_t n) { return memcpy(d, s, n); }
void *dos_api_memcpy_block(void *d, const void *s, size_t n) { return memcpy(d, s, n); }
const void *dos_api_memchr(const void *s, int v, size_t n) { return memchr(s, v, n); }
bool iomem_write_string(void *o, uint32_t a, uint32_t b, int n) { (void)o; (void)a; (void)b; (void)n; return false; }
bool iomem_write_string_ptr(void *o, uint32_t a, const uint8_t *b, int n) { (void)o; (void)a; (void)b; (void)n; return false; }
#endif
static unsigned native_calls;           /* --native: what a handler got, and what it leaves */
static uint32_t native_got[8], native_leaves[8];
static uint8_t native_id;
bool rp2350_bios_handler(CPU *cpu, uint8_t id)
{
    if (!native_calls) {                /* the random programs: half of the vectors, see main() */
        uint16_t *const r = (uint16_t *)&cpu->gprx[id >> 1 & 3u];
        if (!(id & 8u) && (*r & 1u)) {  /* it waits: the stub again */
            *r >>= 1;
            return false;
        }
        *r ^= (uint16_t)(id * 0x101u);
        if (id & 16u) x86_flags.value ^= 0x51u;
        if ((id & 0xE0u) != 0xE0u) return true;
        cpu->next_ip = 0x500;           /* no IRET: on elsewhere */
        return false;
    }
    ++native_calls;
    native_id = id;
    memcpy(native_got, cpu->gprx, 32);
    x86_flags.value ^= id == 0x33 ? 0x8D5u : 0x41u;
    for (unsigned k = 0; k < 8; ++k)    /* the low words; not SP */
        if (k != 4) *(uint16_t *)&cpu->gprx[k] = (uint16_t)native_leaves[k];
    return true;
}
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
#endif

#ifdef VGA_C                    /* the display is src/vga.c: vga_c.c */
#include "vga.h"
static VGAState *display;
extern const uint32_t display_state;
void display_get(void *state, uint8_t *memory);
void display_put(const void *state, const uint8_t *memory);
void display_random(uint32_t (*rnd)(void));
bool display_lent(void);
VGAState *display_init(uint8_t *memory);
static unsigned lent_programs;
struct picture { uint8_t memory[0x40000], state[20480]; };
static struct picture first_picture, last_picture, a_picture;
#elif defined(NO_PAGING)
#include "vga_lend.h"
vga_direct_t vga_direct;      /* (vga.c: no direct writes) */
#endif
/* VGA memory and ports: a hash of every access in order */
static uint32_t bus_hash;
static bool bus_trace;
static void bus_note(uint32_t v) { if (bus_trace) printf("  bus %08x\n", v); bus_hash = (bus_hash ^ v) * 0x01000193u + 0x9e3779b9u; }
/* A read of VGA memory only loads the latches: the last one counts at the
 * next write (an instruction handed over after its operand was read reads
 * it again). */
static uint32_t last_read;
static void bus_read_note(uint32_t v) { last_read = v; }
#ifdef VGA_C                    /* (as pc.c) */
#define VIDEO_READ(a, type) if (VGA_WINDOW(a)) { type v = 0; for (unsigned k = 0; k < sizeof(v); ++k) v |= (type)vga_mem_read(display, (a) - 0xA0000u + k) << 8 * k; return v; }
#define VIDEO_WRITE(a, v) if (VGA_WINDOW(a)) { if (sizeof(v) == 1) vga_mem_write(display, (a) - 0xA0000u, v); else if (sizeof(v) == 2) vga_mem_write16(display, (a) - 0xA0000u, v); else vga_mem_write32(display, (a) - 0xA0000u, v); return; }
#elif !defined(NO_PAGING)
#define VIDEO_READ(a, type) if (video_linear && (a) - 0xA0000u <= 0x10000u - sizeof(type)) { type v; memcpy(&v, a000 + ((a) - 0xA0000u), sizeof(v)); return v; }
#define VIDEO_WRITE(a, v) if (video_linear && (a) - 0xA0000u <= 0x10000u - sizeof(v)) { memcpy(a000 + ((a) - 0xA0000u), &(v), sizeof(v)); return; }
#else
#define VIDEO_READ(a, type)
#define VIDEO_WRITE(a, v)
#endif
/* 16 and 32 bits are bytes one after the other: who splits an operand, and how, is all the same */
uint8_t iomem_read8(void *o, uint32_t a) { (void)o; VIDEO_READ(a, uint8_t) bus_read_note(a); return (uint8_t)(a * 0x9e3779b1u >> 7); }
void iomem_write8(void *o, uint32_t a, uint8_t v) { (void)o; VIDEO_WRITE(a, v) bus_note(last_read); bus_note(a); bus_note(v); }
#define IOMEM(bits, type, half, half_type) \
    type iomem_read##bits(void *o, uint32_t a) { VIDEO_READ(a, type) const type low = iomem_read##half(o, a); return low | (type)iomem_read##half(o, a + (half) / 8u) << (half); } \
    void iomem_write##bits(void *o, uint32_t a, type v) { VIDEO_WRITE(a, v) iomem_write##half(o, a, (half_type)v); iomem_write##half(o, a + (half) / 8u, (half_type)(v >> (half))); }
IOMEM(16, uint16_t, 8, uint8_t) IOMEM(32, uint32_t, 16, uint16_t)
#if EMULATE_LTEMS && defined(NO_PAGING)       /* the page frame of EMS: as the VGA, not RAM */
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
#endif
#if FAST16_JIT
/* What a port handler may do in the firmware: all code goes (A20, paging,
 * a mode of the machine) while a trace or the interpreter waits for it. */
static unsigned n_flushes;
#ifdef PROTECTED
#define FLUSH_PORTS 31
#else
#define FLUSH_PORTS 3
#endif
static void port_flush(int p) { if (jit16_busy && (p & FLUSH_PORTS) == 3) { jit16_flush(); n_flushes++; } }
#else
static void port_flush(int p) { (void)p; }
#endif
/* A native program that waits for some ports (WINN's bridge): the CPU stops
 * right after the instruction, and the answer changes registers. */
static void port_waits(int p) { if ((p & 0x1F) == 6) active_cpu->native_done = true; }
#ifndef NO_PAGING
/* A device that runs guest code of its own: nothing is left of the pages
 * that were in the cache, nor of the place of the code */
static void port_pages(int p)
{
    static uint32_t at;
    if ((p & 7) != 1 || !fast) return;
    memset(&F16_STATE, 0x5A, sizeof(F16_STATE));
    memset(fast->seam, 0xCC, sizeof(fast->seam));
    fast->code = fast->window = 0x5A5A5A5Au;
    for (unsigned k = 0; k < 40u; ++k) (void)ega128_mem_read8((at += 0x5C00u) % 0xA0000u);
}
#else
static void port_pages(int p) { (void)p; }
#endif
static void answer(void)
{
    if (!active_cpu->native_done) return;
    bus_note(XRIP_IP); bus_note(dwordregs[regax]); bus_note(dwordregs[regdx]); bus_note(dwordregs[regsp]);
    dwordregs[regax] = dwordregs[regax] * 5u + 1u;
    active_cpu->native_done = false;
}
#ifdef PROTECTED
static void port_tables(int p, uint32_t v);
#else
static void port_tables(int p, uint32_t v) { (void)p; (void)v; }
#endif
#ifdef VGA_C
#define VGA_PORT(p) (((p) & ~0x1F) == 0x3C0)
#define VGA_IN(p) if (VGA_PORT(p)) return vga_ioport_read(display, p);
#define VGA_IN16(p) if (VGA_PORT(p)) { const u16 v = vga_ioport_read(display, p); return v | vga_ioport_read(display, (p) + 1) << 8; }
#define VGA_OUT(p, v) if (VGA_PORT(p)) { vga_ioport_write(display, p, v); return; }
#define VGA_OUT16(p, v) if (VGA_PORT(p) && (p) != 0x3DF) { vga_ioport_write(display, p, (v) & 255); vga_ioport_write(display, (p) + 1, (v) >> 8); return; }
#else
#define VGA_IN(p)
#define VGA_IN16(p)
#define VGA_OUT(p, v)
#define VGA_OUT16(p, v)
#endif
/* --when: OUT E1h, AL raises an IRQ */
static unsigned raises;
static void port_raises(int p) { if (raises && p == 0xE1) { raises--; active_cpu->intr = true; } }
static u8 io_r8(void *o, int p) { (void)o; VGA_IN(p) port_waits(p); port_flush(p); port_pages(p); bus_note(p); return (u8)(p * 37 + 5); }
static u16 io_r16(void *o, int p) { (void)o; VGA_IN16(p) port_waits(p); port_flush(p); port_pages(p); bus_note(p + 1); return (u16)(p * 1237 + 5); }
static u32 io_r32(void *o, int p) { (void)o; bus_note(p + 2); return (u32)p * 0x9e3779b1u; }
static void io_w8(void *o, int p, u8 v) { (void)o; port_raises(p); VGA_OUT(p, v) port_waits(p); port_flush(p); port_tables(p, v); port_pages(p); bus_note(p); bus_note(v); }
static void io_w16(void *o, int p, u16 v) { (void)o; VGA_OUT16(p, v) port_waits(p); port_flush(p); port_tables(p, v); port_pages(p); bus_note(p); bus_note(v); }
static void io_w32(void *o, int p, u32 v) { (void)o; bus_note(p); bus_note(v); }
static int read_irq(void *o) { (void)o; return 0x60; }

static uint8_t *ram;

/* ---- random programs ---- */
static uint32_t rng;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }
static uint32_t below(uint32_t n) { return rnd() % n; }

static uint8_t code[768];
static unsigned code_len;
static void put(uint8_t b) { code[code_len++] = b; }
static void put16(uint32_t v) { put((uint8_t)v); put((uint8_t)(v >> 8)); }
static void put32(uint32_t v) { put16(v); put16(v >> 16); }
static uint16_t value16(void)
{
    static const uint16_t edge[] = { 0, 1, 2, 0x7F, 0x80, 0xFF, 0x100, 0x7FFF, 0x8000, 0x8001, 0xFFFE, 0xFFFF };
    return rnd() & 3 ? (uint16_t)rnd() : edge[below(12)];
}
static void modrm(int field, bool memory_only)
{
    uint8_t m = (uint8_t)rnd();
    if (field >= 0) m = (uint8_t)((m & 0xC7) | field << 3);
    if (memory_only && m >= 0xC0) m -= 0x40;
    put(m);
    if ((m >> 6) == 1) put((uint8_t)rnd());
    else if ((m >> 6) == 2 || (m & 0xC7) == 6) put16(rnd());
}

struct jump { unsigned at, size, insn; };
static struct jump jumps[96];
static unsigned n_jumps, starts[64], n_insns;
static bool pointers;   /* no segment is in VGA memory: it does not keep a pointer */
static bool shifts;     /* AF is not compared: nothing may store it */
static bool much_wide;  /* most of its instructions have 66h */
static void jump_field(unsigned size)
{
    jumps[n_jumps++] = (struct jump){ code_len, size, n_insns };
    for (unsigned k = 0; k < size; ++k) put(0);
}

static void target(void)         /* the IP of a later instruction, 16 bits */
{
    jump_field(3);
    code_len--;
}
static uint8_t override_prefix; /* of the instruction's own memory operand */
static void store(uint16_t at)  /* MOV WORD [at], imm16: the caller adds the word */
{
    if (override_prefix) put(override_prefix);
    put(0xC7); put(0x06); put16(at);
}
#ifdef PROTECTED
/* 16-bit protected mode: the GDT has SELECTORS segments of 64 KB in RAM. 1:
 * the handler of every vector, HLT; then code in pairs with one base, then
 * data; the last ones are special. Behind them the stack of ring 0 and the
 * TSS: half of the programs run in ring 3, most of these without the I/O
 * privilege, and the TSS allows them half of the ports. */
static uint32_t tables = 0x80000u;      /* (above all that is in conventional memory) */
#define TABLES tables
#define UPPER_TABLES 0xE8000u           /* half of the runs have them there, as with DOS=UMB, and segments below them */
#define RING0_STACK SELECTORS
#define TSS (SELECTORS + 1u)
#define TSS_AT (TABLES + 0x1000u)
#define TSS_LIMIT (0x68u + 0x2000u)
#define SELECTORS 64u
#define FIRST_DATA 34u
#define GATE286 56u
#define GATE386 57u
#define VIDEO 59u
static uint32_t segment_at[SELECTORS];
static bool segment_big[TSS + 1u];      /* a stack there uses ESP */
static unsigned level;                  /* CPL */
static uint16_t good_selector(void)
{
    if (!below(24)) return (uint16_t)(8u * (VIDEO + 1u + below(8)) + below(4));
    if (!below(24)) return (uint16_t)below(4);
    const unsigned first = FAST16_JIT && below(6) ? FIRST_DATA : 2u;
    return (uint16_t)(8u * (first + below(VIDEO - first)) | (below(FAST16_JIT ? 2 : 6) ? 0u : 4u) | level);
}
#define SAME_CODE(cs) ((cs) ^ 8u * below(2))
static void system_tables(void)
{
    gdtr.base = TABLES; gdtr.limit = (uint16_t)((TSS + 1u) * 8u - 1u);
    idtr.base = TABLES + 0x800; idtr.limit = 0x7FF;
    ldtr_selector = 0;
    ldtr = (table_register_t){ TABLES + 8u, 48u * 8u - 1u };       /* the same ones, less a few */
    tr_selector = 8 * TSS;
    tss32 = true;                           /* (a triple fault puts it back) */
    tr = (table_register_t){ TSS_AT, TSS_LIMIT };
}
/* A native program that changes descriptors, or where they are: segments that
 * are loaded stay what they are, the next load is another. */
#ifdef NO_PAGING
static uint8_t table_byte(uint32_t at) { return ram[at]; }
static void set_table_byte(uint32_t at, uint8_t v) { ram[at] = v; }
#else
static uint8_t table_byte(uint32_t at) { return ega128_mem_read8(at); }
static void set_table_byte(uint32_t at, uint8_t v) { ega128_mem_write8(at, v); }
#endif
static void data_base(unsigned k, uint32_t base)
{
    segment_at[k] = base;
    for (unsigned n = 0; n < 3u; ++n) set_table_byte(TABLES + 8u * k + 2u + n, (uint8_t)(base >> 8u * n));
}
static void port_tables(int p, uint32_t v)
{
    if ((p & 0x1F) != 0x11) return;
    const unsigned data = FIRST_DATA + (v >> 2) % (GATE286 - FIRST_DATA), code = 2u + (v >> 2) % (FIRST_DATA - 2u);
    const uint32_t d = TABLES + 8u * data;
    const uint32_t base = segment_at[FIRST_DATA + (v >> 8) % (GATE286 - FIRST_DATA)];
    switch (v & 3u) {
        case 0: case 1: for (unsigned k = 0; k < 3u; ++k) set_table_byte(d + 2u + k, (uint8_t)(base >> 8u * k)); break;
        case 2: set_table_byte(TABLES + 8u * code + 5u, table_byte(TABLES + 8u * code + 5u) ^ 0x80); break;     /* is not present, or is again */
        default: ldtr.base ^= 0x10u; break;     /* (TABLES + 8 or + 0x18) */
    }
}
static void descriptors(void)
{
    for (unsigned k = 0; k < SELECTORS; ++k) {
        uint32_t type = k < FIRST_DATA ? 0x9A : below(6) ? 0x92 : 0x90;
        uint32_t base = below(2) ? below(0x30000) : 0x110000u + below(0xA0000);
#if FAST16_JIT                          /* (traces are there without code in data segments, as a rule) */
        if (below(12)) base = (k < FIRST_DATA ? 0u : 0x50000u) + (below(2) ? below(0x20000) : 0x110000u + below(0x20000));
#endif
#if !EMULATE_LTEMS
        if (TABLES == UPPER_TABLES && !below(6)) base = 0xC0000u + below(0x18000);
#endif
        if (k < FIRST_DATA && k & 1) base = segment_at[k - 1];
        if (k == 1) base = 0x1F0000;
        if (k == VIDEO) base = 0xA0000;
        if (k == GATE286 || k == GATE386) type = k == GATE286 ? 0x84 : 0x8C;
        if (k == 60) type = 0x12;               /* not present */
        if (k == 61) type = 0xF2;               /* DPL 3 */
        if (k == 62) type = 0x98;               /* code that cannot be read */
        if (k == 63) type = 0x82;               /* an LDT */
        segment_big[k] = k >= FIRST_DATA && !below(FAST16_JIT ? 12 : 3);
        if (segment_big[k] && k < VIDEO && base >= 0x110000u) base = 0x110000u + below(0x40000);
        segment_at[k] = base;
        const uint32_t entry[2] = { base << 16 | 0xFFFFu, (base & 0xFF000000u) | (uint32_t)segment_big[k] << 22 | base >> 16 | (type | below(2)) << 8 };
        memcpy(ram + TABLES + 8 * k, k ? entry : (uint32_t[2]){ 0, 0 }, 8);
    }
    for (unsigned v = 0; v < 256; ++v)
        memcpy(ram + TABLES + 0x800 + 8 * v, (uint32_t[2]){ 0x00080000u, v & 1 ? 0xE600u : 0x8600u }, 8);
    ram[0x1F0000] = 0xF4;
    for (unsigned k = 0; k < 2u; ++k) {     /* the gates: to code of ring 0 that ends there or returns */
        const uint32_t to = 0x10u + 0x10u * below(2), count = below(3) ? below(6) : below(32);
        const uint32_t gate[2] = { 8u << 16 | (to + 0x20u * k), (0x84u | k << 3) << 8 | count };
        const uint8_t end[] = { 0x50, 0xE7, 0x80, 0xFA, 0x8C, 0xD0, 0xF4 };     /* PUSH AX; OUT 80h,AX; CLI; MOV AX,SS; HLT */
        const uint8_t back[] = { 0x50, 0xE7, 0x80, 0x58, 0x66, 0xCA, (uint8_t)(count << (1u + k)), 0 };  /* PUSH AX; OUT; POP AX; RETF n */
        memcpy(ram + 0x1F0010 + 0x20u * k, end, sizeof(end));
        memcpy(ram + 0x1F0020 + 0x20u * k, back, 4);
        memcpy(ram + 0x1F0024 + 0x20u * k, back + (k ? 4 : 5), k ? 4 : 3);
        memcpy(ram + TABLES + 8 * (GATE286 + k), gate, 8);
    }
    memcpy(ram + TABLES + 8 * RING0_STACK, (uint32_t[2]){ 0x1000FFFFu, 0x0000921Fu }, 8);
    memcpy(ram + TABLES + 8 * TSS, (uint32_t[2]){ TSS_AT << 16 | TSS_LIMIT, TSS_AT >> 16 | 0x8B00u }, 8);
    memset(ram + TSS_AT, 0, 0x68);
    memcpy(ram + TSS_AT + 4, (uint32_t[2]){ 0x8000u, 8u * RING0_STACK }, 8);        /* ESP0, SS0 */
    ram[TSS_AT + 0x66] = 0x68;                      /* the I/O bitmap: random */
}
/* Half of the programs have paging: all memory where it is without, mostly.
 * Then fast16 runs them, else f32_step() and XRIP. */
#define DIRECTORY (TABLES + 0x18000u)   /* and its page table */
static bool paging;
static uint32_t changed_pages[8];     /* linear, of the last page_tables(); 0: none */
static void page_tables(uint32_t code)
{
    uint32_t *const directory = (uint32_t *)(ram + DIRECTORY), *const table = directory + 1024;
    memset(directory, 0, 0x2000);
    memset(changed_pages, 0, sizeof(changed_pages));
    directory[0] = (DIRECTORY + 0x1000u) | 7u | (rnd() & 0x20u);
    for (uint32_t k = 0; k < RAM_SIZE >> 12; ++k) table[k] = k << 12 | 7u | (rnd() & 0x60u);
    if (below(3)) return;
    for (unsigned n = 1 + below(8); n--;) {
        const uint32_t k = below(0x1C0);
        if (k - (code >> 12) + 1u < 4u || k - (TABLES >> 12) < 0x20u) continue;     /* (the program is compared where it was put) */
        const unsigned kind = below(4);
        changed_pages[n] = k << 12;
        table[k] = kind == 0 ? table[k] & ~1u : kind == 1 ? table[k] & ~2u : kind == 2 ? table[k] & ~4u
                 : (table[k] & 0xFFFu) | (code < 0x100000u ? 0x110u + below(0xA0) : below(0xA0)) << 12;
    }
}
static void same_tables(uint8_t *to)    /* but for bits of use that only one of them set */
{
    uint32_t *const p = (uint32_t *)(ram + DIRECTORY), *const q = (uint32_t *)(to + DIRECTORY);
    for (unsigned k = 0; k < 2048; ++k) if (!((p[k] ^ q[k]) & ~0x60u)) p[k] = q[k];
}
/* The programs of ring 3 have segments of ring 3, but for a few. */
static void set_level(unsigned to)
{
    level = to;
    for (unsigned k = 2; k < SELECTORS; ++k)
        ram[TABLES + 8 * k + 5] = (uint8_t)((ram[TABLES + 8 * k + 5] & 0x9F) | (k == 61 ? level ^ 3 : level) << 5);
}
#else
#define SAME_CODE(cs) (cs)
static uint16_t good_selector(void) { return (uint16_t)((below(3) << 12) | below(0x100)); }
#endif

/* transfers through memory or registers, and far pointers */
static void indirect(uint16_t cs)
{
    const uint16_t at = (uint16_t)rnd();
    override_prefix = below(3) ? 0 : (uint8_t[]){ 0x26, 0x2E, 0x36, 0x3E }[below(4)];
    const unsigned kind = below(10);
    switch (kind) {
        case 0: case 1:                         /* LES, LDS */
            store(at); put16(rnd());
            store((uint16_t)(at + 2)); put16(good_selector());
            if (override_prefix) put(override_prefix);
            put((uint8_t)(0xC4 + kind)); put((uint8_t)(0x06 | below(8) << 3)); put16(at);
            return;
        case 2: case 3:                         /* CALL, JMP [at] */
            store(at); target();
            if (override_prefix) put(override_prefix);
            put(0xFF); put((uint8_t)(0x06 | (kind == 2 ? 2 : 4) << 3)); put16(at);
            return;
        case 4: case 5:                         /* CALL, JMP FAR [at] */
            store(at); target();
            store((uint16_t)(at + 2)); put16(SAME_CODE(cs));
            if (override_prefix) put(override_prefix);
            put(0xFF); put((uint8_t)(0x06 | (kind == 4 ? 3 : 5) << 3)); put16(at);
            return;
        case 6: {                               /* CALL, JMP register */
            const unsigned r = (unsigned[]){ 0, 1, 2, 3, 5, 6, 7 }[below(7)];
            put((uint8_t)(0xB8 | r)); target();
            put(0xFF); put((uint8_t)(0xC0 | (rnd() & 1 ? 2 : 4) << 3 | r));
            return;
        }
        case 7:                                 /* PUSH target; RET n */
            put(0x68); target(); put(0xC2); put16(below(100) * 2);
            return;
        case 8:                                 /* PUSH CS; PUSH target; RETF [n] */
            put(0x0E); put(0x68); target();
            if (rnd() & 1) put(0xCB);
            else { put(0xCA); put16(below(100) * 2); }
            return;
        default:                                /* PUSH flags, CS, target; IRET */
            if (shifts) { put(0x90); return; }
            put(0x68); put16((rnd() & 0x0CD5u) | 0x202u);
            put(0x0E); put(0x68); target(); put(0xCF);
            return;
    }
}

#if FAST16_JIT
/* Immediates of MOV that the program changes while it runs, itself */
static uint8_t soft[sizeof(code)];
static unsigned soft_at[64], n_soft, soft_writes[64], n_soft_writes;
enum { SOFT_SAME = 0x8000 };            /* where the one before it writes */
static uint8_t code_alias;              /* PROTECTED: the prefix of a data segment with the base of CS, */
static uint32_t alias_was;              /* and its own base */
static bool changing;                   /* a program with much of that */
static bool own_code(void)
{
    if ((!changing && below(4)) || n_soft >= 60 || n_soft_writes >= 59) return false;
    if (rnd() & 1) {                            /* MOV r16, imm16 */
        put((uint8_t)(0xB8 | (uint8_t[]){ 0, 1, 2, 3, 5, 6, 7 }[below(7)]));
        soft_at[n_soft++] = code_len;
        soft[code_len] = soft[code_len + 1] = 1;
        put16(rnd());
    } else {                                    /* INC or ADD WORD CS:[one of them], a constant into it */
        const unsigned kind = below(changing ? 16 : 8), x87 = below(3);         /* (or what the FPU has) */
        const uint8_t seg = code_alias && rnd() & 1 ? code_alias : 0x2E;
        if (kind > 5u) {                        /* FILD, FLD1, FADDP, FISTP */
            put(seg); put(0xDF); put(0x06);
            soft_writes[n_soft_writes++] = code_len;
            put16(0);
            put(0xD9); put(0xE8); put(0xDE); put(0xC1);
            put(seg); put(0xDF); put(0x1E);
            soft_writes[n_soft_writes++] = code_len | SOFT_SAME;
            put16(0);
            return true;
        }
        put(seg);
        put(kind < 3u ? (uint8_t[]){ 0xFF, 0x83, 0xC7 }[kind] : (uint8_t[]){ 0xD9, 0xDD, 0xDF }[x87]);
        put(kind < 3u ? 0x06 : (uint8_t[]){ 0x3E, 0x3E, 0x1E }[x87]);           /* FNSTCW, FNSTSW, FISTP */
        soft_writes[n_soft_writes++] = code_len;
        put16(0);
        if (kind == 1) put((uint8_t)rnd());
        if (kind == 2) put16(rnd());
    }
    return true;
}
#endif

#ifdef PROTECTED
/* What fast16 has only in protected mode: 66h, 67h, some of 0F */
static void wide_instruction(void)
{
    const unsigned kind = below(23);
    const uint32_t v = rnd() & 1 ? rnd() : (uint32_t)(int32_t)(int16_t)value16();
    if (kind < 2) {                                 /* POP FS, GS of a good selector */
        put(0x68); put16(good_selector()); put(0x0F); put(kind ? 0xA1 : 0xA9);
        return;
    }
    if (kind == 2) {                                /* LAR */
        const uint8_t r = (uint8_t)below(4);
        put((uint8_t)(0xB8 | r)); put16(below(4) ? good_selector() : rnd());
        put(0x66); put(0x0F); put(0x02); put((uint8_t)(0xC0 | (uint8_t[]){ 0, 1, 2, 3, 5, 6, 7 }[below(7)] << 3 | r));
        return;
    }
    if (kind == 3) {                                /* REP MOVS, STOS with ECX, ESI, EDI */
        put(0x66); put(0xB9); put32(below(3) ? below(24) : below(900));
        if (below(4)) { put(0x66); put(0xBE); put32(below(0x20000)); }
        if (below(4)) { put(0x66); put(0xBF); put32(below(0x20000)); }
        put(0x67); put(below(9) ? 0xF3 : 0xF2);
        if (rnd() & 1) put(0x66);
        put((uint8_t[]){ 0xA4, 0xA5, 0xAA, 0xAB }[below(4)]);
        return;
    }
    if (kind == 4) { put(0x0F); put(0xB6); modrm(-1, false); return; }
    if (kind == 5) { put(0x67); put(0x90); return; }
    if (kind >= 20) {                               /* 16 bits at [EBX], [ESP + d], [d32] */
        put(0x66); put(0xBB); put32(below(0x20000));
        if (kind == 22) put(0x66);
        put(0x67);
        const uint8_t op = (uint8_t[]){ 0x89, 0x8B, 0xF6, 0xF7 }[below(4)], field = op >= 0xF6 ? 0 : (uint8_t)(below(4) << 3);
        put(op);
        switch (below(3)) {
            case 0: put(field | 3); break;
            case 1: put(field | 0x44); put(0x24); put((uint8_t)below(64)); break;
            default: put(field | 5); put32(below(0x20000));
        }
        if (op == 0xF6) put((uint8_t)rnd());
        else if (op == 0xF7) { put16(rnd()); if (kind == 22) put16(rnd()); }
        return;
    }
    put(0x66);
    switch (kind) {
        case 6: case 7: put((uint8_t)(0x50 | below(16))); return;
        case 8: put((uint8_t)(0xB8 | (uint8_t[]){ 0, 1, 2, 3, 5, 6, 7 }[below(7)])); put32(v); return;
        case 9: if (below(3)) { put(0xA3); put16(rnd()); } else put(0x61); return;
        case 10: put(0x0F); put((uint8_t[]){ 0xB6, 0xB7, 0xBE, 0xBF }[below(4)]); modrm(-1, false); return;
        case 11: put(0x0F); put(0xBA); put((uint8_t)(0xE0 | below(8))); put((uint8_t)rnd()); return;
        case 12: put(0x83); modrm(-1, false); put((uint8_t)rnd()); return;
        case 13: put(0x81); modrm(-1, false); put32(v); return;
        case 14: put(0xC7); modrm(0, false); put32(v); return;
        case 15: put(rnd() & 1 ? 0x8F : 0xFF); modrm(code[code_len - 1] == 0xFF ? 6 : 0, code[code_len - 1] == 0x8F); return;
        case 16: put(0x8C); modrm((int)below(6), false); return;
        case 17: put(0x8D); modrm(-1, true); return;
        case 18: put((uint8_t[]){ 0x85, 0x89, 0x8B }[below(3)]); modrm(-1, false); return;
        default: put((uint8_t)(below(8) << 3 | (rnd() & 1 ? 1 : 3))); modrm(-1, false); return;
    }
}
#endif

/* 66h as programs for the 386 have it in 16-bit code */
static void operation32(void)
{
    static const uint8_t regs[7] = { 0, 1, 2, 3, 5, 6, 7 };
    const uint32_t v = below(3) ? (uint32_t)(int32_t)(int16_t)value16() : rnd();
    const uint8_t r = regs[below(7)];
    const unsigned kind = shifts ? 1 + below(23) : below(24);       /* (#DE stores the flags) */
    if (kind == 0) {                                /* DIV, IDIV with a dividend of 32 bits, mostly */
        if (rnd() & 1) { put(0x66); put(0x31); put(0xD2); put(0x66); put(0xF7); modrm(6, false); }
        else { put(0x66); put(0x99); put(0x66); put(0xF7); modrm(7, false); }
        return;
    }
    if (kind == 1) {                                /* 64 bits */
        const uint8_t a = r & 3u, d = (uint8_t)(a + 1u) & 3u, op = rnd() & 1 ? 0x01 : 0x29;
        put(0x66); put(op); put((uint8_t)(0xC0 | regs[below(7)] << 3 | a));
        put(0x66); put(op == 0x01 ? 0x11 : 0x19); put((uint8_t)(0xC0 | regs[below(7)] << 3 | d));
        return;
    }
    if (kind == 2 && !below(3)) {                   /* a short REP */
        put(0xB9); put16(below(3) ? below(24) : below(300));
        put(0x66); put(rnd() & 1 ? 0xF2 : 0xF3); put((uint8_t[]){ 0xA5, 0xAB, 0xAD, 0xA7, 0xAF }[below(5)]);
        return;
    }
    if (!below(kind == 2 ? 2 : 8)) put((uint8_t[]){ 0x26, 0x2E, 0x36, 0x3E }[below(4)]);
    put(0x66);
    switch (kind) {
        case 2: put((uint8_t[]){ 0xA5, 0xAB, 0xAD, 0xA7, 0xAF }[below(5)]); return;
        case 3: put((uint8_t)(0x40 | below(16))); return;
        case 4: put((uint8_t)(5u | below(8) << 3)); put32(v); return;
        case 5: put(rnd() & 1 ? 0xA1 : 0xA3); put16(rnd()); return;
        case 6: case 23: if (!shifts) { put(0xA9); put32(v); return; }
            if (rnd() & 1) { put(0xC1); modrm(-1, false); put((uint8_t)(below(4) ? rnd() & 0x3F : 1)); return; }
            put(below(3) ? 0xD1 : 0xD3); modrm(-1, false); return;
        case 7: if (!shifts) { put(0x98); return; }
            put(0x0F);
            if (below(3)) { put(rnd() & 1 ? 0xA4 : 0xAC); modrm(-1, false); put((uint8_t)(below(3) ? rnd() & 0x3F : 1)); }
            else { put(rnd() & 1 ? 0xA5 : 0xAD); modrm(-1, false); }
            return;
        case 8: put(0xF7); modrm(0, false); put32(v); return;
        case 9: put(0xF7); modrm(2 + (int)below(4), false); return;
        case 10: put(0x0F); put(0xAF); modrm(-1, false); return;
        case 11: if (rnd() & 1) { put(0x69); modrm(-1, false); put32(v); } else { put(0x6B); modrm(-1, false); put((uint8_t)rnd()); } return;
        case 12: put(rnd() & 1 ? 0x98 : 0x99); return;
        case 13: if (rnd() & 1) { put(0x87); modrm(-1, false); } else put((uint8_t)(0x90 | regs[below(7)])); return;
        case 14: if (rnd() & 1) { put(0x68); put32(v); } else { put(0x6A); put((uint8_t)rnd()); } return;
        case 15: put(0xFF); modrm((int[]){ 0, 1, 6 }[below(3)], false); return;
        case 16: put((uint8_t)((rnd() & 1 ? 0x50 : 0x58) | regs[below(7)])); return;
        case 17: put((uint8_t)(0xB8 | r)); put32(v); return;
        case 18: put(0xC7); modrm(0, false); put32(v); return;
        case 19: put(0x0F); put((uint8_t[]){ 0xB6, 0xB7, 0xBE, 0xBF }[below(4)]); modrm(-1, false); return;
        case 20: if (rnd() & 1) { put(0x81); modrm(-1, false); put32(v); } else { put(0x83); modrm(-1, false); put((uint8_t)rnd()); } return;
        case 21: if (rnd() & 1) { put(0x8D); modrm(-1, true); return; } /* fall through */
        case 22: put((uint8_t[]){ 0x85, 0x89, 0x8B }[below(3)]); modrm(-1, false); return;
        default: put((uint8_t)(below(8) << 3 | (rnd() & 1 ? 1 : 3))); modrm(-1, false); return;
    }
}

static void instruction32(void)
{
    operation32();
    if (rnd() & 1) { put((uint8_t)(0x70 | below(16))); jump_field(1); }     /* which flags? */
}

#ifndef NO_PAGING
/* REP MOVS, STOS for rep_string.inl: blocks that overlap or end a page or a segment */
static void rep_instruction(void)
{
    const uint16_t di = below(3) ? (uint16_t)rnd() : (uint16_t)((below(3) ? below(32) * 0x800u : 0u) - below(24));
    if (!shifts || below(6)) put(below(5) ? 0xFC : 0xFD);
    if (below(4)) { put(0xBF); put16(di); }
    if (below(4)) { put(0xBE); put16(below(2) ? di + below(12) - 6u : rnd()); }
    if (!below(4)) { put(0x1E); put(0x07); }        /* ES = DS */
    const bool wide = !below(3);
    if (wide) put(0x66);
    put(0xB9); put16(below(4) ? below(90) : below(3000)); if (wide) put16(0);
    if (!below(5)) put((uint8_t[]){ 0x26, 0x2E, 0x36, 0x3E }[below(4)]);
    if (!below(5) && wide) put(0x67);
    if (wide) put(0x66);
    put(rnd() & 1 ? 0xF2 : 0xF3);
    put((uint8_t[]){ 0xA4, 0xA5, 0xAA, 0xAB }[below(4)]);
}
#endif

#ifdef VGA_C
/* A register of the display, then */
static void display_instruction(void)
{
    static const uint8_t index[] = { 2, 2, 2, 2, 4, 0, 1, 3, 4, 5, 8, 8, 7, 6 };
    const unsigned k = below(sizeof(index)), port = k < 5u ? 0x3C4 : 0x3CE, r = rnd();
    const uint8_t value = k < 4u ? (r & 1u ? 1u << (r >> 1 & 3u) : r >> 3 & 15u) : k == 4u ? (r & 1u ? 6 : 0x0E) :
                          index[k] == 5u ? (r & 3u ? r >> 2 & 3u : r >> 2 & 0x1Bu) : index[k] == 6u ? (r & 7u ? 5 : r >> 3 & 15u) : r & 1u ? (index[k] == 8u ? 255 : 0) : r >> 1;
    if (!below(4)) {            /* MOV DX, a port to read; IN AL, DX (AX) */
        static const uint16_t from[] = { 0x3DA, 0x3DA, 0x3C5, 0x3CF, 0x3C4, 0x3CE, 0x3C9, 0x3D5, 0x388, 0x388, 0x389, 0x38B, 0x387, 0x38C, 0x3BF, 0x3E0 };
        put(0xBA); put16(from[below(16)]);
        put(below(5) ? 0xEC : 0xED);
        return;
    }
    put(0xBA); put16(port);
    put(0xB8); put(index[k]); put(value);
    if (below(3)) { put(0xEF); return; }
    put(0xEE); put(0x42); put(0x88); put(0xE0); put(0xEE);      /* OUT DX, AL; INC DX; MOV AL, AH; OUT DX, AL */
}
/* What games draw with: a byte or word by ES, at DI, SI or BX */
static void drawing_instruction(void)
{
    if (!below(5)) {            /* a block: MOV CX, n; REP MOVSB, MOVSW, STOSB, STOSW */
        put(0xB9); put16(below(4) ? below(24) : below(1500));
        put(below(16) ? 0xF3 : 0xF2); put((uint8_t[]){ 0xA4, 0xA4, 0xA5, 0xAA, 0xAB }[below(5)]);
        return;
    }
    static const uint8_t op[] = { 0x88, 0x88, 0x89, 0x89, 0x8A, 0x8B, 0x00, 0x01, 0x20, 0x09, 0x30, 0x31, 0x02, 0x03, 0x86, 0x87, 0xC6, 0xC7, 0xFE, 0xFF, 0x80, 0x81, 0x38, 0x3B };
    static const uint8_t at[] = { 5, 5, 5, 4, 4, 7 };
    const uint8_t o = op[below(sizeof(op))], near_by = below(3) ? 0 : 0x40;
    unsigned which = below(8);
    /* (not to SP) */
    if (which == 4u && (o == 0x8B || o == 0x03 || o == 0x87)) which = 0;
    if (o == 0xC6 || o == 0xC7) which = 0;
    if (o == 0xFE || o == 0xFF) which &= 1u;
    put(0x26); put(o); put((uint8_t)(near_by | which << 3 | at[below(sizeof(at))]));
    if (near_by) put((uint8_t)rnd());
    if (o == 0xC6 || o == 0x80) put((uint8_t)rnd());
    if (o == 0xC7 || o == 0x81) put16(rnd());
}
#endif

#if defined(PROTECTED) || (FAST16_JIT && FAST32 && defined(NO_PAGING))
#define TEST_X87 1
/* x87 instructions. Any of them, on what is there: most of that soon is no
 * number. Or (calm) with operands of a usual size, and mostly these: floats,
 * integers, control words, doubles, long doubles and 64-bit integers at
 * DS:calm_at. */
static bool calm;
static unsigned calm_doubles;           /* 0: floats, mostly */
static uint16_t calm_at;
enum { CALM_FLOAT = 0, CALM_INTEGER = 128, CALM_CONTROL = 192, CALM_DOUBLE = 200, CALM_LONG = 264, CALM_LARGE = 392, CALM_SIZE = 424 };
static bool calm_es;                    /* some of them at ES: */
static void x87_operand(uint8_t op, unsigned group, unsigned place)
{
    if (calm_es && below(3)) put(0x26);
    static const struct { uint8_t load, in_modrm; } base[] = { { 0xBB, 7 }, { 0xBE, 4 }, { 0xBF, 5 }, { 0xBD, 6 } };
    const uint16_t at = (uint16_t)(calm_at + place);
    if (below(4)) { put(op); put((uint8_t)(group << 3 | 6)); put16(at); return; }
    const unsigned k = below(4), d = k < 3u && !below(4) ? 0 : rnd();
    put(base[k].load);
    if (below(3)) {
        put16((uint16_t)(at - (int8_t)d));
        if (k == 3u) put(0x3E);
        put(op); put((uint8_t)((d ? 0x40 : 0) | group << 3 | base[k].in_modrm));
        if (d) put((uint8_t)d);
    } else {
        put16((uint16_t)(at - d));
        if (k == 3u) put(0x3E);
        put(op); put((uint8_t)(0x80 | group << 3 | base[k].in_modrm)); put16((uint16_t)d);
    }
}
static void calm_instruction(void)
{
#define ANY_OF(...) ((const uint8_t[]){ __VA_ARGS__ }[below(sizeof((const uint8_t[]){ __VA_ARGS__ }))])
    const unsigned number = CALM_FLOAT + 4u * below(32), integer = CALM_INTEGER + 4u * below(16) + 2u * below(2), real = CALM_DOUBLE + 8u * below(8);
    const uint8_t what = ANY_OF(0, 0, 1, 1, 4, 5, 6, 7), sti = (uint8_t)(below(3) ? below(4) : below(8));
    const bool doubles = calm_doubles ? below(5) != 0 : !below(6);
    if (!below(3)) put(0x9B);
    switch (below(24)) {
        case 0: case 1: case 2: case 3: if (doubles) x87_operand(0xDD, 0, real); else x87_operand(0xD9, 0, number); return;
        case 4: case 5: if (doubles) x87_operand(0xDD, ANY_OF(2, 3, 3), real); else x87_operand(0xD9, ANY_OF(2, 3, 3), number); return;
        case 6: if (doubles) x87_operand(0xD9, ANY_OF(2, 3), number); else x87_operand(0xDD, ANY_OF(2, 3), real); return;
        case 7: case 8: case 9: case 10: if (doubles) x87_operand(0xDC, what, real); else x87_operand(0xD8, what, number); return;
        case 11: x87_operand(ANY_OF(0xD8, 0xDC), ANY_OF(2, 3), below(2) ? number : real); return;
        case 12: x87_operand(ANY_OF(0xDA, 0xDE), (uint8_t)below(8), integer); return;
        case 13: x87_operand(ANY_OF(0xDB, 0xDF), 0, integer); return;
        case 14: x87_operand(ANY_OF(0xDB, 0xDF), ANY_OF(2, 3), integer); return;
        case 15: x87_operand(0xDF, ANY_OF(5, 7), CALM_LARGE + 8u * below(4)); return;
        case 16: put(ANY_OF(0xD8, 0xDC, 0xDE, 0xDE)); put((uint8_t)(0xC0 | what << 3 | sti)); return;
        case 17: if (below(2)) { put(0xD9); put((uint8_t)(0xC0 | below(2) << 3 | sti)); }
                 else { put(ANY_OF(0xDD, 0xDD, 0xDF)); put((uint8_t)(0xD0 | below(2) << 3 | sti)); }
                 return;
        case 18: put(0xD9); put(ANY_OF(0xE0, 0xE1, 0xE4, 0xE5, 0xE8, 0xEE, 0xEB, 0xFA, 0xFC, 0xD0)); return;
        case 19: case 20:           /* a comparison, and a jump by it */
            switch (below(6)) {
                case 0: put(0xDE); put(0xD9); break;
                case 1: put(0xDA); put(0xE9); break;
                case 2: put(ANY_OF(0xDD, 0xD8, 0xDC)); put((uint8_t)((code[code_len - 1] == 0xDD ? 0xE0 : 0xD0) | below(2) << 3 | sti)); break;
                case 3: put(0xDE); put((uint8_t)(0xD0 | sti)); break;
                default: if (doubles) x87_operand(0xDC, ANY_OF(2, 3), real); else x87_operand(0xD8, ANY_OF(2, 3), number); break;
            }
            if (!below(4)) return;
            if (!below(3)) x87_operand(0xDD, 7, integer); else { put(0xDF); put(0xE0); }
            if (below(3)) { put(0x9E); if (below(2)) { put((uint8_t)(0x70 | below(16))); jump_field(1); } }
            return;
        case 21: x87_operand(0xD9, ANY_OF(5, 5, 7), CALM_CONTROL + 2u * below(4)); return;
        case 22: x87_operand(0xDB, ANY_OF(5, 7), CALM_LONG + 16u * below(4)); return;
        default: put(0xDB); put(ANY_OF(0xE2, 0xE3, 0xE0, 0xE4)); return;
    }
}
static uint8_t x87_start[1024];         /* the FPU before a program */
static size_t x87_bytes;
/* CW as setcw() has it, */
static void x87_control(void)
{
    const uint32_t cw = 0x7Fu | (below(3) ? 3u : below(4)) << 8 | (below(3) ? 0 : below(4)) << 10;
    *(uint16_t *)(x87_start + FPU_CW) = (uint16_t)cw;
    x87_start[FPU_WIDE + 1] = cw >> 8 & 3u;
    ((uint32_t *)x87_start)[FPU_MODE / 4] = (cw >> 10 & 1u) << 23 | (cw >> 11 & 1u) << 22 | (cw & 0x300u ? 0 : FPU_INEXACT);
    x87_start[FPU_TOP + 1] = cw >> 10 & 3u;
}
/* and the registers as fpset() and setraw() leave them */
static void x87_random(void)
{
    uint32_t *const f = (uint32_t *)x87_start;
    double *const st = (double *)(x87_start + FPU_ST);
    memset(x87_start, 0, x87_bytes);
    x87_control();
    x87_start[FPU_TOP] = below(8);
    for (unsigned k = 0; k < 8; ++k) {
        const float v = (float)((int32_t)rnd() >> below(31)) / (float)(1u << below(20));
        memcpy(&f[FPU_F / 4 + k], &v, 4);
        if (!below(24)) f[FPU_F / 4 + k] = below(3) ? rnd() : below(2) ? 0x80000000u : 0x7F800000u;
        if (below(3)) continue;
        x87_start[FPU_WIDE] |= 1u << k;
        if (below(6)) {
            st[k] = (double)v * 1.1 + 1.0 / 3.0;
            x87_start[FPU_TAGW] |= 1u << k;
        } else {
            uint32_t *const raw = (uint32_t *)(x87_start + FPU_RAW + 12u * k);
            raw[0] = rnd() | 1u; raw[1] = rnd() | 0x80000000u; raw[2] = 0x3FF0u + below(32) + (below(2) << 15);
        }
    }
}
static void x87_numbers(uint8_t *to)
{
    union { float f[106]; uint32_t w[106]; uint16_t h[212]; double d[53]; } data;
    for (unsigned k = 0; k < 32; ++k) data.f[k] = (float)((int32_t)rnd() >> below(24)) / (float)(1u << below(16));
    for (unsigned k = 0; k < 32; k += 1u + below(24)) data.w[k] = below(3) ? (rnd() & 0x807FFFFFu) | (below(2) ? 20u + below(40) : 200u + below(50)) << 23 : below(2) ? 0u : rnd() & 0x807FFFFFu;
    for (unsigned k = 32; k < 48; ++k) data.w[k] = (uint32_t)((int32_t)rnd() >> below(24));
    for (unsigned k = 96; k < 100; ++k) data.h[k] = (uint16_t)(0x7Fu | (below(3) ? 3u : below(4)) << 8 | (below(3) ? 0 : below(4)) << 10);
    for (unsigned k = 25; k < 33; ++k) data.d[k] = below(4) ? (double)(int32_t)rnd() / (double)(1u << below(31)) : (double)((int32_t)rnd() >> below(31));
    for (unsigned k = 25; k < 33; k += 1u + below(24)) data.d[k] *= below(2) ? 1e-37 : 1e34;
    for (unsigned k = 66; k < 98; k += 4) { data.w[k] = rnd() & rnd(); data.w[k + 1] = rnd() | 0x80000000u; data.w[k + 2] = 0x3FE8u + below(48) + (below(2) << 15); data.w[k + 3] = 0; }
    for (unsigned k = 98; k < 106; k += 2) { data.w[k] = rnd(); data.w[k + 1] = below(3) ? (uint32_t)((int32_t)data.w[k] >> 31) : (uint32_t)((int32_t)rnd() >> below(32)); }
    memcpy(to, &data, CALM_SIZE);
}
#endif

static void instruction(uint16_t cs)
{
#if FAST16_JIT
    if (changing && !below(3) && own_code()) return;
#endif
#ifdef TEST_X87
    if (calm && below(4)) { calm_instruction(); return; }
#endif
#ifdef VGA_C
    if (!below(8)) { display_instruction(); return; }
    if (!below(4)) { drawing_instruction(); return; }
#endif
#ifndef NO_PAGING
    if (!below(8)) { rep_instruction(); return; }
#endif
#if FAST16_JIT
    if (own_code()) return;
#endif
#ifndef PROTECTED
    if (!shifts && !below(20)) { put(0xCD); put((uint8_t)(rnd() | 1u)); return; }     /* a handler of ours */
#endif
    if (pointers && !below(12)) { indirect(cs); return; }
    if (much_wide ? below(4) : !below(12)) { instruction32(); return; }
    if (!below(7)) put((uint8_t[]){ 0x26, 0x2E, 0x36, 0x3E }[below(4)]);
#ifndef NO_PAGING
    if (!below(40)) {           /* more than eight bytes: segments, MOV [disp16], imm16 */
        for (unsigned k = 1 + below(4); k--;) put((uint8_t[]){ 0x26, 0x2E, 0x36, 0x3E }[below(4)]);
        put(0xC7); put(0x06); put16(rnd()); put16(rnd()); return;
    }
#endif
    if (!below(60)) put((uint8_t[]){ 0x64, 0x65, 0xF0 }[below(3)]);
#ifdef PROTECTED
    if (!below(4)) { wide_instruction(); return; }
    if (!below(20)) {           /* MOV AX, imm16; OUT 11h, AX: port_tables() */
        const bool again = pointers && rnd() & 1;       /* PUSH imm16; POP ES before it and after it */
        const uint16_t selector = (uint16_t)(8u * (FIRST_DATA + below(14)) | (rnd() & 4u) | level);
        if (again) { put(0x68); put16(selector); put(0x07); }
        put(0xB8); put16(rnd()); put(0xE7); put(0x11);
        if (again) { put(0x68); put16(selector); put(0x07); }
        return;
    }
    if (!below(20)) {                               /* through a gate */
        const uint16_t to = (uint16_t)(8u * (GATE286 + below(2)) | (below(6) ? level : below(4)));
        if (!pointers || rnd() & 1) { put(0x9A); put16(rnd()); put16(to); return; }
        const uint16_t at = (uint16_t)rnd();
        store(at); put16(rnd()); store((uint16_t)(at + 2)); put16(to); put(0xFF); put(3u << 3 | 6u); put16(at);
        return;
    }
    if (!below(8)) {
        if (!below(5)) { put(shifts || rnd() & 1 ? 0x9B : 0x9F); return; }
        put((uint8_t)(0xD8 + below(8)));            /* x87, all there is */
        modrm(-1, false);
        return;
    }
#elif defined(TEST_X87)
    if (!below(12)) {
        if (!below(5)) { put(0x9B); return; }
        put((uint8_t)(0xD8 + below(8)));
        modrm(-1, false);
        return;
    }
#endif
    if (!below(60)) {           /* 66h, 67h: XRIP's, without an operand they would lengthen */
        put(rnd() & 1 ? 0x66 : 0x67); put(0x89); put((uint8_t)(0xC0 | rnd())); return;
    }
    for (;;) {
        const uint8_t op = (uint8_t)rnd();
        switch (op) {
            case 0x00: case 0x01: case 0x02: case 0x03: case 0x08: case 0x09: case 0x0A: case 0x0B:
            case 0x10: case 0x11: case 0x12: case 0x13: case 0x18: case 0x19: case 0x1A: case 0x1B:
            case 0x20: case 0x21: case 0x22: case 0x23: case 0x28: case 0x29: case 0x2A: case 0x2B:
            case 0x30: case 0x31: case 0x32: case 0x33: case 0x38: case 0x39: case 0x3A: case 0x3B:
            case 0x84: case 0x85: case 0x86: case 0x87: case 0x88: case 0x89: case 0x8A: case 0x8B:
                put(op); modrm(-1, false); return;
            case 0x04: case 0x0C: case 0x14: case 0x1C: case 0x24: case 0x2C: case 0x34: case 0x3C: case 0xA8:
            case 0x6A: case 0xB0: case 0xB1: case 0xB2: case 0xB3: case 0xB4: case 0xB5: case 0xB6: case 0xB7:
                put(op); put((uint8_t)rnd()); return;
            case 0x05: case 0x0D: case 0x15: case 0x1D: case 0x25: case 0x2D: case 0x35: case 0x3D: case 0xA9:
            case 0x68: case 0xB8: case 0xB9: case 0xBA: case 0xBB: case 0xBC: case 0xBD: case 0xBE: case 0xBF:
            case 0xA0: case 0xA1: case 0xA2: case 0xA3:
                put(op); put16(value16()); return;
            case 0x06: case 0x0E: case 0x16: case 0x1E:
            case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46: case 0x47:
            case 0x48: case 0x49: case 0x4A: case 0x4B: case 0x4C: case 0x4D: case 0x4E: case 0x4F:
            case 0x50: case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57:
            case 0x58: case 0x59: case 0x5A: case 0x5B: case 0x5C: case 0x5D: case 0x5E: case 0x5F:
            case 0x60: case 0x61: case 0x90: case 0x91: case 0x92: case 0x93: case 0x94: case 0x95:
            case 0x96: case 0x97: case 0x98: case 0x99: case 0xC9: case 0xD7: case 0xF5: case 0xF8:
            case 0xF9: case 0xFA: case 0xFB: case 0xFC: case 0xFD: case 0xEC: case 0xED: case 0xEE: case 0xEF:
                put(op); return;
            case 0x07: case 0x1F: case 0x17:        /* POP sreg: of a good selector */
                put(0x68); put16(good_selector()); put(op); return;
            case 0x27: case 0x2F: case 0x37: case 0x3F: case 0x9C: case 0x9E: case 0x9F: case 0xD5:
                if (shifts) continue;
                put(op); if (op == 0xD5) put((uint8_t)rnd()); return;
            case 0x69: put(op); modrm(-1, false); put16(value16()); return;
            case 0x6B: put(op); modrm(-1, false); put((uint8_t)rnd()); return;
            case 0x80: case 0x82: case 0x83: put(op); modrm(-1, false); put((uint8_t)rnd()); return;
            case 0x81: put(op); modrm(-1, false); put16(value16()); return;
            case 0x8C: put(op); modrm((int)below(6), false); return;
            case 0x8D: put(op); modrm(-1, true); return;
            case 0x8E:                              /* MOV sreg, AX of a good selector */
                put(0xB8); put16(good_selector());
                put(op); put((uint8_t)(0xC0 | (uint8_t[]){ 0, 2, 3, 4, 5, 0, 3 }[below(7)] << 3)); return;
            case 0x8F: put(op); modrm(0, false); return;
            case 0xA4: case 0xA5: case 0xA6: case 0xA7: case 0xAA: case 0xAB: case 0xAC: case 0xAD: case 0xAE: case 0xAF:
                if (below(2)) {                     /* a short REP */
                    put(0xB9); put16(below(3) ? below(24) : below(700));
                    put(rnd() & 1 ? 0xF2 : 0xF3);
                    if (!below(4)) put((uint8_t[]){ 0x26, 0x2E, 0x36, 0x3E }[below(4)]);
                }
                put(op); return;
            case 0xC0: case 0xC1:
                if (!shifts) continue;
                put(op); modrm(-1, false); put((uint8_t)(rnd() & 0x3F)); return;
            case 0xD0: case 0xD1: case 0xD2: case 0xD3:
                if (!shifts) continue;
                put(op); modrm(-1, false); return;
            case 0xC4: case 0xC5: case 0x62: continue;
            case 0xC6: put(op); modrm(0, false); put((uint8_t)rnd()); return;
            case 0xC7: put(op); modrm(0, false); put16(value16()); return;
            case 0xC8: put(op); put16(below(200)); put((uint8_t)(below(3) ? 0 : below(4))); return;
            case 0xF6: case 0xF7: {
                const int f = (int)below(8);
                if (f >= 6 && shifts) continue;     /* #DE stores the flags */
                if (f == 4 && !shifts) continue;    /* MUL: AF too */
                put(op); modrm(f, false);
                if (f < 2) { put((uint8_t)rnd()); if (op & 1) put((uint8_t)rnd()); }
                return;
            }
            case 0xFE: put(op); modrm((int)below(2), false); return;
            case 0xFF: put(op); modrm((int[]){ 0, 1, 6 }[below(3)], false); return;
            case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75: case 0x76: case 0x77:
            case 0x78: case 0x79: case 0x7A: case 0x7B: case 0x7C: case 0x7D: case 0x7E: case 0x7F:
            case 0xE0: case 0xE1: case 0xE2: case 0xE3: case 0xEB:
                put(op); jump_field(1); return;
            case 0xE8: case 0xE9: put(op); jump_field(2); return;
            case 0x0F: put(op); put((uint8_t)(0x80 | below(16))); jump_field(2); return;
            case 0x9A: case 0xEA: put(op); jump_field(4); put16(0); code_len -= 2;
                code[code_len - 2] = (uint8_t)cs; code[code_len - 1] = (uint8_t)(cs >> 8); return;
            case 0xC3:                              /* PUSH target; RET */
                put(0x68); jump_field(3); code_len--; put(op); return;
            case 0xE4: case 0xE5: case 0xE6: case 0xE7: put(op); put((uint8_t)rnd()); return;
            case 0xCD: if (shifts) continue; put(op); put((uint8_t)rnd()); return;
            case 0x9D:
                if (shifts) continue;
                put(0x68);
#ifdef PROTECTED
                put16(rnd() & 0x0ED5u);
#else                                               /* now and then with TF, IOPL, NT */
                put16(rnd() & (below(8) ? 0x0ED5u : 0x7FD5u));
#endif
                put(op); return;
            case 0xF4: if (below(20)) continue; put(op); return;
            default: continue;
        }
    }
}

/* ---- one program on both ---- */
static unsigned long fast_ran, slow_ran;    /* instructions of run_guest(): in the loop, left to XRIP */
struct state { uint32_t gpr[8]; uint32_t flags, ip; uint16_t seg[6]; uint32_t base[6]; uint32_t hash, x87, cr0; unsigned long steps; uint8_t fpu[216]; };
static CPU *cpu;
static uint8_t *before, *after;
static uint32_t used;
#ifndef NO_PAGING
#define run_guest(n) RUN_GUEST(n)
static uint8_t a000_after[sizeof(a000)];
/* The memory of the next run: direct, or in pages cached pages; with fast16 or without */
static void on_memory(uint32_t pages, bool with)
{
    set_cr0(cr0 & ~CR0_PG);
    active = pages != 0;
    f16_variant = !with ? F16_ABSENT : pages ? F16_ON_PAGES : F16_DIRECT;
    fast = NULL;
    if (pages) {
        static uint32_t written = RAM_SIZE;     /* by the last program, too */
        paging_start(pages);
        memcpy(paging_file, ram, used > written ? used : written);
        written = used;
        guest_ram_base = ram_pages;
        if (with) {
            for (unsigned k = 0; k < 4u; ++k) (void)ega128_mem_read8(k * 0x7000u);      /* (some are there already) */
            ega128_fast_start(&fast16p_map);
        }
    } else {
        guest_ram_base = ram;
        ega128_select_direct_backend();
    }
    xrip_bind_memory();
}
static void off_memory(void)
{
    if (!active) return;
    if (!paging_table_right() || !ega128_paging_flush()) panic("pages");
    memcpy(ram, paging_file, used);
}
#endif

static void set(const struct state *t)
{
    memcpy(cpu->gprx, t->gpr, sizeof(t->gpr));
    x86_flags.value = t->flags;
    flags_op = 0;
    XRIP_IP = t->ip;
    memcpy(segregs, t->seg, sizeof(segregs));
    memcpy(segment_base, t->base, sizeof(t->base));
    cpu->i286_irq_shadow = false;
    cpu->native_done = false;
    pending_trap = false;
    halted = false;
    bus_hash = last_read = 0;
#ifdef PROTECTED
    set_code32(false);
    stack32 = segment_big[t->seg[regss] >> 3];
    cpl = level;
    a20_enabled = 1;                        /* (there may have been a triple fault) */
    system_tables();
    cr3 = DIRECTORY;
    set_cr0((cr0 & ~(CR0_PG | 0x0Eu)) | CR0_PE | (paging ? CR0_PG : 0u) | t->cr0);
    flush_tlb();
#elif defined(TEST_X87)
    set_cr0((cr0 & ~0x0Eu) | t->cr0);
#endif
#ifdef TEST_X87
    memcpy(cpu->fpu, x87_start, x87_bytes);
#endif
}
static void get(struct state *t)
{
    memcpy(t->gpr, cpu->gprx, sizeof(t->gpr));
    t->flags = flags_now()->value;
    t->ip = XRIP_IP & 0xFFFF;
    memcpy(t->seg, segregs, sizeof(segregs));
    memcpy(t->base, segment_base, sizeof(t->base));
    t->hash = bus_hash;
#ifdef TEST_X87
    uint8_t x87[sizeof(x87_start)];
    memcpy(x87, cpu->fpu, x87_bytes);
    uint8_t *const st = x87 + (FPU_F + 32 + 7) / 8 * 8, *const raw = st + 64, *const tags = raw + 96;       /* struct FPU */
    for (unsigned k = 0; k < 8; ++k) {
        memset(raw + 12 * k + 10, 0, 2);        /* padding */
        const bool wide = x87[FPU_WIDE] >> k & 1, own = tags[1] >> k & 1;
        if (!wide || !own) memset(st + 8 * k, 0, 8);            /* only a copy of raw, or nothing */
        if (!wide || own) memset(raw + 12 * k, 0, 12);
        if (wide && own) {              /* a double that is a float is the same (x87_quick.inc) */
            uint32_t d[2];
            memcpy(d, st + 8 * k, 8);
            const uint32_t e = d[1] >> 20 & 0x7FF;
            if (!(d[0] << 3) && (e - 897u < 254u || e == 0x7FF || !(d[0] | d[1] << 1))) {
                const uint32_t f = (d[1] & 0xC0000000u) | (d[1] << 3 & 0x3FFFFFF8u) | d[0] >> 29;
                memcpy(x87 + FPU_F + 4 * k, &f, 4);
                memset(st + 8 * k, 0, 8);
                x87[FPU_WIDE] &= ~(1u << k);
            }
        }
        if (x87[FPU_WIDE] >> k & 1) memset(x87 + FPU_F + 4 * k, 0, 4);
    }
    tags[0] = 0;
    tags[1] &= x87[FPU_WIDE];
    memcpy(t->fpu, x87, sizeof(t->fpu));
    t->x87 = 0;
    for (size_t k = 0; k < x87_bytes; ++k) t->x87 = t->x87 * 31u + x87[k];
    t->cr0 = cr0;
#endif
}
static void show(const char *name, const struct state *t)
{
    printf("%s:", name);
    for (int k = 0; k < 8; ++k) printf(" %08x", t->gpr[k]);
    printf(" fl %05x ip %04x seg", t->flags, t->ip);
    for (int k = 0; k < 6; ++k) printf(" %04x", t->seg[k]);
    printf(" bus %08x x87 %08x\n", t->hash, t->x87);
#ifdef TEST_X87
    const uint32_t *const w = (const uint32_t *)t->fpu;
    if (!t->x87) return;
    printf("        CR0 %x mode %08x wide %02x top %u cw %04x sw %04x:", t->cr0, w[0], t->fpu[FPU_WIDE], t->fpu[FPU_TOP], w[2] & 0xFFFFu, w[2] >> 16);
    for (unsigned k = 0; k < 8; ++k)
        if (!(t->fpu[FPU_WIDE] >> k & 1)) printf(" %08x", w[FPU_F / 4 + k]);
        else if (t->fpu[FPU_TAGW] >> k & 1) printf(" %08x_%08x", w[FPU_ST / 4 + 2 * k + 1], w[FPU_ST / 4 + 2 * k]);
        else printf(" %04x_%08x_%08x", w[FPU_RAW / 4 + 3 * k + 2] & 0xFFFFu, w[FPU_RAW / 4 + 3 * k + 1], w[FPU_RAW / 4 + 3 * k]);
    putchar('\n');
#endif
}

#if FAST16_JIT && !defined(JIT16_EXACT)
/* The traces take it that no stack or frame wraps around 64K: a program where
 * SP or BP comes near its ends is not compared. */
static bool strayed;
static bool astray(uint32_t v) { return (uint16_t)(v - 0x1000u) >= 0xE000u; }
#endif
static unsigned steps_of;               /* STEPS=program in the environment */
#ifdef PROTECTED
static bool sp_moved;
static void run_program(bool fast, unsigned steps)
{
    void *context[5];
    fault_point = context;
    if (__builtin_setjmp(context)) deliver_fault();
    while (!halted && steps--) {
        const uint32_t sp = XRIP_SP;
        const bool big = stack32;
        if (steps_of == now) printf("%s %04x:%04x fl %05x sp %08x ax %08x %lu\n", fast ? "f" : "x", segregs[regcs], XRIP_IP & 0xFFFF, flags_now()->value, XRIP_SP, dwordregs[regax], retired);
        if (fast) run_guest(1 + below(200));
        else run_instructions(1);
        answer();
        /* fast16 looks at SP before a batch only: an instruction that puts it
         * near the ends of 64 KB, then a push past them, is not in any program. */
        if (!fast && (big || stack32) && (uint16_t)(XRIP_SP - sp + 64u) > 128u && (uint16_t)(XRIP_SP - 0x1000u) >= 0xE000u) sp_moved = true;
#if FAST16_JIT && !defined(JIT16_EXACT)
        if (!fast && !halted && (astray(XRIP_SP) || astray(XRIP_BP))) { strayed = true; break; }
#endif
    }
}
#else
#ifndef NO_PAGING
/* After a jump to another segment, one to an IP of the old one goes anywhere;
 * neither the FPU nor the memory above used is the same again for the next run. */
static uint32_t code_at;
static bool stays, strayed;
#endif
static void run_program(bool fast, unsigned steps)
{
    while (!halted && steps--) {
        if (steps_of == now) printf("%s %04x:%04x fl %05x sp %08x ax %08x %lu\n", fast ? "f" : "x", segregs[regcs], XRIP_IP & 0xFFFF, flags_now()->value, XRIP_SP, dwordregs[regax], retired);
        if (fast) run_guest(1 + below(200));
        else run_instructions(1);
        answer();
#if FAST16_JIT && !defined(JIT16_EXACT)
        if (!fast && (astray(XRIP_SP) || astray(XRIP_BP))) { strayed = true; break; }
#endif
#ifndef NO_PAGING
        if (!fast && stays && CS_BASE + ip32 - code_at > code_len) { strayed = true; break; }
#endif
    }
}
#endif

static bool same_code(const uint8_t *now)
{
#if FAST16_JIT
    for (unsigned k = 0; k < code_len; ++k)
        if (now[k] != code[k] && !soft[k]) return false;
    return true;
#else
    return !memcmp(now, code, code_len);
#endif
}

static int program(uint32_t seed)
{
    now = seed;
    rng = seed * 2654435761u + 1u;
    for (int k = 0; k < 4; ++k) rnd();
    shifts = rnd() & 1;
    much_wide = !below(3);
    struct state t0 = {0}, x, f;
    for (int k = 0; k < 8; ++k) t0.gpr[k] = rnd() << 16 | value16();
    t0.flags = (rnd() & 0x0CD5u) | 0x0202u;
    for (int k = 0; k < 6; ++k) t0.seg[k] = (uint16_t)((below(3) << 12) | (rnd() & 0xFFFu));
#ifdef VGA_C
    if (!below(2)) t0.seg[reges] = 0xA000 + (below(4) ? 0 : below(0x1000));
    if (!below(6)) t0.seg[regds] = 0xA000 + (below(4) ? 0 : below(0x1000));
    if (!below(8)) t0.seg[regds] = t0.seg[reges] = 0xA000;
    /* DI and SI: often around the borders, where planes may be lent and where the window ends */
    if (below(2)) t0.gpr[regdi] = (below(2) ? 0xC400u : 0x10000u) + below(12) - 6u - (uint32_t)(t0.seg[reges] >= 0xA000 && t0.seg[reges] < 0xB000 ? (t0.seg[reges] - 0xA000) << 4 : 0);
    if (!below(3)) t0.gpr[regsi] = (below(2) ? 0xC400u : 0x10000u) + below(12) - 6u - (uint32_t)(t0.seg[regds] >= 0xA000 && t0.seg[regds] < 0xB000 ? (t0.seg[regds] - 0xA000) << 4 : 0);
    display_random(rnd);
    for (unsigned k = 0; k < 40u; ++k) vga_mem_write(display, rnd() & 0xFFFFu, (uint8_t)rnd());
    memset(&first_picture, 0, sizeof(first_picture));
    display_get(first_picture.state, first_picture.memory);
#else
    if (!below(12)) t0.seg[reges] = 0xA000;
    if (!below(30)) t0.seg[regds] = 0xA000;
#endif
    if (!below(40)) t0.seg[regcs] = (uint16_t)(0x9000 | below(0x1000));     /* the end of the window */
#ifndef PROTECTED
    const bool upper = !below(8);
    for (int k = 0; upper && k < 6; ++k)
        if (rnd() & 1) t0.seg[k] = (uint16_t)(0xC000u | (rnd() & 0x3FFFu));
#if EMULATE_LTEMS       /* no stack in the page frame, a device here: a RET would go anywhere */
    if (t0.seg[regss] >= 0xC000u) t0.seg[regss] |= 0x2000u;
#endif
#endif
#ifndef NO_PAGING
    video_linear = below(3) != 0;
    if (!below(6)) t0.gpr[regdi] = 0xFFF0u + below(32);     /* (the end of a segment or of a page) */
    if (!below(6)) t0.gpr[regsi] = 0x7F0u + below(32);
#if EMULATE_LTEMS
    for (int k = 0; k < 4; ++k) ems_pages[k] = (uint8_t)below(4);
#endif
#endif
    for (int k = 0; k < 6; ++k) t0.base[k] = (uint32_t)t0.seg[k] << 4;
#ifndef NO_PAGING
    /* what each register that addresses memory is for, as a rule */
    static const struct { uint8_t with, in; } places[5] = {
        { regbx, regds }, { regsi, regds }, { regdi, reges }, { regsp, regss }, { regbp, regss },
    };
    for (int k = 0; k < 5; ++k)         /* words across the end of a page */
        if (!below(4)) t0.gpr[places[k].with] |= 0x3FFu;
    for (int k = 0; k < 5; ++k)
        if ((t0.gpr[places[k].with] & 0x3FFu) == 0x3FFu) t0.gpr[places[k].with] -= t0.base[places[k].in] & 0x3FFu;
#endif
#ifdef TEST_X87
    t0.cr0 = below(12) ? 0u : (rnd() & 0x0Eu);      /* MP, EM, TS */
    x87_random();
#endif
#ifdef PROTECTED
    set_level(rnd() & 1 ? 3 : 0);
    if (!below(4)) t0.flags |= 0x3000u;             /* IOPL */
    bool video = false;
#if FAST16_JIT
    paging = !below(50);        /* (no traces) */
#else
    paging = rnd() & 1;
#endif
#if FAST16_JIT
    static unsigned its;
    if (code_alias) data_base(its, alias_was);
    code_alias = 0;
#endif
    const bool low = paging && below(4);            /* (fast16 has these) */
    for (int k = 0; k < 6; ++k) {
        unsigned s;
        do s = k == regcs ? 2 + below(FIRST_DATA - 2) : k == regss ? FIRST_DATA + below(VIDEO - FIRST_DATA)
                         : below(12) ? 2 + below(VIDEO - 2) : VIDEO;
        while (low && segment_at[s] >= 0x90000u);
        t0.seg[k] = (uint16_t)(8 * s | level);
        t0.base[k] = segment_at[s];
        video |= s == VIDEO;
    }
#if FAST16_JIT                                  /* the program writes into its code through DS or ES */
    const unsigned to_code = below(2) ? regds : reges;
    its = t0.seg[to_code] >> 3;
    if (!below(6) && its >= FIRST_DATA && its < 48u) {
        alias_was = segment_at[its];
        code_alias = to_code == regds ? 0x3E : 0x26;
        data_base(its, t0.base[regcs]);
        for (int k = 0; k < 6; ++k) if (t0.seg[k] >> 3 == its) t0.base[k] = t0.base[regcs];
    }
#endif
    if (below(8)) t0.gpr[regsp] = below(4) << 16 | (t0.gpr[regsp] & 0xFFFFu);
    sp_moved = false;
#endif
    pointers = t0.seg[reges] < 0x9000 && t0.seg[regds] < 0x9000 && t0.seg[regcs] < 0x9000;
    t0.ip = below(40) ? 0x100 + below(0xE000) : 0xFC00 + below(0x100);
#ifdef PROTECTED
    pointers = !video;
#endif
#ifndef PROTECTED
    if (t0.base[regcs] < 0xA0000u && t0.base[regcs] > 0x9FC00u) {   /* (IP would wrap, into the display) */
        t0.seg[regcs] = (uint16_t)(0x9FC0u - below(0x100u));
        t0.base[regcs] = (uint32_t)t0.seg[regcs] << 4;
    }
#endif
#if !defined(NO_PAGING) && !defined(PROTECTED)          /* across the end of a page, or up to that of the segment */
    const bool to_end = t0.base[regcs] < 0x80000u && !below(12);
    if (rnd() & 1) t0.ip = ((t0.ip & 0xFC00u) - (t0.base[regcs] & 0x3FFu) - below(below(2) ? 90 : 170)) & 0xFFFFu;
    if (t0.ip > 0xFE00u) t0.ip -= 0x200u;
#endif
    if (t0.base[regcs] < 0xA0000u && t0.base[regcs] + t0.ip > 0x9FC00u) t0.ip = (0x9FC00u - t0.base[regcs]) & 0xFFFF;

#ifndef PROTECTED
    if (t0.base[regcs] >= 0xC0000u) {
        uint32_t at = (t0.base[regcs] + t0.ip) & 0xFFFFFu;
        if (at < 0xC0000u || at > 0xFFC00u) at = 0xC0000u + below(0x8000u);
#if EMULATE_LTEMS
        if (at >= 0xCFC00u && at < 0xE0000u) at = 0xE0000u + below(0x8000u);
#endif
        if (at < t0.base[regcs] || at - t0.base[regcs] > 0xFD00u) {
            t0.seg[regcs] = (uint16_t)((at - 0x100u) >> 4);
            t0.base[regcs] = (uint32_t)t0.seg[regcs] << 4;
        }
        t0.ip = at - t0.base[regcs];
    }
#endif
#ifdef PROTECTED
    used = RAM_SIZE;
#else
    used = upper ? UPPER_USED : t0.seg[regcs] >= 0x7000 ? ALL_USED : LOW_USED;
#if !defined(NO_PAGING) && EMULATE_LTEMS
    if (upper) used = RAM_SIZE;
#endif
#endif
    code_len = n_jumps = n_insns = 0;
#if !defined(NO_PAGING) && !defined(PROTECTED)
    stays = false;
#endif
#ifdef TEST_X87
    calm = !below(3);
#if FAST16_JIT
    changing = !below(6);
    if (changing && below(2)) calm = true;
#endif
    calm_doubles = below(2);
    calm_es = !below(4);
    calm_at = (uint16_t)(below(0x10000u - CALM_SIZE) & (below(2) ? ~3u : ~0u));
#ifndef PROTECTED
    if (calm && !below(3)) {            /* the numbers right before the code or behind it, as in a .COM */
        const uint32_t to = t0.ip + (rnd() & 1 ? 0x90u + below(16) : 0u - CALM_SIZE - below(8));
        if (to <= 0x10000u - CALM_SIZE) {
            t0.seg[regds] = t0.seg[regcs];
            t0.base[regds] = t0.base[regcs];
            calm_at = (uint16_t)to;
        }
    }
    if (calm && calm_es) { t0.seg[reges] = t0.seg[regds]; t0.base[reges] = t0.base[regds]; }
#endif
#endif
#ifndef NO_PAGING       /* (long enough for full batches up to the end of a page) */
    const unsigned count = below(4) ? 1 + below(24) : 30 + below(30);
#else
    const unsigned count = 1 + below(24);
#endif
#if FAST16_JIT
    memset(soft, 0, sizeof(soft));
    n_soft = n_soft_writes = 0;
    starts[n_insns++] = 0;      /* a jump: the head of a trace */
    put(0xEB); put(0);
#endif
    while (n_insns < count) {
        starts[n_insns] = code_len;
        instruction(t0.seg[regcs]);
        n_insns++;
    }
    starts[n_insns] = code_len;
#if FAST16_JIT
    /* DEC BYTE CS:[counter]; JNZ the first instruction: the paths change */
#if FAST16_JIT && defined(TEST_X87)
    const unsigned times = changing ? 9 : below(4) ? 2 + below(8) : 1;
#else
    const unsigned times = below(4) ? 2 + below(8) : 1;
#endif
    put(0x2E); put(0xFE); put(0x0E); put16(t0.ip + code_len + 7);
    put(0x0F); put(0x85); put16(-(int)code_len);        /* back to 2 */
#endif
    put(0xF4);
#if !defined(NO_PAGING) && !defined(PROTECTED)
    if (to_end) t0.ip = 0x10000u - code_len;
#endif
#if FAST16_JIT
    uint32_t to = 0;
    for (unsigned k = 0; k < n_soft_writes; ++k) {
        const unsigned field = soft_writes[k] & ~SOFT_SAME;
        if (field == soft_writes[k]) to = (t0.ip + (n_soft ? soft_at[below(n_soft)] : code_len + 1u + 2u * k)) & 0xFFFF;
        code[field] = (uint8_t)to;
        code[field + 1] = (uint8_t)(to >> 8);
    }
#endif
    for (unsigned k = 0; k < n_jumps; ++k) {        /* forward, to an instruction */
        const struct jump *j = &jumps[k];
        const unsigned to = starts[j->insn + 1 + below(n_insns - j->insn)];
        const uint32_t ip = (t0.ip + to) & 0xFFFF;
        if (j->size == 1) {
            const int d = (int)to - (int)(j->at + 1);
            code[j->at] = d > 127 ? 0 : (uint8_t)d;
        } else if (j->size == 2) {
            const int d = (int)to - (int)(j->at + 2);
            code[j->at] = (uint8_t)d; code[j->at + 1] = (uint8_t)(d >> 8);
        } else {
            uint32_t to_ip = ip;
#if !defined(NO_PAGING) && !defined(PROTECTED)
            if (j->size == 4 && ip >= 0x100u && !below(3)) {    /* the same place in another segment */
                const uint32_t k = 1u + below(16), cs = (code[j->at + 2] | (uint32_t)code[j->at + 3] << 8) + k;
                to_ip -= k * 16u;
                stays = true;
                code[j->at + 2] = (uint8_t)cs; code[j->at + 3] = (uint8_t)(cs >> 8);
            }
#endif
            code[j->at] = (uint8_t)to_ip; code[j->at + 1] = (uint8_t)(to_ip >> 8);
        }
    }
    const uint32_t at = t0.base[regcs] + t0.ip;
#ifdef TEST_X87
    uint32_t numbers = 0;
    if (calm) {                                     /* (not over what the program needs) */
        const uint32_t to = t0.base[regds] + calm_at;
#ifdef PROTECTED
        const bool free = to + CALM_SIZE <= TABLES || to >= TABLES + 0x10000u;
#else
        const bool free = to >= 0x1000u;
#endif
        if (free && (to < 0x9F000u || to - 0x100000u < RAM_SIZE - 0x101000u) && (to >= at + code_len + 1u || to + CALM_SIZE <= at)) x87_numbers(ram + (numbers = to));
    }
#endif
    uint8_t keep[sizeof(code)];
    memcpy(keep, ram + at, code_len);
    memcpy(ram + at, code, code_len);
#if FAST16_JIT
    const uint8_t beyond = ram[at + code_len];
    ram[at + code_len] = (uint8_t)times;
#endif
#ifdef PROTECTED
    page_tables(at);
#endif
    memcpy(before, ram, used);

    bool ended = true;
    int bad = 0;
#if FAST16_JIT
    if (!below(64)) jit16_reset();      /* (else the traces of other programs stay in the arena) */
#ifdef VGA_C
    stub_timer.timerawl += 5000u;
#elif VGA_LENDS
    if (!below(16)) {                   /* the display memory: lent, more of it, or back */
        static const uint32_t rooms[4] = { 0, 0xF000u, 0x30000u, JIT32_BIG };
        vga_lend_room = rooms[below(4)];
    }
    stub_timer.timerawl += 5000u;
    vga_lent_look = true;
#endif
    bool written = true;
    const unsigned runs = 4;
#elif !defined(NO_PAGING)
    const unsigned runs = 4;        /* on pages and on direct memory; XRIP, then with fast16 */
#else
    const unsigned runs = 1;
#endif
    for (unsigned run = 0; run < runs && ended && !bad; ++run) {
        struct state t = t0;
        if (run & 1) {
            for (int k = 0; k < 8; ++k) t.gpr[k] = rnd() << 16 | value16();
            t.flags = (rnd() & 0x0CD5u) | 0x0202u;
            if (run == 3u && seed % 3u == 1u) t.cr0 = rnd() & 0x0Eu;    /* (there are traces of it already) */
#ifdef TEST_X87
            if (run == 3u && seed % 3u == 2u) x87_control();
#endif
        }
#if FAST16_JIT && !defined(JIT16_EXACT)
        t.gpr[regsp] = 0x3000u + below(0xA000u);
        t.gpr[regbp] = 0x3000u + below(0xA000u);
        if (rnd() & 1) { t.gpr[regsp] &= ~1u; t.gpr[regbp] = t.gpr[regsp] + 2u * below(64); }
        strayed = false;
#endif
#ifndef NO_PAGING
        on_memory(0, false);
        memset(a000, 0, sizeof(a000));
#ifndef PROTECTED
        code_at = at;
        strayed = false;
#endif
        const unsigned long retired0 = retired;
#endif
#ifdef VGA_C
        display_put(first_picture.state, first_picture.memory);
#endif
        set(&t);
        run_program(false, 20000);
        /* A program that changed its own code is not compared: XRIP fetches a
         * REP instruction again for every element, the 386 and fast16 do not. */
        ended = halted && same_code(ram + at);
#ifdef PROTECTED
        ended &= !sp_moved && protected_mode;       /* (after a triple fault it runs anything, and stores AF) */
#endif
#if FAST16_JIT && !defined(JIT16_EXACT)
        ended &= !strayed;
#elif !defined(NO_PAGING) && !defined(PROTECTED)
        ended &= !strayed;
#endif
        get(&x);
#ifndef NO_PAGING
        x.steps = retired - retired0;
        memcpy(a000_after, a000, sizeof(a000));
#endif
        memcpy(after, ram, used);
        memcpy(ram, before, used);
#ifdef VGA_C
        display_get(last_picture.state, last_picture.memory);
        display_put(first_picture.state, first_picture.memory);
#endif
        if (ended) {
            memcpy(ram + at, code, code_len);
#if FAST16_JIT
            if (written) {
                xlat_note_host_write(at, code_len);
                jit32_note_write(at, code_len);
#ifdef TEST_X87
                if (numbers) {
                    xlat_note_host_write(numbers, CALM_SIZE);
                    jit32_note_write(numbers, CALM_SIZE);
                }
#endif
            }
#endif
#ifndef NO_PAGING
            on_memory(run & 1 ? 0 : 5u + below(28), run & 2);
#ifndef PROTECTED
            if (!(run & 1) && below(2)) {       /* the pages that it is to use are there */
                for (int k = 0; k < 10; ++k) {
                    const uint32_t to = t0.base[places[k / 2].in] + (uint16_t)(t0.gpr[places[k / 2].with] + (k & 1));
                    if (to < 0xA0000u) (void)ega128_mem_read8(to);
                }
                (void)ega128_mem_read8(at);
                if (at + code_len < 0xA0000u) (void)ega128_mem_read8(at + code_len);
            }
#endif
            arm_native_app_depth = !below(4);
#ifdef PROTECTED    /* physical pages in the cache, where the linear ones are others */
            for (unsigned k = 0; k < 8u; ++k)
                if (changed_pages[k] && !VGA_WINDOW(changed_pages[k])) (void)ega128_mem_read8(changed_pages[k]);
#endif
            memset(a000, 0, sizeof(a000));
#endif
            set(&t);
            const unsigned long r0 = retired, f0 = fast16_retired;
            run_program(true, 5000);
#ifndef NO_PAGING
            if (run & 2)
#endif
            { fast_ran += fast16_retired - f0; slow_ran += retired - r0 - (fast16_retired - f0); }
            get(&f);
#ifdef VGA_C
            lent_programs += display_lent();
            display_get(a_picture.state, a_picture.memory);
            if (memcmp(&a_picture, &last_picture, sizeof(a_picture))) {
                f.hash = ~x.hash;
                for (uint32_t i = 0, n = 0; i < sizeof(a_picture.memory) && n < 8; ++i)
                    if (a_picture.memory[i] != last_picture.memory[i]) { printf("  display [%05x] xrip %02x fast16 %02x\n", i, last_picture.memory[i], a_picture.memory[i]); ++n; }
            }
#endif
#ifndef NO_PAGING
            f.steps = run & 2 ? x.steps : retired - r0;     /* (a REP is one instruction for fast16) */
            off_memory();
            if (memcmp(a000, a000_after, sizeof(a000))) f.hash = ~x.hash;
#endif
#if FAST16_JIT
            written = memcmp(ram + at, code, code_len) != 0;
#endif
            const uint32_t mask = shifts ? ~0x10u : ~0u;
            x.flags &= mask; f.flags &= mask;
#ifdef PROTECTED
            if (shifts && f.seg[regcs] == 8)        /* AF in the flags that a fault pushed */
                for (unsigned k = 4; k < 8; k += 2) {
                    const uint32_t w = f.base[regss] + ((f.gpr[4] + k) & (segment_big[f.seg[regss] >> 3] ? UINT32_MAX : 0xFFFFu));
                    if (w < used) after[w] = (uint8_t)((after[w] & ~0x10) | (ram[w] & 0x10));
                    else f.hash = x.hash;               /* (or in a device) */
                }
#elif defined(TEST_X87)
            if (shifts && f.seg[regcs] == 0xF000) {     /* and that #NM did */
                const uint32_t w = f.base[regss] + ((f.gpr[4] + 4u) & 0xFFFFu);
                if (w < used) after[w] = (uint8_t)((after[w] & ~0x10) | (ram[w] & 0x10));
            }
#endif
#ifdef PROTECTED
            same_tables(after);
#endif
            const bool memory = memcmp(after, ram, used) != 0;
            if (memcmp(&x, &f, sizeof(x)) || memory || !halted) {
                bad = 1;
                printf("program %u, run %u, differs%s%s\n", seed, run, memory ? " (memory)" : "", halted ? "" : " (no end)");
    #if FAST16_JIT
            if (getenv("TRACES")) jit16_dump(getenv("TRACES"));
#endif
            show("start ", &t); show("xrip  ", &x); show("fast16", &f);
                for (unsigned k = 0; k <= n_insns; ++k) {
                    printf("  %04x:", (t0.ip + starts[k]) & 0xFFFF);
                    for (unsigned i = starts[k]; i < (k < n_insns ? starts[k + 1] : code_len); ++i) printf(" %02x", code[i]);
                    printf("\n");
                }
                if (memory)
                    for (uint32_t i = 0, n = 0; i < used && n < 8; ++i)
                        if (after[i] != ram[i]) { printf("  [%05x] xrip %02x fast16 %02x\n", i, after[i], ram[i]); ++n; }
            }
            memcpy(ram, before, used);
        }
    }
    memcpy(ram + at, keep, code_len);
#if FAST16_JIT
    ram[at + code_len] = beyond;
#endif
    return bad ? -1 : ended;
}

/* ---- benchmark: guest programs on one of the two ---- */
static const uint8_t bench_code[] = {
#include "bench_code.h"
};
static int bench(bool fast, bool irqs)
{
    memset(ram, 0, ALL_USED);
    memcpy(ram + 0x10100, bench_code, sizeof(bench_code));
    struct state t = {0};
    for (int k = 0; k < 6; ++k) { t.seg[k] = 0x1000; t.base[k] = 0x10000; }
    t.seg[regss] = 0x2000; t.base[regss] = 0x20000;
    t.seg[regds] = 0x3000; t.base[regds] = 0x30000;
    t.seg[reges] = 0x4000; t.base[reges] = 0x40000;
    t.ip = 0x100; t.gpr[4] = 0xFFF0; t.flags = 0x202;
    set(&t);
    retired = 0;
    /* INT 60h, the IRQ's vector: PUSH AX; INC WORD CS:[0]; POP AX; IRET */
    static const uint8_t handler[] = { 0, 0, 0x50, 0x2E, 0xFF, 0x06, 0, 0, 0x58, 0xCF };
    memcpy(ram + 0x5100, handler, sizeof(handler));
    memcpy(ram + 4 * 0x60, (const uint8_t[]){ 2, 0, 0x10, 0x05 }, 4);
    unsigned raised = 0, calls = 0;
    while (!halted) {
        if (irqs && !cpu->intr && ++calls % 3 == 0) { cpu->intr = true; ++raised; }
        if (fast) run_guest(1 + calls * 37 % 200);
        else run_instructions(128);
    }
    const unsigned taken = ram[0x5100] | ram[0x5101] << 8;
    printf("%s: %lu guest instructions, AX=%04x DX=%04x\n", fast ? "fast16" : "xrip", retired,
           cpu->gprx[0].r16, cpu->gprx[2].r16);
    if (irqs)
        printf("IRQs: %u raised, %u taken%s\n", raised, taken, cpu->intr ? ", one pending" : "");
    return !irqs || taken + cpu->intr == raised ? 0 : 1;
}

#ifndef PROTECTED
/* ---- when does an IRQ come that was raised while IF was off? ----
 * What lets it in: STI, POPF, IRET; what makes it wait: an instruction after
 * STI and after a load of SS. Its handler notes where it came. */
static void some(unsigned n)            /* instructions of one or two bytes */
{
    static const uint8_t kinds[][2] = { { 0x90 }, { 0x40 }, { 0x4B }, { 0x89, 0xC3 }, { 0x01, 0xD8 }, { 0x11, 0xD2 }, { 0x9C }, { 0x58 }, { 0x9F }, { 0x9E }, { 0xF8 }, { 0x43 } };
    while (n--) {
        const unsigned k = below(sizeof(kinds) / sizeof(kinds[0]));
        put(kinds[k][0]);
        if (kinds[k][1]) put(kinds[k][1]);
        if (kinds[k][0] == 0x9C) put(0x58);        /* PUSHF, POP AX */
        if (kinds[k][0] == 0x58) { code[code_len - 1] = 0x50; put(0x58); }
    }
}
static int when(unsigned n, unsigned seed)
{
    /* CS = 510h: [0] = notes, PUSH BP; MOV BP,SP; PUSH AX; PUSH SI; MOV SI,CS:[0]; MOV AX,[BP+2]; MOV CS:[SI+100h],AX;
     * MOV AX,[BP+6]; MOV CS:[SI+102h],AX; ADD WORD CS:[0],4; MOV AL,20h; OUT E1h,AL; POP SI; POP AX; POP BP; IRET */
    static const uint8_t handler[] = { 0, 0, 0x55, 0x8B, 0xEC, 0x50, 0x56, 0x2E, 0x8B, 0x36, 0, 0, 0x8B, 0x46, 2, 0x2E, 0x89, 0x84, 0, 1,
        0x8B, 0x46, 6, 0x2E, 0x89, 0x84, 2, 1, 0x2E, 0x83, 6, 0, 0, 4, 0xB0, 0x20, 0xE6, 0xE1, 0x5E, 0x58, 0x5D, 0xCF };
    /* INT 1: PUSH BP; MOV BP,SP; AND WORD [BP+6],FEFFh; POP BP; INC WORD CS:[F0h]; IRET */
    static const uint8_t trap[] = { 0x55, 0x8B, 0xEC, 0x81, 0x66, 6, 0xFF, 0xFE, 0x5D, 0x2E, 0xFF, 6, 0xF0, 0, 0xCF };
    unsigned bad = 0, taken = 0;
    unsigned long in_loop = 0;
    for (unsigned k = 0; k < n && bad < 5; ++k) {
        rng = (seed + k) * 2654435761u + 1u;
        for (int j = 0; j < 4; ++j) rnd();
        code_len = 0;
        put(0xB9); put16(1 + below(6));         /* MOV CX: so many rounds */
        const unsigned start = code_len;
        for (unsigned parts = 1 + below(5); parts--;) {
            put(0xFA);
            some(below(4));
            put(0xE6); put(0xE1);
            some(below(3) ? below(4) : below(40));
            const uint16_t popped = (uint16_t)((rnd() & 0x0CD5u) | (below(6) ? 0x202u : 2u) | (below(6) ? 0u : rnd() & 0x7100u));
            switch (below(9)) {
                case 0: case 1: put(0xFB); break;                       /* STI */
                case 2: case 3: put(0x68); put16(popped); if (!below(3)) put(0x2E); put(0x9D); break;   /* POPF */
                case 4:                                                 /* IRET */
                    put(0x68); put16(popped); put(0x0E); put(0x68); put16(0x100u + code_len + 3u); put(0xCF); break;
                case 5: put(0x8C); put(0xD0); put(0xFB); put(0x8E); put(0xD0); break;   /* MOV AX,SS; STI; MOV SS,AX */
                case 6: put(0x16); put(0xFB); put(0x17); break;         /* PUSH SS; STI; POP SS */
                case 7: put(0xFB); put(0x2E); put(0xA1); put16(0x100); break;   /* STI; MOV AX,CS:[100h] */
                default: put(0xFB); put(0xFA); break;                   /* STI; CLI: only one of them */
            }
            some(below(5));
        }
        put(0x49); put(0x0F); put(0x85); put16(start - (code_len + 2u));        /* DEC CX; JNZ start */
        put(0xFA); put(0xE6); put(0xE1); put(0xFB); put(0xF4);          /* CLI; OUT; STI; HLT: it ends the HLT */
        put(0xFA); put(0xF4);
        struct state t = {0}, x = {0}, f = {0};
        for (int j = 0; j < 6; ++j) { t.seg[j] = 0x1000; t.base[j] = 0x10000; }
        t.seg[regss] = 0x2000; t.base[regss] = 0x20000;
        t.ip = 0x100; t.gpr[4] = 0x8000; t.flags = 0x202;
        for (int fast = 0; fast < 2; ++fast) {
            memset(ram + 0x5100, 0, 0x4000);
            memset(ram + 0x27000, 0, 0x1000);
            memcpy(ram + 0x5100, handler, sizeof(handler));
            memcpy(ram + 0x5160, trap, sizeof(trap));
            memcpy(ram + 4 * 0x60, (const uint8_t[]){ 2, 0, 0x10, 0x05 }, 4);
            memcpy(ram + 4, (const uint8_t[]){ 0x60, 0, 0x10, 0x05 }, 4);
            memcpy(ram + 0x10100, code, code_len);
#if FAST16_JIT
            jit16_flush();
#endif
            set(&t);
            raises = 40 + 60u * (k & 1u);
            cpu->intr = false;
            for (unsigned steps = 0; (!halted || (cpu->intr && ifl)) && steps < 20000; ++steps) {
                if (fast) run_guest(1 + below(200));
                else run_instructions(1);
            }
            get(fast ? &f : &x);
            (fast ? &f : &x)->steps = cpu->intr;
            if (!fast) memcpy(after, ram + 0x5100, 0x4000), memcpy(after + 0x4000, ram + 0x27000, 0x1000);
        }
        taken += (after[0] | after[1] << 8) / 4u;
        if (memcmp(&x, &f, sizeof(x)) || memcmp(after, ram + 0x5100, 0x4000) || memcmp(after + 0x4000, ram + 0x27000, 0x1000)) {
            bad++;
            printf("when: program %u differs\n", seed + k);
            for (unsigned j = 0; j < code_len; ++j) printf("%02x%s", code[j], j + 1u < code_len ? " " : "\n");
            show("xrip", &x); show("fast", &f);
            for (unsigned j = 0; j < 4u; ++j)
                printf("  IRQ %u: at %02x%02x, %02x%02x\n", j, after[0x101 + 4 * j], after[0x100 + 4 * j], ram[0x5201 + 4 * j], ram[0x5200 + 4 * j]);
        }
    }
    raises = 0;
    cpu->intr = false;
    in_loop = fast16_retired;
    printf("when: %u programs, %u differ; %u IRQs, %lu instructions in the loop\n", n, bad, taken, in_loop);
    return bad != 0;
}

/* ---- shifts and their flags: C O Z S P, each by a branch over a MOV, now
 * and then behind others that change some of the flags or none ---- */
static void operand(unsigned field, bool wide)
{
    static const uint8_t places[][2] = { { 0x46, 0xF0 }, { 0x46, 0xF1 }, { 0x07, 0 }, { 0x04, 0 }, { 0x47, 6 } };     /* [BP-16], [BP-15], [BX], [SI], [BX+6] */
    if (below(4)) {
        const unsigned k = below(5);
        put(places[k][0] | field << 3);
        if (places[k][0] >= 0x40) put(places[k][1]);
    } else {                            /* not BX, SP, BP, SI: AX DX, or DI for a word */
        static const uint8_t words[] = { 0, 2, 7 }, bytes[] = { 0, 2, 4, 6 };
        put(0xC0 | field << 3 | (wide ? words[below(3)] : bytes[below(4)]));
    }
}
static int flags_test(unsigned n, unsigned seed)
{
    unsigned bad = 0;
    for (unsigned k = 0; k < n && bad < 5; ++k) {
        rng = (seed + k) * 2654435761u + 1u;
        for (int j = 0; j < 4; ++j) rnd();
        code_len = 0;
        for (unsigned parts = 1 + below(5); parts--;) {
            const bool wide = below(4) != 0;
            const unsigned what = (unsigned[]){ 2, 3, 3, 4, 5, 5, 7, 7, 0, 1, 1 }[below(11)];
            if (below(2)) { put(0x81); put(0x46); put(0xF0); put16(rnd()); }    /* ADD [BP-16], x */
            if (below(3)) {                             /* by one, or by n (RCL, RCR and O: only by one is defined) */
                put(wide ? 0xD1 : 0xD0); operand(what, wide);
            } else if (what >= 4 || what < 2) { put(wide ? 0xC1 : 0xC0); operand(what, wide); put(1 + below(what < 2 ? 16 : 7)); }
            if (!below(3)) { put(0xD1); operand(what == 4 ? 2 : 3, true); }     /* the other half of a long */
            for (unsigned looks = below(6); looks--;) {
                static const uint8_t tests[] = { 0x72, 0x73, 0x74, 0x75, 0x78, 0x79, 0x7A, 0x7B, 0x70, 0x71 };
                put(tests[below(10)]); put(2); put(0xB0 | (uint8_t[]){ 0, 2, 4, 6 }[below(4)]); put(rnd());   /* AL DL AH DH */
                if (!below(4)) { put(0x89); put(0x47); put(0x20 + 2 * below(8)); }      /* MOV [BX+n], AX */
                if (!below(6)) put(0x47);               /* INC DI: C stays */
            }
        }
        put(0x49); put(0x0F); put(0x85); put16(0u - (code_len + 2u));   /* DEC CX; JNZ start */
        put(0xF4);
        struct state t = {0}, x = {0}, f = {0};
        for (int j = 0; j < 6; ++j) { t.seg[j] = 0x1000; t.base[j] = 0x10000; }
        t.seg[regss] = 0x2000; t.base[regss] = 0x20000; t.seg[regds] = 0x3000; t.base[regds] = 0x30000;
        for (int j = 0; j < 8; ++j) t.gpr[j] = value16();
        t.gpr[regcx] = 3 + below(12); t.gpr[regsp] = 0x8000; t.gpr[regbp] = 0x7000; t.gpr[regbx] = 0x4000; t.gpr[regsi] = 0x4002;
        t.ip = 0x100; t.flags = 0x202 | (rnd() & 0x8D5u);
        uint8_t data[64];
        for (unsigned j = 0; j < sizeof(data); ++j) data[j] = below(3) ? rnd() : below(2) ? 0 : 0xFF;
        for (int fast = 0; fast < 2; ++fast) {
            memcpy(ram + 0x26FE0, data, 32); memcpy(ram + 0x34000, data, 64);
            memcpy(ram + 0x10100, code, code_len);
#if FAST16_JIT
            jit16_flush();
#endif
            set(&t);
            for (unsigned steps = 0; !halted && steps < 20000; ++steps) {
                if (fast) run_guest(1 + below(200));
                else run_instructions(1);
            }
            get(fast ? &f : &x);
            if (!fast) memcpy(after, ram + 0x26FE0, 32), memcpy(after + 32, ram + 0x34000, 64);
        }
        x.flags &= ~0x10u; f.flags &= ~0x10u;           /* (A is not defined) */
        if (memcmp(&x, &f, sizeof(x)) || memcmp(after, ram + 0x26FE0, 32) || memcmp(after + 32, ram + 0x34000, 64)) {
            bad++;
            printf("flags: program %u differs\n", seed + k);
            for (unsigned j = 0; j < code_len; ++j) printf("%02x%s", code[j], j + 1u < code_len ? " " : "\n");
            show("xrip", &x); show("fast", &f);
        }
    }
    printf("flags: %u programs, %u differ\n", n, bad);
    return bad != 0;
}

/* ---- CMPS and SCAS: blocks that are equal but for some bytes, up to and
 * beyond the end of a segment, both ways ---- */
static uint16_t in_a_segment(void) { return below(3) ? rnd() : below(2) ? 0xFFFFu - below(40) : below(40); }
static int compares_test(unsigned n, unsigned seed)
{
    static uint8_t blocks[0x10000];
    unsigned bad = 0;
    for (unsigned k = 0; k < n && bad < 5; ++k) {
        rng = (seed + k) * 2654435761u + 1u;
        for (int j = 0; j < 4; ++j) rnd();
        if (!(k & 63u))
            for (unsigned j = 0; j < sizeof(blocks); ++j) blocks[j] = below(12) ? 0x20 : rnd();
        code_len = 0;
        for (unsigned parts = 1 + below(3); parts--;) {
            const uint16_t si = in_a_segment(), di = below(2) ? si : in_a_segment();
            put(0xBE); put16(si); put(0xBF); put16(di);         /* MOV SI, DI, CX, AX */
            put(0xB9); put16(below(4) ? below(60) : below(4) ? below(2000) : 0);
            put(0xB8); put(below(2) ? 0x20 : blocks[(di + below(40)) & 0xFFFFu]); put(below(3) ? 0x20 : rnd());
            if (!below(5)) put(0xFD);                           /* STD */
            if (below(5)) put(below(2) ? 0xF2 : 0xF3);
            if (!below(5)) put((uint8_t[]){ 0x26, 0x36, 0x3E }[below(3)]);
            put((uint8_t[]){ 0xA6, 0xA7, 0xAE, 0xAF }[below(4)]);
            for (unsigned looks = below(4); looks--;) {
                static const uint8_t tests[] = { 0x72, 0x73, 0x74, 0x75, 0x78, 0x79, 0x7A, 0x7B, 0x70, 0x71 };
                put(tests[below(10)]); put(1); put(0x43);       /* Jcc over INC BX */
            }
            put(0x51); put(0x56); put(0x57); put(0x53);         /* PUSH CX, SI, DI, BX */
            if (below(2)) put(0x9C);                            /* PUSHF */
            put(0xFC);                                          /* CLD */
        }
        put(0x4D); put(0x0F); put(0x85); put16(0u - (code_len + 2u));   /* DEC BP; JNZ start */
        put(0xF4);
        struct state t = {0}, x = {0}, f = {0};
        static const uint16_t segments[6] = { 0x4000, 0x1000, 0x2000, 0x3000, 0, 0 };
        for (int j = 0; j < 6; ++j) { t.seg[j] = segments[j]; t.base[j] = (uint32_t)segments[j] << 4; }
        for (int j = 0; j < 8; ++j) t.gpr[j] = value16();
        t.gpr[regbp] = 2 + below(8); t.gpr[regsp] = 0x8000;
        t.ip = 0x100; t.flags = 0x202 | (rnd() & 0x8D5u);
        const unsigned another = below(0x10000);
        for (int fast = 0; fast < 2; ++fast) {
            memcpy(ram + 0x20000, blocks, sizeof(blocks)); memcpy(ram + 0x30000, blocks, sizeof(blocks)); memcpy(ram + 0x40000, blocks, sizeof(blocks));
            for (unsigned j = another & 63u; j < 0x10000u; j += 64u + (another >> 8)) ram[0x40000 + j] ^= 0x81;
            memcpy(ram + 0x10100, code, code_len);
#if FAST16_JIT
            jit16_flush();
#endif
            set(&t);
            for (unsigned steps = 0; !halted && steps < 200000; ++steps) {
                if (fast) run_guest(1 + below(200));
                else run_instructions(1);
            }
            get(fast ? &f : &x);
            if (!fast) memcpy(after, ram + 0x27E00, 512);
        }
        if (memcmp(&x, &f, sizeof(x)) || memcmp(after, ram + 0x27E00, 512)) {
            bad++;
            printf("compares: program %u differs\n", seed + k);
            for (unsigned j = 0; j < code_len; ++j) printf("%02x%s", code[j], j + 1u < code_len ? " " : "\n");
            show("xrip", &x); show("fast", &f);
            for (unsigned j = 512; j; j -= 2)
                if (memcmp(after + j - 2, ram + 0x27E00 + j - 2, 2)) {
                    printf("  pushed as %u: %02x%02x, %02x%02x\n", (512 - j) / 2 + 1, after[j - 1], after[j - 2], ram[0x27E00 + j - 1], ram[0x27E00 + j - 2]);
                    break;
                }
        }
    }
    printf("compares: %u programs, %u differ\n", n, bad);
    return bad != 0;
}

/* ---- native_interrupt(): one INT in protected mode, everything about it
 * right for the short way but, in half of the cases, one thing ---- */
static int native_test(unsigned n, unsigned seed)
{
    enum { AT = 0x80000,                /* the tables */
           ALL_RIGHT = 0, FUNCTION, VECTOR, HOOK, V86, WIDE_EDI, NULL_ES, NOT_300, OTHER_INT, OWN_GATE, WRONGS };
    unsigned bad = 0, taken = 0;
    for (unsigned k = 0; k < n && bad < 5; ++k) {
        rng = (seed + k) * 2654435761u + 1u;
        for (int j = 0; j < 4; ++j) rnd();
        const bool simulated = below(2), bank = !below(3), wide = below(3) != 0;
        const uint8_t inner = bank ? 0x10 : 0x33;
        unsigned wrong = below(2) ? ALL_RIGHT : 1u + below(WRONGS - 1u);
        if (!simulated && (wrong == WIDE_EDI || wrong == NULL_ES || wrong == NOT_300 || wrong == OTHER_INT)) wrong = ALL_RIGHT;
        if ((simulated && wrong == OWN_GATE) || (wide && wrong == WIDE_EDI)) wrong = ALL_RIGHT;
        /* the GDT: 08 code, 10 data, 18 the host's code, 20 data that has a base */
        memset(ram + AT, 0, 0x1000);
        const uint32_t code[2] = { 0x0000FFFFu, wide ? 0x00CF9B00u : 0x008F9B00u }, data[2] = { 0x0000FFFFu, 0x00CF9300u };
        const uint32_t host[2] = { 0x0000FFFFu, 0x001F9B1Fu }, based[2] = { 0x4560FFFFu, 0x00CF9311u };
        memcpy(ram + AT + 8, code, 8); memcpy(ram + AT + 0x10, data, 8);
        memcpy(ram + AT + 0x18, host, 8); memcpy(ram + AT + 0x20, based, 8);
        for (unsigned v = 0; v < 256; ++v)
            memcpy(ram + AT + 0x800 + 8 * v, (uint32_t[2]){ 0x00180000u | 4u * v, 0x8E00u }, 8);
        if (below(2)) memcpy(ram + AT + 0x800 + 8 * 0x31, (uint32_t[2]){ 0x00180000u | 0x3000u, 0x8E00u }, 8);      /* as DOS/4GW has it */
        if (wrong == OWN_GATE) memcpy(ram + AT + 0x800 + 8 * inner, (uint32_t[2]){ 0x00180000u | 0x4000u, 0x8E00u }, 8);
        gdtr.base = AT; gdtr.limit = 0x2F; idtr.base = AT + 0x800; idtr.limit = 0x7FF; ldtr_selector = 0;
        /* the vectors of real mode */
        *(uint32_t *)(ram + 4 * inner) = (uint32_t)NATIVE_BIOS_STUB_SEG << 16 | NATIVE_BIOS_STUB_OFF_FOR(inner);
        if (bank || !below(3)) {                /* by way of a JMP */
            const uint32_t to = *(uint32_t *)(ram + 4 * inner);
            ram[0xFF065] = 0xEA; memcpy(ram + 0xFF066, &to, 4);
            *(uint32_t *)(ram + 4 * inner) = 0xF000F065u;
        }
        if (wrong == VECTOR) *(uint32_t *)(ram + 4 * inner) = 0x12340056u;
        static cpu_int_hook_t none;
        cpu->int_hooks[inner] = wrong == HOOK ? &none : NULL;
        uint32_t want[8], call[13];
        for (unsigned j = 0; j < 8; ++j) { cpu->gprx[j].r32 = rnd() ^ rnd() << 16; native_leaves[j] = below(4) ? rnd() : 0xFFFFFFFFu; }
        for (unsigned j = 0; j < 13; ++j) call[j] = rnd() ^ rnd() << 16;
        static const uint8_t mouse[] = { 3, 4, 5, 6, 0x0B }, others[] = { 0, 1, 2, 7, 9, 0x0C, 0x14, 0x20 };
        static const uint8_t text[] = { 1, 2, 3, 5, 6, 7, 8, 9, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F }, no_text[] = { 0, 4, 0x10, 0x11, 0x12, 0x13, 0x1A, 0x8E };
        const uint32_t function = wrong == FUNCTION ? (bank ? below(2) ? 0x4F00u + below(5) : (uint32_t)no_text[below(8)] << 8 | below(256) : others[below(8)]) :
                                  bank ? below(4) ? (uint32_t)text[below(14)] << 8 | below(256) : 0x4F05u : mouse[below(5)];
        cr0 = CR0_PE; protected_mode = 1; cpl = 0; stack32 = 1;
        const bool other_es = below(2);
        segregs[regcs] = 8; segment_base[regcs] = 0; segregs[regss] = segregs[regds] = 0x10; segment_base[regss] = segment_base[regds] = 0;
        segregs[reges] = other_es ? 0x20 : 0x10; segment_base[reges] = other_es ? 0x114560 : 0;
        set_code32(wide);
        dwordregs[regsp] = 0x9000;
        if (simulated) {
            call[7] = (call[7] & 0xFFFF0000u) | function;
            dwordregs[regax] = (dwordregs[regax] & 0xFFFF0000u) | (wrong == NOT_300 ? 0x0301u : 0x0300u);
            dwordregs[regbx] = (dwordregs[regbx] & 0xFFFFFF00u) | (wrong == OTHER_INT ? 0x21 : inner);
            dwordregs[regdi] = other_es && wide ? 0x1000u + below(0x70000) : below(0x8000) + 0x7000u;
            if (wrong == WIDE_EDI) dwordregs[regdi] |= 0x10000u;
            if (wrong == NULL_ES) segregs[reges] = 0;
        } else {
            dwordregs[regax] = (dwordregs[regax] & 0xFFFF0000u) | function;
        }
        const uint32_t at = segment_base[reges] + dwordregs[regdi];
        if (simulated) for (unsigned j = 0; j < 13; ++j) mem_write32(at + 4 * j, call[j]);
        v86_ran = wrong == V86;
        x86_flags.value = 0x3202 | (rnd() & 0x8D5u); flags_op = 0;
        const uint32_t flags = x86_flags.value;
        XRIP_IP = firstip = 0x5678; first_esp = 0x9000;
        for (unsigned j = 0; j < 8; ++j) want[j] = dwordregs[j];
        native_calls = 1; native_id = 0;
        const uint8_t vector = simulated ? 0x31 : inner;
        intcall86(vector);
        const char *what = NULL;
        flags_now();
        if (wrong != ALL_RIGHT) {               /* the host's gate, nothing else */
            if (native_calls != 1 || segregs[regcs] != 0x18) what = "the handler was called";
        } else if (native_calls != 2 || native_id != inner) {
            what = "the handler was not called";
        } else {
            ++taken;
            if (segregs[regcs] != 8 || XRIP_IP != 0x5678 || !protected_mode || code32 != wide) what = "not behind the INT";
            if (x86_flags.value != (simulated ? flags & ~1u : flags)) what = "the flags";
            for (unsigned j = 0; j < 8; ++j) {
                const unsigned place = 7u - j;
                if (simulated && j != 4 && native_got[j] != call[place]) what = "what the handler got";
                const uint32_t left = ((simulated ? call[place] : want[j]) & 0xFFFF0000u) | (uint16_t)native_leaves[j];
                if (dwordregs[j] != (simulated || j == 4 ? want[j] : left)) what = "the registers";
                if (simulated && mem_read32(at + 4 * place) != (j == 4 ? call[place] : left)) what = "the registers of the call";
            }
            for (unsigned j = 8; simulated && j < 13; ++j) if (mem_read32(at + 4 * j) != call[j]) what = "the rest of the block";
        }
        if (what) { ++bad; printf("native: case %u (INT %02X, %02X, %u bits, wrong %u): %s\n", seed + k, vector, inner, wide ? 32 : 16, wrong, what); }
        native_calls = 0;
        cpu->int_hooks[inner] = NULL;
        v86_ran = false;
        reset86();
    }
    printf("native: %u cases, %u taken, %u differ\n", n, taken, bad);
    return bad != 0;
}
#endif

#include <signal.h>
#include <ucontext.h>
static void crashed(int number, siginfo_t *info, void *context)
{
    const ucontext_t *const c = context;
    fprintf(stderr, "program %u: signal %d at %08lx, address %08lx, lr %08lx\n", now, number, (long)c->uc_mcontext.arm_pc,
            (long)info->si_addr, (long)c->uc_mcontext.arm_lr);
    _exit(3);
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    const struct sigaction action = { .sa_sigaction = crashed, .sa_flags = SA_SIGINFO };
    sigaction(SIGSEGV, &action, NULL); sigaction(SIGILL, &action, NULL); sigaction(SIGBUS, &action, NULL);
    ram = mmap((void *)0x11000000, RAM_SIZE, PROT_READ | PROT_WRITE,
               MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (ram != (uint8_t *)0x11000000) { perror("mmap"); return 2; }
    before = malloc(RAM_SIZE); after = malloc(RAM_SIZE);
    CPU_CB *cb;
    cpu = cpu_new(3, &cb);
    cpu->cb.io_read8 = io_r8; cpu->cb.io_read16 = io_r16; cpu->cb.io_read32 = io_r32;
    cpu->cb.io_write8 = io_w8; cpu->cb.io_write16 = io_w16; cpu->cb.io_write32 = io_w32;
    cpu->cb.pic_read_irq = read_irq;
    active_cpu = cpu;
    xrip_bind_memory();
#ifdef VGA_C
    display = display_init(xlat_test_near(0x40000));
    if (display_state > sizeof(first_picture.state)) return 2;
#endif
#ifndef NO_PAGING
    if (argc > 1 && !strcmp(argv[1], "--pages")) {
        rng = argc > 3 ? (unsigned)atoi(argv[3]) : 1;
        return paging_replacement(rnd) | paging_pages(argc > 2 ? (unsigned)atoi(argv[2]) : 1000000, rnd);
    }
#endif
#if FAST16_JIT
    xlat_policy = XLAT_POLICY_FASTER;
    if (!jit16_ready()) return 2;
#endif
    if (argc > 1 && !strcmp(argv[1], "--irq"))
        return bench(true, true);
#ifndef PROTECTED
    if (argc > 1 && !strcmp(argv[1], "--when"))
        return when(argc > 2 ? (unsigned)atoi(argv[2]) : 3000, argc > 3 ? (unsigned)atoi(argv[3]) : 1);
    if (argc > 1 && !strcmp(argv[1], "--compares"))
        return compares_test(argc > 2 ? (unsigned)atoi(argv[2]) : 10000, argc > 3 ? (unsigned)atoi(argv[3]) : 1);
    if (argc > 1 && !strcmp(argv[1], "--native"))
        return native_test(argc > 2 ? (unsigned)atoi(argv[2]) : 20000, argc > 3 ? (unsigned)atoi(argv[3]) : 1);
    if (argc > 1 && !strcmp(argv[1], "--flags"))
        return flags_test(argc > 2 ? (unsigned)atoi(argv[2]) : 10000, argc > 3 ? (unsigned)atoi(argv[3]) : 1);
#endif
    if (argc > 1 && !strncmp(argv[1], "--bench", 7)) {
        return bench(argv[1][7] == '=' && argv[1][8] == 'f', false);
    }
    bus_trace = getenv("BUS") != NULL;
    steps_of = getenv("STEPS") ? (unsigned)atoi(getenv("STEPS")) : 0;
    const unsigned n = argc > 1 ? (unsigned)atoi(argv[1]) : 20000, seed = argc > 2 ? (unsigned)atoi(argv[2]) : 1;
    rng = 12345;
    for (uint32_t i = 0; i < RAM_SIZE; i += 4) { const uint32_t v = rnd(); memcpy(ram + i, &v, 4); }
    /* every vector: NOP, HLT in the BIOS segment, which fast16 enters and leaves */
    for (unsigned v = 0; v < 256; ++v) { const uint32_t e = 0xF0000500u; memcpy(ram + 4 * v, &e, 4); }
    ram[0xF0500] = 0x90; ram[0xF0501] = 0xF4;
#ifndef PROTECTED
    for (unsigned v = 1; v < 256; v += 2) {     /* or a call of a handler, and back; not #NM: that would come again */
        if (v == 7) continue;
        const uint32_t e = 0xF000C700u + 3u * v;
        memcpy(ram + 4 * v, &e, 4);
    }
#endif
#ifdef TEST_X87
    cpu->fpu = fpu_new();
    x87_bytes = malloc_usable_size(cpu->fpu);
    if (x87_bytes > sizeof(x87_start)) return 2;
#endif
#ifdef PROTECTED
    a20_enabled = 1;
#ifdef NO_PAGING
    if (seed / 10000000u & 1u) tables = UPPER_TABLES;
#endif
    descriptors();
    system_tables();
    set_cr0(cr0 | CR0_PE);
#endif
    unsigned ran = 0, failed = 0;
    for (unsigned k = 0; k < n && failed < 5; ++k) {
#ifndef PROTECTED
        /* The program before may have written there. XRIP reads the number of the
         * handler from the stub, fast16 takes it from the address. */
        for (unsigned v = 0; v < 256; ++v)
            memcpy(ram + 0xFC700u + 3u * v, (const uint8_t[]){ 0x0F, 0xFF, (uint8_t)v }, 3);
#endif
        const int r = program(seed + k);
        ran += r > 0; failed += r < 0;
    }
    printf("fast16: %u programs, %u compared, %u differ; %lu instructions in the loop, %lu left to XRIP\n",
           n, ran, failed, fast_ran, slow_ran);
#ifndef NO_PAGING
    printf("paging: %lu pages read, %lu written, %lu blocks to the display\n", page_reads, page_writes, video_blocks);
#endif
#if FAST16_JIT
    printf("%u flushes by a port\n", n_flushes);
#ifdef VGA_C
    printf("display memory: lent in %u runs\n", lent_programs);
#elif VGA_LENDS
    printf("display memory: lent %u times\n", vga_lends);
#endif
    printf("traces: %u of %u, %u instructions; %u links, %u killed, %u evicted, %u compactions, %u flushes\n", jit16_stats.traces,
           jit16_stats.attempts, jit16_stats.insns, jit16_stats.links, jit16_stats.killed, jit16_stats.evicted,
           jit16_stats.compactions, jit16_stats.flushes);
#endif
    return failed != 0;
}
