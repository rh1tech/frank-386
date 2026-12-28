/*
 * Traces for fast16: hot paths of real-mode code as Cortex-M33 code in SRAM.
 *
 * A trace is the path the guest just took from a hot jump target (Dynamo's
 * "next executing tail"): up to JIT16_MAX instructions, through jumps, calls
 * and returns, with an exit where a branch goes the other way. It runs on
 * fast16's own state and registers (fast16_m33.S): entering and leaving one
 * costs a jump. r1-r4 hold guest registers, in memory
 * again when the trace is left; flags are computed only where something on the path
 * or behind an exit reads them. What is not translated here, a trace has the
 * interpreter do (f16j_step), or it ends there.
 *
 * Exits are linked to other traces when they are first taken. Written code
 * kills its traces. The arena is small: a new trace takes the place of the
 * neighbours that ran the least of late, if it promises more.
 */
#if FAST16_JIT
#include "platform.h"
#include "cpu.h"
#include "fast16_jit.h"
#include "../fdos/xlat/xlat_internal.h"
#include "../vga.h"             /* VGA_LENDS */
#include <string.h>

#define JIT16_CODE  4096u       /* bytes of one trace, at most */
#define JIT16_WINDOW 976u       /* MARGIN of fast16_m33.S */
#define LIMIT8  0xA0000u
#define LIMIT16 0x9F000u

/* cpu_state.f16 and segment_base, from r6; fast16_m33.S checks them */
#define S_ES 72
#define S_CS 76
#define S_DS 84
#define S_RES 96
#define S_NZ 100
#define S_DST 104
#define S_SEG 196
enum { AX, CX, DX, BX, SP, BP, SI, DI };

/* fast16_m33.S */
extern void f16j_refill(void), f16j_link(void), f16j_goto(void), f16j_ret(void), f16j_interp(void), f16j_step(void),
    f16j_setcs(void), f16j_popf(void), f16j_far(void),
    f16j_add8(void), f16j_add16(void), f16j_sub8(void), f16j_sub16(void), f16j_adc8(void), f16j_adc16(void),
    f16j_sbb8(void), f16j_sbb16(void), f16j_logic8(void), f16j_logic16(void),
    f16j_inc8(void), f16j_inc16(void), f16j_dec8(void), f16j_dec16(void);
#define FOUR(name) extern void name##_1(void), name##_2(void), name##_3(void), name##_4(void); \
    static void (*const name[5])(void) = { 0, name##_1, name##_2, name##_3, name##_4 }
FOUR(f16j_eread8); FOUR(f16j_eread16); FOUR(f16j_ewrite8); FOUR(f16j_ewrite16); FOUR(f16j_dwrite8); FOUR(f16j_dwrite16);
FOUR(f16j_setds); FOUR(f16j_read16); FOUR(f16j_write8); FOUR(f16j_write16); FOUR(f16j_push); FOUR(f16j_pop); FOUR(f16j_push32);

jit16_stats_t jit16_stats;

/* ---- the flags an instruction defines and reads ---- */
enum { F_C = 1, F_Z = 2, F_S = 4, F_O = 8, F_P = 16, F_A = 32, F_ALL = 63 };

static unsigned cond_flags(unsigned cc)
{
    static const uint8_t reads[8] = { F_O, F_C, F_Z, F_C | F_Z, F_S, F_P, F_S | F_O, F_S | F_O | F_Z };
    return reads[cc >> 1 & 7];
}

static void insn_flags(const x86_insn_t *in, unsigned *def, unsigned *use)
{
    unsigned d = 0, u = 0;
    switch (in->op) {
    case XO_ALU:
        d = F_ALL;
        if (in->sub == ALU_ADC || in->sub == ALU_SBB) u = F_C;
        break;
    case XO_INCDEC: d = F_ALL & ~F_C; break;
    case XO_SHIFT:
        if (in->sub == 2 || in->sub == 3) u = F_C;
        if (in->b.kind == OPD_IMM && (in->b.imm & 31u))
            d = in->sub < 4 ? F_C | F_O : F_ALL;
        break;
    case XO_MULDIV:
        if (in->sub == 4) d = F_ALL;
        else if (in->sub == 5 || in->sub == MULDIV_IMUL3) d = F_C | F_O;
#ifdef JIT16_EXACT
        else u = F_ALL;         /* #DE stores them */
#endif
        break;
    case XO_JCC: u = cond_flags(in->sub); break;
    case XO_LOOPCC: u = F_Z; break;
    case XO_FLAG:
        switch (in->sub) {
        case FL_CLC: case FL_STC: d = F_C; break;
        case FL_CMC: d = u = F_C; break;
        case FL_SAHF: d = F_ALL & ~F_O; break;
        case FL_POPF: d = F_ALL; break;
        default: u = F_ALL; break;
        }
        break;
    case XO_STR:
        if (in->sub >= STR_CMPS && !in->rep) d = F_ALL;
        break;
    case XO_INTERP: case XO_FPU: case XO_RET: case XO_IND: case XO_FAR: u = F_ALL; break;
    default: break;
    }
    *def = d;
    *use = u;
}

/* The flags the code at linear address base + ip may read before it writes them. */
static unsigned flags_read_at(uint32_t base, uint32_t ip, unsigned depth)
{
    unsigned open = F_ALL, live = 0;
    for (unsigned n = 0; n < 12u; ++n) {
        x86_insn_t in;
        if (ip > 0xFC00u || base + ip > LIMIT16 - 16u || !x86_decode(fast_memory + base + ip, (uint16_t)ip, &in))
            break;
        unsigned d, u;
        insn_flags(&in, &d, &u);
        live |= u & open;
        open &= ~d;
        if (!open)
            return live;
        ip = in.ip + in.len;
        switch (in.op) {
        case XO_JMP: case XO_CALL: ip = in.target; break;
        case XO_JCC: case XO_LOOP: case XO_LOOPCC: case XO_JCXZ:
            if (!depth)
                return live | open;
            live |= open & flags_read_at(base, in.target, depth - 1u);
            break;
        case XO_RET: case XO_IND: case XO_FAR: return live | open;
        default: break;
        }
    }
    return live | open;
}

/* ---- traces ---- */
/* A call out of a trace, by its return address: the next instruction, how
 * many the trace has left, and which guest registers are in r1-r4 only */
typedef struct { uint16_t off, ip; uint8_t rest, dirty; uint16_t host; } site_t;
/* In PSRAM, where its code is in the arena, times 35/64. (Some need more: the
 * trace is as long then as makes them fit) */
typedef struct { uint32_t lo, hi; } range_t;
typedef struct {
    uint32_t base;
    uint16_t len, ip;
    uint8_t live, n, n_sites, n_ranges;
    uint8_t body;               /* so many instructions from a function's start to its RET; or 0 */
    range_t range[];            /* then its sites */
} trace_t;
#define RANGES 12u
#define FACTS(words) ((words) * 35u / 16u)
#define FACT_WORDS(bytes) (((bytes) * 16u + 34u) / 35u)
#ifndef JIT16_ROOM                              /* of the arena, at most */
#if VGA_LENDS
#define JIT16_ROOM (VGA_LENT_BYTES > XLAT_SRAM_ARENA_SIZE ? VGA_LENT_BYTES : XLAT_SRAM_ARENA_SIZE)
#else
#define JIT16_ROOM XLAT_SRAM_ARENA_SIZE
#endif
#endif
#define MOST(a, b) ((a) > (b) ? (a) : (b))

/* In SRAM. The traces are in a row in the arena, each after a word with its
 * number and its IP; f16j_refill adds to the heat of the trace it is called
 * from, about every 128 instructions. */
#define STR_(x) #x
#define STR(x) STR_(x)
#define table jit16_tables
jit16_tables_t jit16_tables;
#if !defined(XLAT_HOST_TEST)
/* JITMODE 0 marks its loop heads in the bytes that count jumps here in
 * JITMODE 2. xlat_flush() starts either anew; a stray mark or count only
 * costs a look. */
_Static_assert(sizeof(table.count) == XLAT_MAP_BITS / 8u && __builtin_offsetof(__typeof__(table), count) == 2 * JIT16_TRACES, "");
__asm__(".global xlat_entry_map\n.set xlat_entry_map, jit16_tables + 2 * " STR(JIT16_TRACES) "\n");
#endif
#if defined(XLAT_HOST_TEST)
#define IN_RAM_4_EXT
#else
#define IN_RAM_4_EXT __attribute__((section(".bss.ram_4_ext.fast16_jit")))
#endif
uint16_t jit16_start[JIT16_TRACES + 1u] IN_RAM_4_EXT, jit16_number[JIT16_TRACES] IN_RAM_4_EXT;
#define PLACE jit16_place

/* In PSRAM */
struct rec {
    uint32_t head_cs, head;
    unsigned n, through;        /* through: heads of traces do not end it before that */
    uint32_t jumps;             /* to it, at least */
    bool refused;               /* it ended at an instruction that no trace takes */
    bool on, spoiled;           /* recording; and what is recorded was written */
    x86_insn_t in[JIT16_MAX];
    uint32_t cs[JIT16_MAX + 1u];        /* base of each, and of the end */
    uint16_t next[JIT16_MAX];
};
typedef struct { uint16_t pos; uint8_t link; uint32_t to; } call_t;
typedef struct { uint16_t pos; uint8_t cond, rest, reg; uint16_t ip; } exit_t;
enum { HOST_NONE, HOST_SUB, HOST_ADD };     /* the host's flags are x86's; C inverted or not */
enum { M_R0, M_LINEAR, M_ES };              /* r0: host address (DS, SS, CS), linear, offset in ES */
struct translation {
    arm_emit_t e;
    uint8_t code[JIT16_CODE];
    unsigned n, i;
    uint8_t need[JIT16_MAX];    /* flags read later, before they are written again */
    /* r1-r4: the guest registers with this value in the low half (bits), is
     * the upper half garbage, or a zero-extended byte register + 1 */
    uint8_t holds[5], high[5], byte[5];
    uint8_t dirty;              /* guest registers newer there than in memory */
    uint8_t used_at[5], clock, locked;
    uint8_t host, hostin;       /* after this instruction, and before it */
    bool quiet;                 /* the host's flags must stay */
    bool frame;                 /* r7 = SS:BP */
    uint8_t mem;                /* M_*: what r0 is for store() */
    int8_t r0_seg;              /* r0 = this segment + r0_disp; -1: something else */
    uint16_t r0_disp;
    unsigned n_calls, n_exits, n_sites;
    call_t call[200];
    exit_t exit[JIT16_MAX];
    site_t site[JIT16_MAX * 2u];
    bool failed, left;          /* left: nothing follows the last instruction */
};
static struct jit16_memory {
    struct rec path;
    struct translation t;
    uint8_t facts[FACTS(JIT16_ROOM / 4u) + 4u] __attribute__((aligned(4)));
    /* by address, in this period: attempts, and how many jumps would do */
    uint8_t tries[1u << JIT16_COUNT_BITS];
    uint16_t need[1u << JIT16_COUNT_BITS];
    uint16_t to[MOST(JIT16_TRACES, JIT32_TRACES)];      /* compact() */
} *J;
const uint32_t jit16_memory_size = sizeof(struct jit16_memory);
#if VGA_LENDS                   /* behind it is what the lent memory had */
_Static_assert(sizeof(struct jit16_memory) <= JIT32_MEMORY, "");
#endif
bool jit16_busy, jit16_on, jit16_stale;
#define rec (J->path)
#define CS_OF(i) rec.cs[i]
#define T (J->t)
#define ROOM JIT16_ROOM
#define TRACE_AT(k) ((trace_t *)(void *)(J->facts + (FACTS((uint32_t)start[k]) + 3u & ~3u)))
#define RANGE(t, r) ((t)->range[r])
#define SITES(t) ((site_t *)(void *)((t)->range + (t)->n_ranges))
#define SITE(t, i) (SITES(t)[i])
#define FACTS_SIZE(ranges, sites) (sizeof(trace_t) + (ranges) * sizeof(range_t) + (sites) * sizeof(site_t))
#define MOVE_FACTS(k, to) memmove(J->facts + (FACTS((uint32_t)(to)) + 3u & ~3u), t, FACTS_SIZE(t->n_ranges, t->n_sites))
#ifndef JIT16_BIG_HOT           /* the same with much room */
#define JIT16_BIG_HOT 100u
#endif
#define HOT (max_traces > JIT16_TRACES ? JIT16_BIG_HOT : JIT16_HOT)
#define PERIOD (max_traces > JIT16_TRACES ? JIT32_PERIOD : JIT16_PERIOD)
#define BATCH (max_traces > JIT16_TRACES ? JIT32_BATCH : JIT16_BATCH)

#define HEAD 4u
#define STATS jit16_stats
static uint32_t movw_r0(uint32_t ip);
#define UNLINKED(at, x) movw_r0(*(const uint16_t *)(const void *)((x) + 2u))
#define SKIP(hw2, to) 0u

static uint32_t tag_of(uint32_t base, uint32_t ip) { return ip | base << 12; }

#include "jit_traces.inl"

/* A call out of a trace returned to ret: IP of the next instruction |
 * (instructions of the trace after this one) << 16 */
uint32_t __attribute__((used)) jit16_where(uint32_t ret)
{
    const site_t *const s = site_at(ret);
    return s->ip | (uint32_t)s->rest << 16;
}
/* The trace ends there: its registers, r0-r3 at saved and r4, into gprx. */
uint32_t __attribute__((used)) jit16_leave(uint32_t ret, const uint32_t *saved, uint32_t r4, CPU *cpu)
{
    const site_t *const s = site_at(ret);
    for (unsigned g = 0; g < 8u; ++g)
        if (s->dirty >> g & 1u) {
            const unsigned h = 1u + (s->host >> 2u * g & 3u);
            cpu->gprx[g].r16 = (uint16_t)(h == 4u ? r4 : saved[h]);
        }
    return s->ip | (uint32_t)s->rest << 16;
}

/* The exit whose BL returns to ret has a trace at code: a branch there. */
void __attribute__((used)) jit16_linked(uint32_t key, uint32_t ret, uint32_t code)
{
    (void)key;
    const uint32_t at = (ret & ~1u) - 8u;
    put_code(at, branch_bits(at, code, false));
    xlat_sync_code((void *)(uintptr_t)at, 4);
    jit16_stats.links++;
}

static uint32_t movw_r0(uint32_t ip)
{
    uint32_t bits;
    arm_emit_t e = { .buf = (uint8_t *)&bits, .cap = 4 };
    arm_movw(&e, A_R0, ip);
    return bits;
}

/* It may be running, and others branch to it: its start leads elsewhere, over
 * SUBS, IT and BL (nothing returns there but after them) */
static void kill(unsigned k)
{
    trace_t *const t = TRACE_AT(k);
    const uint32_t at = (uint32_t)(uintptr_t)arena + 4u * start[k] + 4u;
    jit16_slot_t *const s = slot_of(t->base, t->ip);
    if (s && (s->code & ~1u) == at)
        s->tag = GONE;
    put_code(at, movw_r0(t->ip));
    put_code(at + 4u, branch_bits(at + 4u, (uint32_t)(uintptr_t)f16j_link, true));
    xlat_sync_code((void *)(uintptr_t)at, 8);
    t->live = 0;
    HEATS[number[k]] = 0;
    jit16_stats.live--;
    jit16_stats.killed++;
}

void jit16_code_written(void)
{
    const uint32_t lo = xlat_write_lo, hi = xlat_write_hi;
    xlat_write_hi = 0;
    if (code_written(lo, hi)) cpu_state.f16.killed = 1;
}

/* ---- recording ---- */
bool jit16_record_begin(uint32_t base, uint32_t ip) { rec.through = 0; return record_begin(base, ip); }

static void mark(uint32_t lo, uint32_t hi)
{
    for (uint32_t b = lo >> XLAT_CODE_BLOCK_SHIFT; b <= (hi - 1u) >> XLAT_CODE_BLOCK_SHIFT; ++b)
        xlat_code_map[b >> 3] |= (uint8_t)(1u << (b & 7u));
}

/* There is a trace. But this is a call of a function that is short enough:
 * its RET does not need to look for the way back then. */
#ifndef JIT16_INLINE
#define JIT16_INLINE 40u
#endif
static bool inlines(uint32_t base, uint32_t ip)
{
    if (rec.n < rec.through) return true;
    const unsigned op = rec.in[rec.n - 1u].op;
    if (max_traces <= JIT16_TRACES || (op != XO_CALL && op != XO_FAR)) return false;
    const trace_t *const t = TRACE_AT(index_at(behind(slot_of(base, ip)->code)));
    if (!t->body || rec.n + t->body > JIT16_INLINE) return false;
    rec.through = rec.n + t->body;
    return true;
}
unsigned jit16_record_insn(uint32_t base, uint32_t ip)
{
    x86_insn_t *const in = &rec.in[rec.n];
    rec.cs[rec.n] = base;
    if (rec.n >= JIT16_MAX || (rec.n && slot_of(base, ip) && !inlines(base, ip)))
        return 0;
    rec.refused = true;
    unsigned how = 1;
    if (ip >= 0x10000u - JIT16_WINDOW || base + ip >= LIMIT8 - JIT16_WINDOW ||
        !x86_decode(fast_memory + base + ip, (uint16_t)ip, in) || in->pad || in->size == 32 || in->op == XO_FPU)
        return 0;
    switch (in->op) {
    case XO_LOOPCC: return 0;
    case XO_FAR:
        if (in->sub == FAR_CALLM || in->sub == FAR_JMPM) return 0;
        break;
    case XO_MISC:
        if (in->sub == MISC_STD) return 0;
        if (in->sub == MISC_MOVZX || in->sub == MISC_MOVSX) {
            if (in->local) return 0;
            how = 2;
        }
        break;
    default: break;
    }
    rec.refused = false;
    mark(base + ip, base + ip + in->len);       /* a write into it is noted from here on */
    rec.on = true;
    return how;
}

bool jit16_record_next(uint32_t base, uint32_t next)
{
    const x86_insn_t *const in = &rec.in[rec.n];
    if (next == in->ip && in->op == XO_STR)
        return false;               /* a long REP goes on: not a part of the trace */
    rec.next[rec.n++] = (uint16_t)next;
    rec.cs[rec.n] = base;
    if (rec.spoiled || (next == rec.head && base == rec.head_cs))
        return false;
    switch (in->op) {
    case XO_JCC: case XO_JMP: case XO_LOOP: case XO_JCXZ:
        return next > in->ip;       /* a loop: its head gets its own trace */
    case XO_IND: return in->sub == IND_CALL;
    default: return true;
    }
}

/* ---- translation ---- */
#define E (&T.e)
#define S16(value) ((int32_t)(int16_t)(value))

static void call_out(void (*to)(void), bool link)
{
    if (T.n_calls >= 200u) { T.failed = true; return; }
    T.call[T.n_calls++] = (call_t){ (uint16_t)E->pos, link, (uint32_t)(uintptr_t)to };
    arm_e32(E, 0xBF00, 0xBF00);
}

/* registers */
static int host_of(unsigned g)
{
    for (int h = 1; h <= 4; ++h) if (T.holds[h] >> g & 1) return h;
    return 0;
}
/* The call before may leave the trace: next instruction, how many are left,
 * what the registers have. */
static void site(uint32_t ip, unsigned rest)
{
    if (T.n_sites >= JIT16_MAX * 2u) { T.failed = true; return; }
    site_t *const s = &T.site[T.n_sites++];
    *s = (site_t){ .off = (uint16_t)E->pos, .ip = (uint16_t)ip, .rest = (uint8_t)rest, .dirty = T.dirty };
    for (unsigned g = 0; g < 8u; ++g)
        if (T.dirty >> g & 1) s->host |= (uint16_t)((unsigned)(host_of(g) - 1) << 2 * g);
}
static void site_here(void) { site(rec.next[T.i], T.n - 1u - T.i); }

static void save(unsigned g)            /* into memory */
{
    if (!(T.dirty >> g & 1)) return;
    arm_ls_imm(E, LS_STRH, host_of(g), A_R5, 4u * g);
    T.dirty &= (uint8_t)~(1u << g);
}
static void save_all(void) { for (unsigned g = 0; g < 8u; ++g) save(g); }
static void release(int h)              /* its guest registers are safe */
{
    for (unsigned g = 0; g < 8u; ++g) if (T.holds[h] >> g & 1) save(g);
    T.holds[h] = T.high[h] = T.byte[h] = 0;
}
static void use(int h) { T.locked |= (uint8_t)(1u << h); T.used_at[h] = ++T.clock; }
static int take(void)
{
    int best = 0;
    for (int h = 1; h <= 4; ++h) {
        if (T.locked >> h & 1) continue;
        const bool empty = !T.holds[h] && !T.byte[h], best_empty = !T.holds[best] && !T.byte[best];
        if (!best || (empty && !best_empty) ||
            (empty == best_empty && (uint8_t)(T.clock - T.used_at[h]) > (uint8_t)(T.clock - T.used_at[best])))
            best = h;
    }
    if (!best) { T.failed = true; return 1; }
    release(best);
    use(best);
    return best;
}
static void forget_byte(unsigned r) { for (int h = 1; h <= 4; ++h) if (T.byte[h] == r + 1u) T.byte[h] = 0; }
static void forget(unsigned g)          /* it has a new value */
{
    for (int h = 1; h <= 4; ++h) T.holds[h] &= (uint8_t)~(1u << g);
    T.dirty &= (uint8_t)~(1u << g);
    if (g < 4u) { forget_byte(g); forget_byte(g + 4u); }
    if (g == BP) T.frame = false;
}
static int any16(unsigned g)            /* the upper half is anything */
{
    int h = host_of(g);
    if (h) { use(h); return h; }
    h = take();
    arm_ls_imm(E, LS_LDRH, h, A_R5, 4u * g);
    T.holds[h] = (uint8_t)(1u << g);
    return h;
}
static void clean(int h) { if (T.high[h]) { arm_uxth(E, h, h); T.high[h] = 0; } }
static int get16(unsigned g) { const int h = any16(g); clean(h); return h; }
static void put16(unsigned g, int h, bool high)
{
    forget(g);
    T.holds[h] |= (uint8_t)(1u << g);
    T.dirty |= (uint8_t)(1u << g);
    T.high[h] = high;
    T.byte[h] = 0;
}
/* A place for the new value of g (-1: not a register's), made of h */
static int result_for(int h, int g)
{
    if (!(T.holds[h] & ~(g >= 0 ? 1u << g : 0u))) {
        if (g >= 0) forget((unsigned)g);
        T.holds[h] = T.byte[h] = T.high[h] = 0;
        return h;
    }
    return take();
}
static unsigned off8(unsigned r) { return 4u * (r & 3u) + (r >> 2); }
static int get8(unsigned r)             /* zero-extended */
{
    for (int h = 1; h <= 4; ++h) if (T.byte[h] == r + 1u) { use(h); return h; }
    const int a = host_of(r & 3u);
    if (a) use(a);
    const int h = take();
    if (!a) arm_ls_imm(E, LS_LDRB, h, A_R5, off8(r));
    else if (r & 4 && !T.high[a]) arm_dp_reg(E, DP_ORR, !T.quiet, h, A_PC, a, SH_LSR, 8);
    else arm_ubfx(E, h, a, r & 4 ? 8 : 0, 8);
    T.byte[h] = (uint8_t)(r + 1u);
    return h;
}
static void put8(unsigned r, int h, bool extended)
{
    const unsigned g = r & 3u;
    const int a = host_of(g);
    if (a && a != h && T.holds[a] == 1u << g) {
        arm_bfi(E, a, h, r & 4 ? 8 : 0, 8);
        T.dirty |= (uint8_t)(1u << g);
    } else {
        save(g);
        if (a) T.holds[a] &= (uint8_t)~(1u << g);
        arm_ls_imm(E, LS_STRB, h, A_R5, off8(r));
    }
    forget_byte(r);
    if (extended && !T.holds[h]) T.byte[h] = (uint8_t)(r + 1u);
}
static void constant(int h, uint32_t v)
{
    if (h < 8 && v <= 255u && !T.quiet) arm_e16(E, (uint16_t)(0x2000u | (unsigned)h << 8 | v));
    else arm_mov32(E, h, v);
}
static void uxtah(int d, int n, int m) { arm_e32(E, (uint16_t)(0xFA10u | n), (uint16_t)(0xF080u | d << 8 | m)); }
static void sext(int d, int m, int size)
{
    if (d < 8 && m < 8) arm_e16(E, (uint16_t)((size == 8 ? 0xB240u : 0xB200u) | m << 3 | d));
    else arm_e32(E, size == 8 ? 0xFA4F : 0xFA0F, (uint16_t)(0xF080u | d << 8 | m));
}
static void mrs(int d) { arm_e32(E, 0xF3EF, (uint16_t)(0x8000u | d << 8)); }
static void msr(int n) { arm_e32(E, (uint16_t)(0xF380u | n), 0x8800); }
/* d = n op imm in the low 16 bits; r12 lost */
static void op_imm(int op, int d, int n, uint32_t k)
{
    const int s = !T.quiet;
    k &= 0xFFFFu;
    const uint32_t other = 0u - (uint32_t)S16(k) & 0xFFFFu;
    if (op == DP_SUB) { op = DP_ADD; k = other; }
    if (op == DP_ADD) {
        const bool minus = k >= 0x8000u;
        if (minus) k = 0x10000u - k;
        if (arm_dp_imm(E, minus ? DP_SUB : DP_ADD, s, d, n, k)) return;
        if (k <= 0xFFFu) { minus ? arm_subw(E, d, n, k) : arm_addw(E, d, n, k); return; }
        if (minus) k = 0x10000u - k;
    } else {
        if (op == DP_AND && k == 0xFFu) { arm_ubfx(E, d, n, 0, 8); return; }
        if (arm_dp_imm(E, op, 0, d, n, k)) return;
        if (op == DP_AND && arm_dp_imm(E, DP_BIC, 0, d, n, ~k & 0xFFFFu)) return;
        if ((op == DP_ADC || op == DP_SBC) && arm_dp_imm(E, op, 0, d, n, (uint32_t)S16(k))) return;
    }
    arm_mov32(E, A_R12, k);
    arm_dp_reg(E, op, 0, d, n, A_R12, SH_LSL, 0);
}

/* ---- memory ---- */
static const int8_t ea_first[8] = { BX, BX, BP, BP, SI, DI, BP, BX }, ea_second[8] = { SI, DI, SI, DI, -1, -1, -1, -1 };
static uint32_t cs_host(void) { return 0x11000000u + CS_OF(T.i); }

static void ls(int kind, int t, int n, int32_t offset)
{
    static const uint16_t negative[] = { [LS_STR] = 0xF840, [LS_STRB] = 0xF800, [LS_STRH] = 0xF820,
                                         [LS_LDR] = 0xF850, [LS_LDRB] = 0xF810, [LS_LDRH] = 0xF830 };
    if (offset >= 0) arm_ls_imm(E, kind, t, n, (uint32_t)offset);
    else arm_e32(E, (uint16_t)(negative[kind] | n), (uint16_t)(t << 12 | 0x0C00 | -offset));
}
/* [BP + disp] of a stack frame: from r7. A frame does not wrap around 64K. */
static bool in_frame(const x86_insn_t *in)
{
#ifdef JIT16_EXACT              /* tools/fast16_test: any BP */
    (void)in;
    return false;
#else
    return !in->mem_direct && in->mem_rm == 6 && in->mem_seg == 2 && S16(in->disp) >= -2048 && S16(in->disp) < 2048;
#endif
}
static void frame(void)
{
    if (T.frame) return;
    uxtah(A_R7, A_R10, any16(BP));
    T.frame = true;
}
/* Can a trace address it? */
static bool memory_ok(const x86_insn_t *in, unsigned i)
{
    return in->mem_seg != 1 || !(in->a.kind == OPD_MEM || in->b.kind == OPD_MEM) || CS_OF(i) + 0x10000u <= LIMIT16;
}
static int offset_sum(const x86_insn_t *in)     /* base + index + disp: a register, garbage above */
{
    const int a = any16((unsigned)ea_first[in->mem_rm]);
    int r = a;
    if (ea_second[in->mem_rm] >= 0) {
        const int b = any16((unsigned)ea_second[in->mem_rm]);
        arm_dp_reg(E, DP_ADD, !T.quiet, A_R0, a, b, SH_LSL, 0);
        r = A_R0;
        T.r0_seg = -1;
    }
    if (in->disp) {
        op_imm(DP_ADD, A_R0, r, in->disp);
        r = A_R0;
        T.r0_seg = -1;
    }
    return r;
}
static void address(const x86_insn_t *in)       /* of the memory operand, into r0 */
{
    const int seg = in->mem_seg == 3 ? A_R9 : A_R10;
    T.mem = in->mem_seg ? M_R0 : M_ES;
    if (in->mem_direct && in->mem_seg) {
        if (T.r0_seg == in->mem_seg) {
            const int32_t delta = (int32_t)in->disp - T.r0_disp;
            if (!delta) return;
            if (delta > -4096 && delta < 4096) {
                if (arm_dp_imm(E, delta < 0 ? DP_SUB : DP_ADD, !T.quiet, A_R0, A_R0, (uint32_t)(delta < 0 ? -delta : delta))) {}
                else if (delta < 0) arm_subw(E, A_R0, A_R0, (uint32_t)-delta);
                else arm_addw(E, A_R0, A_R0, (uint32_t)delta);
                T.r0_disp = in->disp;
                return;
            }
        }
        if (in->mem_seg == 1) arm_mov32(E, A_R0, cs_host() + in->disp);
        else if (in->disp < 4096u) arm_addw(E, A_R0, seg, in->disp);
        else {
            arm_movw(E, A_R0, in->disp);
            arm_dp_reg(E, DP_ADD, 0, A_R0, A_R0, seg, SH_LSL, 0);
        }
        T.r0_seg = (int8_t)in->mem_seg;
        T.r0_disp = in->disp;
        return;
    }
    if (in->mem_direct) constant(A_R0, in->disp);
    else if (in_frame(in)) {
        const int32_t d = S16(in->disp);
        frame();
        if (d < 0) arm_subw(E, A_R0, A_R7, (uint32_t)-d); else arm_addw(E, A_R0, A_R7, (uint32_t)d);
    } else {
        const int r = offset_sum(in);
        if (!in->mem_seg) { if (r != A_R0) arm_mov(E, A_R0, r); }
        else if (in->mem_seg == 1) {
            arm_uxth(E, A_R0, r);
            arm_mov32(E, A_R12, cs_host());
            arm_dp_reg(E, DP_ADD, 0, A_R0, A_R0, A_R12, SH_LSL, 0);
        } else uxtah(A_R0, seg, r);
    }
    T.r0_seg = -1;
    T.locked = 0;
}
/* The operand at r0 into a register of ours; r0 stays its address */
static int load_r0(int size)
{
    const int h = take();
    if (T.mem == M_R0) arm_ls_imm(E, size == 8 ? LS_LDRB : LS_LDRH, h, A_R0, 0);
    else {
        call_out(size == 8 ? f16j_eread8[h] : f16j_eread16[h], true);
        T.mem = M_LINEAR;
        T.r0_seg = -1;
    }
    return h;
}
static int load(const x86_insn_t *in, int size)
{
    const int kind = size == 8 ? LS_LDRB : LS_LDRH;
    if (in->mem_direct && in->mem_seg) {
        const int32_t delta = (int32_t)in->disp - T.r0_disp;
        if (T.r0_seg == in->mem_seg && delta >= -255 && delta < 4096) {
            const int h = take();
            ls(kind, h, A_R0, delta);
            return h;
        }
        if (in->mem_seg != 1 && in->disp < 4096u) {
            const int h = take();
            arm_ls_imm(E, kind, h, in->mem_seg == 3 ? A_R9 : A_R10, in->disp);
            return h;
        }
    } else if (in->mem_seg >= 2 && !in->mem_direct) {
        if (in_frame(in) && S16(in->disp) >= -255) {
            frame();
            T.locked = 0;
            const int h = take();
            ls(kind, h, A_R7, S16(in->disp));
            return h;
        }
        if (!in->disp && ea_second[in->mem_rm] < 0) {
            const int a = get16((unsigned)ea_first[in->mem_rm]);
            T.locked = 0;
            const int h = take();
            arm_ls_reg(E, kind, h, in->mem_seg == 3 ? A_R9 : A_R10, a);
            return h;
        }
    }
    address(in);
    return load_r0(size);
}
static void store(int size, int h)      /* to the address in r0 */
{
    call_out(T.mem == M_R0 ? (size == 8 ? f16j_dwrite8[h] : f16j_dwrite16[h]) :
             T.mem == M_ES ? (size == 8 ? f16j_ewrite8[h] : f16j_ewrite16[h]) :
                             (size == 8 ? f16j_write8[h] : f16j_write16[h]), true);
    if (T.mem != M_R0) T.r0_seg = -1;
    site_here();
}
static int operand(const x86_insn_t *in, const x86_opd_t *o, int size, bool low)   /* low: garbage above is fine */
{
    if (o->kind == OPD_MEM) return load(in, size);
    if (o->kind == OPD_IMM) { const int h = take(); constant(h, o->imm & (size == 8 ? 0xFFu : 0xFFFFu)); return h; }
    return size == 8 ? get8(o->reg) : low ? any16(o->reg) : get16(o->reg);
}
static void result(const x86_opd_t *o, int size, int h, bool high)
{
    if (o->kind == OPD_MEM) store(size, h);
    else if (size == 8) put8(o->reg, h, !high);
    else put16(o->reg, h, high);
}
static void push(int h)
{
    save(SP);
    forget(SP);
    call_out(f16j_push[h], true);
    T.r0_seg = -1;
    site_here();
}
static int pop(void)
{
    const int h = take();
    save(SP);
    forget(SP);
    call_out(f16j_pop[h], true);
    T.r0_seg = -1;
    return h;
}
static void step(void)      /* the interpreter does it */
{
    save_all();
    constant(A_R0, rec.in[T.i].ip);
    call_out(f16j_step, true);
    site_here();
    memset(T.holds, 0, sizeof(T.holds));
    memset(T.byte, 0, sizeof(T.byte));
    T.frame = false;
    T.r0_seg = -1;
    T.host = HOST_NONE;
}

/* ---- arithmetic ---- */
/* A Jcc comes next: which, or -1 */
static int next_cc(void)
{
    return T.i + 1u < T.n && rec.in[T.i + 1u].op == XO_JCC ? rec.in[T.i + 1u].sub : -1;
}
static unsigned need_after_jcc(void) { return T.need[T.i + 1u]; }
/* The next instruction takes C and nothing else wants the flags: it stays in
 * the host. sub: inverted, as ARM's SBC has it */
static bool carry_for_next(bool sub)
{
    if (T.need[T.i] != F_C || T.i + 1u >= T.n) return false;
    const x86_insn_t *const in = &rec.in[T.i + 1u];
    if (x86_has_mem(in) && (!in->mem_seg || in->a.kind == OPD_MEM || !memory_ok(in, T.i + 1u))) return false;
    if (in->op == XO_ALU) return in->sub == (sub ? ALU_SBB : ALU_ADC);
    return in->op == XO_SHIFT && !sub && !(T.need[T.i + 1u] & ~F_C) && (in->sub == 2 || in->sub == 3) && in->size == 16 &&
           in->b.kind == OPD_IMM && (in->b.imm & 31u) == 1u;
}
/* x86's C into the host's, as ADC or SBC wants it */
static void carry_in(bool sub)
{
    if (T.hostin == (sub ? HOST_SUB : HOST_ADD)) return;
    arm_ls_imm(E, LS_LDR, A_R12, A_R6, S_NZ);
    if (sub) arm_dp_imm(E, DP_EOR, 0, A_R12, A_R12, 0x20000000u);
    msr(A_R12);
}
/* r12 = NZCV of the host, x86's C, into f16.nz: only C, Z, S, O are read */
static void keep_nz(int size, bool sub)
{
    mrs(A_R12);
    if (sub) arm_dp_imm(E, DP_EOR, 0, A_R12, A_R12, 0x20000000u);
    if (size == 8) arm_dp_imm(E, DP_ORR, 0, A_R12, A_R12, 1);
}
/* ADD, SUB with a memory destination (r0 is busy): lr = the result at bit 31 */
static void arith_flags(bool sub, int ha, int hb, uint32_t imm, bool is_imm, int size)
{
    const int s = 32 - size;
    arm_lsl(E, A_LR, ha, s);
    if (is_imm) arm_mov32(E, A_R12, imm << s);
    else arm_lsl(E, A_R12, hb, s);
    arm_strd(E, A_LR, A_R12, A_R6, S_DST);
    arm_dp_reg(E, sub ? DP_SUB : DP_ADD, 1, A_LR, A_LR, A_R12, SH_LSL, 0);
    keep_nz(size, sub);
    arm_strd(E, A_LR, A_R12, A_R6, S_RES);
}
/* The same by a helper, the operands in r0 and r12: r0 = the result at bit 31 */
static void flags_by(void (*helper)(void), int ha, int hb, uint32_t imm, bool is_imm)
{
    arm_mov(E, A_R0, ha);
    if (is_imm) arm_mov32(E, A_R12, imm); else if (hb >= 0) arm_mov(E, A_R12, hb);
    call_out(helper, true);
    T.r0_seg = -1;
}
/* Z and N of a value for the Jcc, as after CMP value, 0 */
static void test_value(int h, int size, int cc)
{
    const int kind = cc >> 1;
    if (kind == 2 && size == 16 && !T.high[h]) arm_dp_imm(E, DP_SUB, 1, A_PC, h, 0);
    else {
        T.r0_seg = -1;
        if (kind == 2 || kind == 4) arm_dp_reg(E, DP_ORR, 1, A_R0, A_PC, h, SH_LSL, 32 - size);
        else {
            sext(A_R0, h, size);
            arm_dp_imm(E, DP_SUB, 1, A_PC, A_R0, 0);
        }
    }
    T.host = HOST_SUB;
}
/* CMP for the Jcc alone */
static void compare(int ha, int hb, uint32_t imm, bool is_imm, int size, int cc)
{
    const int kind = cc >> 1, s = 32 - size;
    if (kind == 2 || kind == 1 || kind == 3) {          /* equal, unsigned */
        if (!is_imm) arm_dp_reg(E, DP_SUB, 1, A_PC, ha, hb, SH_LSL, 0);
        else if (!arm_dp_imm(E, DP_SUB, 1, A_PC, ha, imm)) {
            arm_mov32(E, A_R12, imm);
            arm_dp_reg(E, DP_SUB, 1, A_PC, ha, A_R12, SH_LSL, 0);
        }
    } else {
        /* a << s against b << s: signed, sign, overflow */
        arm_lsl(E, A_LR, ha, s);
        const int d = kind == 4 || kind == 0 ? A_LR : A_PC;
        if (!is_imm) arm_dp_reg(E, DP_SUB, 1, d, A_LR, hb, SH_LSL, s);
        else if (!arm_dp_imm(E, DP_SUB, 1, d, A_LR, imm << s)) {
            arm_mov32(E, A_R12, imm << s);
            arm_dp_reg(E, DP_SUB, 1, d, A_LR, A_R12, SH_LSL, 0);
        }
    }
    T.host = HOST_SUB;
}

static void carry_op(const x86_insn_t *in)      /* ADC, SBB */
{
    const int size = in->size, s = 32 - size, cc = next_cc();
    const unsigned need = T.need[T.i];
    const bool sbb = in->sub == ALU_SBB, memory = in->a.kind == OPD_MEM, is_imm = in->b.kind == OPD_IMM;
    const uint32_t imm = in->b.imm & (size == 8 ? 0xFFu : 0xFFFFu);
    int ha, hb = 0;
    if (x86_has_mem(in) && !in->mem_seg) T.hostin = HOST_NONE;  /* (a helper reads it) */
    T.quiet = T.hostin == (sbb ? HOST_SUB : HOST_ADD);
    if (memory) {
        if (need & (F_Z | F_P | F_A)) { T.quiet = false; step(); return; }
        address(in);
        ha = load_r0(size);
        if (!is_imm) hb = operand(in, &in->b, size, true);
    } else {
        if (in->b.kind == OPD_MEM) { hb = load(in, size); ha = operand(in, &in->a, size, true); }
        else { ha = operand(in, &in->a, size, true); if (!is_imm) hb = operand(in, &in->b, size, true); }
    }
    carry_in(sbb);
    T.quiet = true;             /* (until the operation) */
    if (!need) {
        const int d = result_for(ha, !memory && size == 16 ? in->a.reg : -1);
        if (is_imm) op_imm(sbb ? DP_SBC : DP_ADC, d, ha, size == 8 ? (uint32_t)(int32_t)(int8_t)imm : imm);
        else arm_dp_reg(E, sbb ? DP_SBC : DP_ADC, 0, d, ha, hb, SH_LSL, 0);
        T.quiet = false;
        result(&in->a, size, d, true);
        return;
    }
    if (need & (F_Z | F_P | F_A)) {
        flags_by(sbb ? size == 8 ? f16j_sbb8 : f16j_sbb16 : size == 8 ? f16j_adc8 : f16j_adc16, ha, hb, imm, is_imm);
        T.quiet = false;
        const int d = result_for(ha, size == 16 ? in->a.reg : -1);
        arm_dp_reg(E, DP_ORR, 1, d, A_PC, A_R0, SH_LSR, s);
        result(&in->a, size, d, false);
        return;
    }
    arm_lsl(E, A_LR, ha, s);
    if (!sbb) {                 /* the carry goes through the bits below */
        arm_mov32(E, A_R12, (1u << s) - 1u);
        arm_dp_reg(E, DP_ORR, 0, A_LR, A_LR, A_R12, SH_LSL, 0);
    }
    if (is_imm) arm_mov32(E, A_R12, imm << s);
    arm_dp_reg(E, sbb ? DP_SBC : DP_ADC, 1, A_LR, A_LR, is_imm ? A_R12 : hb, SH_LSL, is_imm ? 0 : s);
    const int kind = cc >> 1;
    const bool fused = cc >= 0 && !memory && kind != 2 && kind != 3 && kind != 5 && kind != 7;
    if ((!memory && carry_for_next(sbb)) || (fused && !(need_after_jcc() & need))) T.host = sbb ? HOST_SUB : HOST_ADD;
    else {
        keep_nz(size, sbb);
        arm_ls_imm(E, LS_STR, A_R12, A_R6, S_NZ);
        if (fused) T.host = sbb ? HOST_SUB : HOST_ADD;
    }
    const int d = result_for(ha, !memory && size == 16 ? in->a.reg : -1);
    arm_lsr(E, d, A_LR, s);
    T.quiet = false;
    result(&in->a, size, d, false);
    if (memory) T.host = HOST_NONE;
}

static void alu(const x86_insn_t *in)
{
    const int size = in->size, s = 32 - size, cc = next_cc(), kind = cc >> 1;
    const unsigned need = T.need[T.i];
    const bool writes = in->sub != ALU_CMP && in->sub != ALU_TEST;
    const bool logic = in->sub == ALU_OR || in->sub == ALU_AND || in->sub == ALU_XOR || in->sub == ALU_TEST;
    const bool sub = in->sub == ALU_SUB || in->sub == ALU_CMP;
    const bool memory = writes && in->a.kind == OPD_MEM, is_imm = in->b.kind == OPD_IMM;
    const bool same = in->a.kind == OPD_REG && in->b.kind == OPD_REG && in->a.reg == in->b.reg;
    const uint32_t imm = in->b.imm & (size == 8 ? 0xFFu : 0xFFFFu);
    const bool fused = cc >= 0 && kind != 5;
    /* what must be stored: a write can end the trace before the Jcc */
    const unsigned keep = fused && !memory ? need_after_jcc() & need : need;
    if (in->sub == ALU_ADC || in->sub == ALU_SBB) { carry_op(in); return; }

    if (same && (in->sub == ALU_XOR || in->sub == ALU_SUB)) {
        const unsigned g = in->a.reg & 3u;
        int d = 0;
        if (size == 8 && in->a.reg >= 4u)       /* after a byte into the lower half: zero-extended */
            for (int h = 1; h <= 4; ++h) if (T.byte[h] == g + 1u) d = h;
        if (d && !host_of(g)) {
            put16(g, d, false);
            use(d);
            if (!keep && !(cc >= 0 && need)) return;
        } else {
            const int a = size == 8 ? host_of(g) : 0;
            if (a && T.holds[a] == 1u << g) {   /* the other half stays */
                if (in->a.reg < 4u) arm_dp_imm(E, DP_BIC, 0, a, a, 0xFFu);
                else { arm_ubfx(E, a, a, 0, 8); T.high[a] = 0; }
                T.dirty |= (uint8_t)(1u << g);
                forget_byte(in->a.reg);
                if (!keep && !(cc >= 0 && need)) return;
            } else {
                d = take();
                constant(d, 0);
                result(&in->a, size, d, false);
            }
        }
        if (keep) { constant(A_R0, 0); flags_by(size == 8 ? f16j_logic8 : f16j_logic16, A_R0, -1, 0, false); }
        if (cc >= 0 && need) { const int z = take(); constant(z, 0); test_value(z, 16, cc); }
        return;
    }
    if (in->sub == ALU_NEG) {
        if (memory && need) { step(); return; }
        if (memory) address(in);
        const int ha = memory ? load_r0(size) : operand(in, &in->a, size, true);
        if (need) {
            arm_mov(E, A_R12, ha);
            arm_dp_imm(E, DP_ORR, 0, A_R0, A_PC, 0);
            call_out(size == 8 ? f16j_sub8 : f16j_sub16, true);
            T.r0_seg = -1;
            T.host = HOST_SUB;
        }
        const int d = result_for(ha, !memory && size == 16 ? in->a.reg : -1);
        if (need) arm_lsr(E, d, A_R0, s); else arm_dp_imm(E, DP_RSB, 1, d, ha, 0);
        result(&in->a, size, d, !need);
        return;
    }

    /* the operands: memory first, r0 stays its address */
    const bool shifted = need && !logic;        /* the upper halves go */
    const bool unsigned_cmp = fused && !keep && !writes && kind >= 1 && kind <= 3;
    const bool low = !logic && (!need || (shifted && !unsigned_cmp && !(writes && fused && !keep)));
    int ha, hb = 0;
    if (memory) { address(in); ha = load_r0(size); if (!is_imm) hb = operand(in, &in->b, size, low); }
    else if (in->b.kind == OPD_MEM) { hb = load(in, size); ha = operand(in, &in->a, size, low); }
    else { ha = operand(in, &in->a, size, low); if (!is_imm) hb = operand(in, &in->b, size, low); }
    const int g = writes && !memory && size == 16 ? in->a.reg : -1;

    if (!logic && need) {
        const bool carry = !memory && carry_for_next(sub);
        if (carry) {                            /* C alone, in the host */
            arm_lsl(E, A_LR, ha, s);
            if (is_imm) arm_mov32(E, A_R12, imm << s);
            arm_dp_reg(E, sub ? DP_SUB : DP_ADD, 1, writes ? A_LR : A_PC, A_LR, is_imm ? A_R12 : hb, SH_LSL, is_imm ? 0 : s);
            T.host = sub ? HOST_SUB : HOST_ADD;
            if (!writes) return;
            const int d = result_for(ha, g);
            arm_lsr(E, d, A_LR, s);
            result(&in->a, size, d, false);
            return;
        }
        if (keep) {
            if (memory) arith_flags(sub, ha, hb, imm, is_imm, size);
            else flags_by(sub ? size == 8 ? f16j_sub8 : f16j_sub16 : size == 8 ? f16j_add8 : f16j_add16, ha, hb, imm, is_imm);
            T.host = sub ? HOST_SUB : HOST_ADD;
            if (!writes) return;
            const int d = result_for(ha, g);
            arm_lsr(E, d, memory ? A_LR : A_R0, s);
            result(&in->a, size, d, false);
            if (memory) T.host = HOST_NONE;
            return;
        }
        if (!writes) { compare(ha, hb, imm, is_imm, size, cc); return; }
        if (kind != 2 && kind != 4) {           /* by the operation, not by the result */
            if (!sub && kind == 3) {            /* C or Z of an ADD */
                flags_by(size == 8 ? f16j_add8 : f16j_add16, ha, hb, imm, is_imm);
                const int d = result_for(ha, g);
                arm_lsr(E, d, A_R0, s);
                result(&in->a, size, d, false);
                return;
            }
            arm_lsl(E, A_LR, ha, s);
            if (!is_imm) arm_dp_reg(E, sub ? DP_SUB : DP_ADD, 1, A_LR, A_LR, hb, SH_LSL, s);
            else if (!arm_dp_imm(E, sub ? DP_SUB : DP_ADD, 1, A_LR, A_LR, imm << s)) {
                arm_mov32(E, A_R12, imm << s);
                arm_dp_reg(E, sub ? DP_SUB : DP_ADD, 1, A_LR, A_LR, A_R12, SH_LSL, 0);
            }
            T.host = sub ? HOST_SUB : HOST_ADD;
            const int d = result_for(ha, g);
            arm_lsr(E, d, A_LR, s);
            result(&in->a, size, d, false);
            return;
        }
    }
    if (!writes && !need) return;               /* (a memory operand was read) */
    int d = ha;
    if (!(same && logic)) {
        static const uint8_t op[9] = { DP_ADD, DP_ORR, 0, 0, DP_AND, DP_SUB, DP_EOR, DP_SUB, DP_AND };
        if (in->sub == ALU_TEST && !keep && kind == 2 && is_imm && arm_thumb_imm(imm) >= 0) {
            arm_dp_imm(E, DP_AND, 1, A_PC, ha, imm);
            T.host = HOST_SUB;
            return;
        }
        d = writes ? result_for(ha, g) : take();
        if (is_imm) op_imm(op[in->sub], d, ha, imm);
        else arm_dp_reg(E, op[in->sub], 1, d, ha, hb, SH_LSL, 0);
    }
    if (keep && logic) {
        if (memory) {
            arm_lsl(E, A_LR, d, s);
            arm_dp_imm(E, DP_ADD, 1, A_LR, A_LR, 0);
            mrs(A_R12);
            arm_dp_imm(E, DP_ORR, 0, A_R12, A_R12, size == 8 ? 3 : 2);
            arm_strd(E, A_LR, A_R12, A_R6, S_RES);
        } else flags_by(size == 8 ? f16j_logic8 : f16j_logic16, d, -1, 0, false);
    }
    if (writes && !(same && logic)) result(&in->a, size, d, !logic);
    if (keep && logic && !memory) T.host = HOST_ADD;
    else if (cc >= 0 && need && !memory) test_value(d, size, cc);
}

static void inc_dec(const x86_insn_t *in)
{
    const int size = in->size, cc = next_cc(), kind = cc >> 1;
    const unsigned need = T.need[T.i] & (F_ALL & ~F_C);
    const bool memory = in->a.kind == OPD_MEM, by_value = cc >= 0 && (kind == 2 || kind == 4);
    const unsigned keep = by_value && !memory ? need_after_jcc() & need : need;
    if (memory && keep) {
        /* r0 is busy: the flags without the helper */
        address(in);
        const int ha = load_r0(size), s = 32 - size;
        arm_lsl(E, A_LR, ha, s);
        arm_mov32(E, A_R12, 1u << s);
        arm_strd(E, A_LR, A_R12, A_R6, S_DST);
        arm_dp_reg(E, in->sub ? DP_SUB : DP_ADD, 1, A_LR, A_LR, A_R12, SH_LSL, 0);
        mrs(A_R12);
        arm_lsr(E, ha, A_LR, s);
        arm_ls_imm(E, LS_STR, A_LR, A_R6, S_RES);
        arm_ls_imm(E, LS_LDR, A_LR, A_R6, S_NZ);
        arm_ubfx(E, A_LR, A_LR, 29, 1);
        arm_bfi(E, A_R12, A_LR, 29, 1);
        if (size == 8) arm_dp_imm(E, DP_ORR, 0, A_R12, A_R12, 1);
        arm_ls_imm(E, LS_STR, A_R12, A_R6, S_NZ);
        store(size, ha);
        return;
    }
    if (memory) address(in);
    const int ha = memory ? load_r0(size) : operand(in, &in->a, size, true);
    if (keep) {
        flags_by(in->sub ? size == 8 ? f16j_dec8 : f16j_dec16 : size == 8 ? f16j_inc8 : f16j_inc16, ha, -1, 0, false);
        if (cc >= 0 && kind != 1 && kind != 3 && kind != 5) T.host = HOST_SUB;
        const int d = result_for(ha, size == 16 ? in->a.reg : -1);
        arm_lsr(E, d, A_R0, 32 - size);
        result(&in->a, size, d, false);
        return;
    }
    const int d = result_for(ha, !memory && size == 16 ? in->a.reg : -1);
    arm_dp_imm(E, in->sub ? DP_SUB : DP_ADD, 1, d, ha, 1);
    result(&in->a, size, d, true);
    if (need) test_value(d, size, cc);
}

static void shift(const x86_insn_t *in)
{
    const int size = in->size, s = 32 - size;
    const unsigned need = T.need[T.i] & (in->sub < 4 ? F_C | F_O : F_ALL);
    const bool imm = in->b.kind == OPD_IMM, memory = in->a.kind == OPD_MEM;
    const unsigned n = in->b.imm & 31u;
    if (imm && !n) { if (memory) step(); return; }
    if (in->sub == 2 || in->sub == 3) {                 /* RCL, RCR */
        if (n != 1 || !imm || (need & ~F_C) || memory || size == 8) { step(); return; }
        T.quiet = T.hostin == HOST_ADD;
        const int ha = operand(in, &in->a, size, in->sub == 2);
        carry_in(false);
        T.quiet = true;
        const int d = result_for(ha, in->a.reg);
        if (in->sub == 2) arm_dp_reg(E, DP_ADC, 0, d, ha, ha, SH_LSL, 0);
        else {
            arm_mov32(E, A_R12, 0);
            arm_dp_reg(E, DP_ADC, 0, A_R12, A_R12, A_R12, SH_LSL, 0);
            if (d != ha) arm_mov(E, d, ha);
            arm_bfi(E, d, A_R12, 16, 1);
            arm_dp_reg(E, DP_ORR, 1, d, A_PC, d, SH_LSR, 1);
        }
        if (need) {
            if (in->sub == 2) arm_dp_reg(E, DP_ORR, 1, A_LR, A_PC, d, SH_LSL, 16);
            if (carry_for_next(false)) T.host = HOST_ADD;
            else {                                      /* the others stay */
                arm_mov32(E, A_R12, 0);
                arm_dp_reg(E, DP_ADC, 0, A_R12, A_R12, A_R12, SH_LSL, 0);
                arm_ls_imm(E, LS_LDR, A_LR, A_R6, S_NZ);
                arm_bfi(E, A_LR, A_R12, 29, 1);
                arm_ls_imm(E, LS_STR, A_LR, A_R6, S_NZ);
            }
        }
        put16(in->a.reg, d, in->sub == 2);
        T.quiet = false;
        return;
    }
    /* SHL, SHR, SAR by a constant: C, Z, S; the other flags by the interpreter */
    if (need && (!imm || in->sub < 4 || (need & (F_O | F_P | F_A)) || n > (unsigned)size)) { step(); return; }
    if (memory) address(in);
    const bool left = in->sub == 4 || in->sub == 6;
    const int ha = memory ? load_r0(size) : operand(in, &in->a, size, left);
    const int c = host_of(CX);          /* (before the result of SHL CX, CL takes its place) */
    const int d = result_for(ha, !memory && size == 16 ? in->a.reg : -1);
    const int cc = next_cc(), kind = cc >> 1;
    if (need) {
        if (left) {
            arm_lsl(E, A_LR, ha, s);
            arm_dp_reg(E, DP_ORR, 1, A_LR, A_PC, A_LR, SH_LSL, (int)n);
        } else {                                        /* the bits that leave go through C */
            if (in->sub == 7) sext(A_LR, ha, size); else arm_mov(E, A_LR, ha);
            arm_dp_reg(E, DP_ORR, 1, A_LR, A_PC, A_LR, in->sub == 7 ? SH_ASR : SH_LSR, (int)n);
        }
        const bool fused = cc >= 0 && kind != 5 && kind != 3 && !memory;
        const unsigned keep = memory ? need : carry_for_next(false) ? 0 : fused ? need_after_jcc() & need : need;
        if (keep) {
            mrs(A_R12);
            arm_dp_imm(E, DP_ORR, 0, A_R12, A_R12, size == 8 ? 3 : 2);
            arm_ls_imm(E, LS_STR, A_R12, A_R6, S_NZ);
        }
        if (left) arm_lsr(E, d, A_LR, s); else arm_mov(E, d, A_LR);
        T.quiet = true;
        result(&in->a, size, d, in->sub == 7);
        T.quiet = false;
        if (!memory && (fused || !keep)) T.host = HOST_ADD;
        return;
    }
    if (imm) {
        switch (in->sub) {
        case 4: case 6: arm_dp_reg(E, DP_ORR, 1, d, A_PC, ha, SH_LSL, (int)n); break;
        case 5:
            if (n >= (unsigned)size) constant(d, 0);
            else arm_dp_reg(E, DP_ORR, 1, d, A_PC, ha, SH_LSR, (int)n);
            break;
        case 7: { const int k = n >= (unsigned)size ? size - 1 : (int)n; arm_sbfx(E, d, ha, k, size - k); break; }
        default: {
            const int k = (int)((in->sub ? n : 0u - n) & (unsigned)(size - 1));     /* right */
            arm_dp_reg(E, DP_ORR, 0, d, ha, ha, SH_LSL, size);
            if (k) arm_dp_reg(E, DP_ORR, 1, d, A_PC, d, SH_LSR, k);
            break;
        }
        }
        result(&in->a, size, d, in->sub != 5);
        return;
    }
    if (c) arm_dp_imm(E, DP_AND, 0, A_R12, c, in->sub < 2 ? (uint32_t)size - 1u : 31u);
    else {
        arm_ls_imm(E, LS_LDRB, A_R12, A_R5, 4u * CX);
        arm_dp_imm(E, DP_AND, 0, A_R12, A_R12, in->sub < 2 ? (uint32_t)size - 1u : 31u);
    }
    switch (in->sub) {
    case 4: case 6: arm_shift_reg(E, SH_LSL, d, ha, A_R12); break;
    case 5: arm_shift_reg(E, SH_LSR, d, ha, A_R12); break;
    case 7: sext(A_LR, ha, size); arm_shift_reg(E, SH_ASR, d, A_LR, A_R12); break;
    default:
        arm_dp_reg(E, DP_ORR, 0, A_LR, ha, ha, SH_LSL, 16);
        if (size == 8) arm_dp_reg(E, DP_ORR, 0, A_LR, A_LR, A_LR, SH_LSL, 8);
        if (!in->sub) arm_dp_imm(E, DP_RSB, 0, A_R12, A_R12, 32);
        arm_shift_reg(E, SH_ROR, d, A_LR, A_R12);
        break;
    }
    result(&in->a, size, d, in->sub != 5);
}

static void mul_div(const x86_insn_t *in)
{
    if ((T.need[T.i] & (in->sub == 4 ? F_ALL : F_C | F_O)) ||
        (in->sub != 4 && in->sub != 5 && in->sub != MULDIV_IMUL3)) { step(); return; }
    const int size = in->size;
    if (in->sub == MULDIV_IMUL3) {
        const int hb = operand(in, &in->b, size, true);
        arm_mov32(E, A_R12, in->a.imm & 0xFFFFu);
        const int d = result_for(hb, in->b.kind == OPD_REG ? in->a.reg : -1);
        arm_mul(E, d, hb, A_R12);
        put16(in->a.reg, d, true);
        return;
    }
    const bool is_signed = in->sub == 5;
    const int hb = operand(in, &in->b, size, is_signed);
    const int ha = size == 8 ? get8(AX) : is_signed ? any16(AX) : get16(AX);
    int x = ha, y = hb;
    if (is_signed) {
        sext(A_R12, ha, size);
        sext(A_LR, hb, size);
        x = A_R12; y = A_LR;
    }
    const int d = result_for(ha, size == 16 ? AX : -1);
    arm_mul(E, d, x, y);
    put16(AX, d, true);
    if (size == 16) {
        const int h = take();
        arm_dp_reg(E, DP_ORR, 1, h, A_PC, d, SH_LSR, 16);
        put16(DX, h, false);
    }
}

static void load_segment(unsigned seg, int h)       /* ES or DS = h */
{
    clean(h);
    if (seg == 3) {
        call_out(f16j_setds[h], true);
        T.r0_seg = -1;
        site_here();
        return;
    }
    arm_ls_imm(E, LS_STRH, h, A_R6, S_SEG);
    arm_dp_reg(E, DP_ORR, 1, A_R0, A_PC, h, SH_LSL, 4);
    arm_ls_imm(E, LS_STR, A_R0, A_R6, S_ES);
    T.r0_seg = -1;
}
static int selector(unsigned seg)
{
    const int h = take();
    if (seg == 1) constant(h, CS_OF(T.i) >> 4);
    else arm_ls_imm(E, LS_LDRH, h, A_R6, S_SEG + 2u * seg);
    return h;
}

/* A branch to an exit: the path continues where the condition fails. reg:
 * the register with the IP, not a constant one */
#define EXIT_FAR   0x40u        /* r0 = CS:IP */
#define EXIT_AGAIN 0x80u        /* the interpreter runs this instruction */
static void leave_if(int cond, uint32_t ip, unsigned reg)
{
    if (T.n_exits >= JIT16_MAX) { T.failed = true; return; }
    save_all();
    T.exit[T.n_exits++] = (exit_t){ (uint16_t)arm_branch_slot(E), (uint8_t)cond, (uint8_t)(T.n - 1u - T.i), (uint8_t)reg, (uint16_t)ip };
}
static void leave_unless(int h, uint32_t value, uint32_t ip, unsigned reg)
{
    if (!arm_dp_imm(E, DP_SUB, 1, A_PC, h, value)) {
        arm_mov32(E, A_R12, value);
        arm_dp_reg(E, DP_SUB, 1, A_PC, h, A_R12, SH_LSL, 0);
    }
    leave_if(C_NE, ip, reg);
}

static void jcc(const x86_insn_t *in)
{
    const uint32_t next = rec.next[T.i], fall = (uint16_t)(in->ip + in->len);
    if (in->target == fall) return;
    const bool taken = next == in->target;
    const unsigned cc = in->sub;
    int cond;       /* of the x86 condition */
    if ((cc >> 1) == 5) {
        arm_ls_imm(E, LS_LDR, A_R12, A_R6, S_RES);
        arm_ls_imm(E, LS_LDRB, A_LR, A_R6, S_NZ);
        /* the low byte of the result, its parity in bit 0 */
        arm_dp_imm(E, DP_AND, 0, A_LR, A_LR, 1);
        arm_dp_reg(E, DP_ORR, 0, A_LR, A_PC, A_LR, SH_LSL, 3);
        arm_shift_reg(E, SH_LSR, A_R12, A_R12, A_LR);
        arm_ubfx(E, A_R12, A_R12, 16, 8);
        arm_dp_reg(E, DP_EOR, 0, A_R12, A_R12, A_R12, SH_LSR, 4);
        arm_dp_reg(E, DP_EOR, 0, A_R12, A_R12, A_R12, SH_LSR, 2);
        arm_dp_reg(E, DP_EOR, 0, A_R12, A_R12, A_R12, SH_LSR, 1);
        arm_dp_imm(E, DP_AND, 1, A_PC, A_R12, 1);
        cond = C_EQ;            /* even */
    } else if (T.hostin == HOST_SUB) {
        static const uint8_t map[8] = { C_VS, C_CC, C_EQ, C_LS, C_MI, 0, C_LT, C_LE };
        cond = map[cc >> 1];
    } else if ((cc >> 1) == 3) {
        arm_ls_imm(E, LS_LDR, A_R12, A_R6, S_NZ);
        arm_dp_imm(E, DP_AND, 1, A_PC, A_R12, 0x60000000u);
        cond = C_NE;
    } else {
        static const uint8_t map[8] = { C_VS, C_CS, C_EQ, 0, C_MI, 0, C_LT, C_LE };
        if (T.hostin == HOST_NONE) {
            arm_ls_imm(E, LS_LDR, A_R12, A_R6, S_NZ);
            msr(A_R12);
        }
        cond = map[cc >> 1];
    }
    if (cc & 1) cond ^= 1;
    leave_if(taken ? cond ^ 1 : cond, taken ? fall : in->target, 0);
}

static void advance(unsigned g, int size)       /* SI, DI: DF is 0 */
{
    const int h = any16(g), d = result_for(h, (int)g);
    arm_dp_imm(E, DP_ADD, 1, d, h, (uint32_t)size / 8u);
    put16(g, d, true);
}
static void string(const x86_insn_t *in)
{
    if (in->rep || in->sub >= STR_CMPS || (in->sub != STR_STOS && in->mem_seg == 1)) { step(); return; }
    x86_insn_t m = *in;
    m.mem_rm = 4;                               /* [SI] */
    const int h = in->sub != STR_STOS ? load(&m, in->size) : in->size == 8 ? get8(AX) : any16(AX);
    use(h);
    if (in->sub == STR_LODS) {
        result(&(x86_opd_t){ .kind = OPD_REG, .reg = AX }, in->size, h, false);
        T.locked = 0;
        advance(SI, in->size);
        return;
    }
    if (in->sub == STR_MOVS) advance(SI, in->size);
    arm_mov(E, A_R0, any16(DI));
    advance(DI, in->size);                      /* (the write may leave) */
    T.mem = M_ES;
    store(in->size, h);
}

static void translate_insn(const x86_insn_t *in)
{
    T.hostin = T.host;
    T.host = HOST_NONE;
    T.locked = 0;
    const uint32_t fall = (uint16_t)(in->ip + in->len);
    if (!memory_ok(in, T.i)) { step(); return; }
    switch (in->op) {
    case XO_ALU: alu(in); break;
    case XO_INCDEC: inc_dec(in); break;
    case XO_SHIFT: shift(in); break;
    case XO_MULDIV: mul_div(in); break;
    case XO_STR: string(in); break;
    case XO_NOP: T.host = T.hostin; break;
    case XO_MOV:
        if (in->a.kind == OPD_MEM) {
            address(in);
            store(in->size, operand(in, &in->b, in->size, true));
        } else if (in->b.kind == OPD_REG && in->size == 16) {
            if (in->a.reg != in->b.reg) {
                const int h = any16(in->b.reg);
                put16(in->a.reg, h, T.high[h]);
            }
        } else {
            const int h = operand(in, &in->b, in->size, true);
            result(&in->a, in->size, h, false);
        }
        break;
    case XO_LEA: {
        const int g = in->a.reg;
        if (in->mem_direct) { const int h = take(); constant(h, in->disp); put16(in->a.reg, h, false); break; }
        const int a = any16((unsigned)ea_first[in->mem_rm]);
        const int b = ea_second[in->mem_rm] >= 0 ? any16((unsigned)ea_second[in->mem_rm]) : 0;
        const int d = result_for(a, g);
        if (b) arm_dp_reg(E, DP_ADD, 1, d, a, b, SH_LSL, 0);
        if (in->disp || !b) op_imm(DP_ADD, d, b ? d : a, in->disp);
        put16(in->a.reg, d, true);
        break;
    }
    case XO_XCHG:
        if (in->a.kind == OPD_MEM) {
            address(in);
            const int m = load_r0(in->size);
            int r = operand(in, &in->b, in->size, true);
            /* the register first: the write may leave the trace */
            if (in->size == 8) {
                T.byte[r] = 0;
                put8(in->b.reg, m, true);
            } else {
                T.holds[r] &= (uint8_t)~(1u << in->b.reg);
                put16(in->b.reg, m, false);
            }
            store(in->size, r);
        } else if (in->size == 8) {
            const int a = get8(in->a.reg), b = get8(in->b.reg);
            T.byte[a] = T.byte[b] = 0;
            put8(in->a.reg, b, true);
            T.byte[b] = 0;
            put8(in->b.reg, a, true);
        } else if (in->a.reg != in->b.reg) {
            const int a = any16(in->a.reg), b = any16(in->b.reg);
            if (a == b) break;
            const bool ha = T.high[a], hb = T.high[b];
            put16(in->a.reg, b, hb);
            T.holds[a] &= (uint8_t)~(1u << in->a.reg);
            put16(in->b.reg, a, ha);
        }
        break;
    case XO_PUSH: push(operand(in, &in->b, 16, true)); break;
    case XO_POP:
        if (in->a.kind != OPD_REG) {    /* (no address has SP in it) */
            const int h = pop();
            T.locked = 0;
            use(h);
            address(in);
            store(16, h);
            break;
        }
        put16(in->a.reg, pop(), false);
        break;
    case XO_STK:
        if (in->sub != STK_LEAVE) { step(); break; }
        {
            const int b = any16(BP);
            put16(SP, b, T.high[b]);
            T.locked = 0;
            put16(BP, pop(), false);
        }
        break;
    case XO_SEG:
        switch (in->sub) {
        case SEG_PUSH: push(selector(in->sreg)); break;
        case SEG_POP: load_segment(in->sreg, pop()); break;
        case SEG_LOAD: load_segment(in->sreg, operand(in, &in->b, 16, false)); break;
        case SEG_STORE:
            if (in->a.kind == OPD_MEM) {
                address(in);
                store(16, selector(in->sreg));
            } else put16(in->a.reg, selector(in->sreg), false);
            break;
        default: {
            address(in);
            const int h = load_r0(16);
            int sel;
            if (T.mem == M_R0) { sel = take(); arm_ls_imm(E, LS_LDRH, sel, A_R0, 2); }
            else {
                sel = take();
                arm_dp_imm(E, DP_ADD, 1, A_R0, A_R0, 2);
                call_out(f16j_read16[sel], true);       /* r0 is linear */
            }
            put16(in->a.reg, h, false);
            load_segment(in->sreg, sel);
            break;
        }
        }
        break;
    case XO_MISC:
        switch (in->sub) {
        case MISC_CLD: break;
        case MISC_CBW: {
            const int h = get8(0);
            const int d = result_for(h, AX);
            sext(d, h, 8);
            put16(AX, d, true);
            break;
        }
        case MISC_CWD: {
            const int h = any16(AX), d = take();
            arm_sbfx(E, d, h, 15, 1);
            put16(DX, d, true);
            break;
        }
        case MISC_NOT: {
            if (in->a.kind == OPD_MEM) address(in);
            const int h = in->a.kind == OPD_MEM ? load_r0(in->size) : operand(in, &in->a, in->size, true);
            const int d = result_for(h, in->a.kind == OPD_REG && in->size == 16 ? in->a.reg : -1);
            arm_dp_reg(E, DP_ORN, 0, d, A_PC, h, SH_LSL, 0);
            result(&in->a, in->size, d, true);
            break;
        }
        case MISC_MOVZX: case MISC_MOVSX: {
            const int h = operand(in, &in->b, 8, false), d = result_for(h, -1);
            if (in->sub == MISC_MOVSX) sext(d, h, 8);
            else if (d != h) arm_mov(E, d, h);
            put16(in->a.reg, d, in->sub == MISC_MOVSX);
            break;
        }
        case MISC_XLAT: {
            const int b = any16(BX), a = get8(0);
            arm_dp_reg(E, DP_ADD, 1, A_R0, a, b, SH_LSL, 0);
            T.r0_seg = -1;
            if (in->mem_seg == 1) { step(); break; }
            T.mem = in->mem_seg ? M_R0 : M_ES;
            if (in->mem_seg) uxtah(A_R0, in->mem_seg == 3 ? A_R9 : A_R10, A_R0);
            T.locked = 0;
            put8(0, load_r0(8), true);
            break;
        }
        default: step(); break;
        }
        break;
    case XO_JCC: jcc(in); break;
    case XO_JMP: break;
    case XO_LOOP: case XO_JCXZ: {
        const bool loop = in->op == XO_LOOP;
        int h = any16(CX);
        if (loop) {
            const int d = result_for(h, CX);
            arm_dp_imm(E, DP_SUB, 1, d, h, 1);
            put16(CX, d, true);
            h = d;
        }
        if (in->target == fall) break;
        arm_dp_reg(E, DP_ORR, 1, A_R0, A_PC, h, SH_LSL, 16);
        T.r0_seg = -1;
        const bool taken = rec.next[T.i] == in->target;
        const int cond = loop ? C_NE : C_EQ;
        leave_if(taken ? cond ^ 1 : cond, taken ? fall : in->target, 0);
        break;
    }
    case XO_CALL: {
        const int h = take();
        constant(h, fall);
        push(h);
        break;
    }
    case XO_FAR: {
        const uint32_t cs = CS_OF(T.i), to = CS_OF(T.i + 1u);
        if (in->sub != FAR_RET) {
            if (to != cs) {
                constant(A_R0, to >> 4);
                call_out(f16j_setcs, true);
            }
            if (in->sub == FAR_CALL) {
                const int h = take();
                arm_mov32(E, h, cs << 12 | fall);
                save(SP);
                forget(SP);
                call_out(f16j_push32[h], true);
                site_here();
            }
            T.r0_seg = -1;
            break;
        }
        save(SP);
        call_out(f16j_popf, true);
        forget(SP);
        T.r0_seg = -1;
        if (in->b.imm) {
            const int h = any16(SP), d = result_for(h, SP);
            op_imm(DP_ADD, d, h, in->b.imm);
            put16(SP, d, true);
        }
        leave_unless(A_R0, to << 12 | rec.next[T.i], 0, EXIT_FAR);
        if (to != cs) {
            constant(A_R0, to >> 4);
            call_out(f16j_setcs, true);
        }
        break;
    }
    case XO_IND: {
        const int h = operand(in, &in->b, 16, false);
        if (in->sub == IND_CALL) {
            leave_unless(h, rec.next[T.i], in->ip, EXIT_AGAIN);
            const int r = take();
            constant(r, fall);
            push(r);
            break;
        }
        save_all();
        arm_mov(E, A_R0, h);
        call_out(f16j_goto, false);
        T.left = true;
        break;
    }
    case XO_RET: {
        /* on the path: the return address must be the recorded one */
        const bool last = T.i + 1u == T.n && (rec.next[T.i] != rec.head || rec.cs[T.n] != rec.head_cs);
        if (last && !in->b.imm) {
            save_all();
            call_out(f16j_ret, false);
            T.left = true;
            break;
        }
        const int a = pop();
        if (in->b.imm) {
            const int h = any16(SP), d = result_for(h, SP);
            op_imm(DP_ADD, d, h, in->b.imm);
            put16(SP, d, true);
        }
        if (last) {
            save_all();
            arm_mov(E, A_R0, a);
            call_out(f16j_goto, false);
            T.left = true;
        } else
            leave_unless(a, rec.next[T.i], 0, (unsigned)a);
        break;
    }
    default: step(); break;
    }
}

static void exit_to(uint32_t ip)
{
    arm_movw(E, A_R0, ip);
    call_out(f16j_link, true);
}

/* flags read after each instruction, backwards along the path */
static void live_flags(void)
{
    const uint32_t end = rec.next[T.n - 1u];
    const bool loop = end == rec.head && rec.cs[T.n] == rec.head_cs;
    unsigned live = loop ? 0 : flags_read_at(rec.cs[T.n], end, 2);
    for (unsigned pass = 0; pass < 2u; ++pass) {
        const unsigned start = live;
        for (unsigned i = T.n; i--;) {
            const x86_insn_t *const in = &rec.in[i];
            const uint32_t fall = (uint16_t)(in->ip + in->len);
            unsigned d, u;
            insn_flags(in, &d, &u);
            switch (in->op) {
            case XO_JCC: case XO_LOOP: case XO_JCXZ:
                if (!pass) T.need[i] = (uint8_t)flags_read_at(CS_OF(i), rec.next[i] == in->target ? fall : in->target, 2);
                break;
            case XO_RET: case XO_IND: T.need[i] = F_ALL; u = 0; break;
            case XO_FAR: T.need[i] = in->sub == FAR_RET ? F_ALL : 0; u = 0; break;
            default: if (!pass) T.need[i] = 0; break;
            }
            live |= T.need[i];
            T.need[i] = (uint8_t)live;
            live = (live & ~d) | u;
        }
        if (!loop || start == live)
            break;
    }
}

bool jit16_ready(void)
{
    if (!J) {
        home = jit16_arena(&home_size);
        if (home) J = jit16_memory(sizeof(*J));
        if (J) {
            memset(J, 0, sizeof(*J));
            jit16_on = true;
            jit16_move(home, home_size);
        }
    }
    return J != NULL;
}

void jit16_flush(void)
{
    if (!J)
        return;
    if (!jit16_busy) {
        jit16_reset();
        return;
    }
    /* A port handler, called from a trace or for the interpreter: no trace
     * is entered from here on, and one that waits for it ends after it. */
    memset(SLOTS, 0xFF, (N_SLOTS + JIT16_PROBES - 1u) * sizeof(jit16_slot_t));
    cpu_state.f16.killed = 1;
    rec.spoiled = jit16_stale = true;
}

void jit16_release(void)
{
    jit16_flush();
    jit16_on = false;
    J = NULL;
}

void jit16_reset(void)
{
    if (!J)
        return;
    jit16_stale = false;
    xlat_write_hi = 0;
    memset(J->tries, 0, sizeof(J->tries));      /* (fast32's traces have the same memory) */
    memset(J->need, 0, sizeof(J->need));
    forget_all();
}
/* None is on the stack. */
void jit16_move(uint8_t *where, uint32_t size)
{
    if (!J) return;
    if (n_traces) jit16_stats.flushes++;
    use_room(where, size);
    jit16_reset();
}
#ifndef JIT16_ENOUGH                            /* bytes of traces, to ask for more room */
#define JIT16_ENOUGH (arena_size / 4u * 3u)
#endif
bool jit16_full(void) { return J && (4u * start[n_traces] > JIT16_ENOUGH || n_traces > max_traces / 4u * 3u); }
void jit16_tick(uint32_t count) { tick(count); }

bool jit16_record_end(bool stuck)
{
    if (xlat_write_hi) jit16_code_written();
    rec.on = false;
    rec.refused |= stuck;
    if (!rec.n || rec.spoiled || jit16_stale)
        return false;
    jit16_stats.attempts++;
    if (!wins_room(4u + rec.n * 5u / 2u))
        return false;
    memset(&T, 0, __builtin_offsetof(__typeof__(T), call));
    T.failed = T.left = false;
    T.e.buf = T.code;
    T.e.cap = sizeof(T.code);
    T.n = rec.n;
    live_flags();
    /* SUBS.W r8, #n; IT MI; BLMI f16j_refill */
    T.r0_seg = -1;
    arm_e32(E, 0xF1B8, (uint16_t)(0x0800u | T.n));
    arm_e16(E, 0xBF48);
    call_out(f16j_refill, true);
    site(rec.head, 0);
    for (T.i = 0; T.i < T.n; ++T.i)
        translate_insn(&rec.in[T.i]);
    const uint32_t end = rec.next[T.n - 1u];
    save_all();
    uint32_t loop_at = UINT32_MAX;
    if (end == rec.head && rec.cs[T.n] == rec.head_cs) {
        if (!T.left) loop_at = arm_branch_slot(E);
    } else if (!T.left) {
        if (rec.refused) {
            arm_movw(E, A_R0, end);
            call_out(f16j_interp, false);
        } else
            exit_to(end);
    }
    for (unsigned k = 0; k < T.n_exits; ++k) {
        const exit_t *const x = &T.exit[k];
        const unsigned rest = x->rest + (x->reg == EXIT_AGAIN);
        arm_patch_branch(E, x->pos, E->pos, x->cond);
        if (rest) arm_dp_imm(E, DP_ADD, 0, A_R8, A_R8, rest);
        if (x->reg == EXIT_AGAIN) {
            arm_movw(E, A_R0, x->ip);
            call_out(f16j_interp, false);
        } else if (x->reg & EXIT_FAR) {
            call_out(f16j_far, false);
        } else if (x->reg) {
            arm_mov(E, A_R0, x->reg);
            call_out(f16j_goto, false);
        } else {
            exit_to(x->ip);
        }
    }
    if (loop_at != UINT32_MAX) arm_patch_branch(E, loop_at, 0, C_AL);
    if (E->pos & 2u) arm_e16(E, 0xBF00);
    const uint32_t len = E->pos;
    if (T.failed || E->full)
        return false;
    range_t range[RANGES];
    unsigned n_ranges = 0;
    for (unsigned i = 0; i < T.n; ++i) {
        const uint32_t lo = CS_OF(i) + rec.in[i].ip, hi = lo + rec.in[i].len;
        if (n_ranges && range[n_ranges - 1u].hi == lo) range[n_ranges - 1u].hi = hi;
        else if (n_ranges < RANGES) range[n_ranges++] = (range_t){ lo, hi };
        else return false;
    }
    const uint32_t fact_words = FACT_WORDS(FACTS_SIZE(n_ranges, T.n_sites) + 3u), words = MOST(len / 4u + 1u, fact_words);
    if (!wins_room(words))
        return false;
    unsigned id = 0;
    while (HEATS[id] != FREE) ++id;
    trace_t *const t = TRACE_AT(n_traces);
    t->n_ranges = (uint8_t)n_ranges;
    memcpy(t->range, range, n_ranges * sizeof(range_t));
    for (unsigned r = 0; r < t->n_ranges; ++r) mark(t->range[r].lo, t->range[r].hi);
    t->base = rec.head_cs;
    t->ip = (uint16_t)rec.head;
    t->len = (uint16_t)len;
    t->n = (uint8_t)T.n;
    t->body = 0;
    for (unsigned i = 0, depth = 0; i < T.n && !t->body; ++i) {
        const x86_insn_t *const in = &rec.in[i];
        if (in->op == XO_CALL || (in->op == XO_FAR && in->sub == FAR_CALL) || (in->op == XO_IND && in->sub == IND_CALL)) ++depth;
        else if ((in->op == XO_RET || (in->op == XO_FAR && in->sub == FAR_RET)) && !depth--) t->body = (uint8_t)(i + 1u);
    }
    t->live = 1;
    t->n_sites = (uint8_t)T.n_sites;
    memcpy(SITES(t), T.site, T.n_sites * sizeof(site_t));
    const uint32_t at = (uint32_t)(uintptr_t)arena + 4u * start[n_traces] + 4u;
    put_code(at - 4u, id | rec.head << 16);
    memcpy((void *)(uintptr_t)at, T.code, len);
    memset((void *)(uintptr_t)(at + len), 0, 4u * words - 4u - len);    /* (compact() reads it) */
    for (unsigned k = 0; k < T.n_calls; ++k)
        put_code(at + T.call[k].pos, branch_bits(at + T.call[k].pos, T.call[k].to, T.call[k].link));
    xlat_sync_code((void *)(uintptr_t)(at - 4u), len + 4u);
    number[n_traces] = (uint16_t)id;
    start[n_traces + 1u] = (uint16_t)(start[n_traces] + words);
    n_traces++;
    const uint32_t heat = rec.jumps * T.n * JIT16_WORTH / 128u;
    /* (a period adds up to JIT16_PERIOD * 8: it never becomes FREE) */
    HEATS[id] = (uint16_t)(heat < 0x9000u ? heat : 0x9000u);
    enter(rec.head_cs, rec.head, at | 1u);
    jit16_stats.traces++;
    jit16_stats.insns += T.n;
    jit16_stats.bytes += len;
    jit16_stats.live++;
    return true;
}

#if defined(XLAT_HOST_TEST)
#include <stdio.h>
void jit16_dump(const char *name)
{
    FILE *f = fopen(name, "w");
    for (unsigned k = 0; k < n_traces; ++k) {
        const trace_t *const t = TRACE_AT(k);
        fprintf(f, "%x %x %05X:%04X %u insns%s", (uint32_t)(uintptr_t)arena + 4u * start[k] + 4u, t->len, t->base, t->ip, t->n, t->live ? "" : " dead");
        for (unsigned r = 0; r < t->n_ranges; ++r) fprintf(f, " %05X-%05X", t->range[r].lo, t->range[r].hi);
        fprintf(f, "\n");
    }
    fwrite("\n", 1, 1, f);
    fclose(f);
    char code[256];
    snprintf(code, sizeof(code), "%s.bin", name);
    if (!(f = fopen(code, "wb"))) return;
    fwrite(arena, 1, arena_size, f);
    fclose(f);
}
#endif
#endif
