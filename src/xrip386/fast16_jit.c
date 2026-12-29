/*
 * Traces for fast16: hot paths of real-mode code as Cortex-M33 code in SRAM.
 *
 * A trace is the path the guest just took from a hot jump target (Dynamo's
 * "next executing tail"): up to JIT16_MAX instructions, through jumps, calls
 * and returns, with an exit where a branch goes the other way. It runs on
 * the state of fast16 (fast16_m33.S), with the guest's registers in the host's
 * and DS and SP as host addresses; flags are computed only where something on
 * the path or behind an exit reads them. What is not translated here, a trace
 * has the interpreter do (f16j_step), or it ends there.
 *
 * Exits are linked to other traces when they are first taken. Written code
 * kills its traces. The arena is small: a new trace takes the place of the
 * neighbours that ran the least of late, if it promises more.
 *
 * In 16-bit protected mode (Win16 programs under WINN; `prot`) a segment is a
 * selector whose descriptor is anywhere. What a trace needs to know of its
 * code segment has a number (code_id()), and that is what tells traces apart.
 * There are traces only where DS and SS are plain memory without code; their
 * loads of segment registers look at the descriptor each time (f16p_...()).
 */
#if FAST16_JIT
#include "platform.h"
#include "cpu.h"
#include "fast16_jit.h"
#include "../fdos/xlat/xlat_internal.h"
#include "../vga.h"             /* VGA_LENDS */
#if EMULATE_LTEMS
#include "../ems.h"             /* EMS_WINDOW() */
#endif
#include <string.h>

#if FAST32 && defined(NO_PAGING)
#define X87_TRACES 1            /* fast16_x87.inl; x87_fast.inl is there */
#else
#define X87_TRACES 0
#endif
#define JIT16_CODE  4096u       /* bytes of one trace, at most */
#define JIT16_WINDOW 976u       /* MARGIN of fast16_m33.S */
#define LIMIT8  0xA0000u
#define LIMIT16 0x9F000u

/* cpu_state, from r9; fast16_m33.S checks them */
#define S_ES 72
#define S_CS 76
#define S_RES 96
#define S_NZ 100
#define S_DST 104
#define S_MAPH 172
#define S_SEG 196
#define S_ESH 208
#define S_SSH 212
#define S_ID 222                /* protected mode: code_id() */
#define S_EDGE 236
enum { AX, CX, DX, BX, SP, BP, SI, DI };

/* fast16_m33.S. _b: in traces that look for marks before they store */
extern void f16j_refill(void), f16j_link(void), f16j_link_b(void), f16j_goto(void), f16j_goto_b(void), f16j_far(void), f16j_far_b(void),
    f16j_interp(void), f16j_step(void), f16j_setsp(void), f16j_spcheck(void), f16j_string(void), f16j_out8(void), f16j_out16(void), f16j_in8(void),
    f16j_setds(void), f16j_setds_b(void), f16j_setds_ba(void),
    f16j_eread8(void), f16j_eread16(void), f16j_eread32(void), f16j_ewrite8(void), f16j_ewrite16(void), f16j_dwrite8(void), f16j_dwrite16(void),
    f16j_adc8(void), f16j_adc16(void), f16j_sbb8(void), f16j_sbb16(void),
    f16j_shl8(void), f16j_shl16(void), f16j_shr8(void), f16j_shr16(void), f16j_sar8(void), f16j_sar16(void);
#if FAST32
/* the same for protected mode, only with fast32_16 */
extern void f16p_link(void), f16p_goto(void), f16p_setes(void), f16p_les(void), f16p_setds(void), f16p_lds(void), f16p_codeseg(void),
    f16p_eread8(void), f16p_eread16(void), f16p_eread32(void), f16p_ewrite8(void), f16p_ewrite16(void);
static bool prot;                       /* the traces are of protected mode */
#else
#define prot false
#endif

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
        if (in->sub == 4 && in->size != 32) d = F_ALL;
        else if (in->sub == 4 || in->sub == 5 || in->sub >= MULDIV_IMUL3) d = F_C | F_O;
#if defined(JIT16_EXACT) || defined(JIT16_FRAMES)       /* tools/fast16_test */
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
    case XO_INTERP: case XO_RET: case XO_IND: case XO_FAR: u = F_ALL; break;
#if defined(JIT16_EXACT) || defined(JIT16_FRAMES)       /* and in protected mode these; #NM, too */
    case XO_FPU: u = F_ALL; break;
    case XO_IO: if (prot) u = F_ALL; break;
    case XO_SEG: if (prot && in->sub != SEG_PUSH && in->sub != SEG_STORE) u = F_ALL; break;
#endif
    default: break;
    }
    *def = d;
    *use = u;
}

/* The flags the code at linear address base + ip may read before it writes them. */
static bool code_there(uint32_t at);
static unsigned flags_read_at(uint32_t base, uint32_t ip, unsigned depth)
{
    unsigned open = F_ALL, live = 0;
    for (unsigned n = 0; n < 12u; ++n) {
        x86_insn_t in;
        if (ip > 0xFC00u || !code_there(base + ip) || !x86_decode_wide(fast_memory + base + ip, (uint16_t)ip, &in))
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
/* A call out of a trace, by its return address: the next instruction, and how
 * many the trace has left */
typedef struct { uint16_t off, ip, cs; uint8_t rest; } site_t;
/* In PSRAM, where its code is in the arena, times 1/2. (Some need more: the
 * trace is as long then as makes them fit) */
typedef struct { uint32_t lo, hi; } range_t;
typedef struct {
    uint32_t base;              /* bit 0: its kind (KIND_BIT); or as rec.id */
    uint16_t len, ip;
    uint8_t live, n, n_sites, n_ranges;
    uint8_t body;               /* so many instructions from a function's start to its RET; or 0 */
    range_t range[];            /* then its sites */
} trace_t;
#define RANGES 12u
#define FACTS(words) ((words) * 2u)
#define FACT_WORDS(bytes) (((bytes) + 1u) / 2u)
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
#if defined(XLAT_HOST_TEST) || FAST32          /* (with FAST32 the arena takes all of that) */
#define IN_RAM_4_EXT
#else
#define IN_RAM_4_EXT __attribute__((section(".bss.ram_4_ext.fast16_jit")))
#endif
uint16_t jit16_start[JIT16_TRACES + 1u] IN_RAM_4_EXT, jit16_number[JIT16_TRACES] IN_RAM_4_EXT;
#define PLACE jit16_place

/* A trace that begins where DS and SS have no translated code within their 64
 * KB stores without a look; others look at the marks. (NONE: no traces) */
enum { KIND_NONE, KIND_CLEAN, KIND_MARKS };
#define KIND_BIT(kind) ((kind) == KIND_MARKS ? 1u : 0u)

/* In PSRAM */
struct rec {
    uint32_t head_cs, head;     /* bit 0 of its base: its kind; or as id */
    unsigned n, through;        /* through: heads of traces do not end it before that */
    uint32_t jumps;             /* to it, at least */
    uint8_t kind, end_kind;     /* of the trace, and of where it goes on */
    bool refused;               /* it ended at an instruction that no trace takes */
    bool on, spoiled;           /* recording; and what is recorded was written */
    x86_insn_t in[JIT16_MAX];
    uint32_t cs[JIT16_MAX + 1u];        /* base of each, and of the end */
    uint32_t id[JIT16_MAX + 1u];        /* protected mode: code_id() of each << 16 */
    uint16_t next[JIT16_MAX];
    bool clean[JIT16_MAX];      /* ES was loaded, and is S_ESH now, not 0 */
};
typedef struct { uint16_t pos; uint8_t link; uint32_t to; } call_t;
/* Behind the path: where a branch goes the other way */
enum { X_IP, X_AGAIN, X_ES, X_GOTO, X_OUT, X_CALL, X_FAR, X_FAR_OUT, X_FAR_CALL };
typedef struct {
    uint16_t at, ip;            /* the branch */
    uint8_t cond, rest, kind;
    uint8_t reg;                /* X_GOTO, X_OUT, X_CALL: with the IP; X_FAR*: CS:IP; X_ES: S_ESH must be 0 */
    uint8_t high, late, need;   /* late: number of the operation whose flags are not in memory */
    uint32_t cs, state_cs;      /* the guest's, and S_CS (protected mode: S_MODE) */
} exit_t;
/* and the rare ways of accesses */
enum { V_REG, V_BYTE, V_IMM, V_SP, V_SELECTOR };    /* V_BYTE: bits 8 to 15 */
typedef struct { uint8_t kind, reg; uint16_t imm; } value_t;
enum { S_LOAD, S_STORE, S_MARKED, S_CHANGE, S_READ };     /* S_READ: S_CHANGE that only loads */
typedef struct {
    uint16_t at, back, disp;
    uint8_t cond, kind, size, i, reg, mem_direct, mem_rm;
    uint8_t advance;            /* S_STORE: these registers, before it */
    uint8_t host;               /* back there: HOST_*, */
    uint8_t lr;                 /* T.lr, */
    bool no_es;                 /* r0 = 0 for ES, */
    bool saved, x87_r1;         /* T.saved, T.x87_r1, */
    uint32_t cs;                /* and S_CS */
    value_t value;
    uint32_t wide;              /* V_WIDE_IMM */
} stub_t;
enum { L_ADD, L_SUB, L_LOGIC, L_TEST, L_INC, L_DEC };
typedef struct { uint8_t op, size; bool undo; x86_opd_t a, b; } late_t;
enum { HOST_NONE, HOST_SUB, HOST_ADD };     /* the host's flags are x86's; C inverted or not */
enum { LR_NONE, LR_FRAME, LR_CPU };         /* lr = SS:BP; the CPU's registers (fast16_wide.inl) */
enum { R0_NONE, R0_ES, R0_SEGMENT };        /* r0 = S_ESH, not 0; or a segment (R0_SEGMENT + it) + r0_disp */
/* (one that needs more is not translated) */
#define SITES_MAX (JIT16_MAX * 3u)
#define CALLS (JIT16_MAX * 5u)
#define EXITS (JIT16_MAX + 16u)
#define STUBS (JIT16_MAX + 32u)
struct translation {
    arm_emit_t e;
    unsigned n, i;
    /* flags read behind each: on the path, where its exit leads, and all */
    uint8_t on[JIT16_MAX], out[JIT16_MAX], need[JIT16_MAX];
    uint8_t high, zero8;        /* guest registers with garbage above bit 15; with bits 8 to 15 = 0 */
    uint8_t host, hostin;       /* after this instruction, and before it */
    bool carry;                 /* the next one takes C from the host's flags */
    uint8_t late;               /* X_IP exits: this operation's flags (late_t, + 1) */
    bool quiet;                 /* the host's flags must stay */
    bool marks;                 /* KIND_MARKS */
    uint8_t lr;                 /* LR_* */
    bool es;                    /* S_ESH is not 0 */
    /* fast16_x87.inl: r0 to r3 are on the stack; it was looked whether there is
     * an x87, and at its CW; CW was one for x87_quick.inc; r1 = S_FPU */
    bool saved, x87, x87_mode, doubles, x87_r1;
    uint8_t r0;                 /* R0_* */
    uint16_t r0_disp;
    uint32_t cs;                /* S_CS */
    unsigned n_calls, n_exits, n_sites, n_stubs, n_late;
    bool failed, left;          /* left: nothing follows the last instruction */
    call_t call[CALLS];
    exit_t exit[EXITS];
    site_t site[SITES_MAX];
    stub_t stub[STUBS];
    late_t lates[JIT16_MAX];
    uint8_t code[JIT16_CODE];
};
#ifndef JIT16_BIG_HOT           /* the same with much room */
#define JIT16_BIG_HOT 75u
#endif
#ifndef JIT16_BIG_PERIOD
#define JIT16_BIG_PERIOD 9216u
#endif
#ifndef JIT16_BIG_TRACES
#define JIT16_BIG_TRACES 1300u
#define JIT16_BIG_SLOTS 2048u
#endif
#define BIG_TRACES(size) JIT16_BIG_TRACES
#define BIG_SLOTS(size) JIT16_BIG_SLOTS
#if FAST32
/* Protected mode: a code segment. Its descriptor as it was, where that is (on
 * the host), and the selector | context << 16 */
struct code { uint32_t lo, hi, where, selector; };
#endif
static struct jit16_memory {
    struct rec path;
    struct translation t;
    uint8_t facts[FACTS(JIT16_ROOM / 4u) + 4u] __attribute__((aligned(4)));
    /* by address, in this period: attempts, and how many jumps would do */
    uint8_t tries[1u << JIT16_COUNT_BITS];
    uint16_t need[1u << JIT16_COUNT_BITS];
    uint16_t to[MOST(JIT16_TRACES, JIT16_BIG_TRACES)];      /* compact() */
    uint32_t bare_lo, bare_hi;          /* code_written() */
#if FAST32
    struct code code[256];              /* by number */
    unsigned n_code;
    uint32_t context[8][4];             /* the descriptor tables: GDTR, LDTR */
    unsigned n_contexts;
#endif
} *J;
const uint32_t jit16_memory_size = sizeof(struct jit16_memory);
#if VGA_LENDS                   /* behind it is what the lent memory had */
_Static_assert(sizeof(struct jit16_memory) <= JIT32_MEMORY, "");
#endif
bool jit16_busy, jit16_on, jit16_stale;
#define rec (J->path)
#define CS_OF(i) rec.cs[i]
static uint32_t state_of(unsigned i) { return prot ? rec.id[i] : rec.cs[i]; }          /* S_CS, or S_MODE */
static uint32_t selector_of(unsigned i)
{
#if FAST32
    if (prot) return J->code[rec.id[i] >> 16].selector & 0xFFFFu;
#endif
    return CS_OF(i) >> 4;
}
#define T (J->t)
#define ROOM JIT16_ROOM
#define TRACE_AT(k) ((trace_t *)(void *)(J->facts + (FACTS((uint32_t)start[k]) + 3u & ~3u)))
#define RANGE(t, r) ((t)->range[r])
#define SITES(t) ((site_t *)(void *)((t)->range + (t)->n_ranges))
#define SITE(t, i) (SITES(t)[i])
#define FACTS_SIZE(ranges, sites) (sizeof(trace_t) + (ranges) * sizeof(range_t) + (sites) * sizeof(site_t))
#define MOVE_FACTS(k, to) memmove(J->facts + (FACTS((uint32_t)(to)) + 3u & ~3u), t, FACTS_SIZE(t->n_ranges, t->n_sites))
#define HOT (max_traces > JIT16_TRACES ? JIT16_BIG_HOT : JIT16_HOT)
#define PERIOD (max_traces > JIT16_TRACES ? JIT16_BIG_PERIOD : JIT16_PERIOD)
#define BATCH (max_traces > JIT16_TRACES ? JIT32_BATCH : JIT16_BATCH)
#define KNOWS_FULL true          /* (fast32 has more room, and hardly a refusal) */

#define HEAD 4u
#define STATS jit16_stats
static uint32_t movw_r0(uint32_t ip);
#define UNLINKED(at, x) movw_r0(*(const uint16_t *)(const void *)((x) + 2u))
#define SKIP(hw2, to) 0u

static uint32_t tag_of(uint32_t base, uint32_t ip) { return prot ? ip | base : ip | (base & ~1u) << 12; }
#define LINEAR(base) ((base) & ~1u)
/* As in fast16_m33.S: KIND_B, and .Lp_seen */
static uint32_t hash_of(uint32_t base, uint32_t ip, uint32_t kinds)
{
    if (prot) return (ip | base) + ((ip | base) >> 11);
    return LINEAR(base) + ip + (base & 1u) * kinds;
}
#define HASH(base, ip) hash_of(base, ip, 256u)
#define COUNT_HASH(base, ip) hash_of(base, ip, 0u)

#include "jit_traces.inl"

/* A call out of a trace returned to ret: IP of the next instruction |
 * (instructions of the trace after this one) << 16 */
uint32_t __attribute__((used)) jit16_where(uint32_t ret)
{
    const site_t *const s = site_at(ret);
    return s->ip | (uint32_t)s->rest << 16;
}
/* The same, and the interpreter goes on there */
uint32_t __attribute__((used)) jit16_leave(uint32_t ret)
{
    const site_t *const s = site_at(ret);
    if (prot) cpu_state.t16.mode = (uint32_t)s->cs << 16;
    else cpu_state.segment_base[regcs] = (uint32_t)s->cs << 4;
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

/* To another trace, and to where one may be */
static void (*link_to(bool marks))(void)
{
#if FAST32
    if (prot) return f16p_link;
#endif
    return marks ? f16j_link_b : f16j_link;
}
static void (*goto_to(bool marks))(void)
{
#if FAST32
    if (prot) return f16p_goto;
#endif
    return marks ? f16j_goto_b : f16j_goto;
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
    const uint32_t at = host_at(start[k]) + 4u;
    jit16_slot_t *const s = slot_of(t->base, t->ip);
    if (s && (s->code & ~1u) == at)
        s->tag = GONE;
    put_code(at, movw_r0(t->ip));
    put_code(at + 4u, branch_bits(at + 4u, (uint32_t)(uintptr_t)link_to(t->base & 1u), true));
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
    if ((prot || !jit16_lent) && code_written(lo, hi)) cpu_state.f16.killed = 1;
}

/* ---- recording ---- */
#define LOWSEG 0x8F000u         /* fast16_m33.S: DS and SS */
static bool x87_ok(const x86_insn_t *in);               /* fast16_x87.inl */
#if FAST32
#include "fast16_prot.inl"
#endif
static bool code_there(uint32_t at)     /* and 16 bytes from there on */
{
#if FAST32
    if (prot) return at < LIMIT8 - 16u || at - 0x100000u < extended - 16u;
#endif
    return at <= LIMIT16 - 16u;
}
/* lo to hi has translated code (or did): which segments reach it */
void jit16_marked(uint32_t lo, uint32_t hi)
{
    if (prot) return;                   /* (they have something else there) */
    uint16_t *const edge = cpu_state.t16.edge;
    lo &= ~((1u << XLAT_CODE_BLOCK_SHIFT) - 1u);
    hi = (hi | ((1u << XLAT_CODE_BLOCK_SHIFT) - 1u)) + 1u;
    if (hi > 0x100000u) hi = 0x100000u;
    if (lo >= hi) return;
    const uint32_t last = (hi - 1u) >> 4;
    bool changed = edge[last >> 8] < last;
    if (changed) edge[last >> 8] = (uint16_t)last;
    for (uint32_t p = lo > 0x10010u ? (lo - 0x10010u) >> 12 : 0u; p < last >> 8; ++p)
        if (edge[p] != 0xFFFFu) { edge[p] = 0xFFFFu; changed = true; }
    if (changed) cpu_state.t16.known[0] = ~0u;
}
void jit16_unmarked(void)
{
#if FAST32
    if (prot) { forget_segments(); return; }
#endif
    uint16_t *const edge = cpu_state.t16.edge;
    for (unsigned p = 0; p < 256u; ++p) edge[p] = p < LOWSEG >> 12 ? 0 : 0xFFFFu;
    cpu_state.t16.known[0] = ~0u;
}
/* As .Lj_known */
static unsigned kind_now(void)
{
#if FAST32
    if (prot) return known_plain() ? KIND_CLEAN : KIND_NONE;
#endif
    const uint32_t ss = cpu_state.segment_base[regss], ds = cpu_state.segment_base[regds];
    if (ss > LOWSEG || ds > LOWSEG || ss != (uint32_t)cpu_state.selector[regss] << 4 || ds != (uint32_t)cpu_state.selector[regds] << 4)
        return KIND_NONE;
    const uint16_t *const edge = cpu_state.t16.edge;
    return ss >> 4 > edge[ss >> 12] && ds >> 4 > edge[ds >> 12] ? KIND_CLEAN : KIND_MARKS;
}
static void mark(uint32_t lo, uint32_t hi)
{
#if FAST32
    if (prot) { mark_protected(lo, hi); return; }
#endif
    /* (what writes looks at its first byte only: up to 8 of them) */
    for (uint32_t b = (lo > 7u ? lo - 7u : 0u) >> XLAT_CODE_BLOCK_SHIFT; b <= (hi - 1u) >> XLAT_CODE_BLOCK_SHIFT; ++b)
        xlat_code_map[b >> 3] |= (uint8_t)(1u << (b & 7u));
    jit16_marked(lo, hi);
}
bool jit16_record_begin(uint32_t base, uint32_t ip)
{
    rec.through = 0;
    unsigned kind = kind_now();
#if FAST32
    if (prot) {
        const uint32_t id = f16p_here();
        rec.kind = rec.end_kind = (uint8_t)kind;
        return kind && id && record_begin(id, ip);
    }
#endif
    for (unsigned s = regss; s <= regds; ++s)       /* (its own marks count) */
        if (kind && base + ip + 16u > cpu_state.segment_base[s] && base + ip < cpu_state.segment_base[s] + 0x10010u) kind = KIND_MARKS;
    rec.kind = rec.end_kind = (uint8_t)kind;
    return kind && record_begin(base | KIND_BIT(kind), ip);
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
/* fast16_wide.inl */
static bool is_wide(const x86_insn_t *in) { return in->size == 32 || (in->op == XO_MISC && in->local); }
static bool wide_ok(const x86_insn_t *in);
/* 0: no. 1: fast16 runs it, 2: XRIP does. */
unsigned jit16_record_insn(uint32_t base, uint32_t ip)
{
    x86_insn_t *const in = &rec.in[rec.n];
    uint32_t key = base | KIND_BIT(rec.kind);
    rec.cs[rec.n] = base;
#if FAST32
    if (prot) key = rec.id[rec.n] = f16p_here();
#endif
    if (rec.n >= JIT16_MAX || (rec.n && slot_of(key, ip) && !inlines(key, ip)))
        return 0;
    rec.refused = true;
#if FAST32
    if (prot) {
        if (!key || !record_protected(base + ip, ip, in)) return 0;
        rec.refused = false;
        mark(base + ip, base + ip + in->len);
        rec.on = true;
        return is_wide(in) && wide_ok(in) ? 2 : 1;
    }
#endif
    unsigned how = 1;
    if (ip >= 0x10000u - JIT16_WINDOW || base + ip >= LIMIT8 - JIT16_WINDOW ||
        !x86_decode_wide(fast_memory + base + ip, (uint16_t)ip, in))
        return 0;
    if (in->pad) x86_decode_pad(fast_memory + base + ip, (uint16_t)ip, 1, in);  /* one by one */
    if (in->op == XO_FPU && !x87_ok(in)) return 0;
    if (is_wide(in)) {
        if (!wide_ok(in)) return 0;
        how = 2;
    }
    switch (in->op) {
    case XO_LOOPCC: return 0;
    case XO_MISC:
        if (in->sub == MISC_STD) return 0;
        if (in->sub == MISC_MOVZX || in->sub == MISC_MOVSX) how = 2;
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
    const unsigned kind = kind_now();
    if (next == in->ip && in->op == XO_STR)
        return false;               /* a long REP goes on: not a part of the trace */
#if FAST32
    if (prot) {
        const uint32_t id = f16p_here();
        if (!goes_on(in, base, next, id)) { rec.refused = true; return false; }
        rec.clean[rec.n] = cpu_state.t16.es_host != 0;
        rec.id[rec.n + 1u] = id;
    } else
#endif
    {
        /* #DE of a 32-bit one, which XRIP ran: this is the handler */
        if (in->op == XO_MULDIV && (base != rec.cs[rec.n] || next != (uint16_t)(in->ip + in->len))) { rec.refused = true; return false; }
        const uint32_t es = cpu_state.selector[reges];
        rec.clean[rec.n] = es > cpu_state.t16.edge[es >> 8];
    }
    rec.next[rec.n++] = (uint16_t)next;
    rec.cs[rec.n] = base;
    if (kind != rec.kind) {
        rec.end_kind = (uint8_t)kind;
        /* (else its own marks did that) */
        if (in->op != XO_SEG || in->sreg != 3u || in->sub == SEG_PUSH || in->sub == SEG_STORE) rec.spoiled = true;
        return false;
    }
    if (rec.spoiled || (next == rec.head && base == rec.cs[0] && state_of(rec.n) == state_of(0)))
        return false;
    switch (in->op) {
    case XO_JCC: case XO_JMP: case XO_LOOP: case XO_JCXZ:
        return next > in->ip;       /* a loop: its head gets its own trace */
    case XO_IND: return in->sub == IND_CALL;
    case XO_FAR: return in->sub != FAR_JMPM;
    default: return true;
    }
}

/* ---- translation ----
 * r1-r4 AX CX DX BX, r5-r7 BP SI DI, r10 SP as a host address, r11 DS (the
 * same), r8 instructions left, r9 cpu_state; r0, r12, lr are free. See
 * fast16_m33.S for what holds between traces. */
#define E (&T.e)
#define S16(value) ((int32_t)(int16_t)(value))
#define ST A_R9
#define STACK A_R10
#define DATA A_R11
static const uint8_t reg_of[8] = { A_R1, A_R2, A_R3, A_R4, STACK, A_R5, A_R6, A_R7 };
#define BIT(g) (1u << (g))

static void call_out(void (*to)(void), bool link)
{
    if (T.n_calls >= CALLS) { T.failed = true; return; }
    T.call[T.n_calls++] = (call_t){ (uint16_t)E->pos, link, (uint32_t)(uintptr_t)to };
    arm_e32(E, 0xBF00, 0xBF00);
    T.lr = LR_NONE;
    T.r0 = R0_NONE;
}
/* The call before may leave the trace: next instruction, how many are left. */
static void site(unsigned i, uint32_t ip, unsigned rest)
{
    if (T.n_sites >= SITES_MAX) { T.failed = true; return; }
    T.site[T.n_sites++] = (site_t){ .off = (uint16_t)E->pos, .ip = (uint16_t)ip, .cs = (uint16_t)(prot ? rec.id[i] >> 16 : rec.cs[i] >> 4), .rest = (uint8_t)rest };
}
static void site_behind(unsigned i) { site(i + 1u, rec.next[i], T.n - 1u - i); }

/* ---- emitting ---- */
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
static void mov(int d, int m) { if (d != m) arm_mov(E, d, m); }
/* d = m >> n, flags as they like */
static void lsr(int d, int m, int n) { arm_dp_reg(E, DP_ORR, !T.quiet, d, A_PC, m, SH_LSR, n); }
static void lsls(int d, int m, int n) { arm_dp_reg(E, DP_ORR, 1, d, A_PC, m, SH_LSL, n); }

static const uint16_t ls_low[] = { [LS_STR] = 0xF840, [LS_STRB] = 0xF800, [LS_STRH] = 0xF820,
                                   [LS_LDR] = 0xF850, [LS_LDRB] = 0xF810, [LS_LDRH] = 0xF830 };
static void ls(int kind, int t, int n, int32_t offset)      /* -255 to 4095 */
{
    if (offset >= 0) arm_ls_imm(E, kind, t, n, (uint32_t)offset);
    else arm_e32(E, (uint16_t)(ls_low[kind] | n), (uint16_t)(t << 12 | 0x0C00 | -offset));
}
static void state(int kind, int t, unsigned offset) { arm_ls_imm(E, kind, t, ST, offset); }
static void push(int t) { arm_e32(E, 0xF820 | STACK, (uint16_t)(t << 12 | 0x0D02)); }       /* STRH t, [STACK, #-2]! */
static void push32(int t) { arm_e32(E, 0xF840 | STACK, (uint16_t)(t << 12 | 0x0D04)); }
static void pop(int t) { arm_e32(E, 0xF830 | STACK, (uint16_t)(t << 12 | 0x0B02)); }        /* LDRH t, [STACK], #2 */
static void pop32(int t) { arm_e32(E, 0xF850 | STACK, (uint16_t)(t << 12 | 0x0B04)); }

/* d = n + the signed 16 bits of k */
static void add_to(int d, int n, uint32_t k)
{
    const int32_t v = S16(k);
    const uint32_t m = (uint32_t)(v < 0 ? -v : v);
    if (!v) mov(d, n);
    else if (arm_dp_imm(E, v < 0 ? DP_SUB : DP_ADD, !T.quiet, d, n, m)) {}
    else if (v < 0) arm_subw(E, d, n, m);
    else arm_addw(E, d, n, m);
}
/* d = n op the 16-bit k, garbage above but after AND; t is lost */
static void op_imm(int op, int d, int n, uint32_t k, int t)
{
    if (op == DP_ADD || op == DP_SUB) { add_to(d, n, op == DP_ADD ? k : 0u - k); return; }
    if (op == DP_AND && k == 0xFFu) { arm_ubfx(E, d, n, 0, 8); return; }
    if (arm_dp_imm(E, op, 0, d, n, k)) return;
    if ((op == DP_ADC || op == DP_SBC) && arm_dp_imm(E, op, 0, d, n, (uint32_t)S16(k))) return;
    arm_mov32(E, t, k);
    arm_dp_reg(E, op, !T.quiet && op != DP_ADC && op != DP_SBC, d, n, t, SH_LSL, 0);
}
/* CMP n, k */
static void compare_imm(int n, uint32_t k, int t)
{
    if (arm_dp_imm(E, DP_SUB, 1, A_PC, n, k)) return;
    arm_mov32(E, t, k);
    arm_dp_reg(E, DP_SUB, 1, A_PC, n, t, SH_LSL, 0);
}

/* ---- registers ---- */
static void wrote(unsigned g, bool high)        /* g has a new value */
{
    T.high = (uint8_t)(high ? T.high | BIT(g) : T.high & ~BIT(g));
    T.zero8 &= (uint8_t)~BIT(g);
    if (g == BP && T.lr == LR_FRAME) T.lr = LR_NONE;
}
static void clean(unsigned g)
{
    if (T.high & BIT(g)) arm_uxth(E, reg_of[g], reg_of[g]);
    T.high &= (uint8_t)~BIT(g);
}
static void clean_all(uint8_t high) { for (unsigned g = 0; g < 8u; ++g) if (high & BIT(g)) arm_uxth(E, reg_of[g], reg_of[g]); }
/* Its value, garbage above; SP into t */
static int low16(unsigned g, int t)
{
    if (g != SP) return reg_of[g];
    state(LS_LDR, t, S_SSH);
    arm_dp_reg(E, DP_SUB, 0, t, STACK, t, SH_LSL, 0);
    return t;
}
static int zext16(unsigned g, int t)
{
    if (g != SP) { clean(g); return reg_of[g]; }
    low16(g, t);
    arm_uxth(E, t, t);
    return t;
}
static int low8(unsigned r, int t)              /* garbage above */
{
    if (r < 4u) return reg_of[r];
    lsr(t, reg_of[r - 4u], 8);
    return t;
}
static int zext8(unsigned r, int t)
{
    const unsigned g = r & 3u;
    if (r < 4u && T.zero8 & ~T.high & BIT(g)) return reg_of[g];
    if (r >= 4u && !(T.high & BIT(g))) lsr(t, reg_of[g], 8);
    else arm_ubfx(E, t, reg_of[g], r < 4u ? 0 : 8, 8);
    return t;
}
/* The low byte of h; extended: nothing above */
static void set8(unsigned r, int h, bool extended)
{
    const unsigned g = r & 3u;
    if (r < 4u && T.zero8 & BIT(g)) {
        if (extended) mov(reg_of[g], h); else arm_ubfx(E, reg_of[g], h, 0, 8);
        T.high &= (uint8_t)~BIT(g);
    } else {
        arm_bfi(E, reg_of[g], h, r < 4u ? 0 : 8, 8);
        if (r >= 4u) T.zero8 &= (uint8_t)~BIT(g);
    }
}
/* SP = r12 */
static void set_sp(void)
{
    call_out(f16j_setsp, true);
    site_behind(T.i);
}
static void check_sp(void)
{
    call_out(f16j_spcheck, true);
    site_behind(T.i);
}
/* f16j_refill has looked at so much below SP that a batch does not push more */
#ifdef JIT16_EXACT
#define SP_CHECKED 0
#else
#define SP_CHECKED 128
#endif
static bool sp_far(uint32_t k) { return S16(k) > SP_CHECKED || S16(k) < -SP_CHECKED; }
static void frame(void)                         /* lr = SS:BP */
{
    if (T.lr == LR_FRAME) return;
    state(LS_LDR, A_LR, S_SSH);
    if (T.high & BIT(BP)) uxtah(A_LR, A_LR, A_R5);
    else arm_dp_reg(E, DP_ADD, 0, A_LR, A_LR, A_R5, SH_LSL, 0);
    T.lr = LR_FRAME;
}
static void sync_cs(uint32_t cs)        /* (state_of()) */
{
    if (T.cs == cs) return;
    if (prot) {
        arm_movw(E, A_R12, cs >> 16);
        state(LS_STRH, A_R12, S_ID);
        T.cs = cs;
        return;
    }
    arm_mov32(E, A_R12, cs);
    state(LS_STR, A_R12, S_CS);
    T.cs = cs;
}

/* ---- memory ---- */
static const int8_t ea_first[8] = { BX, BX, BP, BP, SI, DI, BP, BX }, ea_second[8] = { SI, DI, SI, DI, -1, -1, -1, -1 };
static uint32_t cs_host(void) { return 0x11000000u + CS_OF(T.i); }
/* base + disp, or base + index */
typedef struct { int8_t base, index; int16_t disp; } ea_t;
#define AT(b) ((ea_t){ (b), -1, 0 })
#define AT_DISP(b, d) ((ea_t){ (b), -1, (int16_t)(d) })
#define AT_INDEX(b, i) ((ea_t){ (b), (i), 0 })
static void access(int kind, int t, ea_t m)
{
    if (m.index >= 0) arm_ls_reg(E, kind, t, m.base, m.index);
    else ls(kind, t, m.base, m.disp);
}
#define LD(size) ((size) == 8 ? LS_LDRB : (size) == 16 ? LS_LDRH : LS_LDR)
#define STO(size) ((size) == 8 ? LS_STRB : (size) == 16 ? LS_STRH : LS_STR)

/* [BP + disp] of a stack frame: from lr. A frame does not wrap around 64K. */
static bool in_frame(const x86_insn_t *in)
{
#ifdef JIT16_EXACT              /* tools/fast16_test: any BP */
    (void)in;
    return false;
#else
    return !in->mem_direct && in->mem_rm == 6 && in->mem_seg == 2 && S16(in->disp) >= -2048 && S16(in->disp) < 2048;
#endif
}
/* Can a trace address it? */
static bool memory_ok(const x86_insn_t *in, unsigned i)
{
#if FAST32
    if (prot) return in->mem_seg != 1 || (!(in->a.kind == OPD_MEM && (in->op != XO_ALU || (in->sub != ALU_CMP && in->sub != ALU_TEST))) &&
                                          whole_there(CS_OF(i)));
#endif
    return in->mem_seg != 1 || !(in->a.kind == OPD_MEM || in->b.kind == OPD_MEM || in->op == XO_STR) || CS_OF(i) + 0x10000u <= LIMIT16;
}
/* The offset, garbage above */
static void offset_sum(int d, const x86_insn_t *in)
{
    if (in->mem_direct) { constant(d, in->disp); return; }
    const int a = reg_of[(unsigned)ea_first[in->mem_rm]];
    if (ea_second[in->mem_rm] < 0) { add_to(d, a, in->disp); return; }
    arm_dp_reg(E, DP_ADD, !T.quiet, d, a, reg_of[(unsigned)ea_second[in->mem_rm]], SH_LSL, 0);
    if (in->disp) add_to(d, d, in->disp);
}
static bool one_register(const x86_insn_t *in) { return !in->mem_direct && !in->disp && ea_second[in->mem_rm] < 0; }

/* The rare way of an access: behind the trace. Host flags NE or EQ: there. */
static stub_t *stub(int cond, unsigned kind, const x86_insn_t *in, unsigned size)
{
    static stub_t none;
    if (T.n_stubs >= STUBS) { T.failed = true; return &none; }
    stub_t *const s = &T.stub[T.n_stubs++];
    *s = (stub_t){ .at = (uint16_t)arm_branch_slot(E), .cond = (uint8_t)cond, .kind = (uint8_t)kind, .size = (uint8_t)size, .i = (uint8_t)T.i,
                   .reg = A_R12, .mem_direct = in->mem_direct, .mem_rm = in->mem_rm, .disp = in->disp };
    return s;
}
/* It comes back here. */
static void rejoin(stub_t *s)
{
    if (!s) return;
    s->back = (uint16_t)E->pos;
    s->lr = T.lr;
    s->host = T.host;
    s->no_es = T.r0 == R0_ES;
    s->saved = T.saved;
    s->x87_r1 = T.x87_r1;
    s->cs = T.cs;
}
/* r0 = ES as a host address; if it may have none: elsewhere */
static stub_t *es_base(unsigned kind, const x86_insn_t *in, unsigned size)
{
    if (T.r0 != R0_ES) state(LS_LDR, A_R0, S_ESH);
    T.r0 = R0_ES;
    if (T.es) return NULL;
    arm_dp_imm(E, DP_SUB, 1, A_PC, A_R0, 0);
    return stub(C_EQ, kind, in, size);
}
/* The memory operand. How: S_LOAD, S_STORE; S_CHANGE: loaded and stored, and
 * the address leaves r12 alone; S_READ: so, but only loaded. *s: the rare way,
 * or NULL. The host's flags are lost where there is one. */
static ea_t locate(const x86_insn_t *in, unsigned how, unsigned size, stub_t **s)
{
    const unsigned seg = in->mem_seg;
    const bool one = one_register(in);
    *s = NULL;
    if (!seg) {
        if (one) clean((unsigned)ea_first[in->mem_rm]);
        *s = es_base(how, in, size);
        if (one) return AT_INDEX(A_R0, reg_of[(unsigned)ea_first[in->mem_rm]]);
        if (in->mem_direct) {
            if (in->disp < 4096u) return AT_DISP(A_R0, in->disp);
            const int d = how >= S_CHANGE ? A_R0 : A_R12;
            arm_dp_imm(E, DP_ADD, 0, d, A_R0, in->disp & 0xFF00u);
            if (d == A_R0) T.r0 = R0_NONE;
            return AT_DISP(d, in->disp & 0xFFu);
        }
        if (how >= S_CHANGE) {          /* (r12 has nothing yet) */
            offset_sum(A_R12, in);
            uxtah(A_R0, A_R0, A_R12);
            T.r0 = R0_NONE;
            return AT(A_R0);
        }
        offset_sum(A_R12, in);
        uxtah(A_R12, A_R0, A_R12);
        return AT(A_R12);
    }
    /* (code's own segment has code) */
    const bool look = how != S_LOAD && how != S_READ && (seg == 1 || T.marks);
    ea_t m;
    if (in->mem_direct) {
        const int32_t delta = (int32_t)in->disp - T.r0_disp;
        if (seg == 3 && in->disp < 4096u) m = AT_DISP(DATA, in->disp);
        else if (T.r0 == R0_SEGMENT + seg && delta >= -255 && delta < 4096) m = AT_DISP(A_R0, delta);
        else {
            const uint32_t page = in->disp & 0xFF00u;
            if (seg == 1) arm_mov32(E, A_R0, cs_host() + page);
            else {
                if (seg == 2) state(LS_LDR, A_R0, S_SSH);
                if (page) arm_dp_imm(E, DP_ADD, 0, A_R0, seg == 2 ? A_R0 : DATA, page);
            }
            T.r0 = (uint8_t)(R0_SEGMENT + seg);
            T.r0_disp = (uint16_t)page;
            m = AT_DISP(A_R0, in->disp - page);
        }
    } else if (in_frame(in)) {
        const int32_t d = S16(in->disp);
        frame();
        if (d >= -255) m = AT_DISP(A_LR, d);
        else { arm_subw(E, A_R0, A_LR, (uint32_t)-d); T.r0 = R0_NONE; m = AT(A_R0); }
    } else {
        if (one) clean((unsigned)ea_first[in->mem_rm]);
        const int g = one ? reg_of[(unsigned)ea_first[in->mem_rm]] : -1;
        if (one && seg == 3) m = AT_INDEX(DATA, g);
        else {
            if (!one) offset_sum(A_R0, in);
            if (seg == 3) {
                if (how == S_LOAD) { arm_uxth(E, A_R0, A_R0); m = AT_INDEX(DATA, A_R0); }
                else { uxtah(A_R0, DATA, A_R0); m = AT(A_R0); }
            } else {
                if (seg == 1) arm_mov32(E, A_R12, cs_host()); else state(LS_LDR, A_R12, S_SSH);
                if (one) arm_dp_reg(E, DP_ADD, 0, A_R0, A_R12, g, SH_LSL, 0);
                else uxtah(A_R0, A_R12, A_R0);
                m = AT(A_R0);
            }
            T.r0 = R0_NONE;
        }
    }
    if (look) {                         /* is there code near it? */
        if (m.index >= 0) arm_dp_reg(E, DP_ADD, 0, A_R0, m.base, m.index, SH_LSL, 0);
        else if (m.base != A_R0 || m.disp) { if (m.disp < 0) arm_subw(E, A_R0, m.base, (uint32_t)-m.disp); else arm_addw(E, A_R0, m.base, (uint32_t)m.disp); }
        T.r0 = R0_NONE;
        m = AT(A_R0);
        state(LS_LDR, A_R12, S_MAPH);
        arm_dp_reg(E, DP_ADD, 0, A_R12, A_R12, A_R0, SH_LSR, 9);
        arm_ls_imm(E, LS_LDRB, A_R12, A_R12, 0);
        arm_dp_imm(E, DP_SUB, 1, A_PC, A_R12, 0);
        *s = stub(C_NE, how == S_STORE ? S_MARKED : how, in, size);
    }
    return m;
}
static void load(const x86_insn_t *in, unsigned size, int t)
{
    stub_t *s;
    const ea_t m = locate(in, S_LOAD, size, &s);
    access(LD(size), t, m);
    if (t == A_R0) T.r0 = R0_NONE;
    if (s) s->reg = (uint8_t)t;
    rejoin(s);
}
/* A register that neither r12 nor the address is; r0 or lr is lost */
static int other(ea_t m)
{
    if (m.base == A_LR || (T.lr && m.base != A_R0 && m.index != A_R0)) { T.r0 = R0_NONE; return A_R0; }
    T.lr = LR_NONE;
    return A_LR;
}

/* What a store takes: a register's low bits (t: where to build others) */
static value_t value_of(const x86_opd_t *o, unsigned size)
{
    if (o->kind == OPD_IMM) return (value_t){ V_IMM, 0, (uint16_t)o->imm };
    if (size == 8) return (value_t){ o->reg < 4u ? V_REG : V_BYTE, reg_of[o->reg & 3u], 0 };
    if (o->reg == SP) return (value_t){ V_SP, 0, 0 };
    return (value_t){ V_REG, reg_of[o->reg], 0 };
}
static int value_in(value_t v, int t)
{
    switch (v.kind) {
    case V_REG: return v.reg;
    case V_BYTE: lsr(t, v.reg, 8); return t;
    case V_IMM: constant(t, v.imm); return t;
    case V_SP: return low16(SP, t);
    default:                            /* V_SELECTOR */
        if (v.reg == 1) constant(t, selector_of(T.i));
        else state(LS_LDRH, t, S_SEG + 2u * v.reg);
        return t;
    }
}
static void store(const x86_insn_t *in, unsigned size, value_t v)
{
    stub_t *s;
    const ea_t m = locate(in, S_STORE, size, &s);
    int t = A_R12;
    if (m.base == A_R12) { t = A_R0; if (v.kind != V_REG) T.r0 = R0_NONE; }
    access(STO(size), value_in(v, t), m);
    if (s) s->value = v;
    rejoin(s);
}
static void step(void)                  /* the interpreter does it */
{
    sync_cs(state_of(T.i));
    arm_movw(E, A_R0, rec.in[T.i].ip);
    call_out(f16j_step, true);
    site_behind(T.i);
    T.high = T.zero8 = 0;
    T.host = HOST_NONE;
    if (rec.in[T.i].op == XO_SEG) T.es = false;         /* (LES SP) */
}

/* ---- flags ---- */
enum { K_O = 1, K_B = 2, K_Z = 4, K_BE = 8, K_S = 16, K_P = 32, K_L = 64, K_LE = 128 };
/* The JCCs that come next: what they look at (K_*), and the flags that are
 * read where they lead. Returned: those read behind them, on the path. */
static unsigned chain(unsigned *kinds, unsigned *outs)
{
    unsigned i = T.i + 1u;
    *kinds = *outs = 0;
    for (; i < T.n && rec.in[i].op == XO_JCC && (rec.in[i].sub >> 1) != 5; ++i) {
        if (rec.in[i].target == (uint16_t)(rec.in[i].ip + rec.in[i].len)) continue;
        *kinds |= 1u << (rec.in[i].sub >> 1);
        *outs |= T.out[i];
    }
    return T.on[i - 1u];
}
/* The next instruction takes C and nothing else wants the flags: it stays in
 * the host. sub: inverted, as ARM's SBC has it */
static bool carry_for_next(bool sub)
{
    if (T.need[T.i] != F_C || T.i + 1u >= T.n) return false;
    const x86_insn_t *const in = &rec.in[T.i + 1u];
    if (in->size == 32 || (in->a.kind == OPD_REG && in->size == 16 && in->a.reg == SP) ||
        (x86_has_mem(in) && (!in->mem_seg || !memory_ok(in, T.i + 1u))) ||
        (in->a.kind == OPD_MEM && (T.marks || in->mem_seg == 1 || in->size == 8 || T.need[T.i + 1u] & (F_Z | F_P | F_A)))) return false;
    if (in->op == XO_ALU) return in->sub == (sub ? ALU_SBB : ALU_ADC);
    return in->op == XO_SHIFT && !sub && !(T.need[T.i + 1u] & ~F_C) && (in->sub == 2 || in->sub == 3) && in->size == 16 &&
           in->b.kind == OPD_IMM && (in->b.imm & 31u) == 1u;
}
/* x86's C into the host's, as ADC or SBC wants it */
static void carry_in(bool sub, int t)
{
    if (T.hostin == (sub ? HOST_SUB : HOST_ADD)) return;
    state(LS_LDR, t, S_NZ);
    if (sub) arm_dp_imm(E, DP_EOR, 0, t, t, 0x20000000u);
    msr(t);
}
/* What of the operation in registers p, q goes into memory; q = its NZCV */
static void keep_flags(int p, int q, unsigned size, bool sub, unsigned bits, unsigned need)
{
    mrs(q);
    if (sub) arm_dp_imm(E, DP_EOR, 0, q, q, 0x20000000u);
    if (size == 8) bits |= 1u;
    if (bits) arm_dp_imm(E, DP_ORR, 0, q, q, bits);
    if (need & (F_P | F_A)) arm_strd(E, p, q, ST, S_RES);
    else state(LS_STR, q, S_NZ);
}
/* p = p +- q, both at bit 31. The host's flags are the operation's then, also
 * in those below. */
static void arith_flags(bool sub, unsigned size, int p, int q, unsigned need)
{
    if (need & F_A) arm_strd(E, p, q, ST, S_DST);
    arm_dp_reg(E, sub ? DP_SUB : DP_ADD, 1, p, p, q, SH_LSL, 0);
    if (need) keep_flags(p, q, size, sub, 0, need);
}
static void logic_flags(unsigned size, int p, int q, unsigned need)     /* p: the result */
{
    arm_dp_imm(E, DP_ADD, 1, p, p, 0);
    if (need) keep_flags(p, q, size, false, 2u, need);
}
static void step_flags(bool dec, unsigned size, int p, int q, unsigned need)    /* INC, DEC; need with C: that stays */
{
    arm_mov32(E, q, 1u << (32u - size));
    if (need & F_A) arm_strd(E, p, q, ST, S_DST);
    arm_dp_reg(E, dec ? DP_SUB : DP_ADD, 1, p, p, q, SH_LSL, 0);
    if (!(need & ~F_C)) return;
    mrs(q);
    if (need & F_C) {
        state(LS_STR, p, S_RES);
        state(LS_LDR, p, S_NZ);
        arm_ubfx(E, p, p, 29, 1);
        arm_bfi(E, q, p, 29, 1);
        state(LS_LDR, p, S_RES);
    }
    if (size == 8) arm_dp_imm(E, DP_ORR, 0, q, q, 1);
    if (need & (F_P | F_A)) arm_strd(E, p, q, ST, S_RES);
    else state(LS_STR, q, S_NZ);
}
/* d = an operand at bit 31; one in memory was loaded into r12 */
static void top(int d, const x86_opd_t *o, unsigned size)
{
    const int s = 32 - (int)size;
    if (o->kind == OPD_IMM) arm_mov32(E, d, o->imm << s);
    else if (o->kind == OPD_MEM) arm_lsl(E, d, A_R12, s);
    else if (size == 16) arm_lsl(E, d, low16(o->reg, d), s);
    else if (o->reg < 4u) arm_lsl(E, d, reg_of[o->reg], s);
    else { arm_ubfx(E, d, reg_of[o->reg - 4u], 8, 8); arm_lsl(E, d, d, s); }
}
/* An exit where flags are read that only the host had: from the operands,
 * which are still there; undo: a has the result already */
static void late_flags(const late_t *l, unsigned need)
{
    const int s = 32 - l->size;
    top(A_R0, &l->a, l->size);
    if (l->op == L_LOGIC || l->op == L_TEST) {
        if (l->op == L_TEST) {
            top(A_R12, &l->b, l->size);
            arm_dp_reg(E, DP_AND, 1, A_R0, A_R0, A_R12, SH_LSL, 0);
        }
        logic_flags(l->size, A_R0, A_R12, need);
        return;
    }
    if (l->op == L_INC || l->op == L_DEC) {
        arm_dp_imm(E, l->op == L_INC ? DP_SUB : DP_ADD, 0, A_R0, A_R0, 1u << s);
        step_flags(l->op == L_DEC, l->size, A_R0, A_R12, need);
        return;
    }
    top(A_R12, &l->b, l->size);
    if (l->undo) arm_dp_reg(E, l->op == L_SUB ? DP_ADD : DP_SUB, 1, A_R0, A_R0, A_R12, SH_LSL, 0);
    arith_flags(l->op == L_SUB, l->size, A_R0, A_R12, need);
}
static void late(unsigned op, const x86_insn_t *in, bool undo)
{
    if (T.n_late >= JIT16_MAX) { T.failed = true; return; }
    T.lates[T.n_late++] = (late_t){ .op = (uint8_t)op, .size = in->size, .undo = undo, .a = in->a, .b = in->b };
    T.late = (uint8_t)T.n_late;
}

/* The host's flags for JCCs that look at kinds, by a value in h: as after CMP
 * value, 0. at: its first bit; zero: nothing is above it. r0 is lost. */
static void test_value(int h, unsigned size, unsigned at, bool zero, unsigned kinds)
{
    T.host = HOST_SUB;
    if (kinds == K_Z) {
        if (zero) { arm_dp_imm(E, DP_SUB, 1, A_PC, h, 0); return; }
        if (size == 8) { arm_dp_imm(E, DP_AND, 1, A_PC, h, 0xFFu << at); return; }
    }
    T.r0 = R0_NONE;
    if (!(kinds & ~(K_Z | K_S)) && !at) { lsls(A_R0, h, 32 - (int)size); return; }
    if (at) arm_sbfx(E, A_R0, h, (int)at, (int)size); else sext(A_R0, h, (int)size);
    arm_dp_imm(E, DP_SUB, 1, A_PC, A_R0, 0);
}
static void test_register(unsigned r, unsigned size, unsigned kinds)
{
    if (size == 16) test_value(reg_of[r], 16, 0, !(T.high & BIT(r)), kinds);
    else test_value(reg_of[r & 3u], 8, r < 4u ? 0 : 8, r < 4u && (T.zero8 & ~T.high & BIT(r)), kinds);
}

static const uint8_t alu_op[9] = { DP_ADD, DP_ORR, DP_ADC, DP_SBC, DP_AND, DP_SUB, DP_EOR, DP_SUB, DP_AND };

/* A register's new value where no flags are needed; b in memory: r12 */
static void alu_plain(const x86_insn_t *in)
{
    const int op = alu_op[in->sub];
    const unsigned r = in->a.reg, g = in->size == 8 ? r & 3u : r;
    const int d = reg_of[g];
    const bool logic = op == DP_AND || op == DP_ORR || op == DP_EOR;
    if (in->size == 16) {
        if (in->b.kind == OPD_IMM) {
            const uint32_t k = in->b.imm & 0xFFFFu;
            if (op == DP_AND && arm_thumb_imm(k) < 0 && arm_thumb_imm(~k & 0xFFFFu) >= 0) arm_dp_imm(E, DP_BIC, 0, d, d, ~k & 0xFFFFu);
            else {
                op_imm(op, d, d, k, A_R12);
                if (op == DP_AND) T.high &= (uint8_t)~BIT(g);
            }
            if (op == DP_AND ? k < 256u : k >= 256u) T.zero8 = (uint8_t)(op == DP_AND ? T.zero8 | BIT(g) : T.zero8 & ~BIT(g));
        } else {
            const int b = in->b.kind == OPD_MEM ? A_R12 : low16(in->b.reg, A_R12);
            const bool own = in->b.kind == OPD_REG && in->b.reg != SP;
            const bool high = in->b.kind == OPD_REG && (!own || T.high & BIT(in->b.reg)), zero = own && T.zero8 & BIT(in->b.reg);
            arm_dp_reg(E, op, !T.quiet, d, d, b, SH_LSL, 0);
            if (op == DP_AND) {
                if (!high) T.high &= (uint8_t)~BIT(g);
                if (zero) T.zero8 |= (uint8_t)BIT(g);
            } else {
                if (high) T.high |= (uint8_t)BIT(g);
                if (!zero) T.zero8 &= (uint8_t)~BIT(g);
            }
        }
        if (!logic) wrote(g, true);
        else if (g == BP && T.lr == LR_FRAME) T.lr = LR_NONE;
        return;
    }
    if (in->b.kind == OPD_IMM) {
        const uint32_t k = in->b.imm & 0xFFu;
        const unsigned at = r < 4u ? 0 : 8;
        if (op == DP_AND) arm_dp_imm(E, DP_BIC, 0, d, d, (~k & 0xFFu) << at);
        else if (logic) arm_dp_imm(E, op, 0, d, d, k << at);
        else if (at) { arm_dp_imm(E, op, 0, d, d, k << 8); T.high |= (uint8_t)BIT(g); }
        else if (T.zero8 & BIT(g)) {
            arm_dp_imm(E, op, !T.quiet, d, d, k);
            arm_ubfx(E, d, d, 0, 8);
            T.high &= (uint8_t)~BIT(g);
        } else { arm_dp_imm(E, op, 0, A_R12, d, k); arm_bfi(E, d, A_R12, 0, 8); }
        if (at && op != DP_AND && k) T.zero8 &= (uint8_t)~BIT(g);
        return;
    }
    const int b = in->b.kind == OPD_MEM ? A_R12 : low8(in->b.reg, A_R12);
    if (r >= 4u && op != DP_AND) {      /* into bits 8 to 15, and what is above */
        arm_dp_reg(E, op, 0, d, d, b, SH_LSL, 8);
        if (in->b.kind != OPD_MEM || !logic) T.high |= (uint8_t)BIT(g);
        T.zero8 &= (uint8_t)~BIT(g);
        return;
    }
    if (r < 4u && in->b.kind == OPD_MEM && logic && op != DP_AND) { arm_dp_reg(E, op, 0, d, d, b, SH_LSL, 0); return; }
    int a = d;
    if (r >= 4u) { lsr(A_R0, d, 8); a = A_R0; T.r0 = R0_NONE; }
    arm_dp_reg(E, op, 0, A_R12, a, b, SH_LSL, 0);
    set8(r, A_R12, false);
}

/* The operation on memory; m is its address */
static void alu_memory(const x86_insn_t *in, unsigned keep, unsigned kinds)
{
    const unsigned size = in->size;
    const int s = 32 - (int)size, op = alu_op[in->sub];
    const bool logic = op == DP_AND || op == DP_ORR || op == DP_EOR, sub = op == DP_SUB, is_imm = in->b.kind == OPD_IMM;
    const uint32_t imm = in->b.imm & (size == 8 ? 0xFFu : 0xFFFFu);
    stub_t *rare;
    const ea_t m = locate(in, S_CHANGE, size, &rare);
    const int t = other(m);
    access(LD(size), A_R12, m);
    if (logic || (!keep && !(kinds & ~(K_Z | K_S)))) {
        if (is_imm) op_imm(op, A_R12, A_R12, imm, t);
        else arm_dp_reg(E, op, 0, A_R12, A_R12, size == 8 ? low8(in->b.reg, t) : low16(in->b.reg, t), SH_LSL, 0);
        access(STO(size), A_R12, m);
        if (keep) {
            arm_lsl(E, A_R12, A_R12, s);
            logic_flags(size, A_R12, t, keep);
            T.host = HOST_ADD;
        } else if (kinds) test_value(A_R12, size, 0, false, kinds);
    } else {
        arm_lsl(E, A_R12, A_R12, s);
        if (is_imm) arm_mov32(E, t, imm << s); else top(t, &in->b, size);
        arith_flags(sub, size, A_R12, t, keep);
        arm_lsr(E, A_R12, A_R12, s);
        access(STO(size), A_R12, m);
        T.host = sub ? HOST_SUB : HOST_ADD;
    }
    if (rare) T.r0 = R0_NONE;
    rejoin(rare);
}

static void carry_op(const x86_insn_t *in)      /* ADC, SBB */
{
    const unsigned size = in->size;
    const int s = 32 - (int)size;
    const bool sbb = in->sub == ALU_SBB, memory = in->a.kind == OPD_MEM, is_imm = in->b.kind == OPD_IMM;
    const uint32_t imm = in->b.imm & (size == 8 ? 0xFFu : 0xFFFFu);
    unsigned kinds, outs, keep = chain(&kinds, &outs);
    keep |= outs;
    const bool sp = !memory && size == 16 && in->a.reg == SP;
    if (sp || (memory && (keep & (F_Z | F_P | F_A)))) { step(); return; }
    if (x86_has_mem(in) && !in->mem_seg) T.hostin = HOST_NONE;  /* (that is looked at) */
    if (!memory && carry_for_next(sbb)) { kinds = K_B; keep = 0; T.carry = true; }
    if (kinds & (K_Z | K_BE | K_LE) || memory) {        /* (the bits below are not 0: no Z) */
        if (kinds) keep |= F_C | F_S | F_O;
        if (kinds & (K_Z | K_BE | K_LE)) keep |= F_Z;
        if (memory && (keep & F_Z)) { step(); return; }
        kinds = 0;
    }
    stub_t *rare = NULL;
    ea_t m = AT(0);
    int a, b = 0;
    if (memory) {
        if (!in->mem_seg || in->mem_seg == 1 || T.marks) T.hostin = HOST_NONE;      /* (a look) */
        T.quiet = T.hostin != HOST_NONE;
        m = locate(in, S_CHANGE, size, &rare);
        access(LD(size), A_R12, m);
        const int t = other(m);
        carry_in(sbb, t);
        T.quiet = true;
        if (is_imm) arm_mov32(E, t, imm << s); else top(t, &in->b, size);
        if (sbb) arm_lsl(E, A_R12, A_R12, s);
        else {                          /* the carry goes through the bits below */
            arm_dp_reg(E, DP_ORN, 0, A_R12, A_PC, A_R12, SH_LSL, 0);
            arm_lsl(E, A_R12, A_R12, s);
            arm_dp_reg(E, DP_ORN, 0, A_R12, A_PC, A_R12, SH_LSL, 0);
        }
        arm_dp_reg(E, sbb ? DP_SBC : DP_ADC, 1, A_R12, A_R12, t, SH_LSL, 0);
        if (keep) keep_flags(A_R12, t, size, sbb, 0, keep);
        arm_lsr(E, A_R12, A_R12, s);
        access(STO(size), A_R12, m);
        T.quiet = false;
        if (rare) T.r0 = R0_NONE;
        rejoin(rare);
        return;
    }
    T.quiet = T.hostin == (sbb ? HOST_SUB : HOST_ADD);
    if (in->b.kind == OPD_MEM) { load(in, size, A_R12); b = A_R12; }
    carry_in(sbb, A_R0);
    T.quiet = true;
    T.r0 = R0_NONE;
    if (!is_imm && in->b.kind == OPD_REG) b = size == 8 ? low8(in->b.reg, A_R12) : low16(in->b.reg, A_R12);
    a = size == 8 ? low8(in->a.reg, A_R0) : reg_of[in->a.reg];
    if (!keep && !kinds) {
        const int d = size == 8 ? A_R12 : a;
        if (is_imm) op_imm(sbb ? DP_SBC : DP_ADC, d, a, size == 8 ? (uint32_t)(int32_t)(int8_t)imm & 0xFFFFu : imm, A_R12);
        else arm_dp_reg(E, sbb ? DP_SBC : DP_ADC, 0, d, a, b, SH_LSL, 0);
        if (size == 8) set8(in->a.reg, d, false); else wrote(in->a.reg, true);
        T.quiet = false;
        return;
    }
    if (keep & (F_Z | F_P | F_A)) {
        if (is_imm) arm_mov32(E, A_R12, imm); else mov(A_R12, b);
        mov(A_R0, a);
        call_out(sbb ? size == 8 ? f16j_sbb8 : f16j_sbb16 : size == 8 ? f16j_adc8 : f16j_adc16, true);
    } else {
        if (sbb) arm_lsl(E, A_R0, a, s);
        else {
            const int low = size == 8 && a == A_R0 ? A_LR : A_R0;
            if (low == A_LR) T.lr = LR_NONE;
            arm_mov32(E, low, (1u << s) - 1u);
            arm_dp_reg(E, DP_ORR, 0, A_R0, low, a, SH_LSL, s);
        }
        if (is_imm) arm_mov32(E, A_R12, imm << s);
        arm_dp_reg(E, sbb ? DP_SBC : DP_ADC, 1, A_R0, A_R0, is_imm ? A_R12 : b, SH_LSL, is_imm ? 0 : s);
        if (kinds) T.host = sbb ? HOST_SUB : HOST_ADD;
        if (keep) keep_flags(A_R0, A_R12, size, sbb, 0, keep);
    }
    if (size == 8) { arm_lsr(E, A_R0, A_R0, s); set8(in->a.reg, A_R0, true); }
    else { arm_lsr(E, reg_of[in->a.reg], A_R0, s); wrote(in->a.reg, false); }
    T.quiet = false;
}

static void zero(const x86_insn_t *in, unsigned keep, unsigned kinds)    /* XOR r, r; SUB r, r */
{
    const unsigned r = in->a.reg, g = in->size == 8 ? r & 3u : r;
    const int d = reg_of[g];
    if (in->size == 16) {
        constant(d, 0);
        wrote(g, false);
        T.zero8 |= (uint8_t)BIT(g);
    } else if (r < 4u) arm_dp_imm(E, DP_BIC, 0, d, d, 0xFFu);
    else {
        if (!(T.zero8 & ~T.high & BIT(g))) arm_ubfx(E, d, d, 0, 8);
        T.high &= (uint8_t)~BIT(g);
        T.zero8 |= (uint8_t)BIT(g);
    }
    if (keep) {
        constant(A_R0, 0);
        T.r0 = R0_NONE;
        arm_mov32(E, A_R12, 0x40000000u);
        arm_dp_imm(E, DP_ORR, 0, A_R12, A_R12, in->size == 8 ? 3 : 2);
        if (keep & (F_P | F_A)) arm_strd(E, A_R0, A_R12, ST, S_RES); else state(LS_STR, A_R12, S_NZ);
    }
    if (kinds) { arm_dp_reg(E, DP_SUB, 1, A_PC, ST, ST, SH_LSL, 0); T.host = HOST_SUB; }
}

static void alu(const x86_insn_t *in)
{
    if (in->sub == ALU_ADC || in->sub == ALU_SBB) { carry_op(in); return; }
    const unsigned size = in->size;
    const int s = 32 - (int)size;
    const bool writes = in->sub != ALU_CMP && in->sub != ALU_TEST;
    const bool logic = in->sub == ALU_OR || in->sub == ALU_AND || in->sub == ALU_XOR || in->sub == ALU_TEST;
    const bool sub = in->sub == ALU_SUB || in->sub == ALU_CMP;
    const bool memory = writes && in->a.kind == OPD_MEM, is_imm = in->b.kind == OPD_IMM;
    const bool same = in->a.kind == OPD_REG && in->b.kind == OPD_REG && in->a.reg == in->b.reg;
    const bool sp = writes && size == 16 && in->a.kind == OPD_REG && in->a.reg == SP;
    const uint32_t imm = in->b.imm & (size == 8 ? 0xFFu : 0xFFFFu);
    unsigned kinds, outs, keep = chain(&kinds, &outs);
    bool later = outs != 0;             /* (at the exits) */
    if (!sp && !logic && in->sub != ALU_NEG && carry_for_next(sub)) { kinds = K_B; keep = 0; T.carry = true; }
    if (kinds & K_BE && !sub && !logic) keep |= F_C | F_Z;      /* (no such condition) */
    if (keep || memory || sp || (same && !logic) || in->sub == ALU_NEG || (writes && size == 8 && in->b.kind == OPD_MEM)) { keep |= outs; later = false; }

    if (sp) {
        if (kinds) keep |= F_ALL;
        if (is_imm && !logic) {
            if (keep) {
                T.r0 = R0_NONE;
                top(A_R0, &in->a, 16);
                arm_mov32(E, A_R12, imm << 16);
                arith_flags(sub, 16, A_R0, A_R12, keep);
            }
            const uint32_t k = sub ? 0u - imm : imm;
            add_to(STACK, STACK, k);
            if (sp_far(k)) check_sp();
            return;
        }
        step();
        return;
    }
    if (same && (in->sub == ALU_XOR || in->sub == ALU_SUB)) { zero(in, keep | (later ? outs : 0u), kinds); return; }
    if (in->sub == ALU_NEG) {
        stub_t *rare = NULL;
        ea_t m = AT(0);
        if (memory) { m = locate(in, S_CHANGE, size, &rare); access(LD(size), A_R12, m); }
        if (keep || kinds) {
            const int t = memory ? other(m) : A_R0;
            if (!memory) T.r0 = R0_NONE;
            top(A_R12, &in->a, size);
            constant(t, 0);
            arith_flags(true, size, t, A_R12, keep);
            T.host = HOST_SUB;
            arm_lsr(E, A_R12, t, s);
        } else arm_dp_imm(E, DP_RSB, 0, A_R12, memory ? A_R12 : size == 8 ? low8(in->a.reg, A_R12) : reg_of[in->a.reg], 0);
        if (memory) {
            access(STO(size), A_R12, m);
            if (rare) T.r0 = R0_NONE;
            rejoin(rare);
        } else if (size == 8) set8(in->a.reg, A_R12, keep || kinds);
        else { mov(reg_of[in->a.reg], A_R12); wrote(in->a.reg, !(keep || kinds)); }
        return;
    }
    if (memory) { alu_memory(in, keep, kinds); return; }

    /* one operand may be in memory: r12 */
    if (in->a.kind == OPD_MEM || in->b.kind == OPD_MEM) load(in, size, A_R12);
    if (!keep && !kinds) { if (writes) alu_plain(in); return; }

    if (logic) {
        if (writes) {
            if (!same) alu_plain(in);
            if (!keep) {
                test_register(in->a.reg, size, kinds);
                if (later) late(L_LOGIC, in, true);
                return;
            }
            T.r0 = R0_NONE;
            top(A_R0, &in->a, size);
        } else {
            T.r0 = R0_NONE;
            if (same && !keep) {
                test_register(in->a.reg, size, kinds);
                if (later) late(L_LOGIC, in, true);
                return;
            }
            if (!keep && kinds == K_Z && is_imm && in->a.kind == OPD_REG && (size == 8 || arm_thumb_imm(imm) >= 0)) {
                arm_dp_imm(E, DP_AND, 1, A_PC, size == 8 ? reg_of[in->a.reg & 3u] : low16(in->a.reg, A_R0), size == 8 && in->a.reg >= 4u ? imm << 8 : imm);
                T.host = HOST_SUB;
                if (later) late(L_TEST, in, false);
                return;
            }
            top(A_R0, &in->a, size);
            if (is_imm && arm_dp_imm(E, DP_AND, 0, A_R0, A_R0, imm << s)) {}
            else if (is_imm) {
                const int t = in->a.kind == OPD_MEM ? A_LR : A_R12;
                if (t == A_LR) T.lr = LR_NONE;
                arm_mov32(E, t, imm << s);
                arm_dp_reg(E, DP_AND, 0, A_R0, A_R0, t, SH_LSL, 0);
            } else {
                int b, t = in->a.kind == OPD_MEM ? A_LR : A_R12;
                if (in->b.kind == OPD_REG && (size == 8 ? in->b.reg >= 4u : in->b.reg == SP) && t == A_LR) T.lr = LR_NONE;
                b = size == 8 ? low8(in->b.reg, t) : low16(in->b.reg, t);
                arm_dp_reg(E, DP_AND, 0, A_R0, A_R0, b, SH_LSL, s);
            }
            if (!keep) {
                arm_dp_imm(E, DP_SUB, 1, A_PC, A_R0, 0);
                T.host = HOST_SUB;
                if (later) late(L_TEST, in, false);
                return;
            }
        }
        logic_flags(size, A_R0, A_R12, keep);
        T.host = HOST_ADD;
        return;
    }

    if (keep) {
        T.r0 = R0_NONE;
        top(A_R0, &in->a, size);
        top(A_R12, &in->b, size);
        arith_flags(sub, size, A_R0, A_R12, keep);
        T.host = sub ? HOST_SUB : HOST_ADD;
    } else if (!(kinds & ~(K_B | K_Z | K_BE)) && sub && (!writes || size == 16)) {      /* equal, unsigned */
        T.r0 = R0_NONE;
        T.host = HOST_SUB;
        if (writes) {
            const int d = zext16(in->a.reg, A_R0);
            const int b = in->b.kind == OPD_MEM ? A_R12 : is_imm ? -1 : zext16(in->b.reg, A_R12);
            if (b >= 0) arm_dp_reg(E, DP_SUB, 1, d, d, b, SH_LSL, 0);
            else if (!arm_dp_imm(E, DP_SUB, 1, d, d, imm)) {
                arm_mov32(E, A_R12, imm);
                arm_dp_reg(E, DP_SUB, 1, d, d, A_R12, SH_LSL, 0);
            }
            wrote(in->a.reg, true);
        } else {
            const int t = in->a.kind == OPD_MEM ? A_R0 : A_R12;
            const int a = in->a.kind == OPD_MEM ? A_R12 : size == 8 ? zext8(in->a.reg, A_R0) : zext16(in->a.reg, A_R0);
            if (is_imm) compare_imm(a, imm, t);
            else arm_dp_reg(E, DP_SUB, 1, A_PC, a, in->b.kind == OPD_MEM ? A_R12 : size == 8 ? zext8(in->b.reg, t) : zext16(in->b.reg, t), SH_LSL, 0);
        }
        if (later) late(L_SUB, in, writes);
        return;
    } else if (writes && !(kinds & ~(K_Z | K_S))) {     /* by the result */
        alu_plain(in);
        test_register(in->a.reg, size, kinds);
        if (later) late(sub ? L_SUB : L_ADD, in, true);
        return;
    } else {
        T.r0 = R0_NONE;
        top(A_R0, &in->a, size);
        const int t = in->a.kind == OPD_MEM ? A_LR : A_R12, d = writes ? A_R0 : A_PC;
        if (is_imm) {
            if (!arm_dp_imm(E, sub ? DP_SUB : DP_ADD, 1, d, A_R0, imm << s)) {
                if (t == A_LR) T.lr = LR_NONE;
                arm_mov32(E, t, imm << s);
                arm_dp_reg(E, sub ? DP_SUB : DP_ADD, 1, d, A_R0, t, SH_LSL, 0);
            }
        } else {
            int b = A_R12;
            if (in->b.kind == OPD_REG) {
                if (t == A_LR && (size == 8 ? in->b.reg >= 4u : in->b.reg == SP)) T.lr = LR_NONE;
                b = size == 8 ? low8(in->b.reg, t) : low16(in->b.reg, t);
            }
            arm_dp_reg(E, sub ? DP_SUB : DP_ADD, 1, d, A_R0, b, SH_LSL, s);
        }
        T.host = sub ? HOST_SUB : HOST_ADD;
        if (later) late(sub ? L_SUB : L_ADD, in, writes);
    }
    if (!writes) return;
    if (size == 8) { arm_lsr(E, A_R0, A_R0, s); T.quiet = true; set8(in->a.reg, A_R0, true); T.quiet = false; }
    else { arm_lsr(E, reg_of[in->a.reg], A_R0, s); wrote(in->a.reg, false); }
}

static void inc_dec(const x86_insn_t *in)
{
    const unsigned size = in->size, old_c = T.need[T.i] & F_C;
    const int s = 32 - (int)size;
    const bool memory = in->a.kind == OPD_MEM, dec = in->sub, sp = !memory && size == 16 && in->a.reg == SP;
    unsigned kinds, outs, keep = chain(&kinds, &outs) & ~F_C;
    outs &= ~F_C;
    bool later = outs != 0;
    if (kinds & (K_B | K_BE)) keep |= F_Z | F_S | F_O;          /* C is in memory */
    if (keep || memory || sp) { keep |= outs; later = false; }
    const bool from_memory = kinds & (K_B | K_BE);
    if (memory) {
        stub_t *rare;
        const ea_t m = locate(in, S_CHANGE, size, &rare);
        access(LD(size), A_R12, m);
        if (keep || kinds & ~(K_Z | K_S)) {
            const int t = other(m);
            arm_lsl(E, A_R12, A_R12, s);
            step_flags(dec, size, A_R12, t, keep ? keep | old_c : 0u);
            arm_lsr(E, A_R12, A_R12, s);
            access(STO(size), A_R12, m);
            if (!from_memory) T.host = HOST_ADD;
        } else {
            arm_dp_imm(E, dec ? DP_SUB : DP_ADD, 0, A_R12, A_R12, 1);
            access(STO(size), A_R12, m);
            if (kinds) test_value(A_R12, size, 0, false, kinds);
        }
        if (rare) T.r0 = R0_NONE;
        rejoin(rare);
        return;
    }
    if (sp) {
        if (kinds) keep |= F_ALL & ~F_C;
        if (keep) { T.r0 = R0_NONE; top(A_R0, &in->a, 16); step_flags(dec, 16, A_R0, A_R12, keep | old_c); }
        add_to(STACK, STACK, dec ? 0xFFFFu : 1u);
        if (sp_far(1)) check_sp();
        return;
    }
    const unsigned r = in->a.reg, g = size == 8 ? r & 3u : r;
    const int d = reg_of[g];
    if (keep || kinds & ~(K_Z | K_S)) {
        T.r0 = R0_NONE;
        top(A_R0, &in->a, size);
        if (keep) step_flags(dec, size, A_R0, A_R12, keep | old_c);
        else arm_dp_imm(E, dec ? DP_SUB : DP_ADD, 1, A_R0, A_R0, 1u << s);
        if (size == 8) { arm_lsr(E, A_R0, A_R0, s); set8(r, A_R0, true); }
        else { arm_lsr(E, d, A_R0, s); wrote(g, false); }
        if (!from_memory) T.host = HOST_ADD;
        if (later) late(dec ? L_DEC : L_INC, in, true);
        return;
    }
    if (size == 16) {
        const bool exact = dec && kinds == K_Z && !(T.high & BIT(g));       /* (as it was 0 to FFFF) */
        arm_dp_imm(E, dec ? DP_SUB : DP_ADD, 1, d, d, 1);
        wrote(g, true);
        if (exact) T.host = HOST_ADD;
        else if (kinds) test_register(g, 16, kinds);
    } else {
        if (r >= 4u) { arm_dp_imm(E, dec ? DP_SUB : DP_ADD, 0, d, d, 0x100u); T.high |= (uint8_t)BIT(g); T.zero8 &= (uint8_t)~BIT(g); }
        else {
            arm_dp_imm(E, dec ? DP_SUB : DP_ADD, 0, A_R12, d, 1);
            set8(r, A_R12, false);
        }
        if (kinds) test_register(r, 8, kinds);
    }
    if (later) late(dec ? L_DEC : L_INC, in, true);
}

/* Bytes swapped */
static void rev16(int d, int m) { if (d < 8 && m < 8) arm_e16(E, (uint16_t)(0xBA40u | m << 3 | d)); else arm_e32(E, (uint16_t)(0xFA90u | m), (uint16_t)(0xF090u | d << 8 | m)); }

static void shift(const x86_insn_t *in)
{
    const unsigned size = in->size, sub = in->sub == 6 ? 4 : in->sub, mine = sub < 4u ? F_C | F_O : F_ALL;
    const int s = 32 - (int)size;
    const bool imm = in->b.kind == OPD_IMM, memory = in->a.kind == OPD_MEM, sp = !memory && size == 16 && in->a.reg == SP;
    const unsigned n = in->b.imm & 31u;
    unsigned kinds, outs, keep = chain(&kinds, &outs);
    keep = (keep | outs) & mine;
    if (sp) { step(); return; }
    if (imm && !n) { if (memory) step(); return; }
    const bool carry = imm && n && carry_for_next(false);
    if (carry) { keep = 0; kinds = K_B; T.carry = true; }
    if (sub < 2u && imm && !((sub ? n : 0u - n) & (size - 1u)) && !keep && !kinds) { if (memory) step(); return; }
    const unsigned r = in->a.reg, g = size == 8 ? r & 3u : r;
    stub_t *rare = NULL;
    ea_t m = AT(0);
    if (sub == 2 || sub == 3) {                         /* RCL, RCR by 1 */
        if (n != 1 || !imm || kinds & ~K_B || size == 8) { step(); return; }
        const bool left = sub == 2;
        int t = A_R0;
        if (memory) {
            if (!in->mem_seg || in->mem_seg == 1 || T.marks) T.hostin = HOST_NONE;
            T.quiet = T.hostin != HOST_NONE;
            m = locate(in, S_CHANGE, size, &rare);
            access(LS_LDRH, A_R12, m);
            t = other(m);
        } else { T.r0 = R0_NONE; if (!left) { T.quiet = T.hostin == HOST_ADD; clean(g); T.quiet = false; } }
        const int d = memory ? A_R12 : reg_of[g];
        carry_in(false, t);
        T.quiet = true;
        if (left) {
            arm_dp_reg(E, DP_ADC, 0, d, d, d, SH_LSL, 0);
            if (keep || kinds) lsls(t, d, 16);          /* (bit 16 leaves) */
        } else {
            arm_dp_imm(E, DP_ADC, 0, t, d, 0);          /* bit 16 = C: d + C - d ... */
            arm_dp_reg(E, DP_SUB, 0, t, t, d, SH_LSL, 0);
            arm_dp_reg(E, DP_ORR, 0, d, d, t, SH_LSL, 16);
            arm_dp_reg(E, DP_ORR, 1, d, A_PC, d, SH_LSR, 1);
        }
        if (memory) access(LS_STRH, d, m);
        else wrote(g, left);
        if (keep) {                                     /* the others stay */
            const bool v = keep & F_O;
            if (memory) t = other(m);
            if (v) {                                    /* the two top bits differ; RCL: that and C */
                arm_dp_reg(E, DP_EOR, 0, t, d, d, SH_LSL, 1);
                arm_ubfx(E, t, t, left ? 16 : 15, 1);
            }
            arm_mov32(E, A_R12, 0);
            arm_dp_reg(E, DP_ADC, 0, A_R12, A_R12, A_R12, SH_LSL, 0);
            if (v) arm_dp_reg(E, DP_ORR, 0, A_R12, t, A_R12, SH_LSL, 1);
            state(LS_LDR, t, S_NZ);
            arm_bfi(E, t, A_R12, v ? 28 : 29, v ? 2 : 1);
            state(LS_STR, t, S_NZ);
        }
        T.quiet = false;
        if (kinds) T.host = HOST_ADD;
        if (rare) T.r0 = R0_NONE;
        rejoin(rare);
        return;
    }
    /* ROL, ROR: C is the bit that went around, V if it differs from its neighbour */
    const bool ring = sub < 2u && (keep || kinds);
    if (ring && (!imm || memory || kinds & ~K_B || !(n & (size - 1u)))) { step(); return; }
    /* V of a SHR by one: from the result, behind the store */
    const bool top = keep & F_O && sub == 5u && n == 1u;
    const bool easy = imm && !(top && !memory) && !(kinds & ~(K_B | K_Z | K_S)) && (sub != 4u || s + (int)n < 32);
    const bool flags = (keep || kinds) && !ring;
    if (flags && !easy && memory) { step(); return; }
    if (memory) { m = locate(in, S_CHANGE, size, &rare); access(LD(size), A_R12, m); }
    else T.r0 = R0_NONE;
    if (flags && !easy) {                               /* a helper */
        const int a = size == 8 ? low8(r, A_R0) : reg_of[g];
        if (imm) constant(A_R12, n); else arm_dp_imm(E, DP_AND, 0, A_R12, reg_of[CX], 31);
        mov(A_R0, a);
        call_out(sub == 4 ? size == 8 ? f16j_shl8 : f16j_shl16 : sub == 5 ? size == 8 ? f16j_shr8 : f16j_shr16 :
                 size == 8 ? f16j_sar8 : f16j_sar16, true);
        if (size == 8) set8(r, A_R0, false); else { mov(reg_of[g], A_R0); wrote(g, true); }
        return;
    }
    const int t = memory ? other(m) : A_R0;
    const int home = memory ? A_R12 : size == 8 ? t : reg_of[g];       /* where the result goes */
    bool high = true;
    if (flags) {
        if (sub == 4) {
            const int a = memory ? A_R12 : size == 8 ? low8(r, t) : reg_of[g];
            if (keep & F_O) {                           /* V = C ^ N */
                arm_lsl(E, t, a, s + (int)n - 1);
                arm_dp_reg(E, DP_ADD, 1, t, t, t, SH_LSL, 0);
            } else lsls(t, a, s + (int)n);
            if (keep & F_P) state(LS_STR, t, S_RES);
            arm_lsr(E, home, t, s);
            high = false;
        } else if (sub == 5) {
            const int a = memory ? A_R12 : size == 8 ? zext8(r, t) : zext16(g, t);
            arm_dp_reg(E, DP_ORR, 1, home, A_PC, a, SH_LSR, (int)n);
            high = false;
        } else {
            if (memory || r < 4u || size == 16) sext(t, memory ? A_R12 : reg_of[g], (int)size); else arm_sbfx(E, t, reg_of[g], 8, 8);
            arm_dp_reg(E, DP_ORR, 1, home, A_PC, t, SH_ASR, (int)n);
        }
        T.host = HOST_ADD;
        T.quiet = true;
        if (keep) {
            const int q = memory ? t : A_R12;
            if (keep & F_P && sub != 4) {
                arm_lsl(E, q, home, s);
                state(LS_STR, q, S_RES);
            }
            mrs(q);
            arm_dp_imm(E, DP_ORR, 0, q, q, size == 8 ? 3 : 2);
            if (keep & F_O && sub != 4) arm_dp_imm(E, DP_BIC, 0, q, q, 1u << 28);
            if (!top) state(LS_STR, q, S_NZ);
        }
    } else {
        /* a: the value, its first bit at */
        const int a = memory ? A_R12 : reg_of[g];
        const int at = !memory && size == 8 && r >= 4u ? 8 : 0;
        if (imm) {
            const int left_over = (int)size - (int)n;
            if (sub == 4) {
                if (at) { lsr(t, a, 8); arm_dp_reg(E, DP_ORR, 1, home, A_PC, t, SH_LSL, (int)n); }
                else arm_dp_reg(E, DP_ORR, 1, home, A_PC, a, SH_LSL, (int)n);
            } else if (sub == 5) {
                high = false;
                if (left_over <= 0) constant(home, 0);
                else arm_ubfx(E, home, a, at + (int)n, left_over);
            } else if (sub == 7) {
                const int k = left_over <= 0 ? (int)size - 1 : (int)n;
                arm_sbfx(E, home, a, at + k, (int)size - k);
            } else {
                const int k = (int)((sub ? n : 0u - n) & (size - 1u));          /* right */
                if (size == 16 && !k) mov(home, a);
                else if (size == 16 && k == 8) rev16(home, a);
                else if (size == 16) {
                    const int z = memory ? A_R12 : zext16(g, t);
                    arm_dp_reg(E, DP_ORR, 0, t, z, z, SH_LSL, 16);
                    arm_dp_reg(E, DP_ORR, 1, home, A_PC, t, SH_LSR, k);
                } else {
                    const int z = memory ? A_R12 : zext8(r, t);
                    arm_dp_reg(E, DP_ORR, 0, t, z, z, SH_LSL, 8);
                    arm_dp_reg(E, DP_ORR, 1, home, A_PC, t, SH_LSR, k);
                }
            }
        } else {
            int c = A_R12;                              /* the count */
            if (memory) c = t;
            arm_dp_imm(E, DP_AND, 0, c, reg_of[CX], sub < 2u ? size - 1u : 31u);
            const int v = memory ? A_R12 : t;           /* the value, wide */
            if (sub == 4) arm_shift_reg(E, SH_LSL, home, at ? (lsr(t, a, 8), t) : a, c);
            else if (sub == 5) arm_shift_reg(E, SH_LSR, home, memory ? A_R12 : size == 8 ? zext8(r, t) : zext16(g, t), c);
            else if (sub == 7) {
                if (at) arm_sbfx(E, v, a, 8, 8); else sext(v, a, (int)size);
                arm_shift_reg(E, SH_ASR, home, v, c);
            } else {
                const int z = memory ? A_R12 : size == 8 ? zext8(r, t) : zext16(g, t);
                arm_dp_reg(E, DP_ORR, 0, v, z, z, SH_LSL, (int)size);
                if (size == 8) arm_dp_reg(E, DP_ORR, 0, v, v, v, SH_LSL, 16);
                if (!sub) arm_dp_imm(E, DP_RSB, 0, c, c, 32);
                arm_shift_reg(E, SH_ROR, home, v, c);
            }
            if (sub == 5) high = false;
        }
    }
    if (memory) {
        access(STO(size), A_R12, m);
        if (top) {
            arm_ubfx(E, A_R12, A_R12, (int)size - 2, 1);
            arm_bfi(E, t, A_R12, 28, 1);
            state(LS_STR, t, S_NZ);
        }
        if (rare) T.r0 = R0_NONE;
        rejoin(rare);
    } else if (size == 8) set8(r, home, !high);
    else wrote(g, high);
    if (ring) {
        const int d = reg_of[g], low = size == 8 && r >= 4u ? 8 : 0, c = sub ? low + (int)size - 1 : low;
        if (keep) {                                     /* the others stay */
            const bool v = keep & F_O;
            T.quiet = true;
            arm_ubfx(E, A_R12, d, c, 1);
            if (v) {
                arm_dp_reg(E, DP_EOR, 0, A_R0, d, d, sub ? SH_LSL : SH_LSR, sub ? 1 : (int)size - 1);
                arm_ubfx(E, A_R0, A_R0, c, 1);
                arm_dp_reg(E, DP_ORR, 0, A_R12, A_R0, A_R12, SH_LSL, 1);
            }
            state(LS_LDR, A_R0, S_NZ);
            arm_bfi(E, A_R0, A_R12, v ? 28 : 29, v ? 2 : 1);
            state(LS_STR, A_R0, S_NZ);
        }
        if (kinds) {
            arm_dp_reg(E, DP_ORR, 1, A_R0, A_PC, d, SH_LSR, c + 1);
            T.host = HOST_ADD;
        }
    }
    T.quiet = false;
}

/* A branch to an exit: the path continues where the condition fails. */
static exit_t *leave_if(int cond, unsigned kind, uint32_t ip)
{
    static exit_t none;
    if (T.n_exits >= EXITS) { T.failed = true; return &none; }
    exit_t *const x = &T.exit[T.n_exits++];
    *x = (exit_t){ .at = (uint16_t)arm_branch_slot(E), .cond = (uint8_t)cond, .rest = (uint8_t)(T.n - 1u - T.i), .kind = (uint8_t)kind, .ip = (uint16_t)ip,
                   .reg = A_R12, .high = T.high, .state_cs = T.cs, .cs = state_of(T.i) };
    return x;
}

/* C and O of IMUL: does the product in p, of all 32 bits, fit? */
static void fits(int p, unsigned size)
{
    sext(A_R0, p, (int)size);
    arm_dp_reg(E, DP_SUB, 1, A_R0, A_R0, p, SH_LSL, 0);
    arm_e16(E, 0xBF18);         /* IT NE */
    arm_e16(E, 0x2003);         /* MOVNE r0, #3 */
    state(LS_LDR, A_R12, S_NZ);
    arm_bfi(E, A_R12, A_R0, 28, 2);
    state(LS_STR, A_R12, S_NZ);
}

static void mul_div(const x86_insn_t *in)
{
    const unsigned size = in->size, need = T.need[T.i];
    const bool is_mem = in->b.kind == OPD_MEM, sp = !is_mem && size == 16 && in->b.reg == SP;
    if (sp || (in->sub == MULDIV_IMUL3 && in->a.reg == SP) || (in->sub == 7 && size == 8) ||
        (in->sub == 4 && need & F_ALL)) { step(); return; }
    const bool flags = in->sub != 4 && need & (F_C | F_O);
    if (is_mem) load(in, size, A_R12);
    T.r0 = R0_NONE;
    if (in->sub == MULDIV_IMUL3) {
        if (flags) sext(A_R12, is_mem ? A_R12 : reg_of[in->b.reg], 16);
        arm_mov32(E, A_R0, flags ? (uint32_t)(int16_t)in->a.imm : in->a.imm & 0xFFFFu);
        arm_mul(E, reg_of[in->a.reg], is_mem || flags ? A_R12 : reg_of[in->b.reg], A_R0);
        wrote(in->a.reg, true);
        if (flags) fits(reg_of[in->a.reg], 16);
        return;
    }
    if (in->sub == 4 || in->sub == 5) {
        int a, b;
        if (in->sub == 4) {
            a = size == 8 ? zext8(0, A_R0) : zext16(AX, A_R0);
            b = is_mem ? A_R12 : size == 8 ? zext8(in->b.reg, A_R12) : zext16(in->b.reg, A_R12);
        } else {
            sext(A_R0, reg_of[AX], (int)size);
            if (size == 8 && !is_mem && in->b.reg >= 4u) arm_sbfx(E, A_R12, reg_of[in->b.reg - 4u], 8, 8);
            else sext(A_R12, is_mem ? A_R12 : reg_of[in->b.reg], (int)size);
            a = A_R0; b = A_R12;
        }
        arm_mul(E, reg_of[AX], a, b);
        wrote(AX, size == 16 || in->sub == 5);
        if (size == 16) {
            arm_dp_reg(E, DP_ORR, 1, reg_of[DX], A_PC, reg_of[AX], SH_LSR, 16);
            wrote(DX, false);
        }
        if (flags) fits(reg_of[AX], size);
        return;
    }
    /* DIV, IDIV: what makes an exception is for the interpreter */
    if (size == 8) {                    /* (DIV) */
        const int b = is_mem ? A_R12 : zext8(in->b.reg, A_R12);
        clean(AX);
        arm_dp_reg(E, DP_SUB, 1, A_PC, reg_of[AX], b, SH_LSL, 8);
        leave_if(C_CS, X_AGAIN, in->ip);
        arm_udiv(E, A_R0, reg_of[AX], b);
        T.lr = LR_NONE;
        arm_mls(E, A_LR, A_R0, b, reg_of[AX]);
        arm_dp_reg(E, DP_ORR, 0, reg_of[AX], A_R0, A_LR, SH_LSL, 8);
        wrote(AX, false);
        return;
    }
    if (in->sub == 6) {
        clean(AX);
        clean(DX);
        const int b = is_mem ? A_R12 : zext16(in->b.reg, A_R12), q = b == A_R12 ? A_LR : A_R12;
        arm_dp_reg(E, DP_SUB, 1, A_PC, reg_of[DX], b, SH_LSL, 0);
        leave_if(C_CS, X_AGAIN, in->ip);
        if (q == A_LR) T.lr = LR_NONE;
        arm_dp_reg(E, DP_ORR, 0, A_R0, reg_of[AX], reg_of[DX], SH_LSL, 16);
        arm_udiv(E, q, A_R0, b);
        arm_mls(E, reg_of[DX], q, b, A_R0);
        arm_mov(E, reg_of[AX], q);
        wrote(AX, false);
        wrote(DX, false);
        return;
    }
    clean(AX);
    sext(A_R12, is_mem ? A_R12 : reg_of[in->b.reg], 16);
    arm_dp_imm(E, DP_SUB, 1, A_PC, A_R12, 0);
    leave_if(C_EQ, X_AGAIN, in->ip);
    T.lr = LR_NONE;
    arm_dp_reg(E, DP_ORR, 0, A_R0, reg_of[AX], reg_of[DX], SH_LSL, 16);
    arm_sdiv(E, A_LR, A_R0, A_R12);
    arm_dp_imm(E, DP_ADD, 0, A_LR, A_LR, 0x8000u);      /* from -8000h to 7FFFh? */
    arm_dp_imm(E, DP_SUB, 1, A_PC, A_LR, 0x10000u);
    leave_if(C_CS, X_AGAIN, in->ip);
    arm_dp_imm(E, DP_SUB, 0, A_LR, A_LR, 0x8000u);
    arm_mls(E, reg_of[DX], A_LR, A_R12, A_R0);
    arm_mov(E, reg_of[AX], A_LR);
    wrote(AX, true);
    wrote(DX, true);
}

static void load_es(int h)              /* the selector in h, zero-extended; not in r0 */
{
    state(LS_STRH, h, S_SEG);
    arm_lsr(E, A_R0, h, 8);
    arm_dp_reg(E, DP_ADD, 0, A_R0, ST, A_R0, SH_LSL, 1);
    arm_ls_imm(E, LS_LDRH, A_R0, A_R0, S_EDGE);
    arm_dp_reg(E, DP_SUB, 1, A_PC, A_R0, h, SH_LSL, 0);
    T.es = rec.clean[T.i];
    if (T.es) {                         /* (another time not: other code) */
        exit_t *const x = leave_if(C_CS, X_ES, rec.next[T.i]);
        x->cs = rec.cs[T.i + 1u];
        arm_lsl(E, A_R0, h, 4);
        arm_dp_imm(E, DP_ADD, 0, A_R0, A_R0, 0x11000000u);
        state(LS_STR, A_R0, S_ESH);
        T.r0 = R0_ES;
        return;
    }
    arm_dp_imm(E, DP_ADD, 0, A_R0, h, 0x1100000u);
    arm_lsl(E, A_R0, A_R0, 4);
    arm_e16(E, 0xBF28);                 /* IT CS */
    arm_e16(E, 0x2000);                 /* MOVCS r0, #0 */
    state(LS_STR, A_R0, S_ESH);
    T.r0 = R0_ES;
}
static void load_ds(void)               /* the selector in r12, zero-extended */
{
    const unsigned to = T.i + 1u == T.n ? rec.end_kind : rec.kind;
    if (!to) {                          /* no traces with it: the interpreter goes on */
        state(LS_STRH, A_R12, S_SEG + 6);
        arm_dp_imm(E, DP_ADD, 0, DATA, A_R12, 0x1100000u);
        arm_lsl(E, DATA, DATA, 4);
        T.r0 = R0_NONE;
        return;
    }
    call_out(to == KIND_MARKS ? f16j_setds_b : rec.kind == KIND_MARKS ? f16j_setds_ba : f16j_setds, true);
    site_behind(T.i);
}
#if FAST32
/* Protected mode: the selector in r12. The instruction runs again if that
 * does not go; release: SP moves by so much. */
static void loaded_es(void)             /* r0 = S_ESH */
{
    T.r0 = R0_ES;
    T.es = rec.clean[T.i];
    if (!T.es) return;
    arm_dp_imm(E, DP_SUB, 1, A_PC, A_R0, 0);
    leave_if(C_EQ, X_ES, rec.next[T.i]);
}
static void loads_segment(unsigned seg, unsigned release)
{
    call_out(seg ? f16p_setds : f16p_setes, true);
    site(T.i, rec.in[T.i].ip, T.n - T.i);
    if (release) arm_dp_imm(E, DP_ADD, 0, STACK, STACK, release);
    if (!seg) loaded_es();
}
/* A far transfer at the same level. f16p_codeseg looks for the segment and
 * has r0 = the tag of where it leads. */
static void far_protected(const x86_insn_t *in)
{
    const uint32_t fall = (uint16_t)(in->ip + in->len);
    const bool from_memory = in->sub == FAR_CALLM || in->sub == FAR_JMPM;
    if (from_memory) load(in, 32, A_R12);
    else if (in->sub == FAR_RET) ls(LS_LDR, A_R12, STACK, 0);
    else arm_mov32(E, A_R12, (in->a.imm & 0xFFFFu) << 16 | in->target);
    if (in->sub == FAR_JMPM) { clean_all(T.high); T.high = 0; }
    call_out(f16p_codeseg, true);
    site(T.i, in->ip, T.n - T.i);
    if (in->sub == FAR_JMPM) {
        call_out(f16p_goto, false);
        T.left = true;
        return;
    }
    bool far = false;
    if (in->sub == FAR_RET) {
        arm_dp_imm(E, DP_ADD, 0, STACK, STACK, 4);
        if (in->b.imm) add_to(STACK, STACK, in->b.imm);
        far = in->b.imm && (sp_far(in->b.imm) || in->b.imm > 0x7FFFu);
    } else if (in->sub != FAR_JMP) {
        arm_mov32(E, A_R12, selector_of(T.i) << 16 | fall);
        push32(A_R12);
    }
    compare_imm(A_R0, rec.id[T.i + 1u] | rec.next[T.i], A_R12);
    exit_t *const x = leave_if(C_NE, far ? X_OUT : X_GOTO, 0);
    x->reg = A_R0;
    x->cs = x->state_cs;                /* (it has set S_MODE) */
    T.cs = rec.id[T.i + 1u];
    if (far) check_sp();
}
#endif
static void load_segment(unsigned seg, int h)
{
#if FAST32
    if (prot) { mov(A_R12, h); loads_segment(seg, 0); return; }
#endif
    if (seg) { mov(A_R12, h); load_ds(); }
    else load_es(h);
}

static void jcc(const x86_insn_t *in)
{
    const uint32_t next = rec.next[T.i], fall = (uint16_t)(in->ip + in->len);
    const unsigned cc = in->sub;
    if (T.i + 1u < T.n && rec.in[T.i + 1u].op == XO_JCC) T.host = T.hostin;
    if (in->target == fall) return;
    const bool taken = next == in->target;
    int cond;       /* of the x86 condition */
    if ((cc >> 1) == 5) {
        T.host = HOST_NONE;
        T.lr = LR_NONE;
        state(LS_LDR, A_R12, S_RES);
        state(LS_LDRB, A_LR, S_NZ);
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
        state(LS_LDR, A_R12, S_NZ);
        arm_dp_imm(E, DP_AND, 1, A_PC, A_R12, 0x60000000u);
        cond = C_NE;
        T.host = HOST_NONE;
    } else {
        static const uint8_t map[8] = { C_VS, C_CS, C_EQ, 0, C_MI, 0, C_LT, C_LE };
        if (T.hostin == HOST_NONE) {
            state(LS_LDR, A_R12, S_NZ);
            msr(A_R12);
            if (T.i + 1u < T.n && rec.in[T.i + 1u].op == XO_JCC) T.host = HOST_ADD;
        }
        cond = map[cc >> 1];
    }
    if (cc & 1) cond ^= 1;
    exit_t *const x = leave_if(taken ? cond ^ 1 : cond, X_IP, taken ? fall : in->target);
    x->late = T.out[T.i] ? T.late : 0;
    x->need = T.out[T.i];
}

static void advance(unsigned g, unsigned size)          /* SI, DI: DF is 0 */
{
    arm_dp_imm(E, DP_ADD, !T.quiet, reg_of[g], reg_of[g], size / 8u);
    wrote(g, true);
}
static void string(const x86_insn_t *in)
{
    const bool compares = in->sub == STR_CMPS || in->sub == STR_SCAS;
    if (compares || (in->rep && in->sub <= STR_STOS)) {
        static const uint8_t opcode[] = { [STR_MOVS] = 0xA4, [STR_STOS] = 0xAA, [STR_CMPS] = 0xA6, [STR_SCAS] = 0xAE };
        sync_cs(state_of(T.i));
        if (in->sub == STR_STOS || in->sub == STR_SCAS || in->mem_seg == 3) arm_dp_imm(E, DP_SUB, 0, A_R0, DATA, 0x11000000u);
        else if (in->mem_seg == 1) arm_mov32(E, A_R0, CS_OF(T.i));
        else if (in->mem_seg == 2) { state(LS_LDR, A_R0, S_SSH); arm_dp_imm(E, DP_SUB, 0, A_R0, A_R0, 0x11000000u); }
        else if (prot) state(LS_LDR, A_R0, S_ES);
        else { state(LS_LDRH, A_R0, S_SEG); arm_lsl(E, A_R0, A_R0, 4); }
        arm_mov32(E, A_R12, in->ip << 16 | (uint32_t)in->rep << 8 | opcode[in->sub] | (in->size == 16));
        call_out(f16j_string, true);
        site_behind(T.i);
        T.high &= (uint8_t)~(BIT(CX) | BIT(SI) | BIT(DI));
        T.zero8 &= (uint8_t)~(BIT(CX) | BIT(SI) | BIT(DI));
        return;
    }
    if (in->rep) { step(); return; }
    x86_insn_t m = *in;
    m.mem_direct = 0;
    m.disp = 0;
    m.mem_rm = 4;                               /* [SI] */
    if (in->sub != STR_STOS) {
        const bool direct = in->sub == STR_LODS && (in->size == 16 || T.zero8 & BIT(AX));
        load(&m, in->size, direct ? reg_of[AX] : A_R12);
        if (in->sub == STR_LODS) {
            if (!direct) set8(0, A_R12, true);
            else if (in->size == 16) wrote(AX, false);
            else T.high &= (uint8_t)~BIT(AX);
            advance(SI, in->size);
            return;
        }
    }
    m.mem_seg = 0;
    m.mem_rm = 5;                               /* ES:[DI] */
    clean(DI);
    stub_t *const s = es_base(S_STORE, &m, in->size);
    if (s) s->value = in->sub == STR_STOS ? value_of(&(x86_opd_t){ .kind = OPD_REG, .reg = AX }, in->size) : (value_t){ V_REG, A_R12, 0 };
    if (s) s->advance = in->sub == STR_STOS ? BIT(DI) : BIT(DI) | BIT(SI);      /* (the write may leave) */
    access(STO(in->size), in->sub == STR_STOS ? A_R1 : A_R12, AT_INDEX(A_R0, reg_of[DI]));
    if (in->sub == STR_MOVS) advance(SI, in->size);
    advance(DI, in->size);
    rejoin(s);
}

static int byte_of(unsigned r, int t) { return r < 4u ? reg_of[r] : zext8(r, t); }      /* in t: nothing is above it */
static void leave_frame(void)           /* MOV SP, BP; POP BP */
{
    int at = A_LR;
    if (T.lr != LR_FRAME) {
        at = A_R12;
        state(LS_LDR, at, S_SSH);
        uxtah(at, at, A_R5);
    }
    arm_mov(E, STACK, at);
    pop(A_R5);
    wrote(BP, false);
    if (!SP_CHECKED || T.marks) check_sp();
}

/* Will the high byte of g be 0 whatever it is now, with nothing before that
 * which reads it or may leave the trace? */
static bool high_cleared(unsigned g)
{
    for (unsigned i = T.i + 1u; i < T.n && i <= T.i + 8u; ++i) {
        const x86_insn_t *const in = &rec.in[i];
        const bool reg = in->a.kind == OPD_REG;
        if (in->size == 32) return false;       /* (step()) */
        if (in->size == 8 && reg && in->a.reg == g + 4u &&
            ((in->op == XO_MOV && in->b.kind == OPD_IMM && !in->b.imm) ||
             (in->op == XO_ALU && (in->sub == ALU_XOR || in->sub == ALU_SUB) && in->b.kind == OPD_REG && in->b.reg == in->a.reg))) return true;
        if (!reg || in->a.reg == (in->size == 8 ? g + 4u : g) || (in->size == 16 && in->a.reg == SP) ||
            (in->b.kind == OPD_REG && in->b.reg == (in->size == 8 ? g + 4u : g)) || !memory_ok(in, i)) return false;
        if (in->b.kind == OPD_MEM && !in->mem_direct &&
            ((unsigned)ea_first[in->mem_rm] == g || ea_second[in->mem_rm] == (int)g)) return false;
        if (in->op != XO_MOV && in->op != XO_INCDEC && (in->op != XO_ALU || in->sub == ALU_ADC || in->sub == ALU_SBB) &&
            (in->op != XO_SHIFT || in->sub < 4u || in->b.kind != OPD_IMM)) return false;
    }
    return false;
}

static void move(const x86_insn_t *in)
{
    const unsigned size = in->size, r = in->a.reg;
    if (in->a.kind == OPD_MEM) { store(in, size, value_of(&in->b, size)); return; }
    if (size == 16) {
        if (r == SP) {
#ifndef JIT16_EXACT
            if (in->b.kind == OPD_REG && in->b.reg == BP) {
                const x86_insn_t *const next = T.i + 1u < T.n ? &rec.in[T.i + 1u] : NULL;
                if (next && next->op == XO_POP && next->a.kind == OPD_REG && next->a.reg == BP) {    /* LEAVE */
                    ++T.i;
                    leave_frame();
                    return;
                }
                T.r0 = R0_NONE;         /* (0 is 10000h) */
                arm_dp_imm(E, DP_SUB, 0, A_R12, A_R5, 1);
                state(LS_LDR, A_R0, S_SSH);
                uxtah(STACK, A_R0, A_R12);
                arm_dp_imm(E, DP_ADD, 0, STACK, STACK, 1);
                return;
            }
#endif
            if (in->b.kind == OPD_MEM) load(in, 16, A_R12);
            else if (in->b.kind == OPD_IMM) arm_mov32(E, A_R12, in->b.imm);
            else mov(A_R12, low16(in->b.reg, A_R12));
            set_sp();
            return;
        }
        const int d = reg_of[r];
        if (in->b.kind == OPD_MEM) { load(in, 16, d); wrote(r, false); return; }
        if (in->b.kind == OPD_IMM) {
            constant(d, in->b.imm);
            wrote(r, false);
            if (in->b.imm < 256u) T.zero8 |= (uint8_t)BIT(r);
            return;
        }
        if (in->b.reg == r) return;
        if (in->b.reg == SP) {
            low16(SP, d);               /* (SP = 0 is 10000h) */
            wrote(r, true);
#ifndef JIT16_EXACT
            if (r == BP) { arm_mov(E, A_LR, STACK); T.lr = LR_FRAME; }
#endif
            return;
        }
        arm_mov(E, d, reg_of[in->b.reg]);
        const bool zero = T.zero8 & BIT(in->b.reg);
        wrote(r, T.high & BIT(in->b.reg));
        if (zero) T.zero8 |= (uint8_t)BIT(r);
        return;
    }
    const unsigned g = r & 3u;
    if (r < 4u && high_cleared(g)) { T.zero8 |= (uint8_t)BIT(g); T.high |= (uint8_t)BIT(g); }
    if (in->b.kind == OPD_MEM) {
        const bool direct = r < 4u && T.zero8 & BIT(g);
        load(in, 8, direct ? reg_of[g] : A_R12);
        if (direct) T.high &= (uint8_t)~BIT(g);
        else set8(r, A_R12, true);
        return;
    }
    if (in->b.kind == OPD_IMM) {
        const uint32_t k = in->b.imm & 0xFFu;
        if (r < 4u && T.zero8 & BIT(g)) { constant(reg_of[g], k); T.high &= (uint8_t)~BIT(g); }
        else if (r >= 4u && !k) {
            if (!(T.zero8 & ~T.high & BIT(g))) arm_ubfx(E, reg_of[g], reg_of[g], 0, 8);
            T.high &= (uint8_t)~BIT(g);
            T.zero8 |= (uint8_t)BIT(g);
        } else {
            constant(A_R12, k);
            set8(r, A_R12, true);
        }
        return;
    }
    if (in->b.reg == r) return;
    const int b = byte_of(in->b.reg, A_R12);
    set8(r, b, b == A_R12);
}

static void exchange(const x86_insn_t *in)
{
    const unsigned size = in->size, a = in->a.reg, b = in->b.reg;
    if (size == 16 && (b == SP || (in->a.kind == OPD_REG && a == SP))) { step(); return; }
    if (in->a.kind == OPD_MEM) {
        stub_t *rare;
        const ea_t m = locate(in, S_CHANGE, size, &rare);
        access(LD(size), A_R12, m);
        const int v = size == 16 ? reg_of[b] : b < 4u ? reg_of[b] : low8(b, other(m));
        access(STO(size), v, m);
        if (size == 8) set8(b, A_R12, true); else { mov(reg_of[b], A_R12); wrote(b, false); }
        if (rare) T.r0 = R0_NONE;
        rejoin(rare);
        return;
    }
    if (a == b) return;
    if (size == 8) {
        if ((a & 3u) == (b & 3u)) { rev16(reg_of[a & 3u], reg_of[a & 3u]); T.zero8 &= (uint8_t)~BIT(a & 3u); T.high |= (uint8_t)BIT(a & 3u); return; }
        T.r0 = R0_NONE;
        mov(A_R12, low8(a, A_R12));
        const int v = low8(b, A_R0);
        set8(a, v, false);
        set8(b, A_R12, false);
        return;
    }
    const uint8_t high = T.high, zero8 = T.zero8;
    arm_mov(E, A_R12, reg_of[a]);
    arm_mov(E, reg_of[a], reg_of[b]);
    arm_mov(E, reg_of[b], A_R12);
    wrote(a, high & BIT(b));
    wrote(b, high & BIT(a));
    if (zero8 & BIT(b)) T.zero8 |= (uint8_t)BIT(a);
    if (zero8 & BIT(a)) T.zero8 |= (uint8_t)BIT(b);
}

static void stack_op(const x86_insn_t *in)
{
    switch (in->sub) {
    case STK_LEAVE: leave_frame(); break;
    case STK_ENTER0:
        push(A_R5);
        low16(SP, A_R5);
        wrote(BP, true);
#ifndef JIT16_EXACT
        arm_mov(E, A_LR, STACK);
        T.lr = LR_FRAME;
#endif
        if (in->b.imm) add_to(STACK, STACK, 0u - in->b.imm);
        if (sp_far(0u - in->b.imm) || in->b.imm > 0x7FFFu) check_sp();
        break;
    case STK_PUSHA:
        low16(SP, A_R12);
        for (unsigned g = 0; g < 8u; ++g) push(g == SP ? A_R12 : reg_of[g]);
        break;
    case STK_POPA:
        for (unsigned g = 8; g--;)
            if (g == SP) arm_dp_imm(E, DP_ADD, 0, STACK, STACK, 2);
            else { pop(reg_of[g]); wrote(g, false); }
        break;
    default: step(); break;
    }
}

#include "fast16_wide.inl"
#include "fast16_x87.inl"

static void translate_insn(void)
{
    const x86_insn_t *const in = &rec.in[T.i];
    T.hostin = in->op == XO_JCC || T.carry ? T.host : HOST_NONE;
    if (in->op != XO_JCC) T.late = 0;
    T.host = HOST_NONE;
    T.carry = false;
#if X87_TRACES
    if (in->op == XO_FPU) { x87(in); return; }
    if (in->op != XO_NOP && in->op != XO_JMP) x87_restore();
#endif
    const uint32_t fall = (uint16_t)(in->ip + in->len);
    if (!memory_ok(in, T.i)) { step(); return; }
    if (is_wide(in)) { wide_insn(in); return; }
    switch (in->op) {
    case XO_ALU: alu(in); break;
    case XO_INCDEC: inc_dec(in); break;
    case XO_SHIFT: shift(in); break;
    case XO_MULDIV: mul_div(in); break;
    case XO_STR: string(in); break;
    case XO_NOP: case XO_JMP: break;
    case XO_MOV: move(in); break;
    case XO_LEA: {
        const int d = in->a.reg == SP ? A_R12 : reg_of[in->a.reg];
        offset_sum(d, in);
        if (d == A_R12) set_sp(); else wrote(in->a.reg, !in->mem_direct);
        break;
    }
    case XO_XCHG: exchange(in); break;
    case XO_PUSH:
        if (in->b.kind == OPD_MEM) { load(in, 16, A_R12); push(A_R12); }
        else push(value_in(value_of(&in->b, 16), A_R12));
        break;
    case XO_POP:
        if (in->a.kind == OPD_REG) {
            pop(in->a.reg == SP ? A_R12 : reg_of[in->a.reg]);
            if (in->a.reg == SP) set_sp(); else wrote(in->a.reg, false);
        } else {                        /* (no address has SP in it) */
            stub_t *rare;
            const ea_t m = locate(in, S_CHANGE, 16, &rare);
            pop(A_R12);
            access(LS_STRH, A_R12, m);
            if (rare) T.r0 = R0_NONE;
            rejoin(rare);
        }
        break;
    case XO_STK: stack_op(in); break;
    case XO_SEG:
        switch (in->sub) {
        case SEG_PUSH: push(value_in((value_t){ V_SELECTOR, in->sreg, 0 }, A_R12)); break;
        case SEG_POP:
#if FAST32
            if (prot) { ls(LS_LDRH, A_R12, STACK, 0); loads_segment(in->sreg, 2); break; }
#endif
            pop(A_R12);
            load_segment(in->sreg, A_R12);
            break;
        case SEG_LOAD:
            if (in->b.kind == OPD_MEM) { load(in, 16, A_R12); load_segment(in->sreg, A_R12); }
            else load_segment(in->sreg, zext16(in->b.reg, A_R12));
            break;
        case SEG_STORE:
            if (in->a.kind == OPD_MEM) store(in, 16, (value_t){ V_SELECTOR, in->sreg, 0 });
            else if (in->a.reg == SP) step();
            else { value_in((value_t){ V_SELECTOR, in->sreg, 0 }, reg_of[in->a.reg]); wrote(in->a.reg, false); }
            break;
        default:                        /* LES, LDS */
            if (in->a.reg == SP) { step(); break; }
            load(in, 32, A_R12);
#if FAST32
            if (prot) {
                call_out(in->sreg ? f16p_lds : f16p_les, true);
                site(T.i, in->ip, T.n - T.i);
                arm_uxth(E, reg_of[in->a.reg], A_R12);
                wrote(in->a.reg, false);
                if (!in->sreg) loaded_es();
                break;
            }
#endif
            arm_uxth(E, reg_of[in->a.reg], A_R12);
            wrote(in->a.reg, false);
            arm_lsr(E, A_R12, A_R12, 16);
            load_segment(in->sreg, A_R12);
            break;
        }
        break;
    case XO_MISC:
        switch (in->sub) {
        case MISC_CLD: break;
        case MISC_CBW: sext(A_R1, A_R1, 8); wrote(AX, true); break;
        case MISC_CWD: arm_sbfx(E, A_R3, A_R1, 15, 1); wrote(DX, true); break;
        case MISC_NOT:
            if (in->a.kind == OPD_MEM) {
                stub_t *rare;
                const ea_t m = locate(in, S_CHANGE, in->size, &rare);
                access(LD(in->size), A_R12, m);
                arm_dp_reg(E, DP_ORN, 0, A_R12, A_PC, A_R12, SH_LSL, 0);
                access(STO(in->size), A_R12, m);
                if (rare) T.r0 = R0_NONE;
                rejoin(rare);
            } else if (in->size == 8) {
                const unsigned g = in->a.reg & 3u;
                arm_dp_imm(E, DP_EOR, 0, reg_of[g], reg_of[g], in->a.reg < 4u ? 0xFFu : 0xFF00u);
                if (in->a.reg >= 4u) T.zero8 &= (uint8_t)~BIT(g);
            } else if (in->a.reg == SP) step();
            else { arm_dp_reg(E, DP_ORN, 0, reg_of[in->a.reg], A_PC, reg_of[in->a.reg], SH_LSL, 0); wrote(in->a.reg, true); }
            break;
        case MISC_MOVZX: case MISC_MOVSX: {
            const bool wide = in->sub == MISC_MOVSX;
            if (in->a.reg == SP) { step(); break; }
            const int d = reg_of[in->a.reg];
            if (in->b.kind == OPD_MEM) load(in, 8, d);
            else if (in->b.reg >= 4u) arm_ubfx(E, d, reg_of[in->b.reg - 4u], 8, 8);
            else arm_ubfx(E, d, reg_of[in->b.reg], 0, 8);
            if (wide) sext(d, d, 8);
            wrote(in->a.reg, wide);
            if (!wide) T.zero8 |= (uint8_t)BIT(in->a.reg);
            break;
        }
        case MISC_XLAT:
            if (in->mem_seg != 3) { step(); break; }
            T.r0 = R0_NONE;
            arm_dp_reg(E, DP_ADD, 1, A_R0, A_R4, zext8(0, A_R0), SH_LSL, 0);
            arm_uxth(E, A_R0, A_R0);
            arm_ls_reg(E, LS_LDRB, A_R12, DATA, A_R0);
            set8(0, A_R12, true);
            break;
        default: step(); break;
        }
        break;
    case XO_IO:
        if (!in->local || (in->sub != IO_OUT && in->size != 8)) { step(); break; }
        sync_cs(state_of(T.i));                 /* perhaps the interpreter does it: f16j_out8 */
        arm_movw(E, A_R0, in->ip);
        call_out(in->sub != IO_OUT ? f16j_in8 : in->size == 8 ? f16j_out8 : f16j_out16, true);
        site_behind(T.i);
        T.host = HOST_NONE;
        break;
    case XO_FLAG: {
#if X87_TRACES
        if (in->sub == FL_SAHF) { sahf(); break; }
#endif
        if (in->sub > FL_CMC) { step(); break; }
        if (!(T.need[T.i] & F_C)) break;
        static const uint8_t op[3] = { [FL_CLC] = DP_BIC, [FL_STC] = DP_ORR, [FL_CMC] = DP_EOR };
        state(LS_LDR, A_R12, S_NZ);
        arm_dp_imm(E, op[in->sub], 0, A_R12, A_R12, 0x20000000u);
        state(LS_STR, A_R12, S_NZ);
        break;
    }
    case XO_JCC: jcc(in); break;
    case XO_LOOP: case XO_JCXZ: {
        const bool loop = in->op == XO_LOOP;
        if (loop) {
            const bool exact = !(T.high & BIT(CX));
            arm_dp_imm(E, DP_SUB, 1, A_R2, A_R2, 1);
            wrote(CX, true);
            if (in->target == fall) break;
            if (!exact) test_register(CX, 16, K_Z);
        } else {
            if (in->target == fall) break;
            test_register(CX, 16, K_Z);
        }
        T.host = HOST_NONE;
        const bool taken = rec.next[T.i] == in->target;
        const int cond = loop ? C_NE : C_EQ;
        leave_if(taken ? cond ^ 1 : cond, X_IP, taken ? fall : in->target);
        break;
    }
    case XO_CALL:
        arm_mov32(E, A_R12, fall);
        push(A_R12);
        break;
    case XO_FAR: {
#if FAST32
        if (prot) { far_protected(in); T.r0 = R0_NONE; break; }
#endif
        const uint32_t cs = CS_OF(T.i), to = CS_OF(T.i + 1u);
        if (in->sub == FAR_JMPM) {
            load(in, 32, A_R12);
            mov(A_R0, A_R12);
            clean_all(T.high);
            call_out(T.marks ? f16j_far_b : f16j_far, false);
            T.left = true;
        } else if (in->sub == FAR_CALLM) {
            load(in, 32, A_R12);
            compare_imm(A_R12, to << 12 | rec.next[T.i], A_R0);
            leave_if(C_NE, X_FAR_CALL, fall);
            arm_mov32(E, A_R12, cs << 12 | fall);
            push32(A_R12);
        } else if (in->sub != FAR_RET) {
            if (in->sub == FAR_CALL) {
                arm_mov32(E, A_R12, cs << 12 | fall);
                push32(A_R12);
            }
        } else {
            pop32(A_R12);
            if (in->b.imm) add_to(STACK, STACK, in->b.imm);
            const bool far = in->b.imm && (sp_far(in->b.imm) || in->b.imm > 0x7FFFu);
            compare_imm(A_R12, to << 12 | rec.next[T.i], A_R0);
            leave_if(C_NE, far ? X_FAR_OUT : X_FAR, 0);
            if (far) check_sp();
        }
        T.r0 = R0_NONE;
        break;
    }
    case XO_IND: {
        int h = A_R12;
        if (in->b.kind == OPD_MEM) load(in, 16, A_R12); else h = zext16(in->b.reg, A_R12);
        if (in->sub == IND_CALL) {
            T.r0 = R0_NONE;
            compare_imm(h, rec.next[T.i], A_R0);
            leave_if(C_NE, X_CALL, fall)->reg = (uint8_t)h;
            arm_mov32(E, A_R12, fall);
            push(A_R12);
            break;
        }
        mov(A_R0, h);
        sync_cs(state_of(T.i));         /* (r12 is lost) */
        clean_all(T.high);
        call_out(goto_to(T.marks), false);
        T.left = true;
        break;
    }
    case XO_RET: {
        pop(A_R12);
        if (in->b.imm) add_to(STACK, STACK, in->b.imm);
        const bool far = in->b.imm && (sp_far(in->b.imm) || in->b.imm > 0x7FFFu);
        T.r0 = R0_NONE;
        compare_imm(A_R12, rec.next[T.i], A_R0);
        leave_if(C_NE, far ? X_OUT : X_GOTO, 0);
        if (far) check_sp();
        break;
    }
    default: step(); break;
    }
}

/* ---- the ways out ---- */
static void exit_to(uint32_t ip, unsigned kind)         /* another trace */
{
    arm_movw(E, A_R0, ip);
    if (kind) call_out(link_to(kind == KIND_MARKS), true);
    else call_out(f16j_interp, false);
}
static void emit_exit(const exit_t *x)
{
    const unsigned rest = x->rest + (x->kind == X_AGAIN), kind = rec.kind;
    arm_patch_branch(E, x->at, E->pos, x->cond);
    if (rest) arm_dp_imm(E, DP_ADD, 0, A_R8, A_R8, rest);
    if (x->late) late_flags(&T.lates[x->late - 1u], x->need);
    clean_all(x->high);
    if (x->kind > X_ES) mov(A_R0, x->reg);
    if (x->kind == X_ES) { constant(A_R0, 0); state(LS_STR, A_R0, S_ESH); }
    T.cs = x->state_cs;
    if (x->kind < X_FAR) sync_cs(x->cs);
    switch (x->kind) {
    case X_IP: case X_ES: exit_to(x->ip, kind); break;
    case X_AGAIN: exit_to(x->ip, 0); break;
    case X_CALL:
        arm_mov32(E, A_R12, x->ip);
        push(A_R12);
        /* fallthrough */
    case X_GOTO: call_out(goto_to(kind == KIND_MARKS), false); break;
    case X_OUT:
        if (prot) arm_uxth(E, A_R0, A_R0);
        call_out(f16j_interp, false);
        break;
    case X_FAR_CALL:
        arm_mov32(E, A_R12, x->cs << 12 | x->ip);
        push32(A_R12);
        /* fallthrough */
    case X_FAR: call_out(kind == KIND_MARKS ? f16j_far_b : f16j_far, false); break;
    default:                            /* X_FAR_OUT: SP is to be looked at */
        arm_lsr(E, A_R12, A_R0, 16);
        arm_lsl(E, A_R12, A_R12, 4);
        state(LS_STR, A_R12, S_CS);
        arm_uxth(E, A_R0, A_R0);
        call_out(f16j_interp, false);
        break;
    }
}
static void emit_stub(const stub_t *s)
{
    void (*const real_read[3])(void) = { f16j_eread8, f16j_eread16, f16j_eread32 }, (*const real_write[2])(void) = { f16j_ewrite8, f16j_ewrite16 };
    void (*const *read)(void) = real_read, (*const *write)(void) = real_write;
#if FAST32
    void (*const prot_read[3])(void) = { f16p_eread8, f16p_eread16, f16p_eread32 }, (*const prot_write[2])(void) = { f16p_ewrite8, f16p_ewrite16 };
    if (prot) { read = prot_read; write = prot_write; }
#endif
    x86_insn_t m = { .mem_direct = s->mem_direct, .mem_rm = s->mem_rm, .disp = s->disp };
    arm_patch_branch(E, s->at, E->pos, s->cond);
    T.i = s->i;
    T.cs = s->cs;
    T.quiet = false;
    switch (s->kind) {
    case S_LOAD:
        offset_sum(A_R0, &m);
        call_out(read[s->size >> 4], true);
        mov(s->reg, A_R12);
        break;
    case S_STORE: case S_MARKED:
        if (s->size == 32) { wide_stub(s, &m, write[1]); break; }
        mov(A_R12, value_in(s->value, A_R12));
        if (s->kind == S_STORE) offset_sum(A_R0, &m);
        for (unsigned g = SI; g <= DI; ++g) if (s->advance & BIT(g)) arm_dp_imm(E, DP_ADD, 1, reg_of[g], reg_of[g], s->size / 8u);
        call_out(s->kind == S_STORE ? write[s->size >> 4] : s->size == 8 ? f16j_dwrite8 : f16j_dwrite16, true);
        site_behind(s->i);
        break;
    default:
        if (s->saved) arm_e16(E, 0xBC00u | SAVED);
        sync_cs(state_of(s->i));
        arm_movw(E, A_R0, rec.in[s->i].ip);
        call_out(f16j_step, true);
        site_behind(s->i);
        if (s->saved) arm_e16(E, 0xB400u | SAVED);
        if (s->x87_r1) state(LS_LDR, A_R1, S_FPU);
        sync_cs(s->cs);
        break;
    }
    if (s->host) {
        state(LS_LDR, A_R12, S_NZ);
        if (s->host == HOST_SUB) arm_dp_imm(E, DP_EOR, 0, A_R12, A_R12, 0x20000000u);
        msr(A_R12);
    }
    if (s->lr == LR_CPU) state(LS_LDR, A_LR, S_CPU);
    if (s->lr == LR_FRAME) {
        state(LS_LDR, A_LR, S_SSH);
        uxtah(A_LR, A_LR, A_R5);
    }
    if (s->no_es) arm_mov32(E, A_R0, 0);
    arm_patch_branch(E, arm_branch_slot(E), s->back, C_AL);
}

static bool is_loop(void) { return rec.next[T.n - 1u] == rec.head && rec.cs[T.n] == rec.cs[0] && state_of(T.n) == state_of(0) && rec.end_kind == rec.kind; }
/* flags read after each instruction, backwards along the path */
static void live_flags(void)
{
    const uint32_t end = rec.next[T.n - 1u];
    const bool loop = is_loop();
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
                if (!pass) T.out[i] = (uint8_t)flags_read_at(CS_OF(i), rec.next[i] == in->target ? fall : in->target, 2);
                break;
            case XO_RET: case XO_IND: T.out[i] = F_ALL; u = 0; break;
            case XO_FAR:
                T.out[i] = in->sub == FAR_CALL || in->sub == FAR_JMP ? 0 : F_ALL;
                if (!prot) u = 0;
                break;
            default: if (!pass) T.out[i] = 0; break;
            }
            T.on[i] = (uint8_t)live;
            live |= T.out[i];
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

#if FAST32
/* The arena is the traces' of protected mode from here on, or not any more */
void jit16_protected_start(uint8_t *where, uint32_t size)
{
    J = size >= 1024u ? jit16_memory(sizeof(*J)) : NULL;
    prot = jit16_on = J != NULL;
    if (!J) return;
    memset(J, 0, sizeof(*J));
    home = where;
    home_size = size;
    jit16_move(where, size);
}
void jit16_protected_stop(void)
{
    if (!prot) return;
    jit16_flush();
    prot = jit16_on = jit16_stale = false;
    J = NULL;
    jit32_code_size = 0;
    jit16_unmarked();
}
/* What a call of WINN runs each time: behind that variant of fast32 (whose
 * place in SRAM nobody else can have while `prot`), as f16s_gate(). */
#if defined(NO_PAGING) && defined(__ARM_ARCH_8M_MAIN__)
#define IN_SIXTEEN __attribute__((noinline, section(".fast32s.text")))
#else
#define IN_SIXTEEN __attribute__((noinline))
#endif
static __attribute__((noinline)) void other_things(uint32_t size)
{
    if (size != extended) { extended = size; jit16_stale = true; }
    if (jit16_stale) jit16_reset();
    if (xlat_write_hi) jit16_code_written();
    if (memcmp(tables_now, &xrip_protection, sizeof(tables_now))) other_context();
}
/* Before fast16_run(): are there traces? so much extended memory */
bool IN_SIXTEEN jit16_protected_ready(uint32_t size)
{
    if (!prot) return false;
    const uint32_t *const now = &xrip_protection.gdt.base;
    if ((size ^ extended) | jit16_stale | xlat_write_hi | (now[0] ^ tables_now[0]) | (now[1] ^ tables_now[1]) |
        (now[2] ^ tables_now[2]) | (now[3] ^ tables_now[3]))
        other_things(size);
    cpu_state.f16.killed = 0;
    return true;
}
/* jit16_tick() for these: so many have run */
static __attribute__((noinline)) void protected_period(void)
{
    ticks = PERIOD;
    jit16_tick(1);
}
void IN_SIXTEEN jit16_protected_tick(uint32_t ran)
{
    static uint32_t some;
    some += ran;
    if (some < 1024u) return;
    ticks += some / 1024u;
    some %= 1024u;
    if (ticks >= PERIOD) protected_period();
}
/* jit32_written() for these traces */
void jit16_wrote(uint32_t linear, uint32_t size)
{
    if (prot && marked(linear, linear + size) && code_written(linear, linear + size)) cpu_state.f16.killed = 1;
}
#endif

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
void jit16_tick(uint32_t count)
{
    if (!J) return;
    tick(count);
#if FAST32
    if (prot && !ticks) look_again();
#endif
}

bool jit16_record_end(bool stuck)
{
    if (xlat_write_hi) jit16_code_written();
    rec.on = false;
    rec.refused |= stuck;
    if (!rec.n || rec.spoiled || jit16_stale)
        return false;
    jit16_stats.attempts++;
#if FAST32
    if (prot) look_again();             /* (what is not translated is no code) */
#endif
    if (!wins_room(4u + rec.n * 5u / 2u))
        return false;
    memset(&T, 0, __builtin_offsetof(__typeof__(T), call));
    T.marks = rec.kind == KIND_MARKS;
    T.cs = state_of(0);
    T.e.buf = T.code;
    T.e.cap = sizeof(T.code);
    T.n = rec.n;
    live_flags();
    /* SUBS.W r8, #n; IT MI; BLMI f16j_refill */
    arm_e32(E, 0xF1B8, (uint16_t)(0x0800u | T.n));
    arm_e16(E, 0xBF48);
    call_out(f16j_refill, true);
    for (T.i = 0; T.i < T.n; ++T.i)
        translate_insn();
#if X87_TRACES
    x87_restore();
#endif
    uint32_t loop_at = UINT32_MAX;
    if (!T.left) {
        clean_all(T.high);
        sync_cs(state_of(T.n));
        if (is_loop()) loop_at = arm_branch_slot(E);
        else exit_to(rec.next[T.n - 1u], rec.refused ? KIND_NONE : rec.end_kind);
    }
    T.quiet = false;
    for (unsigned k = 0; k < T.n_exits; ++k) emit_exit(&T.exit[k]);
    for (unsigned k = 0; k < T.n_stubs; ++k) emit_stub(&T.stub[k]);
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
        if (in->op == XO_CALL || (in->op == XO_FAR && (in->sub == FAR_CALL || in->sub == FAR_CALLM)) || (in->op == XO_IND && in->sub == IND_CALL)) ++depth;
        else if ((in->op == XO_RET || (in->op == XO_FAR && in->sub == FAR_RET)) && !depth--) t->body = (uint8_t)(i + 1u);
    }
    t->live = 1;
    t->n_sites = (uint8_t)T.n_sites;
    memcpy(SITES(t), T.site, T.n_sites * sizeof(site_t));
    const uint32_t at = host_at(start[n_traces]) + 4u;
    put_code(at - 4u, id | rec.head << 16);
    memcpy((void *)(uintptr_t)at, T.code, len);
    memset((void *)(uintptr_t)(at + len), 0, 4u * words - 4u - len);    /* (compact() reads it) */
    for (unsigned k = 0; k < T.n_calls; ++k)
        put_code(at + T.call[k].pos, branch_bits(at + T.call[k].pos, T.call[k].to, T.call[k].link));
    xlat_sync_code((void *)(uintptr_t)(at - 4u), len + 4u);
    number[n_traces] = (uint16_t)id;
    placed(words);
    J->bare_hi = 0;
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
        fprintf(f, "%x %x %05X:%04X %u insns%s", host_at(start[k]) + 4u, t->len, LINEAR(t->base), t->ip, t->n, t->live ? "" : " dead");
        for (unsigned r = 0; r < t->n_ranges; ++r) fprintf(f, " %05X-%05X", t->range[r].lo, t->range[r].hi);
        fprintf(f, "\n");
    }
    fwrite("\n", 1, 1, f);
    fclose(f);
    char code[256];
    snprintf(code, sizeof(code), "%s.bin", name);
    if (!(f = fopen(code, "wb"))) return;
    for (unsigned i = 0; i < n_banks; ++i) fwrite((void *)(uintptr_t)(bank[i].host + 4u * bank[i].from), 4, bank[i].to - bank[i].from, f);
    fclose(f);
}
#endif
#endif
