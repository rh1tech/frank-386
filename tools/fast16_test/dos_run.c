/*
 * A real-mode DOS program on XRIP's CPU core with fast16, on the host: just
 * enough DOS, BIOS, PIT, PIC and VGA memory for Doom8088 and small
 * benchmarks. Time is guest instructions (MIPS), so a run is repeatable.
 *
 *   dos_run [-x] [-m MIPS] [-n MINSNS] [-d DIR] PROGRAM.EXE [arguments]
 *     -x        the full interpreter only (run_instructions)
 *     -m 10     guest instructions per microsecond of guest time
 *     -n N      stop after N million instructions, print the state
 *     -s FILE   the 320x200 screen before the program leaves mode 13h, as PPM
 *     -e N      with -s: also every N million instructions, FILE.NNNNN
 *     -t        trace DOS calls
 *     -G A,M,N  the guest time in which the 16-bit word at A (hexadecimal)
 *               goes from M to N, then stop
 *     -H FILE   with -x: executions of every linear address (uint32_t each),
 *               then the first megabyte of memory at the end
 *     -r FILE   all of memory at the end (with -DVGA_C the display's too)
 *     -S        a Sound Blaster 16 (220h, IRQ 5, DMA 1 and 5) and AdLib, silent
 *     -E -M     no EMS, no XMS (default: a 64 KB EMS frame at E000, XMS)
 *     -K N      the end of conventional memory, KB (640)
 *     -U        the program in upper memory, C0100 to F9000 (with -E)
 *     -X N      XMS, KB (all above the HMA)
 *     -Z SEED   random bytes in memory at the start (0: zeros)
 *     -b N      instructions between device services (4096, as pc_step());
 *               0: random, 1 to 4096
 *     -a        time is the host's clock, IRQ 0 comes at any instruction
 *     -c        time is the clock model's (tools/cycle_model)
 *     -i        time is instructions with the translator too, as without it
 *   With the translator (run_dos.sh --jit), -a (default), -c or -i, and
 *     -p N      xlat_policy: 0 always, 1 never, 2 where it is faster
 *     -J N      another JITMODE or JITMEM, by chance, at every N-th BIOS or
 *               DOS call or so, and at every 16 N-th burst
 *     -P N      policy 0 before the program's first N million instructions
 *   Built with -DVGA_C and vga_c.c: the display is src/vga.c itself, for what
 *   an access costs, and for its modes other than 13h and Y.
 */
#include <sys/mman.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <strings.h>
#include <ctype.h>
#include <dirent.h>
#include <fnmatch.h>
#ifndef FNM_CASEFOLD
#define FNM_CASEFOLD 16
#endif
#include <sys/stat.h>
#include <signal.h>
#include <time.h>
#include <sys/time.h>
/* What fast32 leaves to XRIP: by mode and opcode, with -DF32_PROFILE */
#ifdef F32_PROFILE
#include <stdint.h>
static void left_note(void *cpu, uint32_t *n);
static void report_opcodes(void);
static unsigned long left_why[128];
#define F32_LEFT(c, n) left_note(c, n)
#endif
#if FAST16_STATS
#include <hardware/structs/timer.h>
#endif
#include "../../src/xrip386/cpu.c"

#define RAM_SIZE 0x800000u
unsigned long phys_mem_size = RAM_SIZE;
static uint64_t pc_block[0x20000 / 8];
void *g_pc = pc_block;
void panic(const char *format, ...) { fprintf(stderr, "panic: %s\n", format); exit(2); }
void *nf_memset(void *p, int v, size_t n) { return memset(p, v, n); }
uint32_t pc_guest_video_copy(uint32_t s, uint32_t d, uint32_t n);
#if FAST16_STATS
void fast16_stats_cache(void) { }
void fast16_bus_begin(void) { }
void fast16_bus_end(uint32_t us) { (void)us; }
void fast16_bus_reset(void) { }
uint32_t fast16_bus_number(unsigned idx, uint64_t all_us) { (void)idx; (void)all_us; return 0; }
#endif
#if XLAT
timer_hw_t stub_timer;
int config_mips_limit_milli;
bool bios_xlat_can_dispatch(CPU *c, uint8_t id) { (void)c; (void)id; return false; }
bool pc_xlat_safe_out(void *o, uint16_t port, bool word) { (void)o; (void)port; (void)word; return false; }
bool pc_xlat_safe_out32(uint16_t port) { (void)port; return false; }
void *xlat_test_calloc(size_t size)
{
    /* the JIT memory (PSRAM) and L1 (SRAM): known addresses for the clock
     * model. A block of 11 before is replaced (-J). */
    static unsigned blocks;
    unsigned at = 1;
    if (size != XLAT_SRAM_ARENA_SIZE) {
        at = blocks++ % 12u;
        at += at != 0;
    }
    void *p = mmap((void *)(0x12000000u + at * 0x1000000u), size, PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}
void *xlat_test_near(size_t size)
{
    static uintptr_t at = 0x00900000;
    void *p = mmap((void *)at, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    at += (size + 0xFFFFu) & ~0xFFFFu;
#if FAST32
    if (!fast32_test_traces) fast32_test_traces = p, fast32_test_traces_size = (uint32_t)size;     /* stub/fast32_arena.h */
#endif
    return p == MAP_FAILED ? NULL : p;
}
#define HOST_WRITE(at, n) xlat_note_host_write(at, n)
#else
#define HOST_WRITE(at, n) ((void)0)
FPU *fpu_new(void) { return NULL; }
void fpu_delete(FPU *f) { (void)f; }
bool fpu_exec1(FPU *f, void *c, int o, int g, unsigned i) { (void)f; (void)c; (void)o; (void)g; (void)i; return true; }
bool fpu_exec2(FPU *f, void *c, bool z, int o, int g, int s, uint32_t a) { (void)f; (void)c; (void)z; (void)o; (void)g; (void)s; (void)a; return true; }
#endif

static uint8_t *ram;
#ifdef VGA_C
#include "vga.h"
static VGAState *display;
#define dac (display->palette)
#define seq (display->sr)
#define crtc (display->cr)
#define vga (display->vga_ram)
#else
static uint8_t dac[768];
static uint8_t vga[0x40000] __attribute__((aligned(4)));                        /* as in vga.c: byte a of plane k at 4 * a + k; mode 13h: a */
static uint8_t seq[8] = { 0, 0, 15, 0, 0x0E }, seq_at, gc[16], gc_at, crtc[32], crtc_at, latches[4] __attribute__((aligned(4)));
static unsigned dac_at;
#endif
#define UNCHAINED (!(seq[4] & 8))
static CPU *cpu;
static bool only_xrip, tracing, no_ems, no_xms;
static double mips = 10;

#if XLAT
#include "vga.h"
#endif
#if defined(VGA_C)
#define VGA_AT(at) vga[at]
static const bool vbe_on = false;
static uint8_t vbe[1];
static uint32_t vbe_bank;
uint8_t iomem_read8(void *o, uint32_t a) { (void)o; return vga_mem_read(display, a - 0xA0000u); }
void iomem_write8(void *o, uint32_t a, uint8_t v) { (void)o; vga_mem_write(display, a - 0xA0000u, v); }
uint16_t iomem_read16(void *o, uint32_t a) { return iomem_read8(o, a) | iomem_read8(o, a + 1) << 8; }
void iomem_write16(void *o, uint32_t a, uint16_t v) { (void)o; vga_mem_write16(display, a - 0xA0000u, v); }
uint32_t iomem_read32(void *o, uint32_t a) { return iomem_read16(o, a) | (uint32_t)iomem_read16(o, a + 2) << 16; }
void iomem_write32(void *o, uint32_t a, uint32_t v) { (void)o; vga_mem_write32(display, a - 0xA0000u, v); }
/* pc_guest_video_copy(): chain 4 */
uint32_t pc_guest_video_write(uint32_t s, const uint8_t *data, uint32_t d, uint32_t n)
{
    if ((s < 0x100000u && s + n > 0xA0000u) || d < 0xA0000u || d + n > 0xB0000u) return 0;
    uint8_t *const to = vga_chain4_write_span(display, d - 0xA0000u, n);
    if (!to) return 0;
    dos_api_memcpy(to, data, n);
    return n;
}
uint32_t pc_guest_video_copy(uint32_t s, uint32_t d, uint32_t n) { return pc_guest_video_write(s, ram + s, d, n); }
/* What INT 10h AH=0 leaves in the registers, for the modes 3, 13h, Dh and 12h */
static void display_mode(unsigned number)
{
    static const struct { uint8_t number, msr, sr[5], cr[25], gr[9]; } modes[] = {
        { 0x03, 0x67, { 3, 0, 3, 0, 2 }, { 0x5F, 0x4F, 0x50, 0x82, 0x55, 0x81, 0xBF, 0x1F, 0, 0x4F, 0x0D, 0x0E, 0, 0, 0, 0, 0x9C, 0x8E, 0x8F, 0x28, 0x1F, 0x96, 0xB9, 0xA3, 0xFF },
          { 0, 0, 0, 0, 0, 0x10, 0x0E, 0, 0xFF } },
        { 0x13, 0x63, { 3, 1, 15, 0, 0x0E }, { 0x5F, 0x4F, 0x50, 0x82, 0x54, 0x80, 0xBF, 0x1F, 0, 0x41, 0, 0, 0, 0, 0, 0, 0x9C, 0x8E, 0x8F, 0x28, 0x40, 0x96, 0xB9, 0xA3, 0xFF },
          { 0, 0, 0, 0, 0, 0x40, 5, 15, 0xFF } },
        { 0x0D, 0x63, { 3, 9, 15, 0, 6 }, { 0x2D, 0x27, 0x28, 0x90, 0x2B, 0x80, 0xBF, 0x1F, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x9C, 0x8E, 0x8F, 0x14, 0, 0x96, 0xB9, 0xE3, 0xFF },
          { 0, 0, 0, 0, 0, 0, 5, 15, 0xFF } },
        { 0x12, 0xE3, { 3, 1, 15, 0, 6 }, { 0x5F, 0x4F, 0x50, 0x82, 0x54, 0x80, 0x0B, 0x3E, 0, 0x40, 0, 0, 0, 0, 0, 0, 0xEA, 0x8C, 0xDF, 0x28, 0, 0xE7, 0x04, 0xE3, 0xFF },
          { 0, 0, 0, 0, 0, 0, 5, 15, 0xFF } },
    };
    for (unsigned k = 0; k < sizeof(modes) / sizeof(modes[0]); ++k) {
        if (modes[k].number != number) continue;
        vga_ioport_write(display, 0x3C2, modes[k].msr);
        for (unsigned i = 0; i < 5; ++i) { vga_ioport_write(display, 0x3C4, i); vga_ioport_write(display, 0x3C5, modes[k].sr[i]); }
        vga_ioport_write(display, 0x3D4, 0x11); vga_ioport_write(display, 0x3D5, 0);
        for (unsigned i = 0; i < 25; ++i) { vga_ioport_write(display, 0x3D4, i); vga_ioport_write(display, 0x3D5, modes[k].cr[i]); }
        for (unsigned i = 0; i < 9; ++i) { vga_ioport_write(display, 0x3CE, i); vga_ioport_write(display, 0x3CF, modes[k].gr[i]); }
        for (uint32_t a = 0; a < 0x10000u && number != 3; a += 4u) vga_mem_write32(display, a, 0);
        return;
    }
    fprintf(stderr, "no mode %02X\n", number);
}
#elif VGA_LENDS
/* LEND=1: the last part of vga[] is lent to the traces, as in vga.c: they get
 * another place, in reach of a BL here; what the guest has there is in
 * vga_copy[] then, and vga[] keeps a pattern that nobody may touch. LEND=2: it is
 * shown, off and on. LEND=3: never more than in mode Y. */
static uint8_t vga_copy[VGA_LENT_BYTES];
static uint32_t vga_near = 0x40000u;               /* what is lent begins here */
static void vga_direct_update(void);
static unsigned lend, lends;
uint32_t vga_lent_accesses;
volatile bool vga_lent_look;
#define VGA_AT(at) (*((at) >= vga_near ? (vga_lent_accesses++, vga_copy + (at) - vga_near) : vga + (at)))
uint32_t vga_can_lend(void)
{
    static uint32_t some = 1;
    static bool shown;
    some = some * 1103515245u + 12345u;
    if (lend == 2 && !(some >> 16 & 255u)) shown = !shown;
    return !lend || shown ? 0u : UNCHAINED || lend == 3 ? VGA_LENT_FROM : VGA_LENT_CHAINED;
}
uint8_t *vga_lend(uint8_t *copy, uint32_t *size)
{
    static uint8_t *place;
    (void)copy;
    const uint32_t from = vga_near != 0x40000u ? 0u : vga_can_lend();
    if (!from) return NULL;
    if (!place) place = xlat_test_near(VGA_LENT_BYTES);
    *size = 0x40000u - from;
    memcpy(vga_copy, vga + from, *size);
    memset(vga + from, 0x5A, *size);
    vga_near = from;
    vga_direct_update();
    vga_lent_accesses = 0;
    lends++;
    return place;
}
void vga_take_back(void)
{
    for (uint32_t k = vga_near; k < 0x40000u; ++k) if (vga[k] != 0x5A) panic("a direct write to what is lent");
    memcpy(vga + vga_near, vga_copy, 0x40000u - vga_near);
    vga_near = 0x40000u;
    vga_direct_update();
}
#else
#define vga_near 0x40000u
#define VGA_LENT_FROM 0u
#define VGA_AT(at) vga[at]
#endif
#ifndef VGA_C

/* Mode 13h, and its unchained form (mode Y) with write modes 0 (no logic) and 1. */
static uint8_t vbe[0x80000];                       /* VBE 101h: no place for a direct write, as in vga.c */
static uint32_t vbe_bank;
static bool vbe_on;
uint8_t iomem_read8(void *o, uint32_t a)
{
    (void)o;
    if ((a -= 0xA0000u) >= 0x10000u) return 0xFF;
    if (vbe_on) return vbe[vbe_bank + a];
    if (!UNCHAINED) return vga[a];
    for (unsigned k = 0; k < 4; ++k) latches[k] = VGA_AT(a << 2 | k);
    return latches[gc[4] & 3];
}
void iomem_write8(void *o, uint32_t a, uint8_t v)
{
    (void)o;
    if ((a -= 0xA0000u) >= 0x10000u) return;
    if (vbe_on) { vbe[vbe_bank + a] = v; return; }
    if (!UNCHAINED) { vga[a] = v; return; }
    for (unsigned k = 0; k < 4; ++k) if (seq[2] >> k & 1) VGA_AT(a << 2 | k) = gc[5] & 1 ? latches[k] : v;
}
#if FAST32
/* (vga.c) */
vga_direct_t vga_direct;
static void vga_direct_update(void)
{
    const unsigned planes = seq[2] & 15;
    uint8_t *const base = vbe_on ? NULL : !UNCHAINED ? vga : vga_near >= VGA_LENT_FROM && !(gc[5] & 3) && planes && !(planes & (planes - 1)) ? vga + __builtin_ctz(planes) : NULL;
    vga_direct.base = base;
    vga_direct.shift = UNCHAINED ? 2 : 0;
    vga_direct.linear = UNCHAINED || !base ? 0 : (uintptr_t)base - 0xA0000u;
    vga_direct.planar = UNCHAINED && base ? (uintptr_t)base - 0x280000u : 0;
    vga_direct.reads = !vbe_on && UNCHAINED && vga_near >= VGA_LENT_FROM && !(gc[5] & 8) ? (uintptr_t)vga - 0x280000u : 0;
    vga_direct.latch = (uint32_t *)(void *)latches;
    vga_direct.read_shift = (gc[4] & 3u) * 8u;
}
#else
#define vga_direct_update() ((void)0)
#endif
uint32_t pc_guest_video_write(uint32_t s, const uint8_t *data, uint32_t d, uint32_t n)
{
    if ((s < 0x100000u && s + n > 0xA0000u) || d < 0xA0000u || d + n > 0xB0000u || UNCHAINED) return 0;
    const uint32_t band = 3200u - (d - 0xA0000u) % 3200u;           /* VBE 101h cuts copies like this */
    if (n > band) n = band;
    memcpy(vbe_on ? vbe + vbe_bank + d - 0xA0000u : vga + d - 0xA0000u, data, n);
    return n;
}
uint32_t pc_guest_video_copy(uint32_t s, uint32_t d, uint32_t n) { return pc_guest_video_write(s, ram + s, d, n); }
uint16_t iomem_read16(void *o, uint32_t a) { return iomem_read8(o, a) | iomem_read8(o, a + 1) << 8; }
void iomem_write16(void *o, uint32_t a, uint16_t v) { iomem_write8(o, a, (uint8_t)v); iomem_write8(o, a + 1, v >> 8); }
uint32_t iomem_read32(void *o, uint32_t a) { return iomem_read16(o, a) | (uint32_t)iomem_read16(o, a + 2) << 16; }
void iomem_write32(void *o, uint32_t a, uint32_t v) { iomem_write16(o, a, (uint16_t)v); iomem_write16(o, a + 2, v >> 16); }
#endif

/* ---- PIT channel 0, PIC with IRQ 0, DAC ---- */
static bool async_clock, model_clock;
static volatile uint64_t clock_us;
static double model_skipped;
static double guest_us(void)
{
#if XLAT
    if (model_clock) return stub_timer.timerawl + model_skipped;
#endif
    return async_clock ? (double)clock_us : retired / mips;
}
static sigset_t alarm_set;
static void quiet(bool on) { if (async_clock) sigprocmask(on ? SIG_BLOCK : SIG_UNBLOCK, &alarm_set, NULL); }
static uint32_t pit_count = 65536, pit_latch;
static unsigned pit_write;
static double pit_next = 54925;
static uint8_t pic_irr, pic_isr, pic_imr, port61;
static uint8_t pic_base[2] = { 8, 0x70 }, pic_icw[2], pic_icw1[2], slave_imr = 0xFF;
static bool pic_read_isr;
static unsigned long irq_raised, irq_lost, irq_taken;
static bool pic_ready(void)
{
    const unsigned ready = pic_irr & ~pic_imr;
    return ready && (!pic_isr || __builtin_ctz(ready) < __builtin_ctz(pic_isr));
}
static void pic_update(void) { cpu->intr = pic_ready(); }
static int read_irq(void *o)
{
    (void)o;
    int vector = pic_base[0] + 7;
    quiet(true);
    if (pic_ready()) {      /* the CPU has cleared its intr already */
        const unsigned irq = (unsigned)__builtin_ctz(pic_irr & ~pic_imr);
        pic_irr &= ~(1u << irq); pic_isr |= 1u << irq; irq_taken++;
        vector = pic_base[0] + irq;
        pic_update();
    }
    quiet(false);
    return vector;
}
/* ---- -S: the Sound Blaster 16 (220h, IRQ 5, DMA 1 and 5) and the timers of
 * the OPL, as far as a sound library's handlers can tell; no sound ---- */
static bool sound;
static struct {
    uint8_t command, need, got, arg[3], out[4], outs, mixer_at, mixer[256], status;
    uint32_t rate, block, irqs, sum;     /* sum: of all that was played */
    bool playing, single, wide, stereo;
    double from, next;
} sb = { .rate = 11025, .block = 0x800, .mixer = { [0x80] = 2, [0x81] = 0x22 } };
static struct { uint16_t base[2]; uint8_t flip; } dma[8];
static uint8_t dma_page[16];
static uint8_t opl_at, opl_timers;
static FILE *sound_log;     /* SOUND_LOG=FILE: each block and each write to the OPL */
static double sb_rate(void) { return sb.rate * (sb.stereo ? 2.0 : 1.0) / 1e6; }     /* DMA transfers in 1 us */
static void sb_start(bool wide, bool single, uint32_t block)
{
    sb.wide = wide; sb.single = single; sb.block = block; sb.playing = true;
    sb.from = guest_us(); sb.next = sb.from + block / sb_rate();
}
static void sb_command(void)
{
    const uint8_t c = sb.command, *const a = sb.arg;
    if (c == 0x40) { sb.rate = 1000000u / (256u - a[0]); sb.stereo = false; }
    else if (c == 0x41 || c == 0x42) sb.rate = a[0] << 8 | a[1];
    else if (c == 0x48) sb.block = (a[0] | a[1] << 8) + 1u;
    else if (c == 0x14) sb_start(false, true, (a[0] | a[1] << 8) + 1u);
    else if (c == 0x1C || c == 0x90) sb_start(false, false, sb.block);
    else if (c >= 0xB0 && c < 0xD0) { sb.stereo = a[0] & 0x20; sb_start(c < 0xC0, !(c & 4), (a[1] | a[2] << 8) + 1u); }
    else if (c == 0xD0 || c == 0xD5 || c == 0xD9 || c == 0xDA) sb.playing = false;
    else if (c == 0xE0) { sb.out[0] = (uint8_t)~a[0]; sb.outs = 1; }
    else if (c == 0xE1) { sb.out[0] = 4; sb.out[1] = 5; sb.outs = 2; }
}
static int opl_port(int p)      /* adlib_canonical_port() */
{
    return (p >= 0x220 && p <= 0x223) || p == 0x228 || p == 0x229 || p == 0x38A || p == 0x38B ? 0x388 | (p & 1) : p;
}
static bool sound_in(int p, u8 *v)
{
    if (p == 0x38A || p == 0x38B) { *v = 0xFF; return true; }     /* adlib_read() */
    if ((opl_port(p) & ~1) == 0x388) { *v = opl_timers & 0x80 ? 0 : (opl_timers & 1 ? 0xC0 : 0) | (opl_timers & 2 ? 0xA0 : 0); return true; }
    if (p == 0x224) { *v = sb.mixer_at; return true; }
    if (p == 0x225) { *v = sb.mixer_at == 0x82 ? sb.status : sb.mixer[sb.mixer_at]; return true; }
    if (p == 0x22A) { *v = sb.outs ? sb.out[0] : 0xFF; if (sb.outs) { sb.out[0] = sb.out[1]; sb.outs--; } return true; }
    if (p == 0x22C) { *v = 0x7F; return true; }
    if (p == 0x22E) { *v = sb.outs ? 0xFF : 0x7F; sb.status &= ~1; return true; }
    if (p == 0x22F) { *v = 0xFF; sb.status &= ~2; return true; }
    if (p > 0x80 && p < 0x90) { *v = dma_page[p & 15]; return true; }
    const unsigned at = p < 8 ? p : (p & ~0x0E) == 0xC0 ? 8 + ((p - 0xC0) >> 1) : 99;
    if (at == 99) return false;
    const unsigned channel = at >> 1;
    const uint32_t length = dma[channel].base[1] + 1u,
        done = sb.playing && channel == (sb.wide ? 5 : 1) ? (uint32_t)((guest_us() - sb.from) * sb_rate()) % length : 0;
    const uint16_t now = (uint16_t)(at & 1 ? length - 1u - done : dma[channel].base[0] + done);
    *v = (u8)(now >> (dma[channel >> 2 << 2].flip++ & 1 ? 8 : 0));
    return true;
}
static void sound_out(int p, u8 v)
{
    p = opl_port(p);
    if (p == 0x388) { opl_at = v; return; }
    if (p == 0x389) { if (opl_at == 4) opl_timers = v; if (sound_log) fprintf(sound_log, "opl %02X %02X\n", opl_at, v); return; }
    if (p == 0x224) { sb.mixer_at = v; return; }
    if (p == 0x225) { sb.mixer[sb.mixer_at] = v; return; }
    if (p == 0x226) { if (!(v & 1)) { sb.out[0] = 0xAA; sb.outs = 1; sb.playing = false; sb.need = 0; } return; }
    if (p == 0x22C) {
        if (sb.need) { sb.arg[sb.got++] = v; if (--sb.need) return; }
        else {
            sb.command = v; sb.got = 0;
            sb.need = v == 0x10 || v == 0x40 || v == 0xE0 ? 1 : v == 0x41 || v == 0x42 || v == 0x48 || v == 0x14 ? 2 : v >= 0xB0 && v < 0xD0 ? 3 : 0;
            if (sb.need) return;
        }
        sb_command();
        return;
    }
    if (p > 0x80 && p < 0x90) { dma_page[p & 15] = v; return; }
    if (p == 0x0C) { dma[0].flip = 0; return; }
    if (p == 0xD8) { dma[4].flip = 0; return; }
    const unsigned at = p < 8 ? p : (p & ~0x0E) == 0xC0 ? 8 + ((p - 0xC0) >> 1) : 99;
    if (at == 99) return;
    uint16_t *const to = &dma[at >> 1].base[at & 1];
    *to = dma[at >> 3 << 2].flip++ & 1 ? (uint16_t)((*to & 0xFF) | v << 8) : (uint16_t)((*to & 0xFF00) | v);
}
static void sb_tick(void)
{
    while (sb.playing && guest_us() >= sb.next) {
        const uint32_t channel = sb.wide ? 5 : 1, step = sb.wide ? 2 : 1, length = dma[channel].base[1] + 1u,
            at = (uint32_t)((sb.next - sb.from) * sb_rate() + 0.5) - sb.block,
            page = dma_page[sb.wide ? 0x0B : 0x03] << 16, base = page | (uint16_t)(dma[channel].base[0] * step);
        const uint8_t *const from = ram + ((base + (at % length) * step) & (RAM_SIZE - 1u));
        uint32_t loud = 0;
        for (uint32_t k = 0; k < sb.block * step; ++k) sb.sum = (sb.sum ^ from[k]) * 16777619u;
        for (uint32_t k = 0; k < sb.block; ++k)
            loud += (uint32_t)abs(sb.wide ? (int16_t)(from[2u * k] | from[2u * k + 1u] << 8) : (from[k] - 128) * 256);
        if (sound_log) fprintf(sound_log, "block %u at %.3f s: sum %08X, level %u\n", sb.irqs, guest_us() / 1e6, sb.sum, loud / sb.block);
        sb.next += sb.block / sb_rate();
        if (sb.single) sb.playing = false;
        sb.status |= sb.wide ? 2 : 1;
        sb.irqs++;
        pic_irr |= 1 << 5;
        pic_update();
    }
}
static void tick(void)
{
    if (sound) sb_tick();
    while (guest_us() >= pit_next) {
        pit_next += pit_count / 1.193182;
        irq_raised++;
        if (pic_irr & 1) irq_lost++;
        pic_irr |= 1;
        pic_update();
    }
}
static void on_alarm(int s)
{
    static uint64_t start;
    struct timespec t;
    (void)s;
    clock_gettime(CLOCK_MONOTONIC, &t);
    const uint64_t now = t.tv_sec * 1000000ull + t.tv_nsec / 1000;
    if (!start) start = now;
    clock_us = now - start;
#if XLAT
    stub_timer.timerawl = (uint32_t)clock_us;
#endif
    tick();
}
static u8 in8(void *o, int p)
{
    (void)o;
    u8 value;
    if (sound && sound_in(p, &value)) return value;
#ifdef VGA_C
    if (p >= 0x3C0 && p < 0x3E0 && p != 0x3DA) return vga_ioport_read(display, p);
#endif
    switch (p) {
        case 0x20: return pic_read_isr ? pic_isr : pic_irr;
        case 0x21: return pic_imr;
        case 0xA0: return 0;
        case 0xA1: return slave_imr;
        case 0x92: return 2;
        case 0x40: return (u8)((uint32_t)((pit_next - guest_us()) * 1.193182) >> (pit_latch++ & 1 ? 8 : 0));
        case 0x61: return port61 ^= 0x10;
#ifndef VGA_C
        case 0x3C5: return seq[seq_at];
        case 0x3CF: return gc[gc_at];
        case 0x3D5: return crtc[crtc_at];
        case 0x3C9: { const u8 v = dac[dac_at % 768]; dac_at++; return v; }
#endif
        case 0x3DA: return ((unsigned long)guest_us() % 14286) < 1200 ? 0x09 : 0x00;
        default: return p >= 0x60 && p <= 0x64 ? 0 : 0xFF;
    }
}
static void out8(void *o, int p, u8 v)
{
    (void)o;
    quiet(true);
    if (sound) sound_out(p, v);
    switch (p) {
        case 0x20: case 0xA0:
            if (v & 0x10) { pic_icw[p >> 7] = 2; pic_icw1[p >> 7] = v; if (p == 0x20) { pic_isr = pic_irr = pic_imr = 0; pic_update(); } }
            else if (p == 0xA0) break;
            else if (v & 8) { if (v & 2) pic_read_isr = v & 1; }
            else if (v == 0x20) { pic_isr &= pic_isr - 1; pic_update(); }
            else if ((v & 0xF8) == 0x60) { pic_isr &= ~(1u << (v & 7)); pic_update(); }
            break;
        case 0x21: case 0xA1: {
            uint8_t *const icw = &pic_icw[p >> 7];      /* the ICW that comes next */
            const uint8_t icw1 = pic_icw1[p >> 7];
            if (*icw) {
                if (*icw == 2) pic_base[p >> 7] = v & 0xF8;
                *icw = *icw == 2 && !(icw1 & 2) ? 3 : *icw < 4 && icw1 & 1 ? 4 : 0;
            }
            else if (p == 0xA1) slave_imr = v;
            else { pic_imr = v; pic_update(); }
            break;
        }
        case 0x43: if (!(v & 0xC0)) pit_write = 0; break;
        case 0x40:
            if (!(pit_write++ & 1)) pit_latch = v;
            else {
                pit_count = pit_latch | v << 8;
                if (!pit_count) pit_count = 65536;
                pit_latch = 0;
                pit_next = guest_us() + pit_count / 1.193182;
            }
            break;
        case 0x61: port61 = v; break;
#ifdef VGA_C
        case 0x3C0 ... 0x3D9: case 0x3DB ... 0x3DF: vga_ioport_write(display, p, v); break;
#else
        case 0x3C4: seq_at = v & 7; break;
        case 0x3C5: seq[seq_at] = v; vga_direct_update(); break;
        case 0x3CE: gc_at = v & 15; break;
        case 0x3CF: gc[gc_at] = v; vga_direct_update(); break;
        case 0x3D4: crtc_at = v & 31; break;
        case 0x3D5: crtc[crtc_at] = v; break;
        case 0x3C8: dac_at = v * 3u; break;
        case 0x3C9: dac[dac_at++ % 768] = v; break;
#endif
    }
    quiet(false);
}
static u16 in16(void *o, int p) { return in8(o, p) | in8(o, p + 1) << 8; }
static void out16(void *o, int p, u16 v) { out8(o, p, (u8)v); out8(o, p + 1, v >> 8); }
static u32 in32(void *o, int p) { return in16(o, p) | (u32)in16(o, p + 2) << 16; }
static void out32(void *o, int p, u32 v) { out16(o, p, (u16)v); out16(o, p + 2, v >> 16); }

/* ---- DOS ---- */
#define AX cpu->gprx[0].r16
#define CX cpu->gprx[1].r16
#define DX cpu->gprx[2].r16
#define BX cpu->gprx[3].r16
#define SI cpu->gprx[6].r16
#define DI cpu->gprx[7].r16
#define AL cpu->gprx[0].r8[0]
#define AH cpu->gprx[0].r8[1]
static bool finished;
static cpu_int_hook_t services[256];
#if XLAT
static unsigned shuffle_every, shuffles[8], native_runs;
#if FAST16_JIT
extern bool xlat_test_stacks;
#endif
static void shuffle(unsigned rarer)
{
    static uint32_t seed = 7;
    seed = seed * 1103515245u + 12345u;
    if (!shuffle_every || (seed >> 8) % (shuffle_every * rarer)) return;
    seed = seed * 1103515245u + 12345u;
#if FAST16_JIT
    if (!(seed >> 27 & 3u)) {           /* a native program begins, or ends */
        native_runs++;
        if (xlat_test_stacks) { xlat_test_stacks = false; xlat_stacks_leave(); }
        else xlat_test_stacks = xlat_stacks_enter();
        return;
    }
#endif
    const unsigned what = seed >> 24 & 7u;
    shuffles[what]++;
    if (what < 3u) xlat_set_policy((uint8_t)what);
    else if (what == 7u) xlat_set_policy(XLAT_POLICY_FASTER);
    else xlat_set_arenas(what == 3u ? 0 : what == 4u ? 65536u : 524288u, 393216u);
}
/* INT 2Fh AX=E3xxh as jit_2fh() (fdos_2fh.c) has it */
static void carry(bool set);
static void jit_control(void)
{
    xlat_arena_info_t i;
    carry(false);
    xlat_get_arenas(&i);
    switch (AL) {
        case 0x00: AL = 0xFF; BX = 0x4A54; CX = 1; break;
        case 0x01: BX = i.arena >> 10; CX = i.pm32 >> 10; DX = i.arena_now >> 10; SI = i.pm32_now >> 10; DI = 0; AL = i.pending; break;
        case 0x02: if (!xlat_set_arenas(BX * 1024u, CX * 1024u)) carry(true); break;
        case 0x03: xlat_default_arenas(&i.arena, &i.pm32); xlat_set_arenas(i.arena, i.pm32); break;
        case 0x0A: if (BX < XLAT_POLICIES) xlat_set_policy((uint8_t)BX); BX = xlat_policy; CX = 0x4650; DX = 0x5452; AX = 0; break;
        case 0x0C: BX = xlat_block_size(true) >> 10; SI = xlat_block_size(false) >> 10; DI = 0x4D58; CX = xlat_policy; DX = 0x5452; AX = 0; break;
        default: carry(true);
    }
}
#else
static void shuffle(unsigned rarer) { (void)rarer; }
#endif
/* A ROM stub (0F FF id), then IRET: CF and ZF go to the flags on the stack. */
bool rp2350_bios_handler(CPU *c, uint8_t id)
{
    shuffle(1);
    if (!services[id].handler) return true;
    services[id].handler(c, services[id].opaque);
    const uint32_t at = SS_BASE + (uint16_t)(cpu->gprx[4].r16 + 4u);
    ram[at] = (uint8_t)((ram[at] & ~0x41u) | (flags_now()->value & 0x41u));
    return true;
}
static int exit_code;
static const char *directory = ".";
static int files[20];
static uint32_t PSP = 0x1000u;          /* -U: in upper memory */
static uint32_t top_paragraph = 0x9FFFu;
static struct { uint16_t at, size; } blocks[1024];    /* owned, sorted */
static unsigned n_blocks;

static void carry(bool set) { flags_now()->bits.CF = set; }
static void fail(uint16_t code) { AX = code; carry(true); }
static uint16_t allocate(uint32_t size, uint16_t *largest)
{
    uint32_t from = PSP;
    *largest = 0;
    for (unsigned k = 0; k <= n_blocks; ++k) {
        const uint32_t to = k < n_blocks ? blocks[k].at - 1u : top_paragraph;
        const uint32_t room = to > from ? to - from : 0;
        if (size <= room && size) {
            memmove(&blocks[k + 1], &blocks[k], (n_blocks - k) * sizeof(blocks[0]));
            blocks[k].at = (uint16_t)from; blocks[k].size = (uint16_t)size; n_blocks++;
            return (uint16_t)from;
        }
        if (room > *largest) *largest = (uint16_t)room;
        if (k < n_blocks) from = blocks[k].at + blocks[k].size + 1u;
    }
    return 0;
}
/* A DOS path below -d, whatever its case */
static char dos_cwd[68];
static bool host_path(const char *name, char *path, size_t size)
{
    size_t at = (size_t)snprintf(path, size, "%s", directory);
    if (name[0] && name[1] == ':') name += 2;
    char all[300];
    if (*name != '\\' && *name != '/') { snprintf(all, sizeof(all), "%s\\%s", dos_cwd, name); name = all; }
    while (*name) {
        char part[64];
        size_t n = 0;
        while (*name == '\\' || *name == '/') ++name;
        while (*name && *name != '\\' && *name != '/' && n < sizeof(part) - 1) part[n++] = *name++;
        part[n] = 0;
        if (!n || !strcmp(part, ".")) continue;
        DIR *d = opendir(path);
        struct dirent *e;
        bool found = false;
        while (d && (e = readdir(d)))
            if (!strcasecmp(e->d_name, part)) { snprintf(part, sizeof(part), "%s", e->d_name); found = true; break; }
        if (d) closedir(d);
        at += (size_t)snprintf(path + at, size - at, "/%s", part);
        if (!found) return false;
    }
    return true;
}
static int host_open(const char *name, int access)
{
    char path[512];
    return host_path(name, path, sizeof(path)) ? open(path, access) : -1;
}
/* INT 21h AH=4Eh and 4Fh: how many were found already is in the DTA */
static uint32_t dta;
static char found_pattern[128];
static bool host_find(void)
{
    char where[512], *name;
    snprintf(where, sizeof(where), "%s", found_pattern);
    name = where;
    for (char *p = where; *p; ++p) if (*p == '\\' || *p == '/' || *p == ':') name = p + 1;
    char pattern[16];
    snprintf(pattern, sizeof(pattern), "%s", name);
    if (name > where && name[-1] != ':') name[-1] = 0; else *name = 0;
    char path[512];
    if (!host_path(where, path, sizeof(path))) return false;
    DIR *d = opendir(path);
    struct dirent *e;
    uint32_t skip;
    memcpy(&skip, ram + dta, 4);
    for (uint32_t k = 0; d && (e = readdir(d)); ) {
        if (strlen(e->d_name) > 12 || e->d_name[0] == '.' || fnmatch(!strcmp(pattern, "*.*") ? "*" : pattern, e->d_name, FNM_CASEFOLD) || k++ < skip) continue;
        struct stat st;
        char full[800];
        snprintf(full, sizeof(full), "%s/%s", path, e->d_name);
        if (stat(full, &st)) continue;
        memcpy(ram + dta, &k, 4);
        ram[dta + 0x15] = S_ISDIR(st.st_mode) ? 0x10 : 0x20;
        const uint32_t size = (uint32_t)st.st_size;
        memcpy(ram + dta + 0x1A, &size, 4);
        for (unsigned j = 0; j < 13; ++j) ram[dta + 0x1E + j] = (uint8_t)toupper(j < strlen(e->d_name) ? e->d_name[j] : 0);
        closedir(d);
        return true;
    }
    if (d) closedir(d);
    return false;
}

static bool int21(CPU *c, void *o)
{
    (void)c; (void)o;
    const uint32_t dsdx = DS_BASE + DX;
    if (tracing && AH != 0x2C) fprintf(stderr, "[%lu] INT21 AX=%04X BX=%04X CX=%04X DX=%04X%s%.64s\n", retired, AX, BX, CX, DX,
                                       AH == 0x3C || AH == 0x3D || AH == 0x4E || AH == 0x41 || AH == 0x43 ? " " : "",
                                       AH == 0x3C || AH == 0x3D || AH == 0x4E || AH == 0x41 || AH == 0x43 ? (const char *)ram + dsdx : "");
    carry(false);
    switch (AH) {
        case 0x02: putchar(DX & 0xFF); break;
        case 0x06: if ((DX & 0xFF) != 0xFF) putchar(DX & 0xFF); break;
        case 0x09: for (uint32_t a = dsdx; ram[a] != '$'; ++a) putchar(ram[a]); break;
        case 0x0E: AL = 26; break;
        case 0x19: AL = 2; break;
        case 0x1A: dta = dsdx; break;
        case 0x2F: BX = (uint16_t)(dta & 15); load_segment(reges, (uint16_t)(dta >> 4)); break;
        case 0x36: AX = 64; BX = 20000; CX = 512; DX = 40000; break;
        case 0x3B: {
            const char *to = (const char *)ram + dsdx;
            char path[512], all[200];
            struct stat st;
            if (to[0] && to[1] == ':') to += 2;
            if (!host_path(to, path, sizeof(path)) || stat(path, &st) || !S_ISDIR(st.st_mode)) { fail(3); break; }
            snprintf(all, sizeof(all), "%s\\%s", *to == '\\' ? "" : dos_cwd, to);
            dos_cwd[0] = 0;
            for (char *part = strtok(all, "\\/"); part; part = strtok(NULL, "\\/")) {
                size_t n = strlen(dos_cwd);
                if (strcmp(part, ".") && n + strlen(part) + 2 < sizeof(dos_cwd)) sprintf(dos_cwd + n, "%s%s", n ? "\\" : "", part);
            }
            break;
        }
        case 0x47: strcpy((char *)ram + DS_BASE + SI, dos_cwd); break;
        case 0x3C: {
            char path[512];
            host_path((const char *)ram + dsdx, path, sizeof(path));
            int h = 5;
            while (h < 20 && files[h]) ++h;
            const int fd = h < 20 ? open(path, O_RDWR | O_CREAT | O_TRUNC, 0644) : -1;
            if (fd < 0) { fail(5); break; }
            files[h] = fd; AX = (uint16_t)h;
            break;
        }
        case 0x25: memcpy(ram + 4u * AL, &DX, 2); memcpy(ram + 4u * AL + 2, &segregs[regds], 2); break;
        case 0x35:
            memcpy(&BX, ram + 4u * AL, 2);
            { uint16_t s; memcpy(&s, ram + 4u * AL + 2, 2); load_segment(reges, s); }
            break;
        case 0x2A: CX = 2026; DX = 12 << 8 | 24; AL = 4; break;
        case 0x2C: {        /* ClkEntry(): from the BIOS ticks */
            uint32_t ticks;
            memcpy(&ticks, ram + 0x46C, 4);
            const unsigned long cs = (unsigned long)(ticks * 6553600ull / 1193182u);
            CX = (uint16_t)((cs / 360000 % 24) << 8 | cs / 6000 % 60); DX = (uint16_t)((cs / 100 % 60) << 8 | cs % 100); break; }
        case 0x30: AX = 0x0005; BX = CX = 0; break;
        case 0x33: DX = 0; break;
        case 0x3D: {
            const int fd = host_open((const char *)ram + dsdx, AL & 3 ? O_RDWR : O_RDONLY);
            int h = 5;
            while (h < 20 && files[h]) ++h;
            if (fd < 0 || h == 20) { fail(2); break; }
            files[h] = fd; AX = (uint16_t)h;
            break;
        }
        case 0x3E: if (BX >= 5 && BX < 20 && files[BX]) { close(files[BX]); files[BX] = 0; } else if (BX > 4) fail(6); break;
        case 0x3F: {
            if (BX >= 20 || !files[BX]) { if (BX < 5) AX = 0; else fail(6); break; }
            const ssize_t n = read(files[BX], ram + dsdx, CX);
            if (n > 0) HOST_WRITE(dsdx, (uint32_t)n);
            AX = (uint16_t)n;
            break;
        }
        case 0x40:
            if (BX == 1 || BX == 2) { fwrite(ram + dsdx, 1, CX, stdout); fflush(stdout); AX = CX; }
            else if (BX < 20 && files[BX]) AX = (uint16_t)write(files[BX], ram + dsdx, CX);
            else fail(6);
            break;
        case 0x42: {
            if (BX >= 20 || !files[BX]) { fail(6); break; }
            const off_t r = lseek(files[BX], (int32_t)((uint32_t)CX << 16 | DX), AL == 0 ? SEEK_SET : AL == 1 ? SEEK_CUR : SEEK_END);
            AX = (uint16_t)r; DX = (uint16_t)(r >> 16);
            break;
        }
        case 0x43: {        /* attributes */
            const int fd = AL ? -1 : host_open((const char *)ram + dsdx, O_RDONLY);
            if (fd < 0) { fail(AL ? 1 : 2); break; }
            close(fd);
            CX = 0x20;
            break;
        }
        case 0x44: if (AL == 0) { if (BX < 5) DX = 0x80D3; else if (BX < 20 && files[BX]) DX = 2; else fail(6); } else fail(1); break;
        case 0x48: { uint16_t largest; const uint16_t at = allocate(BX, &largest);
            if (at) AX = at; else { fail(8); BX = largest; } break; }
        case 0x49:
            for (unsigned k = 0; k < n_blocks; ++k)
                if (blocks[k].at == segregs[reges]) {
                    memmove(&blocks[k], &blocks[k + 1], (n_blocks - k - 1) * sizeof(blocks[0]));
                    n_blocks--;
                    return true;
                }
            fail(9);
            break;
        case 0x4A:
            for (unsigned k = 0; k < n_blocks; ++k)
                if (blocks[k].at == segregs[reges]) {
                    const uint32_t end = k + 1 < n_blocks ? blocks[k + 1].at - 1u : top_paragraph;
                    if (blocks[k].at + (uint32_t)BX > end) { BX = (uint16_t)(end - blocks[k].at); fail(8); }
                    else blocks[k].size = BX;
                    return true;
                }
            fail(9);
            break;
        case 0x4C: case 0x00: exit_code = AL; finished = true; cpu->native_done = true; break;
        case 0x4E: snprintf(found_pattern, sizeof(found_pattern), "%s", (const char *)ram + dsdx); memset(ram + dta, 0, 4);     /* fall through */
        case 0x4F: if (!host_find()) fail(18); break;
        case 0x58: AX = 0; break;
        case 0x62: BX = PSP; break;
        default: fprintf(stderr, "INT 21h AX=%04X\n", AX); fail(1); break;
    }
    return true;
}
static const char *shot;
static bool shot_taken;
static void screen(const char *name)
{
    FILE *f = fopen(name, "wb");
    if (vbe_on) {
        fprintf(f, "P6 640 480 255\n");
        for (unsigned k = 0; k < 640u * 480u; ++k)
            for (int j = 0; j < 3; ++j) fputc(dac[vbe[k] * 3 + j] * 4, f);
        fclose(f);
        return;
    }
    fprintf(f, "P6 320 200 255\n");
    const unsigned start = crtc[12] << 8 | crtc[13];
    for (unsigned k = 0; k < 64000; ++k)
        for (int j = 0; j < 3; ++j)
            fputc(dac[VGA_AT(UNCHAINED ? ((start + k / 4) & 0xFFFF) << 2 | (k & 3) : k) * 3 + j] * 4, f);
    fclose(f);
}

static bool int10(CPU *c, void *o)
{
    (void)c; (void)o;
    if (tracing) fprintf(stderr, "[%lu] INT10 AX=%04X\n", retired, AX);
    if (AH == 0x4F) {               /* VBE 1.2 with the mode 101h, as in bios_10h.c */
        uint8_t *const to = ram + ES_BASE + DI;
        const uint16_t what = AX;
        AX = 0x004F;
        if (what == 0x4F00) {
            static const uint16_t info[] = { 0x4556, 0x4153, 0x0102, 0x1200, 0xF000, 0, 0, 0x1210, 0xF000, 8 };
            memset(to, 0, 256);
            memcpy(to, info, sizeof(info));
            memcpy(ram + 0xF1200, "stand", 6);
            memcpy(ram + 0xF1210, "\x01\x01\xFF\xFF", 4);
        } else if (what == 0x4F01 && (CX & 0x3FFF) == 0x101) {
            static const uint8_t info[] = { 0x19, 0, 7, 0, 64, 0, 64, 0, 0, 0xA0, 0, 0, 0x20, 0x12, 0, 0xF0, 640 & 255, 640 >> 8, 640 & 255, 640 >> 8,
                                            480 & 255, 480 >> 8, 8, 16, 1, 8, 5, 4, 64 };
            memset(to, 0, 256);
            memcpy(to, info, sizeof(info));
            ram[0xF1220] = 0xCB;
        } else if (what == 0x4F02 && (BX & 0x7FFF) == 0x101) {
#ifdef VGA_C
            AX = 0x014F;
#else
            ram[0x449] = 0x13; vbe_on = true; vbe_bank = 0; vga_direct_update();
            if (!(BX & 0x8000)) memset(vbe, 0, sizeof(vbe));
#endif
        } else if (what == 0x4F03) BX = vbe_on ? 0x101 : ram[0x449];
        else if (what == 0x4F05 && vbe_on && BX == 0 && DX < 8) vbe_bank = DX << 16;
        else if (what == 0x4F05 && vbe_on && BX == 0x100) DX = (uint16_t)(vbe_bank >> 16);
        else AX = 0x014F;
    }
    else if (AH == 0) {
        if (shot && ram[0x449] == 0x13) { screen(shot); shot_taken = true; }
        ram[0x449] = AL & 0x7F;
#ifdef VGA_C
        display_mode(AL & 0x7F);
#else
        vbe_on = false;
        for (uint32_t k = 0; k < sizeof(vga); ++k) VGA_AT(k) = 0;
        seq[2] = 15; seq[4] = 0x0E; memset(gc, 0, sizeof(gc)); vga_direct_update(); memset(crtc, 0, sizeof(crtc));
#endif
    }
    else if (AH == 0x0F) { AX = 80 << 8 | ram[0x449]; BX &= 0xFF; }
    else if (AX == 0x1A00) { AL = 0x1A; BX = 8; }
    else if (AH == 0x0E) putchar(AL);
    return true;
}
/* XMS: blocks above the HMA, moves by the driver entry (INT F1h; RETF at F000:1100) */
#define XMS_LOW 0x110000u
static uint32_t xms_top = RAM_SIZE;
static struct { uint32_t at, size; uint8_t locks; bool used; } xms_blocks[32];     /* handle - 1 */
static uint32_t xms_hole(uint32_t size, uint32_t *largest)
{
    uint32_t best = 0;
    *largest = 0;
    for (unsigned k = 0; k <= 32; ++k) {        /* from the bottom or after a block, up to the next one */
        const uint32_t from = k ? xms_blocks[k - 1].at + xms_blocks[k - 1].size : XMS_LOW;
        uint32_t to = xms_top;
        if (k && !xms_blocks[k - 1].used) continue;
        for (unsigned j = 0; j < 32; ++j)
            if (xms_blocks[j].used && xms_blocks[j].size && xms_blocks[j].at >= from && xms_blocks[j].at < to) to = xms_blocks[j].at;
        if (to - from > *largest) *largest = to - from;
        if (to - from >= size && (!best || from < best)) best = from;
    }
    return best;
}
static uint8_t *xms_place(uint16_t handle, uint32_t offset, uint32_t length)
{
    if (handle) return handle <= 32 && xms_blocks[handle - 1].used && offset + length <= xms_blocks[handle - 1].size
                       ? ram + xms_blocks[handle - 1].at + offset : NULL;
    const uint32_t a = (offset >> 16) * 16u + (offset & 0xFFFFu);
    return a + length <= RAM_SIZE ? ram + a : NULL;
}
static bool int_xms(CPU *c, void *o)
{
    uint32_t largest;
    (void)c; (void)o;
    if (tracing) fprintf(stderr, "[%lu] XMS AX=%04X BX=%04X DX=%04X\n", retired, AX, BX, DX);
    const unsigned h = DX - 1u;
    if (((AH >= 0x0A && AH <= 0x0F) && AH != 0x0B) && (h >= 32 || !xms_blocks[h].used)) { AX = 0; BX = 0xA2; return true; }
    switch (AH) {
        case 0x00: AX = 0x0300; BX = 0x0300; DX = 1; break;
        case 0x03: case 0x04: case 0x05: case 0x06: case 0x07: AX = 1; BX &= 0xFF00; break;
        case 0x08: xms_hole(1, &largest); AX = DX = (uint16_t)(largest >> 10); BX &= 0xFF00; break;
        case 0x09: {
            const uint32_t size = DX * 1024u, at = xms_hole(size, &largest);
            unsigned k = 0;
            while (k < 32 && xms_blocks[k].used) ++k;
            if (!at || k == 32) { AX = 0; BX = 0xA0; break; }
            xms_blocks[k].used = true; xms_blocks[k].at = at; xms_blocks[k].size = size; xms_blocks[k].locks = 0;
            AX = 1; DX = (uint16_t)(k + 1u);
            break;
        }
        case 0x0A: xms_blocks[h].used = false; AX = 1; break;
        case 0x0B: {
            struct __attribute__((packed)) { uint32_t length; uint16_t from; uint32_t from_at; uint16_t to; uint32_t to_at; } m;
            memcpy(&m, ram + DS_BASE + SI, sizeof(m));
            uint8_t *const f = xms_place(m.from, m.from_at, m.length), *const t = xms_place(m.to, m.to_at, m.length);
            if (f && t) { memmove(t, f, m.length); if (!m.to) HOST_WRITE((uint32_t)(t - ram), m.length); AX = 1; } else { AX = 0; BX = 0xA7; }
            break;
        }
        case 0x0C: xms_blocks[h].locks++; AX = 1; DX = xms_blocks[h].at >> 16; BX = (uint16_t)xms_blocks[h].at; break;
        case 0x0D: xms_blocks[h].locks--; AX = 1; break;
        case 0x0E: AX = 1; BX = xms_blocks[h].locks << 8 | 16; DX = (uint16_t)(xms_blocks[h].size >> 10); break;
        default: fprintf(stderr, "XMS AX=%04X\n", AX); AX = 0; BX = 0x80; break;
    }
    return true;
}
static bool int_ems(CPU *c, void *o)
{
    (void)c; (void)o;
    if (tracing) fprintf(stderr, "[%lu] EMS AX=%04X BX=%04X\n", retired, AX, BX);
    switch (AH) {
        case 0x41: BX = 0xE000; break;
        case 0x42: BX = 4; DX = 4; break;
        case 0x43: DX = 1; break;
        case 0x44: if ((AX & 0xFF) != BX) fprintf(stderr, "EMS: page %u at %u\n", BX, AX & 0xFF); break;
        case 0x46: AL = 0x40; break;
    }
    AH = 0;
    return true;
}
static bool int_none(CPU *c, void *o)
{
    const unsigned v = (unsigned)(uintptr_t)o;
    (void)c;
    if (tracing) fprintf(stderr, "[%lu] INT%02X AX=%04X\n", retired, v, AX);
    if (v == 0x12) AX = 640;
    else if (v == 0x11) AX = 0x0021;
#if XLAT
    else if (v == 0x2F && AH == 0xE3) jit_control();
#endif
    else if (v == 0x2F) {
        if (AX == 0x4300 && !no_xms) AL = 0x80;
        else if (AX == 0x4310 && !no_xms) { load_segment(reges, 0xF000); BX = 0x1100; }
        else AL = 0;
    }
    else if (v == 0x16) { if ((AH & 0x0F) == 1) flags_now()->bits.ZF = 1; else AX = 0; }
    else if (v == 0x1A) { CX = ram[0x46E] | ram[0x46F] << 8; DX = ram[0x46C] | ram[0x46D] << 8; AL = 0; }
    else if (v == 0x33) {
        if (tracing) fprintf(stderr, "[%lu] INT33 AX=%04X\n", retired, AX);
        if (AX == 0 || AX == 0x21) { AX = 0xFFFF; BX = 2; }
        else if (AX == 3) { BX = 0; CX = 320; DX = 240; }
        else if (AX == 5 || AX == 6) { AX = BX = CX = DX = 0; }
        else if (AX == 0x0B) CX = DX = 0;
    }
    else if (v == 0x15) { carry(true); AH = 0x86; }
    return true;
}

static void state(void)
{
    static const char *const names[] = { "AX", "CX", "DX", "BX", "SP", "BP", "SI", "DI" };
    for (int k = 0; k < 8; ++k) fprintf(stderr, "%s=%04X ", names[k], cpu->gprx[k].r16);
    fprintf(stderr, "\nCS:IP=%04X:%04X SS=%04X DS=%04X ES=%04X fl=%05X intr=%d irr=%02X isr=%02X imr=%02X halted=%d\n",
            segregs[regcs], XRIP_IP, segregs[regss], segregs[regds], segregs[reges], flags_now()->value,
            cpu->intr, pic_irr, pic_isr, pic_imr, halted);
    fprintf(stderr, "code:");
    for (int k = -16; k < 24; ++k) fprintf(stderr, "%s%02X", k == 0 ? " |" : " ", ram[CS_BASE + XRIP_IP + k]);
    fprintf(stderr, "\nmode %02X, BIOS ticks %u, IRQ0 raised %lu lost %lu taken %lu\n", ram[0x449],
            ram[0x46C] | ram[0x46D] << 8, irq_raised, irq_lost, irq_taken);
}

#if XLAT
static void report(void)
{
#ifdef F32_PROFILE
    report_opcodes();
    for (unsigned k = 0; k < 128; ++k)
        if (left_why[k]) fprintf(stderr, "16-bit, %s%s%s%s%s%s%s: %lu\n", k & 1 ? "CS above 640 KB " : "", k & 2 ? "CPL > IOPL " : "",
                                 k & 4 ? "32-bit stack " : "", k & 8 ? "shadow " : "", k & 16 ? "V86 " : "", k & 32 ? "A20 off " : "",
                                 k & 64 ? "TF " : "", left_why[k]);
#endif
#if FAST32
    fprintf(stderr, "fast32: loaded %u times, now %s\n", fast32_test_loads, fast32_loaded ? "in" : "out");
#if defined(VGA_C)
    fprintf(stderr, "display memory: %s; %u accesses since\n", vga_can_lend() ? "may be lent" : "not to lend", vga_lent_accesses);
    vga_take_back();
#elif VGA_LENDS
    fprintf(stderr, "display memory: lent %u times, %s; %u accesses since\n", lends, vga_near != 0x40000u ? "now too" : "not now", vga_lent_accesses);
    vga_take_back();
#endif
#endif
    if (shuffle_every)
        fprintf(stderr, "shuffles: JITMODE 0 %u, 1 %u, 2 %u; JITMEM 0 %u, 64 %u, 512 %u; stacks %u; now %u, JIT memory %u KB, in XMS %u\n", shuffles[0], shuffles[1],
                shuffles[2] + shuffles[7], shuffles[3], shuffles[4], shuffles[5] + shuffles[6], native_runs, xlat_policy, xlat_block_size(true) >> 10, xlat_block_size(false) >> 10);
    const xlat_stats_t *x = &xlat_stats;
    fprintf(stderr, "translator: %.1f M insns, entries %.2f M + links %.2f M, cuts %.2f M (entered %.2f M), interp %.2f M (side %.2f M)\n"
                    "  %u translations, %.1f ms; %u evictions, %u cold, %u rejects\n",
            x->guest_insns / 1e6, (x->entries - x->links) / 1e6, x->links / 1e6, x->cuts / 1e6, x->cut_entries / 1e6,
            x->interp / 1e6, x->side_interp / 1e6, x->translations, x->translate_us / 1e3, x->evictions, x->cold, x->rejects);
#if FAST16_JIT
    const jit16_stats_t *j = &jit16_stats;
    fprintf(stderr, "traces: %u tried, %u translated, %u insns, %u bytes; %u live; %u too cold, %u evicted, %u flushes, %u killed, %u links\n",
            j->attempts, j->traces, j->insns, j->bytes, j->live, j->cold, j->evicted, j->flushes, j->killed, j->links);
    if (getenv("TRACES")) jit16_dump(getenv("TRACES"));
#if FAST32
    j = &jit32_stats;
    fprintf(stderr, "32-bit: %u tried, %u translated, %u insns, %u bytes; %u live; %u too cold, %u evicted, %u flushes, %u killed, %u links\n",
            j->attempts, j->traces, j->insns, j->bytes, j->live, j->cold, j->evicted, j->flushes, j->killed, j->links);
    if (getenv("TRACES32")) jit32_dump(getenv("TRACES32"));
#endif
#endif
#if XLAT_PM32
    const pm32_stats_t *p = &pm32_stats;
    fprintf(stderr, "PM32: %.1f M insns, %.1f ms; %u translations, %.1f ms, %u rejected, %u evicted, %u invalid; %.2f M entries, %.2f M of %.2f M calls ran\n"
                    "  %.2f M checks, %.1f MB; %u SRAM copies, %.2f M SRAM hits\n",
            p->insns / 1e6, p->us / 1e3, p->translations, p->compile_us / 1e3, p->rejected, p->evicted, p->invalid, p->entries / 1e6,
            p->ctx_runs / 1e6, p->ctx_calls / 1e6, p->checks / 1e6, p->checked_bytes / 1e6, p->sram_promotions, p->sram_hits / 1e6);
#endif
}
#endif

/* -H: what ran, by mode (real, 16-bit and 32-bit protected) and opcode; 0F xx
 * at 256, after a 66h at 512 */
static unsigned long modes[3], opcodes[3][1024];
static void note_opcode(uint32_t at)
{
    const unsigned m = !protected_mode ? 0 : code32 ? 2 : 1;
    unsigned bank = 0;
    modes[m]++;
    for (;; ++at) {
        const uint8_t b = ram[at & (RAM_SIZE - 1u)];
        if (b == 0x66) bank |= 512;
        else if (b == 0x0F) bank |= 256;
        else if (b != 0xF2 && b != 0xF3 && (b & 0xE7) != 0x26 && b != 0x64 && b != 0x65 && b != 0x67) { opcodes[m][bank | b]++; return; }
        else if (b == 0x67 || b == 0x64 || b == 0x65) opcodes[m][b]++;
    }
}
#ifdef F32_PROFILE
static void left_note(void *c, uint32_t *n)
{
    (void)c;
    *n = 1;
    note_opcode(CS_BASE + XRIP_IP);
    if (protected_mode && !code32) {        /* why */
        ++left_why[(CS_BASE >= 0xA0000u) | (cpl > iopl) << 1 | (stack32 != 0) << 2 | (active_cpu->i286_irq_shadow != 0) << 3 |
                   (v86 != 0) << 4 | (!a20_enabled) << 5 | (tf != 0) << 6];
    }
}
#endif
static void report_opcodes(void)
{
    static const char *const names[] = { "real mode", "16-bit protected", "32-bit protected" };
    for (unsigned m = 0; m < 3; ++m) {
        fprintf(stderr, "%s: %.2f M", names[m], modes[m] / 1e6);
        for (unsigned n = 0; n < 60 && modes[m]; ++n) {
            unsigned best = 0;
            for (unsigned k = 1; k < 1024; ++k) if (opcodes[m][k] > opcodes[m][best]) best = k;
            if (opcodes[m][best] * 2000 < modes[m]) break;
            fprintf(stderr, "%s%s%s%02X %.1f%%", n % 10 ? ", " : "\n  ", best & 512 ? "66 " : "", best & 256 ? "0F " : "", best & 255, 100.0 * opcodes[m][best] / modes[m]);
            opcodes[m][best] = 0;
        }
        fprintf(stderr, "\n");
    }
}

/* tools/cycle_model counts from here on */
#if FAST16_JIT
static jit16_stats_t jit_start;
#endif
__attribute__((noinline)) void profile_starts(void)
{
#if FAST16_JIT
    jit_start = jit16_stats;
#endif
#ifdef F16_PROFILE
    memset((void *)0x44000000, 0, 0x440000);
#endif
#ifdef F32_PROFILE
    memset(opcodes, 0, sizeof(opcodes));
    memset(modes, 0, sizeof(modes));
    memset(left_why, 0, sizeof(left_why));
#endif
    __asm volatile ("");
}

/* argv[a] with the arguments up to a "+" */
/* What programs before this one left in memory */
static uint32_t dirt;
static void make_dirty(uint32_t from, uint32_t to)
{
    for (uint32_t at = from; dirt && at < to; ++at) {
        dirt ^= dirt << 13, dirt ^= dirt >> 17, dirt ^= dirt << 5;
        ram[at] = (uint8_t)(dirt >> 11);
    }
}
static bool load_program(int argc, char **argv, int a)
{
    n_blocks = 0;
    memset(xms_blocks, 0, sizeof(xms_blocks));
    /* PSP, environment, EXE */
    uint16_t largest;
    const uint16_t env = 0x0F00;
    memcpy(ram + env * 16, "PATH=C:\\\0\0\1\0C:\\", 15);
    for (unsigned k = 0; k < 13 && argv[a][k]; ++k) ram[env * 16 + 15 + k] = (uint8_t)toupper(argv[a][k]);
    allocate(top_paragraph - PSP, &largest);
    uint8_t *psp = ram + PSP * 16;
    psp[0] = 0xCD; psp[1] = 0x20; psp[2] = (uint8_t)top_paragraph; psp[3] = (uint8_t)(top_paragraph >> 8); memcpy(psp + 0x2C, &env, 2);
    char tail[128] = "";
    for (int k = a + 1; k < argc && strcmp(argv[k], "+"); ++k) { strcat(tail, " "); strcat(tail, argv[k]); }
    psp[0x80] = (uint8_t)strlen(tail); strcpy((char *)psp + 0x81, tail); psp[0x81 + strlen(tail)] = 13;
    const int fd = host_open(argv[a], O_RDONLY);
    static uint8_t image[1 << 20];
    const ssize_t size = fd < 0 ? -1 : read(fd, image, sizeof(image));
    if (size < 28) { fprintf(stderr, "cannot read %s\n", argv[a]); return false; }
    if (image[0] == 'M' && image[1] == 'Z') {
        const uint16_t *h = (const uint16_t *)image;
        const uint32_t header = h[4] * 16u, length = h[2] * 512u - (h[1] ? 512u - h[1] : 0u) - header;
        const uint16_t base = PSP + 0x10;
        memcpy(ram + base * 16u, image + header, length);
        make_dirty(base * 16u + length, top_paragraph * 16u);
        for (unsigned k = 0; k < h[3]; ++k) {
            uint16_t at[2]; memcpy(at, image + h[12] + 4 * k, 4);
            uint16_t w; uint8_t *p = ram + (base + at[1]) * 16u + at[0];
            memcpy(&w, p, 2); w += base; memcpy(p, &w, 2);
        }
        load_segment(regcs, base + h[11]); XRIP_IP = h[10];
        load_segment(regss, base + h[7]); cpu->gprx[4].r32 = h[8];
    } else {
        memcpy(psp + 0x100, image, (size_t)size);
        load_segment(regcs, PSP); XRIP_IP = 0x100; load_segment(regss, PSP); cpu->gprx[4].r32 = 0xFFFC;
    }
    load_segment(regds, PSP); load_segment(reges, PSP);
    dta = PSP * 16u + 0x80u;
    x86_flags.value = 0x0202;
    return true;
}

#ifdef FAST16_COUNT
#define FAST_RETIRED fast16_retired
#else
#define FAST_RETIRED 0ul
#endif
#if FAST16_STATS
#define COUNT_STARTS() fast16_stats_reset(true)
#else
#define COUNT_STARTS() ((void)0)
#endif
int main(int argc, char **argv)
{
#if VGA_LENDS && !defined(VGA_C)        /* (there: always) */
    if (getenv("LEND")) lend = (unsigned)atoi(getenv("LEND"));
#endif
    unsigned long limit = ~0ul, every = 0, next_shot = 0;
    int burst = 4096;
    const char *histogram = NULL, *image_file = NULL;
    unsigned counter = 0, count_from = 0, count_to = 0;
    double count_start = 0;
    unsigned long count_insns = 0, count_fast = 0;
    unsigned count_irqs = 0;
    static uint32_t executed[0x110000];
#if XLAT
    int policy = 0;
    unsigned long policy_at = 0;
    async_clock = true;
#endif
    uint32_t seed = 1, still = 0;
    int a = 1;
    for (; a < argc && argv[a][0] == '-'; ++a) {
        if (!strcmp(argv[a], "-x")) only_xrip = true;
        else if (!strcmp(argv[a], "-t")) tracing = true;
        else if (!strcmp(argv[a], "-a")) async_clock = true;
        else if (!strcmp(argv[a], "-i")) async_clock = model_clock = false;
        else if (!strcmp(argv[a], "-c")) { model_clock = true; async_clock = false; }
#if XLAT
        else if (!strcmp(argv[a], "-p")) policy = atoi(argv[++a]);
        else if (!strcmp(argv[a], "-J")) shuffle_every = (unsigned)atoi(argv[++a]);
        else if (!strcmp(argv[a], "-P")) policy_at = strtoul(argv[++a], NULL, 0) * 1000000ul;
#endif
        else if (!strcmp(argv[a], "-U")) { PSP = 0xC010u; top_paragraph = 0xF900u; }
        else if (!strcmp(argv[a], "-K")) top_paragraph = strtoul(argv[++a], NULL, 0) * 64u - 1u;
        else if (!strcmp(argv[a], "-G")) sscanf(argv[++a], "%x,%u,%u", &counter, &count_from, &count_to);
        else if (!strcmp(argv[a], "-H")) histogram = argv[++a];
        else if (!strcmp(argv[a], "-r")) image_file = argv[++a];
        else if (!strcmp(argv[a], "-E")) no_ems = true;
        else if (!strcmp(argv[a], "-S")) {
            sound = true;
            if (getenv("SOUND_LOG")) sound_log = fopen(getenv("SOUND_LOG"), "w");
        }
        else if (!strcmp(argv[a], "-M")) no_xms = true;
        else if (!strcmp(argv[a], "-Z")) dirt = strtoul(argv[++a], NULL, 0);
        else if (!strcmp(argv[a], "-X")) xms_top = XMS_LOW + strtoul(argv[++a], NULL, 0) * 1024u;
        else if (!strcmp(argv[a], "-b")) burst = atoi(argv[++a]);
        else if (!strcmp(argv[a], "-m")) mips = atof(argv[++a]);
        else if (!strcmp(argv[a], "-n")) limit = strtoul(argv[++a], NULL, 0) * 1000000ul;
        else if (!strcmp(argv[a], "-d")) directory = argv[++a];
        else if (!strcmp(argv[a], "-s")) shot = argv[++a];
        else if (!strcmp(argv[a], "-e")) every = strtoul(argv[++a], NULL, 0) * 1000000ul;
        else break;
    }
    if (a >= argc) { fprintf(stderr, "usage: dos_run [-x] [-m MIPS] [-n MINSNS] [-d DIR] [-s PPM [-e MINSNS]] [-t] PROGRAM [arguments] [+ PROGRAM [arguments]]...\n"); return 2; }
    ram = mmap((void *)0x11000000, RAM_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
#ifdef F16_PROFILE
    if (mmap((void *)0x44000000, 0x800000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) return 2;
#endif
#ifdef VGA_C
    display = display_init(xlat_test_near(0x40000));   /* (traces may live in it) */
#if FAST32
    fast32_test_traces = NULL;
#endif
#endif
    CPU_CB *cb;
    cpu = cpu_new(3, &cb);
    cpu->cb.io_read8 = in8; cpu->cb.io_read16 = in16; cpu->cb.io_read32 = in32;
    cpu->cb.io_write8 = out8; cpu->cb.io_write16 = out16; cpu->cb.io_write32 = out32;
    cpu->cb.pic_read_irq = read_irq;
    active_cpu = cpu;
    xrip_bind_memory();

    make_dirty(XMS_LOW, RAM_SIZE);

    /* BIOS: every vector an IRET (which one, as in bios_post()), INT 8 counts ticks and ends the IRQ */
    static const uint8_t int8[] = { 0x50, 0x1E, 0x31, 0xC0, 0x8E, 0xD8, 0x83, 0x06, 0x6C, 0x04, 0x01, 0x83, 0x16, 0x6E, 0x04,
                                    0x00, 0xB0, 0x20, 0xE6, 0x20, 0x1F, 0x58, 0xCF };
    memset(ram + 0xF0000, 0xCF, 0x10000);
    memcpy(ram + 0xF1000, int8, sizeof(int8));
    memcpy(ram + 0xF1100, "\xCD\xF1\xCB", 3);
    for (unsigned v = 0; v < 256; ++v) { const uint8_t stub[] = { 0x0F, 0xFF, (uint8_t)v }; memcpy(ram + NATIVE_BIOS_STUB_PHYS + 3 * v, stub, 3); }
    if (!no_ems) memcpy(ram + 0xF000A, "EMMXXXX0", 8);
    memset(ram + 0xC0000, 0xFF, 0x20000);
    for (unsigned v = 0; v < 256; ++v) { const uint32_t e = v == 1 || v == 3 || v == 4 || v >= 0x78 ? 0xFFF00006u : 0xF0000000u | (v == 8 ? 0x1000 : v >= 0x10 && v < 0x78 && v != 0x67 && v != 0x70 ? NATIVE_BIOS_STUB_OFF_FOR(v) : 0x0400); memcpy(ram + 4 * v, &e, 4); }
    ram[0x413] = 0x80; ram[0x414] = 2; ram[0x449] = 3; ram[0x44A] = 80; ram[0x463] = 0xD4; ram[0x464] = 3;
    for (unsigned v = 0x10; v < 0x70; ++v) {
        services[v].handler = v == 0x21 ? int21 : v == 0x10 ? int10 : int_none;
        services[v].opaque = (void *)(uintptr_t)v;
    }
    static cpu_int_hook_t xms = { .handler = int_xms };
    cpu->int_hooks[0xF1] = &xms;
    if (!no_ems) {
        /* the device's name is looked for at offset 10 of the vector's segment */
        const uint32_t vector = 0xF0000000u | NATIVE_BIOS_STUB_OFF_FOR(0x67);
        memcpy(ram + 4 * 0x67, &vector, 4);
        services[0x67].handler = int_ems;
    }

    if (!load_program(argc, argv, a)) return 2;
    retired = 0;
    if (async_clock) {
        sigemptyset(&alarm_set); sigaddset(&alarm_set, SIGALRM);
        struct sigaction act = { .sa_handler = on_alarm, .sa_flags = SA_RESTART };
        sigaction(SIGALRM, &act, NULL);
        const struct itimerval every_us = { { 0, 200 }, { 0, 200 } };
        setitimer(ITIMER_REAL, &every_us, NULL);
    }

    while (retired < limit) {
        if (finished) {
            while (a < argc && strcmp(argv[a], "+")) ++a;
            if (++a >= argc) break;
            fprintf(stderr, "\nexit code %d, %.1f M instructions; next: %s\n", exit_code, retired / 1e6, argv[a]);
#if XLAT
            xlat_process_exit();
#endif
            finished = false;
            if (!load_program(argc, argv, a)) return 2;
        }
        cpu->native_done = false;
        shuffle(16);
        if (halted) { if (!cpu->intr) { retired += 64; model_skipped += 10; if (!async_clock) tick(); if (!cpu->intr) continue; } halted = false; }
        const unsigned long before = retired;
#if XLAT
        if (policy >= 0 && retired >= policy_at) { xlat_set_policy((uint8_t)policy); policy = -1; }
#endif
        cpu->next_ip = XRIP_IP;
        int n = burst;
        if (!n) { seed = seed * 1103515245u + 12345u; n = 1 + (seed >> 8 & (seed >> 28 & 1 ? 63u : 4095u)); }
#if FAST16
#if VGA_LENDS
        vga_lent_look = true;
#endif
        if (!only_xrip) xrip_step_cpu(cpu, n);      /* RUN_GUEST */
        else
#endif
        if (histogram)
            for (int k = 0; k < n && !cpu->native_done && !halted; ++k) {
                const uint32_t at = CS_BASE + XRIP_IP;
                if (at < sizeof(executed) / 4) executed[at]++;
                if (!counter || count_start) note_opcode(at);
                run_instructions(1);
            }
        else run_instructions(n);
        if (counter) {
            const unsigned v = ram[counter] | ram[counter + 1] << 8;
            if (!count_start && v - count_from < 3u) { count_start = guest_us(); count_insns = retired; count_fast = FAST_RETIRED; count_irqs = sb.irqs; COUNT_STARTS(); profile_starts(); }
            if (count_start && v - count_to < 9u) {
                fprintf(stderr, "count %u to %u: %.1f ms, %.3f a second\n", count_from, count_to, (guest_us() - count_start) / 1e3,
                        (count_to - count_from) * 1e6 / (guest_us() - count_start));
                fprintf(stderr, "window: %.1f M instructions, %.1f M of them by XRIP, %u sound blocks\n", (retired - count_insns) / 1e6,
                        (retired - count_insns - (FAST_RETIRED - count_fast)) / 1e6, sb.irqs - count_irqs);
#if FAST16_JIT
                fprintf(stderr, "window: %u traces tried, %u too cold, %u translated, %u evicted\n",
                        jit16_stats.attempts - jit_start.attempts, jit16_stats.cold - jit_start.cold,
                        jit16_stats.traces - jit_start.traces, jit16_stats.evicted - jit_start.evicted);
#endif
                break;
            }
        }
        /* (a slice of the translator may be spent on compiling) */
        still = retired == before && !finished ? still + 1 : 0;
        if (still > (async_clock || model_clock ? 1000000u : 0u)) { fprintf(stderr, "no progress\n"); state(); return 3; }
#if XLAT
        if (!async_clock && !model_clock) stub_timer.timerawl = (uint32_t)guest_us();
#endif
        if (!async_clock) tick();
        if (shot && every && retired >= next_shot) {
            char name[512];
            snprintf(name, sizeof(name), "%s.%05lu", shot, retired / 1000000ul);
            screen(name);
            next_shot += every;
        }
    }
    fflush(stdout);
    fprintf(stderr, "\n%s: %s, exit code %d, %.1f M instructions, %.1f s of guest time at %.1f MIPS\n",
            only_xrip ? "xrip" : "fast16", finished ? "finished" : "stopped", exit_code, retired / 1e6, guest_us() / 1e6, mips);
    if (sound) fprintf(stderr, "sound: %u blocks played, %s, %u Hz, blocks of %u; sum %08X\n", sb.irqs, sb.playing ? "playing" : "silent", sb.rate, sb.block, sb.sum);
    if (!finished) state();
#if XLAT
    if (!only_xrip) report();
#endif
#if FAST16_STATS
    for (unsigned k = 0; k < FAST16_STATS_COUNT; ++k) {
        uint32_t v;
        unsigned code;
        if (fast16_stats_number(k, &v, &code) && v) fprintf(stderr, "%s%u%s%02X %u", k % 8 ? "  " : "\nstats ", k, code != k ? "/" : "=", code != k ? code : 0, v);
    }
    fputc('\n', stderr);
#endif
    if (shot && !shot_taken) screen(shot);
    if (image_file) {
        FILE *f = fopen(image_file, "wb");
        fwrite(ram, 1, RAM_SIZE, f);
#ifdef VGA_C
        fwrite(vga, 1, 0x40000, f);
#endif
        fclose(f);
    }
    if (histogram) {
        if (modes[0] + modes[1] + modes[2]) report_opcodes();
#ifdef F16_PROFILE
        memcpy(executed, (void *)0x44000000, sizeof(executed));     /* by fast16, without the traces */
#endif
        FILE *f = fopen(histogram, "wb");
        fwrite(executed, 4, 0x110000, f);
        fwrite(ram, 1, 0x100000, f);
        fclose(f);
    }
    return finished ? exit_code : 4;
}
