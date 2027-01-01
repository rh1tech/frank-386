/*
 * fast16: the C side of fast16_m33.S, a threaded interpreter in SRAM for
 * 16-bit real-mode code. What it does not take (66h, 67h, INT, IRET, x87,
 * SS loads, POPF, ...) run_guest() hands to run_instructions(), one
 * instruction at a time. Its state between two calls is XRIP's own.
 * tools/fast16_test compares the two on random programs.
 */
#if FAST16_JIT
#include "fast16_jit.h"
#endif
_Static_assert(__builtin_offsetof(CPU, flags) == 40 && __builtin_offsetof(CPU, intr) == 48 &&
               __builtin_offsetof(CPU, i286_irq_shadow) == 1204,
               "fast16_m33.S uses these offsets");

#define F16_LIMIT 0xA0000u      /* conventional memory: read and written directly */

#if !defined(__ARM_ARCH_8M_MAIN__)
#define F16_CODE(name) __attribute__((noinline, used)) name
#elif defined(NO_PAGING)
#define F16_CODE(name) __attribute__((noinline, used, section(".time_critical.fast16_" #name))) name
#else                           /* where fast16_load() puts it */
#define F16_CODE(name) __attribute__((noinline, used, section(".fast16.both." #name))) name
#endif
#if defined(NO_PAGING)
#define F16_RUN(name) __time_critical_func(name)
#else
#define F16_RUN(name) F16_CODE(name)
#endif

/* Runs up to limit instructions; the count. Leaves with XRIP_IP at the next
 * one: the limit, a cut (f16.cut), an IRQ to deliver, or an instruction for
 * run_instructions(). */
uint32_t fast16_run(uint32_t limit, CPU *cpu);

/* cpu_state.f16.upper: upper memory (UMBs, ROM) lies in PC_RAM as conventional
 * memory does. As far_direct_at(). */
#define F16_UPPER (phys_mem_size >= 0x100000u ? 0x40000u - 4u : 0u)

#if !defined(NO_PAGING)
/* The firmware with guest-RAM paging has fast16 in RAM_4_EXT, while no page
 * cache lies there: fast16_m33.S for a board with PSRAM, or fast16p_m33.S on
 * the pages of the cache. */
uint32_t fast16p_run(uint32_t limit, CPU *cpu);
extern ega128_fast_t fast16p_map;       /* behind its tables */
enum { F16_ABSENT, F16_DIRECT, F16_ON_PAGES };
static uint8_t f16_variant;
extern f16_state_t fast16_state, fast16p_state;     /* before their tables */
#define F16_STATE (*(f16_variant == F16_ON_PAGES ? &fast16p_state : &fast16_state))

#if defined(__ARM_ARCH_8M_MAIN__)
#include "hardware/sync.h"
/* Copies it there. Returns where the rest of RAM_4_EXT begins. */
uintptr_t fast16_load(bool paged)
{
    extern uint8_t __fast16_start__[], __fast16_own__[], __fast16d_end__[], __fast16p_end__[];
    extern const uint8_t __fast16_source__[], __fast16d_source__[], __fast16p_source__[];
    uint8_t *const end = paged ? __fast16p_end__ : __fast16d_end__;
    memcpy(__fast16_start__, __fast16_source__, (size_t)(__fast16_own__ - __fast16_start__));
    memcpy(__fast16_own__, paged ? __fast16p_source__ : __fast16d_source__, (size_t)(end - __fast16_own__));
    __dsb();
    __isb();
    if (paged) ega128_fast_start(&fast16p_map);
    f16_variant = paged ? F16_ON_PAGES : F16_DIRECT;
    return (uintptr_t)end;
}
#endif

/* The page of code at this address: into the cache, if it is memory. As
 * ega128_fast_t's delta. */
uint32_t F16_CODE(f16_page)(uint32_t linear)
{
    if (VGA_WINDOW(linear)) return 0;
#if EMULATE_LTEMS
    if (EMS_WINDOW(linear)) return 0;
#endif
    (void)ega128_page_ptr(linear, NULL, false);
    return fast16p_map.delta[linear / EGA128_PAGE_SIZE];
}
#else
#define F16_STATE cpu_state.f16
#endif
#if EMULATE_LTEMS
_Static_assert(EMS_START == 0xD0000u && EMS_END == 0xE0000u, "fast16_m33.S: EMS_FIRST, EMS_BEHIND");
#endif

/* May it run now? Real mode, 16-bit code and stack, no single step, no
 * interrupt shadow, direct conventional memory. */
static inline __attribute__((always_inline)) bool f16_ready(const CPU *c)
{
    return !(protected_mode | code32 | stack32 | c->i286_irq_shadow | halted) &&
#if !defined(NO_PAGING)         /* (an IRQ may change pages while a native program runs: rep_string.inl) */
           (f16_variant == F16_ON_PAGES ? ega128_map.cpu_limit && !arm_native_app_depth : fast_memory_size == F16_LIMIT) && !tf;
#else
           fast_memory_size == F16_LIMIT && !tf;
#endif
}

/* Memory outside conventional RAM, the end of it, and blocks with
 * translated code. */
/* The display of the guest is vga.c, without anything between (not in the
 * tests, which have none): nothing else is at A0000-AFFFF. */
#if FAST32 && FAST16_JIT && defined(NO_PAGING) && (!defined(XLAT_HOST_TEST) || defined(VGA_C))
#include "../vga.h"
#define F16_DISPLAY VGA_LENDS
#else
#define F16_DISPLAY 0
#endif
#define F16_VIDEO(address, n) ((address) - 0xA0000u <= 0x10000u - (n))
uint32_t F16_CODE(f16_read8)(uint32_t address)
{
#if F16_DISPLAY
    if (F16_VIDEO(address, 1u)) return vga_mem_read(vga_lender, address - 0xA0000u);
#endif
    return mem_read8(address);
}
uint32_t F16_CODE(f16_read16)(uint32_t address) { return mem_read16(address); }
#if FAST16_JIT
#define F16_WRITTEN() do { if (unlikely(xlat_write_hi) && jit16_busy && jit16_on) jit16_code_written(); } while (0)
#else
#define F16_WRITTEN() ((void)0)
#endif
void F16_CODE(f16_write8)(uint32_t address, uint8_t value)
{
#if F16_DISPLAY
    if (F16_VIDEO(address, 1u)) { vga_mem_write(vga_lender, address - 0xA0000u, value); return; }
#endif
    mem_write8(address, value);
    F16_WRITTEN();
}
void F16_CODE(f16_write16)(uint32_t address, uint16_t value)
{
#if F16_DISPLAY
    if (F16_VIDEO(address, 2u)) { vga_mem_write16(vga_lender, address - 0xA0000u, value); return; }
#endif
    mem_write16(address, value);
    F16_WRITTEN();
}
#if FAST16_JIT
/* CS:IP on the stack, where a trace cannot do it itself (seldom: in flash). */
uint32_t __attribute__((noinline, used)) f16_popped32(void)
{
    const uint32_t sp = (uint16_t)(XRIP_SP - 4u);
    return mem_read16(SS_BASE + sp) | (uint32_t)mem_read16(SS_BASE + (uint16_t)(sp + 2u)) << 16;
}
void __attribute__((noinline, used)) f16_push32(uint32_t value)
{
    mem_write16(SS_BASE + (uint16_t)(XRIP_SP + 2u), (uint16_t)(value >> 16));
    mem_write16(SS_BASE + XRIP_SP, (uint16_t)value);
    F16_WRITTEN();
}
#endif

/* What looks for traces of protected mode went out of its arena meanwhile. */
#if FAST16_JIT && FAST32
#define F16_GONE() do { if (F16_STATE.armed & 4u && !fast32_16) F16_STATE.armed = 0; } while (0)
#else
#define F16_GONE() ((void)0)
#endif

#if FAST16_JIT
/* For the traces: a port of the display, 3C0-3DFh? Then all is done: vga.c
 * looks at nothing of the CPU. */
uint32_t F16_CODE(jit16_out)(uint32_t port, uint32_t value, uint32_t size)
{
#if F16_DISPLAY
    if (port - 0x3C0u < 0x21u - size && likely(!(cpl > iopl)) && likely(!v86)) {
#if FAST16_STATS
        fast16_stats.ports++;
#endif
        if (vga_plane_write(port, value, size)) return true;
        vga_ioport_write(vga_lender, port, (uint8_t)value);
        if (size == 2u) vga_ioport_write(vga_lender, port + 1u, (uint8_t)(value >> 8));
        return true;
    }
#endif
    return false;
}
/* A byte from a port of the display or the AdLib, which look at nothing of the
 * CPU either; else ~0. Music drivers read the AdLib's status 41 times for each
 * of its registers. */
uint32_t F16_CODE(jit16_in)(uint32_t port)
{
#if F16_DISPLAY
    const bool vga = port - 0x3C0u < 0x20u;
    if ((vga || port - 0x388u < 4u) && likely(!(cpl > iopl)) && likely(!v86)) {
#if FAST16_STATS
        fast16_stats.ports++;
#endif
        return vga ? (uint8_t)vga_ioport_read(vga_lender, port) : (uint8_t)portin((uint16_t)port);
    }
#endif
    return ~0u;
}
#endif

/* Ports, with the IP where a device may look for it. A handler may run
 * guest code of its own, or reset the CPU: then it is not at ip any more
 * and fast16_run() leaves (true). So it does for a native program that waits
 * for this access (WINN's x86bridge.c): the next instruction of the guest is
 * for after its answer. And with other descriptor tables: the traces of
 * protected mode are to know (jit16_protected_ready()). */
#if FAST16_JIT && FAST32
#define F16_TABLES const uint32_t gdt = gdtr.base, ldt = ldtr.base
#define F16_TABLES_GONE ((gdtr.base ^ gdt) | (ldtr.base ^ ldt))
#else
#define F16_TABLES (void)0
#define F16_TABLES_GONE 0
#endif
/* May fast16 run x87 instructions and WAIT now (x87_fast.inl)? CR0 stays as it
 * is while it runs. */
#if FAST16_JIT && FAST32 && defined(NO_PAGING)
#define F16_X87(plain) (cpu_state.t16.fpu = cr0 & 0x0Cu || !(plain) ? 0u : (uint32_t)(uintptr_t)active_cpu->fpu)
#define F16_X87_KEPT const uint32_t fpu = cpu_state.t16.fpu     /* (a handler may run the guest) */
#define F16_X87_BACK (cpu_state.t16.fpu = fpu)
#else
#define F16_X87(plain) (void)0
#define F16_X87_KEPT (void)0
#define F16_X87_BACK (void)0
#endif
uint32_t F16_CODE(f16_in)(uint16_t port, uint32_t word, uint32_t ip)
{
#if FAST16_JIT && F16_DISPLAY
    const uint32_t value = word ? ~0u : jit16_in(port);
    if (value != ~0u) { XRIP_AL = (uint8_t)value; return 0; }
#endif
    const __typeof__(F16_STATE) kept = F16_STATE;
    const uint32_t base = CS_BASE;
    F16_TABLES;
    F16_X87_KEPT;
    XRIP_IP = ip;
    if (word) XRIP_AX = (uint16_t)port_read_sized(port, 2);
    else XRIP_AL = (uint8_t)port_read_sized(port, 1);
    F16_WRITTEN();
    const uint32_t killed = F16_STATE.killed;
    F16_STATE = kept;
    F16_X87_BACK;
    F16_GONE();
    F16_STATE.killed |= killed;
    return XRIP_IP != ip || CS_BASE != base || active_cpu->native_done || F16_TABLES_GONE;
}
uint32_t F16_CODE(f16_out)(uint16_t port, uint32_t word, uint32_t ip)
{
#if F16_DISPLAY
    if (jit16_out(port, XRIP_AX, word + 1u)) return 0;
#endif
    const bool was = protected_mode;
    const __typeof__(F16_STATE) kept = F16_STATE;
    const uint32_t base = CS_BASE;
    F16_TABLES;
    F16_X87_KEPT;
    XRIP_IP = ip;
    if (word) port_write_sized(port, XRIP_AX, 2);
    else port_write_sized(port, XRIP_AL, 1);
    F16_WRITTEN();
    const uint32_t killed = F16_STATE.killed;
    F16_STATE = kept;
    F16_X87_BACK;
    F16_GONE();
    F16_STATE.killed |= killed;
    return XRIP_IP != ip || CS_BASE != base || protected_mode != was || active_cpu->native_done || F16_TABLES_GONE;
}

/* RCL and RCR by more than one: XRIP's own, on EFLAGS. */
uint32_t F16_CODE(f16_group2)(uint32_t field, uint32_t count, uint32_t value, uint32_t wide)
{
    reg = (uint8_t)field;
    if (!wide)
        return op_grp2_8((uint8_t)count, (uint8_t)value);
    oper1 = (uint16_t)value;
    return op_grp2_16((uint8_t)count);
}

/* A CALL to XRIP_IP: is there, or should there be, translated code? */
uint32_t XRIP_RARE_FN __attribute__((noinline, used)) f16_call_seen(void)
{
#if XLAT
    xlat_call_seen();
    return xlat_cut;
#else
    return 0;
#endif
}

/* MOVS, STOS, LODS, CMPS, SCAS, with or without REP: up to max elements.
 * True when the instruction is complete (the IP can move on). */
#if defined(NO_PAGING)
static inline __attribute__((always_inline)) bool f16_direct(uint32_t address, uint32_t n)
{
#if FAST32
    if (address >= 0x100000u) {
        address -= 0x100000u;
        return address < cpu_state.f16.extended && n <= cpu_state.f16.extended - address;
    }
#endif
    if (address >= F16_LIMIT) {
#if EMULATE_LTEMS
        if (address < EMS_END && address + n > EMS_START) return false;
#endif
        address -= 0xC0000u;
        return address < cpu_state.f16.upper && n <= cpu_state.f16.upper - address;
    }
    return address + n <= F16_LIMIT;
}
/* Where such a block is, or NULL; in the display's memory only if it is as
 * RAM there (chain 4) */
static inline __attribute__((always_inline)) uint8_t *f16_place(uint32_t address, uint32_t n)
{
    if (f16_direct(address, n)) return fast_memory + address;
#if F16_DISPLAY
    if (F16_VIDEO(address, n) && vga_direct.linear) return (uint8_t *)vga_direct.linear + address;
#endif
    return NULL;
}
#if F16_DISPLAY
/* STOS and MOVS to the planes: how many bytes are done, or 0 (in flash: one
 * call for all of it) */
static __attribute__((noinline)) uint32_t f16_planes(uint32_t kind, uint32_t size, uint32_t from, bool whole, uint32_t to, uint32_t bytes)
{
    uint32_t made = 0;
    to -= 0xA0000u;
    if (kind == 0xAA) made = vga_planes_run(to, NULL, size == 1u ? XRIP_AL * 0x01010101u : XRIP_AX * 0x00010001u, bytes);
    else if (!whole) return 0;
    else if (f16_direct(from, bytes)) made = vga_planes_run(to, fast_memory + from, 0, bytes);
    else if (size == 1u && F16_VIDEO(from, bytes)) made = vga_planes_move(to, from - 0xA0000u, bytes);
    return made & ~(size - 1u);
}
#endif
/* n bytes, upwards; d may be below s in the same block. (The compiler made ten
 * instructions of each word.) */
static inline __attribute__((always_inline)) void f16_copy(uint8_t *d, const uint8_t *s, uint32_t n)
{
    uint32_t v, w;
    __asm__ volatile("subs %2, %2, #8\n\tblo 2f\n"
                     "1:\tldr %3, [%1], #4\n\tldr %4, [%1], #4\n\tstr %3, [%0], #4\n\tstr %4, [%0], #4\n\tsubs %2, %2, #8\n\tbhs 1b\n"
                     "2:\tadds %2, %2, #8\n\tbeq 4f\n"
                     "3:\tldrb %3, [%1], #1\n\tstrb %3, [%0], #1\n\tsubs %2, %2, #1\n\tbne 3b\n"
                     "4:" : "+l"(d), "+l"(s), "+l"(n), "=&l"(v), "=&l"(w) : : "cc", "memory");
}
/* The bytes of v again and again */
static inline __attribute__((always_inline)) void f16_fill(uint8_t *d, uint32_t v, uint32_t n)
{
    __asm__ volatile("subs %2, %2, #8\n\tblo 2f\n"
                     "1:\tstr %1, [%0], #4\n\tstr %1, [%0], #4\n\tsubs %2, %2, #8\n\tbhs 1b\n"
                     "2:\tadds %2, %2, #8\n\tbeq 4f\n"
                     "3:\tstrb %1, [%0], #1\n\tror %1, %1, #8\n\tsubs %2, %2, #1\n\tbne 3b\n"
                     "4:" : "+l"(d), "+l"(v), "+l"(n) : : "cc", "memory");
}
static __attribute__((noinline)) void f16_note_high(uint32_t address, uint32_t bytes) { JIT32_NOTE(address, bytes); }
#endif
/* CMPS and SCAS, one by one: downwards, over the end of a segment, not in
 * plain memory. How many are done; v: the last two values. */
#if defined(NO_PAGING)
static __attribute__((noinline))        /* (in flash: it is rare) */
#else
static inline
#endif
uint32_t f16_compare_each(uint8_t opcode, uint8_t rep, uint32_t src_base, uint32_t n, uint32_t v[2])
{
    CPU *const c = active_cpu;
#define active_cpu c
    const uint32_t size = 1u + (opcode & 1u), es = ES_BASE;
    const bool both = (opcode & 0xFEu) == 0xA6u;
    const int32_t step = df ? -(int32_t)size : (int32_t)size;
    uint32_t si = XRIP_SI, di = XRIP_DI, done = 0;
    bool stop = false;
    while (done < n && !stop) {
        ++done;
        if (both) {
            v[0] = size == 1u ? mem_read8(src_base + si) : mem_read16(src_base + si);
            si = (uint16_t)(si + step);
        }
        v[1] = size == 1u ? mem_read8(es + di) : mem_read16(es + di);
        di = (uint16_t)(di + step);
        stop = rep && (rep == 1u ? v[0] != v[1] : v[0] == v[1]);
    }
    XRIP_SI = (uint16_t)si;
    XRIP_DI = (uint16_t)di;
    return stop ? done | 0x80000000u : done;
#undef active_cpu
}
/* CMPS and SCAS, the same way as f16_string() (strlen(), strcmp(), memchr() of a program).
 * The flags are left as those of a CMP of fast16 are. */
static __attribute__((noinline)) bool F16_CODE(f16_compare)(uint8_t opcode, uint8_t rep, uint32_t src_base, uint32_t max)
{
    CPU *const c = active_cpu;
#define active_cpu c
    const uint32_t size = 1u + (opcode & 1u);
    const bool both = (opcode & 0xFEu) == 0xA6u;
    const uint32_t count = rep ? XRIP_CX : 1u;
    const uint32_t n = count < max ? count : max;
    uint32_t done = 0;
    uint32_t a = size == 1u ? XRIP_AL : XRIP_AX, b = 0;
    bool stop = false;
#if defined(NO_PAGING)
    if (n > 1u && !df) {                /* up to the end of a segment, in memory that is read directly */
        const uint32_t es = ES_BASE, si = XRIP_SI, di = XRIP_DI;
        uint32_t last = both && si > di ? si : di;
        last = (0x10000u - last) / size;
        if (last > n) last = n;
        const uint8_t *const q = f16_direct(es + di, last * size) ? fast_memory + es + di : NULL;
        const uint8_t *const p = !both ? q : f16_direct(src_base + si, last * size) ? fast_memory + src_base + si : NULL;
        if (p && q) {
            const bool equal = rep != 1u;       /* what ends it */
            while (done < last && !stop) {
                if (size == 2u) {
                    b = *(const uint16_t *)(const void *)(q + 2u * done);
                    if (both) a = *(const uint16_t *)(const void *)(p + 2u * done);
                } else {
                    b = q[done];
                    if (both) a = p[done];
                }
                ++done;
                stop = (a == b) == equal;
            }
            if (both) XRIP_SI = (uint16_t)(si + done * size);
            XRIP_DI = (uint16_t)(di + done * size);
        }
    }
    if (!done)
#endif
    {
        uint32_t v[2] = { a, b };
        done = f16_compare_each(opcode, rep, src_base, n, v);
        a = v[0];
        b = v[1];
        stop = done >> 31;
        done &= 0x7FFFFFFFu;
    }
    a <<= 32u - size * 8u;
    b <<= 32u - size * 8u;
    const uint32_t r = a - b;
    f16_state_t *const f = &F16_STATE;
    f->result = r;
    f->nz = (r & 0x80000000u) | (uint32_t)!r << 30 | (uint32_t)(a < b) << 29 | ((a ^ b) & (a ^ r)) >> 31 << 28 | (size == 1u);
    f->dst = a;
    f->src = b;
    if (rep)
        XRIP_CX = (uint16_t)(count - done);
    F16_WRITTEN();
    return stop || count == done;
#undef active_cpu
}

bool F16_CODE(f16_string)(uint8_t opcode, uint8_t rep, uint32_t src_base, uint32_t max)
{
    CPU *const c = active_cpu;
#define active_cpu c
    const uint32_t size = 1u + (opcode & 1u);
    const uint32_t kind = opcode & 0xFEu;
    uint32_t count = rep ? XRIP_CX : 1u;
    if (!count)
        return true;
    if ((kind | 8u) == 0xAEu) return f16_compare(opcode, rep, src_base, max);
    const uint32_t es = ES_BASE;
    const int32_t step = df ? -(int32_t)size : (int32_t)size;
    uint32_t si = XRIP_SI, di = XRIP_DI;
    uint32_t n = count < max ? count : max;
#if !defined(NO_PAGING)
    if (rep && (kind == 0xA4 || kind == 0xAA)) {
        useseg = src_base;
        addrsize32 = 0;
        if (rep_string(opcode, size, max)) return !XRIP_CX;
    }
#else
    const uint32_t bytes = n * size;

    /* A forward MOVS/STOS between conventional (in protected mode also
     * extended) blocks, without code in the destination: whole words. */
    uint8_t *const d = !df && (kind == 0xA4 || kind == 0xAA) && n > 1u && di + bytes <= 0x10000u ?
                       f16_place(es + di, bytes) : NULL;
    if (d) {
        bool direct = true;
#if XLAT
        for (uint32_t b = es + di >= 0x100000u ? UINT32_MAX : (es + di) >> (XLAT_CODE_BLOCK_SHIFT + 3u);
             b <= (es + di + bytes - 1u) >> (XLAT_CODE_BLOCK_SHIFT + 3u); ++b)
            if (xlat_code_map[b]) {
                direct = false;
                break;
            }
#endif
        if (direct && kind == 0xAA) {
            uint32_t v = size == 1u ? XRIP_AL * 0x01010101u : XRIP_AX * 0x00010001u;
            f16_fill(d, v, bytes);
        } else if (direct) {
            const uint32_t sa = src_base + si;
            const uint32_t da = es + di;
            const uint8_t *const s = si + bytes <= 0x10000u && !(da > sa && da < sa + bytes) ? f16_place(sa, bytes) : NULL;
            if (!s) {
                direct = false;
            } else {
                f16_copy(d, s, bytes);
                XRIP_SI = (uint16_t)(si + bytes);
            }
        }
        if (direct) {
            if (es + di >= F16_LIMIT) f16_note_high(es + di, bytes);
            XRIP_DI = (uint16_t)(di + bytes);
            if (rep)
                XRIP_CX = (uint16_t)(count - n);
            return count == n;
        }
    }

    /* MOVS into linear video memory: the device takes the block at once,
     * or whole elements of a part of it */
    if (kind == 0xA4 && !df && n > 1u && si + bytes <= 0x10000u && di + bytes <= 0x10000u &&
        es + di - 0xA0000u < 0x10000u) {
        const uint32_t moved = pc_guest_video_copy(src_base + si, es + di, bytes) & ~(size - 1u);
        if (moved) {
            XRIP_SI = (uint16_t)(si + moved);
            XRIP_DI = (uint16_t)(di + moved);
            if (rep)
                XRIP_CX = (uint16_t)(count - moved / size);
            return moved == count * size;
        }
    }
#if F16_DISPLAY
    /* Planes: whole elements too */
    if (!df && (kind == 0xA4 || kind == 0xAA) && n > 1u && di + bytes <= 0x10000u && F16_VIDEO(es + di, bytes)) {
        const uint32_t made = f16_planes(kind, size, src_base + si, si + bytes <= 0x10000u, es + di, bytes);
        if (made) {
            XRIP_DI = (uint16_t)(di + made);
            if (kind == 0xA4) XRIP_SI = (uint16_t)(si + made);
            if (rep) XRIP_CX = (uint16_t)(count - made / size);
            return made == count * size;
        }
    }
#endif
#endif

    for (uint32_t k = 0; k < n; ++k) {
        switch (kind) {
            case 0xA4:
                if (size == 1u) mem_write8(es + di, mem_read8(src_base + si));
                else mem_write16(es + di, mem_read16(src_base + si));
                si = (uint16_t)(si + step);
                di = (uint16_t)(di + step);
                break;
            case 0xAA:
                if (size == 1u) mem_write8(es + di, XRIP_AL);
                else mem_write16(es + di, XRIP_AX);
                di = (uint16_t)(di + step);
                break;
            default:                    /* LODS */
                if (size == 1u) XRIP_AL = mem_read8(src_base + si);
                else XRIP_AX = mem_read16(src_base + si);
                si = (uint16_t)(si + step);
                break;
        }
    }
    XRIP_SI = (uint16_t)si;
    XRIP_DI = (uint16_t)di;
    if (rep)
        XRIP_CX = (uint16_t)(count - n);
    F16_WRITTEN();
    return count == n;
#undef active_cpu
}


#ifdef FAST16_COUNT
unsigned long fast16_retired;
#endif

#if FAST16_STATS
/* Who ran the guest since the last reset, by timer_hw (1 us: single runs
 * are shorter, the sums are right on average), and what fast16 left to
 * XRIP, by opcode. Read by JITMODE (fdos/fcom/jit_shell.c). */
fast16_stats_t fast16_stats;
struct f16_more {
    struct f16_calls { uint32_t us, calls; } native[64];    /* DOS and BIOS calls without the guest code they run, by INT */
    struct f16_calls dos[128];                  /* INT 21h by AH */
    uint32_t value[FAST16_STATS_COUNT];         /* the last program's */
    uint8_t code[FAST16_STATS_COUNT];
    uint16_t left[256];                         /* halved together when one is full */
};
_Static_assert(sizeof(struct f16_more) <= FAST16_STATS_MEMORY, "");

static __attribute__((noinline)) void f16_note_left(uint32_t linear)
{
    static uint32_t notes;              /* halved n times: every 2^n-th counts */
    struct f16_more *const m = fast16_stats_memory();
    if (!m || notes++ & ((1u << fast16_stats.left_shift) - 1u))
        return;
    uint8_t opcode = mem_read8(linear);
    for (unsigned k = 0; k < 3u && (opcode & 0xE7u) == 0x26u; ++k)
        opcode = mem_read8(++linear);
    if (++m->left[opcode] == UINT16_MAX) {
        for (unsigned k = 0; k < 256u; ++k)
            m->left[k] >>= 1;
        fast16_stats.left_shift++;
    }
}

static uint32_t f16_stats_top(unsigned rank, unsigned *opcode)
{
    const struct f16_more *const m = fast16_stats_memory();
    unsigned best = 0;
    uint32_t below = UINT32_MAX;        /* count << 8 | opcode, descending */
    uint32_t found = 0;
    for (unsigned r = 0; r <= rank; ++r) {
        found = 0;
        for (unsigned k = 0; k < 256u; ++k) {
            const uint32_t v = (uint32_t)m->left[k] << 8 | k;
            if (m->left[k] && v < below && v > found)
                found = v;
        }
        if (!found)
            return 0;
        below = found;
        best = found & 255u;
    }
    *opcode = best;
    return (found >> 8) << fast16_stats.left_shift;
}

static uint64_t f16_noted_us(void)
{
    return fast16_stats.fast_us + fast16_stats.fast32_us + fast16_stats.xrip_us + fast16_stats.jit_us + fast16_stats.record_us;
}

static uint64_t f16_noted_insns(void)
{
    return fast16_stats.fast_insns + fast16_stats.fast32_insns + fast16_stats.xrip_insns + fast16_stats.jit_insns;
}

void fast16_stats_reset(bool all)
{
    struct f16_more *const m = fast16_stats_memory();
    if (m) memset(m->native, 0, sizeof(m->native));
    if (m) memset(m->dos, 0, sizeof(m->dos));
    if (m) memset(m->left, 0, sizeof(m->left));
    if (m && all) m->value[0] = 0;
    memset(&fast16_stats, 0, sizeof(fast16_stats));
#if FAST16_JIT
    const uint32_t live = jit16_stats.live;
    memset(&jit16_stats, 0, sizeof(jit16_stats));
    jit16_stats.live = live;
#endif
#if FAST16_JIT && FAST32
    const uint32_t live32 = jit32_stats.live;
    memset(&jit32_stats, 0, sizeof(jit32_stats));
    jit32_stats.live = live32;
#endif
#if F32_PAST_PAGES
    memset(&past_stats, 0, sizeof(past_stats));
    past_stats.since = timer_hw->timerawl;
#endif
    fast16_stats_cache();
    fast16_bus_reset();
    fast16_stats.cached = fast16_stats.hits = 0;
    fast16_stats.start_us = timer_hw->timerawl;
    fast16_stats.compile0_us = xlat_stats.translate_us;
}

#if FAST16_JIT && FAST32
#define JIT_STAT(field) (jit16_stats.field + jit32_stats.field)
#elif FAST16_JIT
#define JIT_STAT(field) jit16_stats.field
#else
#define JIT_STAT(field) 0u
#endif
static uint32_t f16_top_calls(const struct f16_calls *list, unsigned count, unsigned rank, bool calls, unsigned *code)
{
    uint32_t below = UINT32_MAX;
    for (;; --rank) {
        unsigned best = count;
        for (unsigned k = 0; k < count; ++k)
            if (list[k].us < below && list[k].us && (best == count || list[k].us > list[best].us)) best = k;
        if (best == count) return 0;
        below = list[best].us;
        *code = best;
        if (!rank) return calls ? list[best].calls : below / 1000u;
    }
}
static uint32_t f16_ms(uint64_t us) { return (uint32_t)(us / 1000u); }
static uint32_t fast16_stats_live(unsigned idx, unsigned *code)
{
    const fast16_stats_t *const s = &fast16_stats;
    const struct f16_more *const m = fast16_stats_memory();
    *code = idx;
    if (!m && (idx == 70u || idx >= 80u || (idx >= 16u && idx < 48u))) return 0;
    if (idx >= 16u && idx < 48u) return f16_stats_top(idx - 16u, code);
    if (idx >= 80u && idx < 96u) {                  /* the INTs that took most: ms; how many */
        return f16_top_calls(m->native, 64, (idx - 80u) & 7u, idx >= 88u, code);
    }
    if (idx >= 105u && idx < 113u)                  /* of INT 21h, by AH */
        return f16_top_calls(m->dos, 128, (idx - 105u) & 3u, idx >= 109u, code);
#if F32_PAST_PAGES
    if (idx - 115u < 4u * PAST_NOTES) {             /* the last touches of past_pages.inl: when, what, from where; the last one first */
        const uint32_t k = (idx - 115u) / 4u, many = past_stats.touched;
        if (k >= many) return 0;
        const uint32_t n = (many - 1u - k) % PAST_NOTES;
        return idx % 4u == 3u ? (past_stats.note[n].us - s->start_us) / 1000u : idx % 4u == 0u ? PHYSICAL(past_stats.note[n].host) :
               idx % 4u == 1u ? past_stats.note[n].pc : past_stats.note[n].lr;
    }
#endif
    uint64_t native = 0;
    switch (idx) {
        case 0: return (timer_hw->timerawl - s->start_us) / 1000u;
        case 1: return f16_ms(s->fast_us);
        case 2: return f16_ms(s->fast_insns);
        case 3: return f16_ms(s->jit_us);
        case 4: return f16_ms(s->jit_insns);
        case 5: return f16_ms(s->xrip_us);
        case 6: return f16_ms(s->xrip_insns);
        case 7: return f16_ms(xlat_stats.translate_us - s->compile0_us);
        case 8: return s->jit_enters;
        case 9: return s->jit_misses;
        case 10: return s->irqs;
        case 11: return xlat_stats.translations;
        case 12: return xlat_stats.cold;
        case 13: return s->record_us / 1000u;
        case 14: return JIT_STAT(traces);
        case 15: return JIT_STAT(live);
        case 48: return JIT_STAT(evicted);
        case 49: return JIT_STAT(killed);
        case 50: return JIT_STAT(flushes);
        case 51: return f16_ms(s->fast32_us);
        case 52: return f16_ms(s->fast32_insns);
        case 53: return s->room_us / 1000u;
        case 54: return s->rooms;
        case 55: fast16_stats_cache(); return f16_ms(s->cached);
        case 56: return f16_ms(s->cached - s->hits);
#if F32_PAST_PAGES                          /* memory past the cache: past_pages.inl */
        case 57: return past_stats.pages;
        case 58: return (past_stats.us + (past_count ? timer_hw->timerawl - past_stats.since : 0u)) / 1000u;
        case 59: return past_stats.begun;
        case 60: return past_stats.touched << 16 | past_where >> 12;
        case 61: return past_stats.spoilt;
        case 62: return past_range[0].lo >> 12 << 16 | past_range[0].hi >> 12;
        case 63: return past_range[1].lo >> 12 << 16 | past_range[1].hi >> 12;
#endif
        case 64: return f16_ms(s->own_us);
        case 65: return f16_ms(s->own_insns);
        case 66: return f16_ms(s->far_us);
        case 67: return f16_ms(s->far_insns);
        case 68: return f16_ms(s->port_us);
        case 69: return s->ports;
        case 70:
            for (unsigned k = 0; k < 64u; ++k) native += m->native[k].us;
            return f16_ms(native);
        case 71: return s->stacks;
        case 72: return s->synth_us / 1000u;
        case 73: return s->codes;
        case 77: return s->service_us / 1000u;
        case 78: return s->services;
        case 79: return s->poll_us / 1000u;
        case 96: case 97: case 98: case 99: case 100: case 101: return fast16_bus_number(idx - 96u, s->fast32_us);
        case 102: return s->card_sectors;
        case 103: return s->card_commands;
        case 104: return s->card_us / 1000u;
#if FAST16_JIT && FAST32
        case 113: return f32p_traps;
        case 114: return jit32_stats.trapped;
#if F32_PAST_PAGES
        case 131: return past_stats.moved + pm32_mpu_flips;
#endif
#endif
        default: return 0;                  /* (74 to 76: the name of the program) */
    }
}

bool fast16_stats_number(unsigned idx, uint32_t *value, unsigned *code)
{
    const struct f16_more *const m = fast16_stats_memory();
    if (idx >= FAST16_STATS_COUNT) return false;
    if (m && m->value[0]) {
        *value = m->value[idx];
        *code = m->code[idx];
    } else {
        *value = fast16_stats_live(idx, code);
    }
    return true;
}
void fast16_stats_exec_start(void) { fast16_stats_reset(false); }
/* The parent goes on: what it runs from here on is a new count. */
void fast16_stats_exec_end(const char *path)
{
    struct f16_more *const m = fast16_stats_memory();
    if (m && timer_hw->timerawl - fast16_stats.start_us >= FAST16_STATS_LONG) {
        for (unsigned k = 0; k < FAST16_STATS_COUNT; ++k) {
            unsigned code;
            m->value[k] = fast16_stats_live(k, &code);
            m->code[k] = (uint8_t)code;
        }
        const char *name = path;
        for (const char *p = path; *p; ++p)
            if (*p == '\\' || *p == '/' || *p == ':') name = p + 1;
        strncpy((char *)&m->value[74], name, 12);
    }
    fast16_stats_reset(false);
}
/* A native DOS or BIOS call, without what it ran of the guest */
static uint64_t f16_native_begin(uint32_t *t0)
{
    *t0 = timer_hw->timerawl;
    return f16_noted_us();
}
static void f16_native_end(uint8_t id, uint8_t ah, uint32_t t0, uint64_t noted)
{
    const uint32_t all = timer_hw->timerawl - t0;
    const uint64_t inner = f16_noted_us() - noted;
    struct f16_more *const m = fast16_stats_memory();
    if (!m) return;
    id = id < 63u ? id : 63u;
    if (all > inner) m->native[id].us += (uint32_t)(all - inner);
    m->native[id].calls++;
    if (id != 0x21u || ah >= 128u) return;
    if (all > inner) m->dos[ah].us += (uint32_t)(all - inner);
    m->dos[ah].calls++;
}
#define F16_STAT(...) __VA_ARGS__
#else
#define F16_STAT(...)
#endif
#if FAST16_JIT
#define F16_JIT(...) __VA_ARGS__
#else
#define F16_JIT(...)
#endif

#if FAST16_JIT
static bool xlat_busy;          /* murm_adapter.inl: the RM16 JIT runs (JITMODE 0) */

/* Records the path from here, running it, and translates it. */
static __attribute__((noinline)) uint32_t jit16_record(CPU *c, uint32_t count)
{
    uint32_t done = 0;
    if (xlat_stack_free() < XLAT_STACK_NEEDED + 512u || !jit16_record_begin(CS_BASE, XRIP_IP))
        return 0;
    cpu_state.f16.armed = 0;
    bool stuck = false;
    while (done < count && !(c->intr && ifl) && !c->native_done && f16_ready(c)) {
        const unsigned how = jit16_record_insn(CS_BASE, XRIP_IP);
        if (!how)
            break;
        const unsigned long before = retired;
        cpu_state.f16.stack = SS_BASE;
        cpu_state.f16.upper = F16_UPPER;
        F16_X87(true);
        if (how == 1u) retired += fast16_run(1, c);
        else run_instructions(1);
        if (retired == before) {
            stuck = !(c->intr && ifl);
            break;
        }
        ++done;
        if (!jit16_record_next(CS_BASE, XRIP_IP))
            break;
    }
    jit16_record_end(stuck);
    return done;
}
#endif

#if !defined(NO_PAGING)
#elif XLAT
#define F16_CODE_MAP xlat_code_map
#elif defined(F16_TEST_MARKS)   /* tools/fast16_test: every write by a call, as in marked blocks */
static const uint8_t no_code[0x100000u >> 9] = { [0 ... (0x100000u >> 9) - 1] = 0xFF };
#define F16_CODE_MAP no_code
#else
static const uint8_t no_code[0x100000u >> 9];
#define F16_CODE_MAP no_code
#endif

#if FAST32
#include "../vga.h"             /* VGA_LENDS */
#include "fast32.inl"
#else
#define F32_ON 0
#endif
/* INT n in real mode and what stands behind most vectors, our stub (0F FF n,
 * bios_escape_impl()): 40 % of the time of a short DOS call went into the two
 * bursts of XRIP for them, most of it into reading XRIP from flash. The same
 * is done here in one piece. False: nothing is done, XRIP is to.
 * (f16_ready() is true.) */
#if defined(NO_PAGING) && !XLAT_STREAM_TRACE && !XLAT_WORKLOAD_PROFILE
#define F16_INT 1
bool rp2350_bios_handler(CPU *cpu, uint8_t intnum);
static __attribute__((noinline)) bool f16_int(CPU *c)
{
    uint8_t *const ram = fast_memory;
    const uint32_t ip = XRIP_IP;
    uint32_t at = CS_BASE + ip;
    bool done = false;
    if (c->native_done || XLAT_CUT_PENDING() || (c->intr && ifl) || ip > 0xFFF0u || c->bios) return false;
    if (at < F16_LIMIT - 1u && ram[at] == 0xCDu) {
        const uint8_t vector = ram[at + 1u];
        const uint32_t sp = XRIP_SP, stack = SS_BASE + sp - 6u;
        if (c->int_hooks[vector] || idtr.base || sp < 6u || stack > F16_LIMIT - 6u) return false;
        const uint16_t frame[3] = {(uint16_t)(ip + 2u), XRIP_CS, makeflagsword()};
        __builtin_memcpy(ram + stack, frame, sizeof frame);
        guest_note_write_n(stack, sizeof frame);
        XRIP_SP = (uint16_t)(sp - 6u);
        uint32_t to;
        __builtin_memcpy(&to, ram + vector * 4u, sizeof to);
        XRIP_IP = (uint16_t)to;
        XRIP_CS = (uint16_t)(to >> 16);
        CS_BASE = to >> 16 << 4;
        ifl = tf = 0;
        ++retired;
        done = true;
        at = CS_BASE + XRIP_IP;
    } else if (at - NATIVE_BIOS_STUB_PHYS >= 256u * NATIVE_BIOS_STUB_SIZE)
        return false;
    const uint32_t stub = at - NATIVE_BIOS_STUB_PHYS, id = stub / NATIVE_BIOS_STUB_SIZE;
    uint32_t code;
    if (id > 255u) return done;                     /* a program has it: on with fast16 */
    __builtin_memcpy(&code, ram + at, sizeof code);
    if (id * NATIVE_BIOS_STUB_SIZE != stub || (code & 0xFFFFFFu) != (0xFF0Fu | id << 16))
        return done;
    ++retired;
    pending_trap = false;
    firstip = XRIP_IP;
    first_esp = dwordregs[regsp];
    c->ip = c->next_ip = XRIP_IP;
#if FAST16_STATS
    uint32_t t0;
    const uint8_t ah = XRIP_AH;
    const uint64_t noted = f16_native_begin(&t0);
#endif
    const bool iret = rp2350_bios_handler(c, (uint8_t)id);
#if FAST16_STATS
    f16_native_end((uint8_t)id, ah, t0, noted);
#endif
    XRIP_IP = c->next_ip;
    if (!iret) return true;
    const uint32_t sp = XRIP_SP, stack = SS_BASE + sp;
    if (protected_mode || sp > 0xFFFAu || stack > F16_LIMIT - 6u) {
        interrupt_return(false);
        return true;
    }
    uint16_t frame[3];
    __builtin_memcpy(frame, ram + stack, sizeof frame);
    XRIP_SP = (uint16_t)(sp + 6u);
    XRIP_IP = frame[0];
    XRIP_CS = frame[1];
    CS_BASE = (uint32_t)frame[1] << 4;
    set_flags(frame[2], 0x7FD5);
    return true;
}
#else
#define F16_INT 0
#endif
/* n instructions by XRIP. False: the burst ends here. */
F16_STAT(static bool f16_far;)   /* they are protected-mode code that neither interpreter takes */
static __attribute__((noinline)) bool F16_RUN(run_left)(CPU *c, uint32_t *count, uint32_t n)
{
    const unsigned long before = retired;
    F16_STAT(const bool far = f16_far;          /* (a native call may run more of the guest) */
             const uint32_t t0 = timer_hw->timerawl;
             const uint64_t us0 = f16_noted_us();
             const uint64_t insns0 = f16_noted_insns();)
#ifdef F32_LEFT                 /* tools/fast16_test */
    if (protected_mode) F32_LEFT(c, &n);
#endif
#if F16_INT
    if (!f16_ready(c) || !f16_int(c))
#endif
    run_instructions(n);
    const uint32_t done = (uint32_t)(retired - before);
    F16_STAT(const uint32_t all_us = timer_hw->timerawl - t0;
             const uint64_t inner_us = f16_noted_us() - us0;    /* a guest program within a native call */
             const uint32_t own_us = all_us > inner_us ? all_us - (uint32_t)inner_us : 0u;
             const uint32_t insns = done - (uint32_t)(f16_noted_insns() - insns0);
             if (far) { fast16_stats.far_us += own_us; fast16_stats.far_insns += insns; }
             fast16_stats.xrip_us += own_us;
             fast16_stats.xrip_insns += insns;)
    *count = done < *count ? *count - done : 0;
    return !(c->native_done || halted || XLAT_CUT_PENDING() || !done);
}

#if FAST32
static uint32_t F32_FLAT(f32_run)(uint32_t count, CPU *c, bool traces)
{
    const uint32_t ss = F32_SS, sm = F32_SM, base = segment_base[regss], mask = stack32 ? UINT32_MAX : 0xFFFFu;
    if (ss != base || sm != mask) f32_stack(base, mask);
    f32_x87(fast32_tables, fast32_x87);
    const uint32_t es_prefix = F32_ES_PREFIX;   /* (guest code of a port handler changes it) */
    F32_ES_PREFIX = ES_BASE ? F32_NOT_HERE : F32_DS_PREFIX;
#if FAST16_JIT
    const bool within = jit32_running;          /* guest code of a port handler */
    if (traces && !jit32_traces()) {            /* (f32_traces()) */
        traces = false;
        if (count > JIT32_STAYS) count = JIT32_STAYS;
    }
    F32_TABLE = traces ? (uint32_t)(uintptr_t)jit32_slots() : 0u;
    F32_WINDOW = jit32_window;
    F32_WINDOW_SIZE = jit32_window_size;
    jit32_running = true;
#else
    (void)traces;
    F32_WINDOW = 0x100000u;
    F32_WINDOW_SIZE = extended_memory_size - 0x4000u;
#endif
    const uint32_t ran = fast32_run(count, c, extended_memory_size, cpl <= iopl);
#if FAST16_JIT
    jit32_running = within;
    if (within && (ss != base || sm != mask)) { /* (a trace of that stack may wait for it) */
        f32_stack(ss, sm);
        jit32_stack_stays();
        if (!jit32_traces()) F32_TABLE = 0u;
    }
#endif
    F32_ES_PREFIX = es_prefix;
    retired += ran;
    return ran;
}

#if FAST16_JIT
/* As jit16_record() */
static __attribute__((noinline)) uint32_t jit32_record(CPU *c, uint32_t count, bool paged)
{
    uint32_t done = 0;
    F16_STAT(const uint32_t t0 = timer_hw->timerawl;)
    if (xlat_stack_free() < XLAT_STACK_NEEDED + 512u || !jit32_record_begin(XRIP_IP))
        return 0;
    bool stuck = false;
    while (done < count && !(c->intr && ifl) && !c->native_done && (paged ? f32p_ready(c) && f32p_seen == paging_changes : f32_ready(c))) {
        if (!jit32_record_insn(XRIP_IP, dwordregs, cr0 & 0x0Cu ? NULL : c->fpu))
            break;
        if (!(paged ? f32p_run(1, c, false) : f32_run(1, c, false))) {
            stuck = !(c->intr && ifl);
            break;
        }
        ++done;
        if (!jit32_record_next(XRIP_IP))
            break;
    }
    jit32_record_end(stuck);
    F16_STAT(fast16_stats.record_us += timer_hw->timerawl - t0;)
    return done;
}

/* fast32 with traces, and one more of them when it comes to where one is
 * wanted. Again: XRIP is not needed yet. */
static uint32_t F32_FLAT(f32_traces)(CPU *c, uint32_t count, bool *again)
{
    const bool traces = jit32_ready(extended_memory_size);
    uint32_t ran = f32_run(count, c, traces);
    if (traces && !jit32_traces()) {
        f32_stack_ran += ran;
        if (f32_stack_ran >= JIT32_STAYS) jit32_stack_stays();
        *again = ran >= JIT32_STAYS;
        return ran;
    }
    if (traces && F32_CUT && ran < count && !(c->intr && ifl)) {
        ran += jit32_record(c, count - ran, false);
        *again = true;
    }
    return ran;
}

/* The same for 16-bit protected mode: fast16_run() is to use the traces... */
static bool F32_SIXTEEN(f16p_arm)(void)
{
    if (stack32 || (cr0 & CR0_PG) || !jit16_protected_ready(extended_memory_size))
        return false;
    cpu_state.f16.armed = 4;
    cpu_state.f16.entry_map = (const uint8_t *)jit16_place.slot;
    cpu_state.f16.mask = jit16_place.slots;
    cpu_state.f16.heat = jit16_place.heat;
    return true;
}

/* ... and came to where one is wanted */
static __attribute__((noinline)) uint32_t jit16_protected_record(CPU *c, uint32_t count)
{
    uint32_t done = 0;
    F16_STAT(const uint32_t t0 = timer_hw->timerawl;)
    cpu_state.f16.cut = 0;
    if (!count || (c->intr && ifl) || xlat_stack_free() < XLAT_STACK_NEEDED + 512u || !jit16_record_begin(CS_BASE, XRIP_IP))
        return 0;
    cpu_state.f16.armed = 0;
    bool stuck = false;
    while (done < count && !(c->intr && ifl) && !c->native_done && f16_protected_ready(c) && !stack32 && !(cr0 & CR0_PG)) {
        const unsigned how = jit16_record_insn(CS_BASE, XRIP_IP);
        if (!how)
            break;
        uint32_t ran;
        if (how == 1u) {
            cpu_state.f16.stack = SS_BASE;
            cpu_state.f16.extended = extended_memory_size - 4u;
            cpu_state.f16.upper = F16_UPPER;
            F16_X87(extended_memory_size);
            ran = fast16_run(1, c);
            cpu_state.f16.extended = cpu_state.f16.upper = 0;
            retired += ran;
        } else ran = f32_step(c, 1);
        if (!ran) {
            stuck = !(c->intr && ifl);
            break;
        }
        ++done;
        if (!protected_mode || code32 || !jit16_record_next(CS_BASE, XRIP_IP))
            break;
    }
    jit16_record_end(stuck);
    cpu_state.f16.cut = 0;
    F16_STAT(fast16_stats.record_us += timer_hw->timerawl - t0;)
    return done;
}
#endif

/* An instruction of real mode that fast16 does not take, while fast32 is
 * there: a DOS extender's way through real mode. How many are left to run. */
static uint32_t F32_HOT(f32_real)(CPU *c, uint32_t count)
{
    const uint32_t ran = f32_step(c, count);
    F16_STAT(fast16_stats.fast32_insns += ran;)
    if (XRIP_IP > 0xFFFFu && !protected_mode) XRIP_IP &= 0xFFFFu;
    return ran && (c->native_done || halted) ? 0u : count - ran;
}

#if FAST16_STATS
static __attribute__((noinline)) void f32_note(uint32_t took, uint32_t ran, bool flat)
{
    fast16_bus_end(took);
    fast16_stats.fast32_us += took;
    fast16_stats.fast32_insns += ran;
    if (flat && (F32_SS || F32_SM != UINT32_MAX)) {
        fast16_stats.own_us += took;
        fast16_stats.own_insns += ran;
    }
}
#endif

/* Protected mode: fast32 where it can, fast16 for 16-bit code. How many it
 * ran; XRIP takes n more. */
static uint32_t F32_HOT(run_protected)(CPU *c, uint32_t count, uint32_t *n)
{
    const bool flat = f32_ready(c), paged = !flat && f32p_ready(c);
    if ((flat || paged) && !fast32_variant(paged)) {
        F16_STAT(f16_far = true;)
        *n = count < 64u ? count : 64u;
        return 0;
    }
    const bool here = flat || paged || f16_protected_ready(c);
    F16_STAT(f16_far = !here;)
    if (!here) {
        const uint32_t ran = f32_step(c, count);
        if (ran) {
            F16_STAT(fast16_stats.fast32_insns += ran;)
            *n = 0;
            return ran;
        }
        *n = 1;
        return 0;
    }
    F16_STAT(const uint32_t t0 = timer_hw->timerawl;)
    F16_STAT(fast16_bus_begin();)
#if FAST16_JIT
    const bool busy = jit16_busy;
    jit16_busy = true;                          /* no traces from a port handler either */
#endif
    uint32_t ran;
    bool again = false;
    if (flat) {
#if !FAST16_JIT
        ran = f32_run(count, c, false);
#else
        ran = f32_traces(c, count, &again);
#endif
    } else if (paged) {
#if !FAST16_JIT
        ran = f32p_run(count, c, false);
#else
        f32p_was_busy = busy;
        const bool traces = jit32_ready(jit32_extended);
        ran = f32p_run(count, c, traces);
        if (traces && F32P_CUT && ran < count && !(c->intr && ifl)) {
            ran += jit32_record(c, count - ran, true);
            again = true;
        }
#endif
    } else {
        const uint8_t tables = cpl <= iopl ? F16_PROTECTED : F16_NO_IO;
        if (f16_tables_are != tables) f16_tables(tables);
        cpu_state.f16.sreg = segregs;
        cpu_state.f16.code_map = F16_CODE_MAP;
        cpu_state.f16.armed = 0;
        cpu_state.f16.extended = extended_memory_size ? extended_memory_size - 4u : 0u;     /* (none with paging) */
        cpu_state.f16.upper = extended_memory_size ? F16_UPPER : 0u;
        F16_X87(extended_memory_size && !(cr0 & CR0_PG));
#if FAST16_JIT
        cpu_state.f16.table = NULL;
        cpu_state.f16.killed = 0;
#endif
        cpu_state.f16.stack = f16_stack();
        const uint32_t limit = stack32 && count > F16_STACK_BATCH ? F16_STACK_BATCH : count;
#if FAST16_JIT
        const bool traces = fast32_16 && !busy && f16p_arm();
#endif
        ran = fast16_run(limit, c);
        cpu_state.f16.extended = cpu_state.f16.upper = 0;
        retired += ran;
        again = ran >= limit;
#if FAST16_JIT
        if (traces && cpu_state.f16.cut == 1u) {
            ran += jit16_protected_record(c, count - ran);
            again = true;
        }
#endif
        if (cpu_state.f16.cut) {                /* another ESP: from the start */
            c->i286_irq_shadow = false;
            again = true;
        }
    }
    F16_JIT(jit16_busy = busy;)
    fast32_ran[!flat && !paged && !(cr0 & CR0_PG)] += ran;
    F16_STAT(f32_note(timer_hw->timerawl - t0, ran, flat);)
#ifdef FAST16_COUNT
    fast16_retired += ran;
#endif
    if (ran >= count) return count;
    if (c->native_done) again = true;           /* a port's handler wants out */
    const uint32_t more = again ? 0u : f32_step(c, count - ran);
    if (again || more) {
        F16_STAT(fast16_stats.fast32_insns += more;)
        *n = 0;
        return ran + more;
    }
    *n = 1;                     /* (coming back costs less than an instruction of XRIP) */
    F16_STAT(if (c->intr && ifl) fast16_stats.irqs++;
             else f16_note_left(CS_BASE + XRIP_IP);)
    return ran;
}
#endif

/* Up to count instructions of the guest: fast16 where it can, XRIP for the
 * rest. While what fast16 cannot run comes dense, XRIP takes more at a
 * time. */
static void F16_RUN(run_guest)(uint32_t count)
{
    CPU *const c = active_cpu;
    uint32_t dense = 1;
#if FAST16_JIT
    const bool may = !jit16_busy && !xlat_busy;
    if (may && xlat_policy == XLAT_POLICY_FASTER && !jit16_lent && jit16_ready()) jit16_tick(count);
#if VGA_LENDS
    if (may && vga_lent_look) traces_room();
#endif
#if FAST32
    if (may && fast32_loaded) {
        if (fast32_ran[0] / 8u + fast32_ran[1] >= fast32_sixteen_many) fast32_look();
        if (fast32_16) {                        /* (of the count a call of WINN has only a few) */
            static uint32_t seen;
            jit16_protected_tick((uint32_t)retired - seen);
            seen = (uint32_t)retired;
        } else jit32_tick(count);
    }
#endif
#endif
    /* Latched by a native caller that waits (request_terminate()): not one
     * instruction, as in run_instructions(). */
    if (c->native_done || XLAT_CUT_PENDING())
        return;
    while (count) {
#if FAST32
        if (protected_mode && F32_ON && f32_here()) {
            uint32_t n;
            count -= run_protected(c, count, &n);
            if (!count || (n ? !run_left(c, &count, n) : c->native_done || halted)) return;
            continue;
        }
        if (unlikely(f16_tables_are != F16_REAL)) f16_tables(F16_REAL);
#endif
        if (!f16_ready(c)) {
            if (!c->i286_irq_shadow || protected_mode || count == 1u) {
                run_instructions(count);
                return;
            }
            const unsigned long r0 = retired;   /* the one after MOV SS or STI */
            run_instructions(1);
            if (c->native_done || halted || XLAT_CUT_PENDING() || retired == r0)
                return;
            --count;
            continue;
        }
        F16_STATE.sreg = segregs;
#if XLAT
        cpu_state.f16.code_map = F16_CODE_MAP;
        cpu_state.f16.entry_map = xlat_entry_map;
        cpu_state.f16.armed = xlat_armed ? 3u : 0u;     /* CALL targets are counted */
#if FAST16_JIT
        cpu_state.f16.table = NULL;
        cpu_state.f16.killed = 0;
        /* (looked at each time: XRIP can change all of it) */
        const bool traces = may && jit16_on && !jit16_lent && xlat_policy == XLAT_POLICY_FASTER;
        if (traces) {
            if (jit16_stale) jit16_reset();
            if (xlat_write_hi) jit16_code_written();
            cpu_state.f16.killed = 0;
            cpu_state.f16.armed = 1;
            cpu_state.f16.table = jit16_place.slot;
            cpu_state.f16.mask = jit16_place.slots;
            cpu_state.f16.heat = jit16_place.heat;
            cpu_state.f16.code_map_host = (uint32_t)(uintptr_t)xlat_code_map - (0x11000000u >> 9);
            jit16_busy = true;
        }
#endif
#elif defined(NO_PAGING)
        cpu_state.f16.code_map = F16_CODE_MAP;
        cpu_state.f16.armed = 0;
#endif
        F16_STAT(const uint32_t t0 = timer_hw->timerawl;)
        F16_STATE.stack = SS_BASE;
        F16_STATE.upper = F16_UPPER;
        F16_X87(true);
#if defined(NO_PAGING)
        const uint32_t ran = fast16_run(count, c);
#else
        const uint32_t ran = (f16_variant == F16_ON_PAGES ? fast16p_run : fast16_run)(count, c);
#endif
        F16_JIT(if (traces) jit16_busy = false;)
        retired += ran;
        F16_STAT(const uint32_t t1 = timer_hw->timerawl;
                 fast16_stats.fast_us += t1 - t0;
                 fast16_stats.fast_insns += ran;)
#ifdef FAST16_COUNT
        fast16_retired += ran;
#endif
        count = ran < count ? count - ran : 0;      /* (a trace is not cut short) */
#if FAST16_JIT
        if (traces && cpu_state.f16.cut) {
            if (count && !(c->intr && ifl)) {
                jit16_busy = true;
                count -= jit16_record(c, count);
                jit16_busy = false;
                F16_STAT(fast16_stats.record_us += timer_hw->timerawl - t1;)
            }
            if (c->native_done || halted || !count)
                return;
            continue;
        }
#endif
#if XLAT
        if (cpu_state.f16.cut) {
            xlat_cut = true;
            return;
        }
#endif
        if (!count)
            return;
        dense = ran > 4u ? 1u : dense < 32u ? dense * 2u : 32u;
        F16_STAT(if (c->intr && ifl) fast16_stats.irqs++;
                 else f16_note_left(CS_BASE + XRIP_IP);)
        F16_STAT(f16_far = false;)
#if FAST32
        if (f32_there()) {
            const uint32_t left = f32_real(c, count);
            if (!left) return;
            if (left != count) { count = left; continue; }
        }
#endif
        if (!run_left(c, &count, dense < count ? dense : count))
            return;
    }
}
