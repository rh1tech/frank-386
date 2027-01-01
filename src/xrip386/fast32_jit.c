/*
 * Traces for fast32: hot paths of flat 32-bit protected-mode code as
 * Cortex-M33 code in SRAM. What a trace is, fast16_jit.c tells; the two share
 * jit_traces.inl and, one at a time, the tables in SRAM. With the room of
 * the lent display memory the tables are larger ones, there and in the SRAM
 * that the traces had before (use_room()).
 *
 * All eight guest registers are in host registers throughout, so traces link
 * to each other and to themselves by one branch:
 *   r1 EAX  r2 ECX  r3 EDX  r4 EBX  r5 ESP  r7 EBP  r9 ESI  r10 EDI
 *   r6 size of extended memory less a margin, r8 instructions left,
 *   r11 guest memory; r0, r12 and lr are free.
 *
 * Memory: an address is compared with extended memory (a store: with the
 * part of it that has no translated code) unless the trace knows that it is
 * there: a constant one, or one near another through the same register. The
 * rest goes to jit32_access(). Code that patches the 32-bit constants of
 * instructions (id's drawing loops) does not kill their traces: they read
 * such a constant from where it is.
 *
 * A stack segment that is not flat (jit32_stack()) has traces of its own,
 * with its base in them.
 *
 * With paging (fast32p, jit32_paged) an address is an offset, and leads to
 * memory by the table of pages r11: look(). One look is good for all that is
 * near that address (PAGE_REACH); r6 is a second pointer then, s24 to s31
 * keep words of the table. An access that would fault, or whose page has no
 * word when that was to be expected, ends the trace before its instruction:
 * the interpreter does that. So nothing of the guest is changed before the
 * last access of an instruction. Constant addresses are looked up when the
 * trace is made, and again when the page table may have changed
 * (jit32_piece()).
 */
#if FAST16_JIT && FAST32
#include "platform.h"
#if defined(NO_PAGING) && defined(__ARM_ARCH_8M_MAIN__)         /* with fast32: only while that is loaded (fast32.inl) */
#define JIT32_SRAM(name) __attribute__((noinline, used, section(".fast32.both"))) name
#define JIT32_PAGED(name) __attribute__((noinline, used, section(".fast32p.text"))) name
#else
#define JIT32_SRAM(name) name
#define JIT32_PAGED(name) name
#endif
#include "cpu.h"
#include "fast16_jit.h"
#include "../fdos/xlat/xlat_internal.h"
#include "../fdos/xlat/pm32_decode.h"
#include "../vga.h"
#include "lent_code.h"
#include <string.h>

#define JIT32_CODE  4096u       /* bytes of one trace, at most */
#define JIT32_SITES 56u
#define EXT         0x100000u
#define MARGIN      0x4000u     /* of r6 */
#define LOW_DATA    0x9F000u    /* conventional memory, as in fast32_m33.S */
#define REACH       0x3000      /* one check is good for so many bytes on */
#define SOFT        16u
#define SOFT_KILLS  8u          /* so many traces go because a new one can write there itself */
#define MIXED       32u
#define OFTEN       64u
#define AT_EDGE     2u          /* rec.slow[] */
#define STACKS      8u
#define PAGES       2048u       /* that fast32p has */
#define MOV_R0_LR   0x4670u
#define CODE_TAIL   0x1000u     /* the interpreter runs on for JIT32P_WALK instructions at most */
#ifndef JIT32_PATIENCE
#define JIT32_PATIENCE 64u      /* so many pieces of other memory may come before the traces go for it */
#endif
#define JIT32_SMALL 0x10000u    /* (a CMP with F32P_BAD has other bits) */
#define PAGE_REACH  0xFF8       /* so far behind the address of a look() an access may start */

/* The frame of fast32_run(), and its state below fast32_tables */
#define K_NZ  0
#define K_DST 8
#define K_CPU 16
#define K_FPU 28

enum { AX, CX, DX, BX, SP, BP, SI, DI, ABSOLUTE, VIDEO_BASE, NOWHERE, WORD_OF /* + register: r0 is its word of the table */ };
static const uint8_t host_reg[8] = { 1, 2, 3, 4, 5, 7, 9, 10 };
#define R(g) ((int)host_reg[g])

/* fast32_m33.S */
extern void f32j_refill(void), f32j_link(void), f32j_goto(void), f32j_again(void), f32j_step(void), f32j_slow(void), f32j_clean(void);
extern void f32j_div(void), f32j_idiv(void), f32pj_div(void), f32pj_idiv(void);
extern void f32j_in8(void), f32j_out8(void), f32j_out16(void), f32pj_in8(void), f32pj_out8(void), f32pj_out16(void);
extern void f32j_vga8(void), f32j_vga16(void), f32j_vga32(void), f32j_vread8(void), f32j_vread16(void), f32j_vread32(void), f32j_miss(void), f32j_compared(void);
extern void f32pj_refill(void), f32pj_link(void), f32pj_goto(void), f32pj_again(void), f32pj_step(void), f32pj_slow(void), f32pj_miss(void);
extern void f32pj_look(void), f32pj_trapped(void), f32pj_leave(void), f32pj_compared(void);
extern void f32j_x87(void), f32pj_x87(void);
extern void f32pj_moves(void);
extern void f32j_fld64(void), f32j_fld80(void), f32j_fst64(void), f32j_fst80(void), f32pj_fld64(void), f32pj_fld80(void), f32pj_fst64(void), f32pj_fst80(void);
static const struct helpers { void (*refill)(void), (*link)(void), (*go)(void), (*again)(void), (*step)(void), (*slow)(void), (*miss)(void), (*compared)(void), (*fld64)(void), (*fld80)(void), (*fst64)(void), (*fst80)(void), (*in8)(void), (*out8)(void), (*out16)(void), (*div)(void), (*idiv)(void), (*x87)(void), (*moves)(void); }
    flat_helpers = { f32j_refill, f32j_link, f32j_goto, f32j_again, f32j_step, f32j_slow, f32j_miss, f32j_compared, f32j_fld64, f32j_fld80, f32j_fst64, f32j_fst80, f32j_in8, f32j_out8, f32j_out16, f32j_div, f32j_idiv, f32j_x87, f32j_step },
    paged_helpers = { f32pj_refill, f32pj_link, f32pj_goto, f32pj_again, f32pj_step, f32pj_slow, f32pj_miss, f32pj_compared, f32pj_fld64, f32pj_fld80, f32pj_fst64, f32pj_fst80, f32pj_in8, f32pj_out8, f32pj_out16, f32pj_div, f32pj_idiv, f32pj_x87, f32pj_moves };
static const struct helpers *H = &flat_helpers;
bool jit32_paged;
#define paged jit32_paged
/* The host's address of EIP 0; with paging, where code may be: from an
 * offset, so many bytes */
static uint32_t code_host, piece_from, piece_size;
#define CODE(ip) ((const uint8_t *)(uintptr_t)(code_host + (ip)))
/* EIP to physical memory */
static uint32_t physical_of(uint32_t ip) { return ip + (code_host - (uint32_t)(uintptr_t)fast_memory); }

jit16_stats_t jit32_stats;
uint32_t jit32_range[2], jit32_window = EXT, jit32_window_size, jit32_extended, jit32_killed;
bool jit32_running;
static bool stale, x87_there;

enum { F_C = 1, F_Z = 2, F_S = 4, F_O = 8, F_P = 16, F_A = 32, F_ALL = 63 };
#ifdef JIT16_EXACT              /* tools/fast16_test */
#define F_END F_ALL
#define F_OPEN F_ALL
#else                           /* no program reads PF or AF far from what set it, or takes S and O from a function */
#define F_END (F_C | F_Z)
#define F_OPEN (F_C | F_Z | F_S | F_O)
#endif

static unsigned cond_flags(unsigned cc)
{
    static const uint8_t reads[8] = { F_O, F_C, F_Z, F_C | F_Z, F_S, F_P, F_S | F_O, F_S | F_O | F_Z };
    return reads[cc >> 1 & 7];
}

static void insn_flags(const pm32_insn_t *in, unsigned *def, unsigned *use)
{
    unsigned d = 0, u = 0;
    switch (in->op) {
    case PM32_ALU:
        d = F_ALL;
        if (in->sub == ALU_ADC || in->sub == ALU_SBB) u = F_C;
        break;
    case PM32_NEG: d = F_ALL; break;
    case PM32_INCDEC: d = F_ALL & ~F_C; break;
    case PM32_SHIFT:
        if (in->sub == 2 || in->sub == 3) u = F_C;
        if (in->b.kind == PM32_IMM && (in->b.imm & 31u)) d = in->sub < 4 ? F_C | F_O : F_ALL;
        break;
    case PM32_SHLD: case PM32_SHRD:
        if (in->c.kind == PM32_IMM && (in->c.imm & 31u)) d = F_ALL;
        break;
    case PM32_IMUL: d = F_C | F_O; break;
    case PM32_MULDIV:
        if (in->sub < 6) d = F_C | F_O;
#ifdef JIT16_EXACT
        else u = F_ALL;         /* #DE stores them */
#endif
        break;
    case PM32_JCC: case PM32_SETCC: u = cond_flags(in->sub); break;
    case PM32_LOOP: if (in->sub < 2) u = F_Z; break;
    case PM32_FLAGS:
        switch (in->sub) {
        case 0x9C: case 0x9F: u = F_ALL; break;
        case 0x9D: d = F_ALL; break;
        case 0x9E: d = F_ALL & ~F_O; break;
        case 0xF5: d = u = F_C; break;
        default: d = F_C; break;
        }
        break;
    case PM32_STRING:
        if (!in->rep && (in->sub & ~9u) == 0xA6) d = F_ALL;
        break;
    case PM32_BIT: d = F_C; break;
    case PM32_MOV: case PM32_LEA: case PM32_MOVZX: case PM32_MOVSX: case PM32_XCHG: case PM32_NOT: case PM32_PUSH:
    case PM32_POP: case PM32_CALL: case PM32_JMP: case PM32_NOP: case PM32_LEAVE: case PM32_CBW: case PM32_CWD:
    case PM32_CLD: case PM32_STD: case PM32_STACK: case PM32_XLAT: case PM32_IO:
        break;
    case PM32_CALL_IND: case PM32_JMP_IND: case PM32_RET: u = F_END; break;
    case PM32_FPU: {                                    /* FCMOV and FCOMI only (XRIP), or #NM */
        const unsigned op = in->sub & 7u, group = in->sub >> 3 & 7u;
        if (!x87_there) u = F_ALL;
        if (in->sub < PM32_FPU_WAIT && in->a.kind == PM32_REG &&
            (((op == 2 || op == 3) && group < 4u) || ((op == 3 || op == 7) && group > 4u))) u = F_ALL;
        break;
    }
    default: u = F_ALL; break;
    }
    *def = d;
    *use = u;
}

static bool code_at(uint32_t ip) { return paged ? ip - piece_from < piece_size - CODE_TAIL : ip - EXT < jit32_extended - 16u; }

/* The flags the code at ip may read before it writes them. */
static unsigned flags_read_at(uint32_t ip, unsigned depth)
{
    unsigned open = F_ALL, live = 0;
    for (unsigned n = 0; n < 32u; ++n) {
        pm32_insn_t in;
        if (!code_at(ip) || !pm32_decode(CODE(ip), 15, ip, &in)) return live | open;
        unsigned d, u;
        insn_flags(&in, &d, &u);
        live |= u & open;
        open &= ~d;
        if (!open) return live;
        ip = in.ip + in.len;
        switch (in.op) {
        case PM32_JMP: case PM32_CALL: ip = in.target; break;
        case PM32_JCC: case PM32_LOOP:
            if (!depth) return live | (open & F_OPEN);
            live |= open & flags_read_at(in.target, depth - 1u);
            break;
        case PM32_CALL_IND: case PM32_JMP_IND: case PM32_RET: return live;
        default: break;
        }
    }
    return live | (open & F_OPEN);
}

/* ---- traces ---- */
/* A call out of a trace that may end it, by its return address: the next
 * instruction, and how many the trace has left */
typedef struct __attribute__((packed)) { uint16_t off; uint8_t rest, x87; uint32_t ip; } site_t;       /* x87: which one of the trace's x87_out, from 1; << 6: HOST_* */
/* What s9 to s23 have that goes to struct FPU at an exit: for each register
 * four bits, 0 or which one, from 1; and TOP, or X87_SAME */
typedef struct __attribute__((packed)) { uint32_t in; uint8_t top; } x87_out_t;
#define X87_SAME 0xFFu
#define X87_OUTS 24u
typedef struct __attribute__((packed)) { uint32_t lo, hi; } range_t;
/* The facts of a trace are in PSRAM, where its code is in the arena, times
 * 7/4 bytes a word: they are in one row, too. */
typedef struct __attribute__((packed)) {
    uint32_t base, ip;          /* base: stack_key when it was made */
    uint16_t len;
    uint8_t live, n, n_sites, n_ranges, n_outs;
    uint8_t misses;             /* checks before a loop that failed, lately */
    uint8_t holds;              /* it has patched constants in registers */
    uint8_t loop;               /* its end is its start */
    range_t range[];            /* then its sites, then x87_out_t of some of them */
} trace_t;
#define RANGES 12u
#define FACTS(words) ((words) * 7u / 4u)
#define FACT_WORDS(bytes) (((bytes) * 4u + 6u) / 7u)
#define PLACE jit32_place
#ifndef JIT32_ROOM                              /* of the arena, at most */
#if VGA_LENDS
#define JIT32_ROOM VGA_LENT_BYTES
#else
#define JIT32_ROOM 0x9000u
#endif
#endif
#define MOST(a, b) ((a) > (b) ? (a) : (b))

/* In PSRAM */
struct rec {
    uint32_t head_cs, head;     /* head_cs: stack_key */
    unsigned n;
    uint32_t jumps;
    bool refused, on, spoiled;
    pm32_insn_t in[JIT16_MAX];
    uint32_t ea[JIT16_MAX];     /* the address it had */
    uint32_t sp[JIT16_MAX];     /* where the stack is before it (LEAVE: EBP) */
    uint32_t next[JIT16_MAX];
    uint32_t x87[JIT16_MAX];    /* struct FPU at FPU_WIDE: before it */
    uint16_t cw[JIT16_MAX];
    uint8_t slow[JIT16_MAX];    /* with paging: that has no word in the table; AT_EDGE: memory, but the page behind it is elsewhere */
    bool slow_stack[JIT16_MAX];
};
typedef struct { uint16_t pos; uint8_t link; uint32_t to; } call_t;
typedef struct { uint16_t pos; uint8_t cond, rest, kind; uint32_t ip; x87_out_t x87; } exit_t;
/* A store that was to go to the VGA's memory and cannot: behind the trace */
typedef struct { uint16_t outside, closed, back; uint8_t t, size, rest, x87; uint32_t ip; } stub_t;
enum { TO_LINK, TO_AGAIN, TO_R0, TO_MISS }; /* another trace; the interpreter runs this instruction; EIP is in r0;
                                               the first instruction, and it counts */
/* Register + d is there for lo <= d < hi, by a check of the trace */
enum { UNKNOWN, EXTENDED, WINDOW, LOW, VIDEO, PAGE };       /* the part of it where stores may go; conventional; A0000-AFFFF;
                                                       by the table of pages */
typedef struct { uint8_t where; bool loose; int32_t lo, hi; } room_t;
/* What a loop wants of a register that stays, but for the low byte, or goes
 * on by the same number each time: from its value at the start */
typedef struct { uint8_t where; bool clash; int32_t lo, hi; } want_t;
enum { HOST_NONE, HOST_SUB, HOST_ADD };     /* the host's flags are x86's; C inverted or not */
enum { HOLD_VIDEO = 1, HOLD_SOFT };         /* vga_direct's base; a constant that is patched, by its address */
#define HOLDS 8u
struct translation {
    arm_emit_t e;
    uint8_t code[JIT32_CODE];
    unsigned n, i;
    uint8_t need[JIT16_MAX], exit_need[JIT16_MAX], end_need;    /* flags read later; behind an exit; behind the end */
    uint8_t host, host_ok;      /* the flags that are right there */
    uint8_t hostin, hostin_ok;  /* before this instruction */
    unsigned quiet_to;          /* the host's flags are for this instruction */
    room_t room[8];
    struct { bool known; uint32_t value; } is[8];       /* a constant */
    uint32_t max[8];            /* the largest value the register can have */
    bool borrow[8];             /* it is 0 or -1 */
    uint8_t p;                  /* r0 is the host address of register p + p_d, or p_d */
    int32_t p_d;
    /* With paging: */
    uint8_t q;                  /* r6 is the host address of register q + q_d */
    int32_t q_d;
    uint8_t word_in[8];         /* the word of the table for room[] is in this register s, or 0 */
    bool check_look;            /* the next look() needs its word checked: no trace's access follows it */
    bool unchecked;             /* the next access is the first by a word nobody looked at */
    uint8_t looked[8], pinned;  /* where that was looked up; registers from s24 on that a loop needs */
    unsigned quiet_from;        /* the one that set the host's flags */
    bool carry_waits;           /* this one reads memory first, then the host's C */
    bool only_host, stored;     /* all flags that count are there, and not in the frame; they are in the frame */
    bool sp_sure;               /* ESP is far from both ends of 64 KB, */
    int32_t sp_went;            /* and has moved by so much since */
    uint8_t fixed, low, went;   /* registers that a loop can check before; the low byte was written; it moved, */
    int32_t by[8];              /* by so much */
    bool open;                  /* vga_direct has the base that this trace uses */
    unsigned n_calls, n_exits, n_sites, n_stubs;
    call_t call[200];
    exit_t exit[JIT16_MAX * 2u];
    site_t site[JIT16_MAX * 2u];
    stub_t stub[JIT16_MAX];
    bool failed, left;
    bool soft_read;             /* this instruction's constant is read where it is */
    /* The x87, from where the trace has made sure of its state (enter_x87()) */
    struct {
        bool on;
        struct x87_map {
            uint8_t in[8], dirty;       /* for each register: s9 to s23, from 1; not the same in struct FPU */
            uint8_t top, was_top;       /* as struct FPU has it */
        } now, sure;
        uint8_t precise, rounding;
        uint8_t mode;           /* what FPSCR is made for: the rounding | 4: more than 24 bits */
        uint8_t pops;           /* this instruction does that, but has not yet: site_here() */
        /* The host did what it can not do for all numbers: x87_check() has to
         * look before anything is done that can not be done twice. If so,
         * the interpreter goes on at instruction sure_i, with that map. */
        bool unsure;
        bool to_int;            /* it was that: which need not be exact, whatever the precision */
        uint8_t sure_i;
        bool by_c;              /* C did one: there is an FPU, and what is recorded of its state may be wrong from here on: */
        uint32_t r12_at;        /* r12 is struct FPU for code from here on */
    } x87;
    unsigned n_outs;
    x87_out_t out[X87_OUTS];
    /* What a pass learns for the next one */
    bool again;
    bool loud[JIT16_MAX];       /* this access needs the host's flags for itself */
    bool keep[JIT16_MAX];       /* the word looked up here is used again */
    uint8_t favourite;          /* the register for r6 */
    bool lr_stays;              /* it has what is to be stored */
    uint32_t lo_at;             /* there r12 is a register and the lowest displacement of its room */
    want_t want[8];
    /* What each turn of a loop would read or make anew is in s24 to s31 from
     * its head on: held() */
    struct { uint8_t kind; bool lost; uint32_t what; } hold[HOLDS];
    unsigned n_holds;
    bool no_holds;
    unsigned held;              /* so many of them this pass has loaded */
    bool for_float;             /* VLDR is to read there */
    unsigned counter;           /* instruction with a loop-carried INC/DEC in r6, or n */
    bool counter_lost;
};
static struct jit32_memory {
    struct rec path;
    struct translation t;
    uint8_t facts[FACTS(JIT32_ROOM / 4u)];
    uint8_t tries[1u << JIT16_COUNT_BITS];
    uint16_t need[1u << JIT16_COUNT_BITS];
    uint16_t to[MOST(JIT16_TRACES, JIT32_TRACES)];
    uint32_t bare_lo, bare_hi;  /* code_written() */
    uint32_t mixed[MIXED];      /* heads of loops whose checks failed often; instructions with such a look() */
    unsigned n_mixed;
    uint32_t often[OFTEN];      /* instructions that traces end at (TO_AGAIN), often */
    unsigned n_often;
    uint32_t soft[SOFT];        /* constants that the program patches */
    uint8_t soft_kills[SOFT];
    unsigned n_soft, soft_direct;       /* bits: a trace writes it without a look at the others */
    uint32_t code_lo, code_hi;  /* that was translated since the last reset */
    /* With paging, for each page of offsets: what traces know of it, the
     * host's address of offset 0 as it is mapped; or 0 */
    uint32_t plain[PAGES], known_page[PAGES / 32u], code_page[PAGES / 32u], stored_page[PAGES / 32u];
    uint32_t epoch;
    uint8_t strange, resets;    /* so often the pages were others, and all traces went for that */
    bool same;                  /* they are as the traces know them */
#if F32_PAST_PAGES
    struct jit32_score score[PAGES];                    /* of physical pages: past_watch.inl */
#endif
    struct { uint32_t base, mask; } stack[STACKS];      /* the segments that are not flat, from 1 */
    unsigned n_stacks;
} *J;
_Static_assert(sizeof(struct jit32_memory) + (48u << 10) <= JIT32_MEMORY, "");       /* (the shelf) */
#define rec (J->path)
#define CS_OF(i) 0u
#define T (J->t)
#define ROOM JIT32_ROOM
#define TRACE_AT(k) ((trace_t *)(void *)(J->facts + FACTS((uint32_t)start[k])))
#define RANGE(t, r) ((t)->range[r])
#define SITES(t) ((site_t *)(void *)((t)->range + (t)->n_ranges))
#define SITE(t, i) (SITES(t)[i])
#define OUTS(t) ((x87_out_t *)(void *)(SITES(t) + (t)->n_sites))
#define FACTS_SIZE(ranges, sites, outs) (sizeof(trace_t) + (ranges) * sizeof(range_t) + (sites) * sizeof(site_t) + (outs) * sizeof(x87_out_t))
#define MOVE_FACTS(k, to) memmove(J->facts + FACTS((uint32_t)(to)), t, FACTS_SIZE(t->n_ranges, t->n_sites, t->n_outs))

#define HOT (max_traces > JIT16_TRACES ? JIT32_HOT : JIT16_HOT)
#define BATCH (max_traces > JIT16_TRACES ? JIT32_BATCH : JIT16_BATCH)
#define PERIOD (max_traces > JIT16_TRACES ? JIT32_PERIOD : JIT16_PERIOD)
#define HEAD 8u                 /* its number, its EIP */
#define STATS jit32_stats
#define UNLINKED(at, x) branch_bits(at, (uint32_t)(uintptr_t)H->link, true)
/* An exit has its EIP behind the branch, linked or not. */
static uint32_t helper(void (*f)(void)) { return (uint32_t)(uintptr_t)f & ~1u; }
static bool eip_behind(uint32_t to)
{
    void (*const f[])(void) = { H->link, H->again, H->step, H->miss, H->in8, H->out8, H->out16, H->div, H->idiv, H->moves };
    for (unsigned k = 0; k < sizeof(f) / sizeof(f[0]); ++k) if ((to & ~1u) == helper(f[k])) return true;
    return false;
}
#define SKIP(hw2, to) (word != NO_WORD || eip_behind(to) ? 2u : 0u)
/* Of each stack segment only its own traces can be found: the others have
 * their key and that of now in the upper bits of the tag. */
static uint32_t stack_key, stack_base;
static uint32_t slots_key;      /* the tags are for the traces of this one (jit32_stack_stays()) */
static bool stack_narrow;       /* SP, not ESP */
#define NO_KEY (STACKS << 28)   /* one too many: no traces */
static uint32_t tag_of(uint32_t base, uint32_t ip) { return ip ^ base ^ slots_key; }
static uint32_t branch_bits(uint32_t at, uint32_t to, bool link);
#define SHELVE(k) shelve(k)                     /* compact(): that one goes */
static void shelve(unsigned k);

/* Keep aligned branch targets from piling up in the same four slots.
 * LOOK, f32j_link and f32j_goto in fast32_m33.S use the same hash. */
#define LINEAR(base) (base)
#define HASH(base, ip) ((ip) ^ ((ip) >> JIT16_COUNT_BITS))
#define COUNT_HASH(base, ip) HASH(base, ip)
#include "jit_traces.inl"

/* ---- the shelf: traces that the arena has no room for ----
 * What must leave it for a hotter one goes there, in PSRAM: the last ones, in a
 * ring. When it is wanted again that takes a copy, and no translation: that is
 * most of a millisecond, and a program with more hot code than room has a
 * hundred a second. As good as those in the arena: what is killed is not here
 * either, and with all of them all of these go. But nobody watches the guest's
 * code for them, so there is a sum of it. The code is as if it were at
 * NOWHERE_AT, and leads to no other trace. */
struct shelved {
    uint32_t base, ip, sum;
    uint16_t len, words;
    uint8_t n, n_ranges, n_sites, n_outs, loop, pad[3];
};
#ifndef SHELF_SLOTS
#define SHELF_SLOTS 1024u                       /* a power of 2 */
#endif
#define NOWHERE_AT 0x20100000u                  /* (a BL can reach all of the SRAM from there) */
static uint32_t *shelf;                         /* where in the ring, and 1; 0: none. Behind it the ring, */
static uint32_t shelf_size, shelf_top;          /* its bytes; and all that ever were put there */
#define SHELF_RING ((uint8_t *)(shelf + SHELF_SLOTS))
static uint32_t *shelf_slot(uint32_t base, uint32_t ip) { return &shelf[(ip ^ ip >> 10 ^ base >> 20) & (SHELF_SLOTS - 1u)]; }
static struct shelved *shelf_find(uint32_t base, uint32_t ip)
{
    const uint32_t at = shelf ? *shelf_slot(base, ip) : 0;
    if (!at || shelf_top - (at - 1u) > shelf_size) return NULL;
    struct shelved *const s = (struct shelved *)(void *)(SHELF_RING + (at - 1u) % shelf_size);
    return s->ip == ip && s->base == base ? s : NULL;
}
static void shelf_drop(uint32_t base, uint32_t ip) { if (shelf_find(base, ip)) *shelf_slot(base, ip) = 0; }
static void shelf_clear(void)
{
    if (shelf) memset(shelf, 0, SHELF_SLOTS * 4u);
    shelf_top = 0;
}
static void forget_traces(void) { forget_all(); shelf_clear(); }
/* The guest's code of these ranges, as one number; or it is not all there, or
 * has a constant that is patched: false */
static bool code_sum(const range_t *range, unsigned n, uint32_t *sum)
{
    uint32_t h = 0;
    for (unsigned r = 0; r < n; ++r) {
        const uint32_t lo = range[r].lo, hi = range[r].hi;
        if (!code_at(lo) || !code_at(hi - 1u)) return false;
        for (unsigned k = 0; k < J->n_soft; ++k) if (J->soft[k] + 4u > lo && J->soft[k] < hi) return false;
        for (uint32_t at = lo; at < hi;) {
            uint32_t v = 0;
            const uint32_t left = hi - at, size = left < 4u ? left : 4u;
            memcpy(&v, CODE(at), size);
            h = (h ^ v) * 0x9E3779B1u;
            h ^= h >> 15;
            at += size;
        }
    }
    *sum = h;
    return true;
}
/* A trace's code goes from one place to another: its branches. To the shelf:
 * those to other traces are none. */
static void copy_code(uint16_t *to, uint32_t to_at, const uint16_t *from, uint32_t from_at, uint32_t len, bool away)
{
    const unsigned n = len / 2u;
    for (unsigned i = 0; i < n; ++i) {
        const uint32_t hw1 = to[i] = from[i];
        if (hw1 < 0xE800u || i + 1u >= n) continue;
        const uint32_t hw2 = to[i + 1u] = from[i + 1u], at = from_at + 2u * i++;
        if (hw1 >= 0xF800u || hw1 < 0xF000u || !(hw2 & 0x8000u) || !(hw2 & 0x1000u)) continue;
        const uint32_t s = hw1 >> 10 & 1u, i1 = ~(hw2 >> 13 ^ s) & 1u, i2 = ~(hw2 >> 11 ^ s) & 1u;
        const uint32_t target = at + 4u + ((hw2 & 0x7FFu) << 1 | (hw1 & 0x3FFu) << 12 | i2 << 22 | i1 << 23 | (s ? 0xFF000000u : 0u));
        const uint32_t new_at = at - from_at + to_at;
        bool behind = true;                             /* an EIP: SKIP() */
        if (target - from_at >= len) {                  /* (within it the distance is the same) */
            const bool trace = away && word_at(target) < start[n_traces];
            const uint32_t bits = trace ? UNLINKED(new_at, 0) : branch_bits(new_at, target, hw2 & 0x4000u);
            to[i - 1u] = (uint16_t)bits;
            to[i] = (uint16_t)(bits >> 16);
            behind = trace || eip_behind(target);
        }
        for (unsigned k = 0; behind && k < 2u && i + 1u < n; ++k) { ++i; to[i] = from[i]; }
    }
}
static void shelve(unsigned k)
{
    const trace_t *const t = TRACE_AT(k);
    uint32_t sum;
    if (!shelf || !t->live || t->holds || stale || !code_sum(t->range, t->n_ranges, &sum)) return;
    const uint32_t facts = t->n_ranges * sizeof(range_t) + t->n_sites * sizeof(site_t) + t->n_outs * sizeof(x87_out_t);
    const uint32_t bytes = (sizeof(struct shelved) + t->len + facts + 7u) & ~7u, left = shelf_size - shelf_top % shelf_size;
    if (left < bytes) shelf_top += left;
    if (shelf_top > 0xF0000000u) shelf_clear();
    uint8_t *const to = SHELF_RING + shelf_top % shelf_size;
    *(struct shelved *)(void *)to = (struct shelved){ .base = t->base, .ip = t->ip, .sum = sum, .len = t->len, .words = (uint16_t)words_of(k), .n = t->n,
                           .n_ranges = t->n_ranges, .n_sites = t->n_sites, .n_outs = t->n_outs, .loop = t->loop };
    const uint32_t at = host_at(start[k]) + HEAD;
    copy_code((uint16_t *)(void *)(to + sizeof(struct shelved)), NOWHERE_AT, (const uint16_t *)(uintptr_t)at, at, t->len, true);
    memcpy(to + sizeof(struct shelved) + t->len, t->range, facts);
    *shelf_slot(t->base, t->ip) = shelf_top + 1u;
    shelf_top += bytes;
}
/* What is wanted (rec: head, jumps) is on the shelf: to the arena, if it is
 * worth its room there. False: it has to be made. */
static bool from_shelf(void)
{
    const struct shelved *const s = shelf_find(rec.head_cs, rec.head);
    if (!s || stale) return false;
    const uint8_t *const code = (const uint8_t *)(s + 1);
    const struct shelved h = *s;
    uint32_t sum;
    if (!code_sum((const range_t *)(const void *)(code + h.len), h.n_ranges, &sum) || sum != h.sum) {
        shelf_drop(rec.head_cs, rec.head);
        return false;
    }
    rec.n = h.n;
    const uint32_t top = shelf_top;
    if (!wins_room(h.words)) return true;               /* (nor would a new one) */
    if (shelf_top != top && shelf_find(rec.head_cs, rec.head) != s) {  /* (what left for it is where it was) */
        rec.n = 0;
        return false;
    }
    unsigned id = 0;
    while (HEATS[id] != FREE) ++id;
    trace_t *const t = TRACE_AT(n_traces);
    *t = (trace_t){ .base = h.base, .ip = h.ip, .len = h.len, .live = 1, .n = h.n, .n_sites = h.n_sites, .n_ranges = h.n_ranges,
                    .n_outs = h.n_outs, .loop = h.loop };
    memcpy(t->range, code + h.len, h.n_ranges * sizeof(range_t) + h.n_sites * sizeof(site_t) + h.n_outs * sizeof(x87_out_t));
    const uint32_t at = host_at(start[n_traces]) + HEAD, code_words = (h.len + HEAD) / 4u;
    put_code(at - 8u, id);
    put_code(at - 4u, h.ip);
    copy_code((uint16_t *)(uintptr_t)at, at, (const uint16_t *)(const void *)code, NOWHERE_AT, h.len, false);
    memset((void *)(uintptr_t)(at + h.len), 0, 4u * (h.words - code_words));
    xlat_sync_code((void *)(uintptr_t)(at - 8u), h.len + 8u);
    number[n_traces] = (uint16_t)id;
    placed(h.words);
    J->bare_hi = 0;
    const uint32_t heat = rec.jumps * h.n * JIT16_WORTH / 128u;
    HEATS[id] = (uint16_t)(heat < 0x9000u ? heat : 0x9000u);
    enter(h.base, h.ip, at | 1u);
    *shelf_slot(h.base, h.ip) = 0;                      /* (it comes back with what it is then) */
    jit32_stats.shelved++;
    jit32_stats.live++;
    return true;
}
#include "../fpu_state.h"

/* Code marks: 64-byte blocks of 1 MB, more than once. Only stores into the
 * range that has code are looked up. */
#define BLOCK(address) ((address) >> XLAT_CODE_BLOCK_SHIFT & 0x3FFFu)
static void mark(uint32_t lo, uint32_t hi)              /* EIPs */
{
    if (paged) { lo = physical_of(lo); hi = physical_of(hi); }
    for (uint32_t b = (lo > 3u ? lo - 3u : 0u) >> XLAT_CODE_BLOCK_SHIFT; b <= (hi - 1u) >> XLAT_CODE_BLOCK_SHIFT; ++b)
        xlat_code_map[(b & 0x3FFFu) >> 3] |= (uint8_t)(1u << (b & 7u));
    lo &= 0xFFFFFu;             /* (across 1 MB: fast16's traces begin with none) */
    hi &= 0xFFFFFu;
    if (lo < hi) jit16_marked(lo, hi);
}
#define BIT(map, k) ((map)[(k) >> 5] >> ((k) & 31u) & 1u)
#define SET(map, k) ((map)[(k) >> 5] |= 1u << ((k) & 31u))
static inline __attribute__((always_inline)) bool has_code(uint32_t physical, uint32_t size)
{
    if (!paged || !jit32_code_size || physical >= jit32_code + jit32_code_size || physical + size <= jit32_code) return false;
    for (uint32_t at = 0; at < size; at += 0x1000u) {
        const uint32_t k = (physical + at - physical_of(0)) >> 12;
        if (k < PAGES && BIT(J->code_page, k)) return true;
    }
    return false;
}
LENT_CODE bool jit32_has_code(uint32_t physical, uint32_t size) { return has_code(physical, size); }
bool JIT32_PAGED(jit32_near_code)(uint32_t physical, uint32_t size) { return has_code(physical, size); }     /* the same, for fast32p */
/* A bound that fits an immediate: 8 significant bits */
static uint32_t rounded(uint32_t v, bool up)
{
    const unsigned low = v < 0x100u ? 0u : 24u - (unsigned)__builtin_clz(v);
    if (up) v += (1u << low) - 1u;
    return v >> low << low;
}
/* Stores go directly into what lies above the code, or below it. All traces
 * have the bounds. */
static bool choose_window(void)
{
    const uint32_t end = EXT + jit32_extended - MARGIN;
    const uint32_t top = rounded(J->code_hi + 0x100u, true), bottom = J->code_lo;       /* (0x100: known()) */
    const uint32_t above = top < end ? end - top : 0, below = bottom > EXT + MARGIN ? bottom - EXT - MARGIN : 0;
    const uint32_t lo = above >= below ? top : EXT;
    const uint32_t size = rounded(above >= below ? above : below, false);
    const bool other = lo != jit32_window || size != jit32_window_size;
    jit32_window = lo;
    jit32_window_size = size;
    return other;
}
/* Code from lo to hi is to be translated. */
static void cover_pages(uint32_t lo, uint32_t hi)
{
    for (uint32_t k = lo >> 12; k <= (hi - 1u) >> 12; ++k) {
        if (BIT(J->code_page, k)) continue;
        if (BIT(J->stored_page, k)) {                   /* some traces write there without a look */
            forget_traces();
            J->soft_direct = 0;
            memset(J->stored_page, 0, sizeof(J->stored_page));
            for (unsigned i = 0; i < rec.n; ++i) mark(rec.in[i].ip, rec.in[i].ip + rec.in[i].len);
        }
        SET(J->code_page, k);
        SET(J->known_page, k);
        J->plain[k] = code_host;
        if (k + 1u < PAGES) {                           /* (CODE_TAIL) */
            SET(J->known_page, k + 1u);
            J->plain[k + 1u] = code_host;
        }
        f32p_protect(physical_of(k << 12));
    }
}
static void cover(uint32_t lo, uint32_t hi)
{
    if (paged) {
        if (lo < J->code_lo) J->code_lo = lo;
        if (hi > J->code_hi) J->code_hi = hi;
        jit32_code = physical_of(J->code_lo);
        jit32_code_size = J->code_hi - J->code_lo;
        cover_pages(lo, hi);
        mark(lo, hi);
        return;
    }
    if (lo < J->code_lo || hi > J->code_hi) {
        if (lo < J->code_lo) J->code_lo = lo;
        if (hi > J->code_hi) J->code_hi = hi;
        jit32_code = J->code_lo;
        jit32_code_size = J->code_hi - J->code_lo;
        if (choose_window()) {
            forget_traces();
            J->soft_direct = 0;
            for (unsigned i = 0; i < rec.n; ++i) mark(rec.in[i].ip, rec.in[i].ip + rec.in[i].len);
        }
    }
    mark(lo, hi);
}
static unsigned soft_number(uint32_t address)       /* SOFT: it is not one */
{
    for (unsigned k = 0; k < J->n_soft; ++k)
        if (J->soft[k] == address) return k;
    return SOFT;
}
static bool is_soft(uint32_t address) { return soft_number(address) < SOFT; }

bool jit32_written(uint32_t address, uint32_t size)
{
    if (fast32_16) { if (size) jit16_wrote(address, size); return false; }
    if (!J || !size || address >= jit32_code + jit32_code_size || address + size <= jit32_code) return false;
    const uint32_t from = address > jit32_code ? address : jit32_code;
    const uint32_t end = address + size < jit32_code + jit32_code_size ? address + size : jit32_code + jit32_code_size;
    bool hit = false;
    for (uint32_t b = from >> XLAT_CODE_BLOCK_SHIFT; !hit && b <= (end - 1u) >> XLAT_CODE_BLOCK_SHIFT; ++b)
        hit = xlat_code_map[(b & 0x3FFFu) >> 3] >> (b & 7u) & 1u;
    if (!hit) return false;
    address -= physical_of(0);
    if (size == 4u && is_soft(address)) return false;
    if (!code_written(address, address + size)) return false;
    if (size == 4u && J->n_soft < SOFT) {
        J->soft_kills[J->n_soft] = 0;
        J->soft[J->n_soft++] = address;
    }
    return true;
}

static void link_to(uint32_t at, uint32_t code)
{
    put_code(at, branch_bits(at, code, false));
    xlat_sync_code((void *)(uintptr_t)at, 4);
}
/* The exit whose BL returns to ret has a trace at code: a branch there. */
void __attribute__((used)) jit32_linked(uint32_t ret, uint32_t code)
{
    link_to((ret & ~1u) - 4u, code);
    jit32_stats.links++;
}
uint32_t __attribute__((used)) jit32_rest(uint32_t ret) { return site_at(ret)->rest; }

static void put_exit(uint32_t at, uint32_t ip)
{
    put_code(at, branch_bits(at, (uint32_t)(uintptr_t)H->link, true));
    put_code(at + 4u, ip);
    xlat_sync_code((void *)(uintptr_t)at, 8);
}
/* It may be running, and others branch to it: its start becomes an exit, over
 * SUBS, IT and BL (nothing returns there but after them) */
static void kill(unsigned k)
{
    trace_t *const t = TRACE_AT(k);
    const uint32_t at = host_at(start[k]) + HEAD;
    jit16_slot_t *const s = slot_of(t->base, t->ip);
    if (s && (s->code & ~1u) == at) s->tag = GONE;
    put_exit(at, t->ip);
    t->live = 0;
    shelf_drop(t->base, t->ip);
    HEATS[number[k]] = 0;
    jit32_stats.live--;
    jit32_stats.killed++;
}

/* A trace writes constant k that is patched, by C. Mostly it is older than
 * that, and a new one does it itself: is it gone? */
static bool outdated(unsigned k, uint32_t ret)
{
    if (k >= SOFT || J->soft_kills[k] >= SOFT_KILLS) return false;
    const unsigned x = index_at(behind(ret));
    trace_t *const t = TRACE_AT(x);
    if (!t->live || ++t->misses < 32u) return false;
    J->soft_kills[k]++;
    kill(x);
    return true;
}
/* A write of a trace, of size bytes. If the trace ends here: how many
 * instructions it has left, and one; above that the next EIP. */
uint64_t __attribute__((used)) jit32_store(uint32_t address, uint32_t value, uint32_t size, uint32_t ret)
{
    const unsigned k = size == 4u && address - jit32_code < jit32_code_size ? soft_number(address) : SOFT;
    if (k < SOFT) {                                     /* its traces read it where it is */
        memcpy(fast_memory + address, &value, 4);
        if (outdated(k, ret) || (!paged && TRACE_AT(index_at(behind(ret)))->holds)) jit32_killed = 1;
    } else jit32_write(address, value, size);
    if (!jit32_killed) return 0;
    jit32_killed = 0;
    const site_t *const s = site_at(ret);
    return (uint64_t)s->ip << 32 | (s->rest + 1u);
}

static const uint8_t saved_at[16];
static bool access_page(uint32_t *r, uint32_t ret, uint32_t address, uint32_t *v, uint32_t size, int load);
/* An access of a trace that is not to known memory: the instruction before
 * ret, on r = r0-r5, r7, r9, r10, r12, lr. If the trace ends here: how many
 * instructions it has left, and one; r0 is the next EIP then. */
uint32_t __attribute__((used)) jit32_access(uint32_t *r, uint32_t ret)
{
    const uint8_t *const at = saved_at;
    const uint16_t *code = (const uint16_t *)(uintptr_t)((ret & ~1u) - 8u);
    const bool moved_lr = code[1] == 0x46F4u;           /* MOV r12, lr */
    if (moved_lr) --code;
    const uint32_t address = r[at[code[1] & 15u]];
    uint32_t *const v = &r[moved_lr ? 9u : at[code[1] >> 12]];
    if (paged) return access_page(r, ret, address, v, 1u << (code[0] >> 5 & 3u), code[0] & 0x100u ? -1 : code[0] >> 4 & 1u);
    switch (code[0] & 0xFFF0u) {
    case 0xF810u: *v = jit32_read(address, 1); return 0;
    case 0xF830u: *v = jit32_read(address, 2); return 0;
    case 0xF850u: *v = jit32_read(address, 4); return 0;
    case 0xF910u: *v = (uint32_t)(int8_t)jit32_read(address, 1); return 0;
    case 0xF930u: *v = (uint32_t)(int16_t)jit32_read(address, 2); return 0;
    default: break;
    }
    const uint64_t end = jit32_store(address, *v, 1u << (code[0] >> 5 & 3u), ret);
    if (end) r[0] = (uint32_t)(end >> 32);
    return (uint32_t)end;
}

/* The check before a loop failed. If that is no exception, the next trace
 * looks at each access. */
void __attribute__((used)) jit32_missed(uint32_t ret)
{
    const unsigned k = index_at(behind(ret));
    trace_t *const t = TRACE_AT(k);
    if (!t->live || ++t->misses < 32u || t->misses * 8u < HEATS[number[k]]) return;
    J->mixed[J->n_mixed++ % MIXED] = t->ip;
    kill(k);
}

/* A new trace begins within these: what they have from there on is there
 * twice. The next ones end at its start (jit32_record_insn()). Not a loop, it
 * would be none then, nor what is short anyway. */
#ifndef JIT32_TWICE
#define JIT32_TWICE 24u                         /* bytes of the guest's code */
#define JIT32_TWICE_FAR 0x100u                  /* (one that jumped here from elsewhere stays) */
#endif
static void end_at(uint32_t ip)
{
    for (unsigned k = 0; k < n_traces; ++k) {
        /* (its EIP is in SRAM, what else is known of it is not: 900 of them there take 1 ms) */
        const uint32_t from = ip - *(const uint32_t *)(uintptr_t)(host_at(start[k]) + 4u);
        if (from - 1u >= JIT32_TWICE_FAR) continue;
        const trace_t *const t = TRACE_AT(k);
        if (!t->live || t->loop) continue;
        uint32_t left = 0;
        for (unsigned r = 0; r < t->n_ranges; ++r) {
            const uint32_t lo = RANGE(t, r).lo, hi = RANGE(t, r).hi;
            if (left) left += hi - lo;
            else if (ip - lo < hi - lo) left = hi - ip;
        }
        if (left >= JIT32_TWICE) kill(k);
    }
}

static bool is_mixed(uint32_t ip)
{
    for (unsigned k = 0; k < MIXED; ++k) if (J->mixed[k] == ip) return true;
    return false;
}

static bool is_often(uint32_t ip)
{
    for (unsigned k = 0; k < OFTEN; ++k) if (J->often[k] == ip) return true;
    return false;
}

/* The page of a look has no word, not for the first time. If that is no
 * exception (it is one 32 times, and in one of 100 rounds of a loop), the next
 * trace has another way there. */
static void look_failed(uint32_t ret)
{
    const unsigned k = index_at(behind(ret));
    trace_t *const t = TRACE_AT(k);
    if (t->misses < 255u) ++t->misses;
    if (!t->live || t->misses < 32u || (uint32_t)t->misses * t->n < HEATS[number[k]]) return;
    const uint32_t ip = site_at(ret)->ip;
    if (!is_mixed(ip)) J->mixed[J->n_mixed++ % MIXED] = ip;
    kill(k);
}
/* The register of the USAT before a call of f32pj_look() has an offset, and
 * r0 may have what goes back to lr: look(). r as jit32_access() has it. The word of the table, or 0 or 1: the trace ends. */
static const uint8_t saved_at[16] = { 0, 1, 2, 3, 4, 5, 0, 6, 0, 7, 8, 0, 9, 0, 10, 0 };
uint32_t __attribute__((used)) jit32_look(const uint32_t *r, uint32_t ret)
{
    const uint16_t *const code = (const uint16_t *)(uintptr_t)(ret & ~1u);
    if ((code[-5] & 0xFFF0u) == 0xF5B0u) {              /* CMP register, #JIT32_SMALL: small_number() */
        look_failed(ret);
        return 0;
    }
    const uint32_t offset = r[saved_at[code[code[-3] == MOV_R0_LR ? -10 : -9] & 15u]], word = LENT(f32p_look)(offset);
    if (f32p_watched(offset)) return 0;
    if (word < F32P_BAD) return word;
    look_failed(ret);
    return 0;
}
/* The same without a check: the access at pc was to an address that leads
 * nowhere (F32P_BAD). In the handler of that exception; where it goes on: to
 * f32pj_trapped(), and the trace ends at its site; or 0. */
uint32_t jit32_trap[2];             /* pc, address */
bool f32p_traps;
uint32_t f32p_trap(uint32_t pc, uint32_t address)
{
    if (!paged || !jit32_running || word_at(pc) == NO_WORD ||
        address - F32P_TRAP_FROM >= F32P_TRAP_TO - F32P_TRAP_FROM) return 0;
    jit32_stats.trapped++;
    jit32_trap[0] = pc;
    jit32_trap[1] = address;
    return (uint32_t)(uintptr_t)f32pj_trapped;
}
/* C does the access then, if no other one goes by that word, and the trace
 * runs on. That takes some 1000 clocks; to ask before each of them, some 10. */
static bool too_often(uint32_t pc)
{
    const unsigned k = index_at(behind(pc));
    trace_t *const t = TRACE_AT(k);
    if (!t->live) return false;
    if (t->misses < 255u) ++t->misses;
    if (t->misses < 64u || HEATS[number[k]] * 2u >= 3u * t->misses * t->n) return false;
    const uint32_t ip = site_at(pc)->ip;
    if (!is_mixed(ip)) J->mixed[J->n_mixed++ % MIXED] = ip;
    kill(k);
    return true;
}
/* r as jit32_access() has it. Where the trace goes on, or 0: it ends. */
uint32_t __attribute__((used)) jit32_trapped(uint32_t pc, uint32_t address, uint32_t *r)
{
    const uint16_t *const code = (const uint16_t *)(uintptr_t)(pc & ~1u);
    const bool unknown = address - F32P_UNKNOWN < (PAGES << 12) + 0x2000u;      /* (nobody has asked for that page yet) */
    const bool wide = code[0] >> 11 == 0x1Fu;
    address -= F32P_BY_C;                               /* (that may be behind the page of the look) */
    const bool counts = !unknown && !(address < (PAGES << 12) + 0x2000u && (f32p_watched(address) || f32p_watched(address - 0x1000u)));
    if (wide ? (code[0] & 0xFE8Fu) == 0xF800u && !(code[1] & 0x0FC0u) : code[0] >> 12 == 5u && !(code[0] & 0x38u)) {
        /* LDR or STR t, [r0, offset << shift] */
        static const uint8_t size[8] = { 4, 2, 1, 1, 4, 2, 1, 2 };
        const unsigned op = code[0] >> 9 & 7u, m = wide ? code[1] & 15u : code[0] >> 6 & 7u, to = wide ? code[1] >> 12 : code[0] & 7u;
        const uint32_t offset = r[saved_at[m]] << (wide ? code[1] >> 4 & 3u : 0u);
        const int load = wide ? (code[0] & 0x100u ? -1 : code[0] >> 4 & 1u) : op == 3u || op == 7u ? -1 : op > 3u;
        if (counts && too_often(pc)) return 0;
#ifdef JIT32_TEST_LEAVES                                /* (the way out more often than it is needed, and at more places) */
        if (!(jit32_stats.trapped % JIT32_TEST_LEAVES)) {
            extern void f32p_forget(void);
            f32p_forget();
            return 0;
        }
#endif
        return access_page(r, pc, offset, &r[saved_at[to]], wide ? 1u << (code[0] >> 5 & 3u) : size[op], load) ? 0 : (pc & ~1u) + (wide ? 4u : 2u) + 1u;
    }
    if (counts) look_failed(pc);
    return 0;
}
/* The access before ret, by C. True: it would fault, or the trace is gone. */
static bool access_page(uint32_t *r, uint32_t ret, uint32_t address, uint32_t *v, uint32_t size, int load)
{
    uint8_t *const edge = f32p_direct_edge(address, size, !load);
    if (edge) {
        uint32_t value = 0;
        if (!load) memcpy(edge, v, size);
        else {
            memcpy(&value, edge, size);
            *v = load > 0 ? value : size == 1u ? (uint32_t)(int8_t)value : (uint32_t)(int16_t)value;
        }
        return false;
    }
    uint32_t value = *v;
    if (LENT(f32p_sampled)(address, &value, size, !load)) {
        if (load) *v = load > 0 ? value : size == 1u ? (uint32_t)(int8_t)value : (uint32_t)(int16_t)value;
        return false;
    }
    if (!LENT(f32p_there)(address, size, !load)) return true;
    if (load) {
        value = jit32_read(address, size);
        *v = load > 0 ? value : size == 1u ? (uint32_t)(int8_t)value : (uint32_t)(int16_t)value;
        (void)LENT(f32p_look)(address);
        return false;
    }
    jit32_killed = 0;           /* (no old one: a device must not see this twice) */
    jit32_write(address, *v, size);
    (void)LENT(f32p_look)(address);
    if (size == 4u && address - J->code_lo < J->code_hi - J->code_lo && outdated(soft_number(address), ret)) jit32_killed = 1;
    if (!jit32_killed) return false;
    jit32_killed = 0;
    return true;                /* (the interpreter writes the same once more) */
}
/* The trace ends before its instruction at a site: how many are left, with
 * that one, and its EIP. v: s8 to s23, then the 12 registers that
 * .Ltrace_trapped pushes, then the frame; flags: the host's */
uint64_t __attribute__((used)) jit32_leave(uint32_t *v, uint32_t ret, uint8_t *fpu, uint32_t flags)
{
    const site_t *const s = site_at(ret);
    const unsigned k = index_at(behind(ret)), out = s->x87 & 63u, sense = s->x87 >> 6;
    trace_t *const t = TRACE_AT(k);
    uint32_t call;
    if (sense) v[28 + K_NZ / 4] = ((flags ^ (sense == HOST_SUB ? 0x20000000u : 0u)) & 0xF0000000u) | 2u;       /* as keep() */
    memcpy(&call, (const void *)(uintptr_t)((ret & ~1u) - 4u), 4);
    if (t->live && call == branch_bits((ret & ~1u) - 4u, (uint32_t)(uintptr_t)f32pj_leave, true) && ++t->misses >= 32u) {
        J->often[J->n_often++ % OFTEN] = s->ip;         /* the next one has an exit of its own there */
        kill(k);
    }
    if (out) {
        const uint32_t in = OUTS(t)[out - 1u].in, top = OUTS(t)[out - 1u].top;
        for (unsigned p = 0; p < 8u; ++p)
            if (in >> 4u * p & 15u) ((uint32_t *)(void *)(fpu + FPU_F))[p] = v[in >> 4u * p & 15u];
        if (top != X87_SAME) fpu[FPU_TOP] = (uint8_t)top;
    }
    return (uint64_t)s->ip << 32 | s->rest;
}

/* ---- recording ---- */
bool jit32_record_begin(uint32_t eip) { return record_begin(stack_key, eip) && !from_shelf(); }

static bool translatable(const pm32_insn_t *in, bool x87)
{
    if (in->addr_width != 32 || in->segment == PM32_FS || in->segment == PM32_GS || in->segment == PM32_ES) return false;
    if (in->op == PM32_STRING && in->rep && in->segment != PM32_NO_REG) return false;  /* (it goes on behind the override) */
    const bool wide = in->width == 32;
    switch (in->op) {
    case PM32_ALU: case PM32_INCDEC: case PM32_NOT: case PM32_NEG: case PM32_MOV: case PM32_MOVZX: case PM32_MOVSX:
    case PM32_XCHG: case PM32_SHIFT: case PM32_SHLD: case PM32_SHRD: case PM32_IMUL: case PM32_MULDIV: case PM32_NOP:
    case PM32_CBW: case PM32_CWD: case PM32_CLD: case PM32_XLAT: case PM32_STRING: case PM32_BIT:
        return true;
    case PM32_LEA: case PM32_PUSH: case PM32_POP: case PM32_CALL: case PM32_JMP: case PM32_CALL_IND: case PM32_JMP_IND:
    case PM32_RET: case PM32_LEAVE: case PM32_STACK:
        return wide;
    case PM32_JCC: return wide && (in->sub >> 1) != 5;
    case PM32_SETCC: return (in->sub >> 1) != 5;
    case PM32_LOOP: return wide && in->sub == 2;
    case PM32_FLAGS: return in->sub >= 0x9E;
    case PM32_IO: return true;
    case PM32_FPU: return x87;
    default: return false;
    }
}

static const pm32_operand_t *memory_operand(const pm32_insn_t *in)
{
    return in->a.kind == PM32_MEM ? &in->a : in->b.kind == PM32_MEM ? &in->b : NULL;
}

/* An operand on the stack: its linear address, but for LEA */
static void own_address(pm32_insn_t *in)
{
    if (in->ea.seg == PM32_SS && in->op != PM32_LEA) in->ea.disp += stack_base;
}

bool jit32_record_insn(uint32_t eip, const uint32_t gpr[8], const void *fpu)
{
    pm32_insn_t *const in = &rec.in[rec.n];
    if (rec.n >= JIT16_MAX || (rec.n && slot_of(stack_key, eip))) return false;
    rec.refused = true;
    if (!code_at(eip) || !pm32_decode(CODE(eip), 15, eip, in) || !translatable(in, fpu)) return false;
    rec.refused = false;
    uint32_t ea = in->ea.disp;
    if (in->ea.base != PM32_NO_REG) ea += gpr[in->ea.base];
    if (in->ea.index != PM32_NO_REG) ea += gpr[in->ea.index] << in->ea.scale;
    rec.ea[rec.n] = ea;
    rec.sp[rec.n] = gpr[in->op == PM32_LEAVE ? BP : SP] + stack_base;
    own_address(in);
    if (in->ea.seg == PM32_SS) rec.ea[rec.n] += stack_base;
    x87_there = fpu != NULL;
    rec.x87[rec.n] = fpu ? *(const uint32_t *)(const void *)((const uint8_t *)fpu + FPU_WIDE) : UINT32_MAX;
    rec.cw[rec.n] = fpu ? *(const uint16_t *)(const void *)((const uint8_t *)fpu + FPU_CW) : 0u;
    rec.slow[rec.n] = 0;
    if (paged) {
        if (eip >> 12 >= PAGES - 1u) return false;
        if (memory_operand(in) && in->op != PM32_LEA && LENT(f32p_look)(ea) >= F32P_BAD)
            rec.slow[rec.n] = f32p_watched(ea) ? 0 : f32p_direct_edge(ea, 1, false) ? AT_EDGE : 1u;
        const uint32_t sp = rec.sp[rec.n] - (in->op == PM32_PUSH || in->op == PM32_CALL || in->op == PM32_CALL_IND ? 4u : 0u);
        rec.slow_stack[rec.n] = LENT(f32p_look)(sp) >= F32P_BAD && !f32p_watched(sp);
    }
    cover(eip, eip + in->len);
    rec.on = true;
    return true;
}

bool jit32_record_next(uint32_t next)
{
    const pm32_insn_t *const in = &rec.in[rec.n];
    if (next == in->ip && in->op == PM32_STRING) return false;
    /* The last pass of a loop: the others will not end here. */
    if ((in->op == PM32_JCC || in->op == PM32_LOOP) && in->target == rec.head) next = in->target;
    rec.next[rec.n++] = next;
    if (rec.spoiled || next == rec.head) return false;
    switch (in->op) {
    case PM32_JCC: case PM32_JMP: case PM32_LOOP: return next > in->ip;
    case PM32_JMP_IND: return false;
    default: return true;
    }
}

/* ---- translation ---- */
#define E (&T.e)
#define FLAGS_STAY (T.i < T.quiet_to || T.carry_waits)       /* the host's flags must stay */

/* The host's flags are lost. If they were to stay, another pass knows. */
static void flags_lost(void)
{
    if ((T.i > T.quiet_from && T.i < T.quiet_to) || T.carry_waits) T.loud[T.i] = T.again = true;
}

/* ---- what an exit has to write to struct FPU ---- */
static x87_out_t x87_out(bool after)            /* after this instruction */
{
    x87_out_t o = { 0, X87_SAME };
    const struct x87_map *const m = T.x87.unsure ? &T.x87.sure : &T.x87.now;
    const unsigned pops = after ? T.x87.pops : 0u, top = (m->top + pops) & 7u;
    if (!T.x87.on) return o;
    for (unsigned p = 0; p < 8u; ++p) {
#ifndef JIT16_EXACT
        if (((p - m->top) & 7u) < pops) continue;
#endif
        if (m->dirty >> p & 1u) o.in |= (uint32_t)m->in[p] << 4u * p;
    }
    if (top != m->was_top) o.top = (uint8_t)top;
    return o;
}
static uint8_t out_number(const x87_out_t *o)
{
    if (!o->in && o->top == X87_SAME) return 0;
    unsigned k = 0;
    while (k < T.n_outs && (T.out[k].in != o->in || T.out[k].top != o->top)) ++k;
    if (k == X87_OUTS) { T.failed = true; return 0; }
    if (k == T.n_outs) T.out[T.n_outs++] = *o;
    return (uint8_t)(k + 1u);
}
static uint8_t x87_site(bool after)
{
    const x87_out_t o = x87_out(after);
    return out_number(&o);
}
static void x87_ls(bool store, unsigned s, unsigned p)          /* s: from 1; r12 is lost */
{
    if (T.x87.r12_at != E->pos) arm_ls_imm(E, LS_LDR, A_R12, A_SP, K_FPU);
    s += 8u;
    arm_e32(E, (uint16_t)((store ? 0xED80u : 0xED90u) | (s & 1u) << 6 | A_R12), (uint16_t)(s >> 1 << 12 | 0xA00u | (FPU_F / 4u + p)));
    T.x87.r12_at = E->pos;
}
/* r12 and lr are lost, no flags */
static void x87_write(const x87_out_t *o)
{
    for (unsigned p = 0; p < 8u; ++p) if (o->in >> 4u * p & 15u) x87_ls(true, o->in >> 4u * p & 15u, p);
    if (o->top == X87_SAME) return;
    if (T.x87.r12_at != E->pos) arm_ls_imm(E, LS_LDR, A_R12, A_SP, K_FPU);
    arm_mov32(E, A_LR, o->top);
    arm_ls_imm(E, LS_STRB, A_LR, A_R12, FPU_TOP);
}
static void x87_check(void);
static void x87_spill(void)
{
    x87_check();
    const x87_out_t o = x87_out(false);
    x87_write(&o);
    T.x87.now.dirty = 0;
    T.x87.now.was_top = T.x87.now.top;
}

static void call_out(void (*to)(void), bool link)
{
    if (T.n_calls >= 200u) { T.failed = true; return; }
    T.call[T.n_calls++] = (call_t){ (uint16_t)E->pos, link, (uint32_t)(uintptr_t)to };
    flags_lost();
    arm_e32(E, 0xBF00, 0xBF00);
}
static void word(uint32_t v) { arm_e32(E, (uint16_t)v, (uint16_t)(v >> 16)); }
/* The call before may end the trace */
static void site_here(void)
{
    if (T.n_sites >= JIT32_SITES) { T.failed = true; return; }
    const uint8_t x87 = x87_site(true);
    T.site[T.n_sites++] = (site_t){ .off = (uint16_t)E->pos, .rest = (uint8_t)(T.n - 1u - T.i), .x87 = x87, .ip = rec.next[T.i] };
}
/* The call before may end the trace before this instruction */
static void site_before(void)
{
    if (T.n_sites >= JIT32_SITES) { T.failed = true; return; }
    const unsigned i = T.x87.unsure ? T.x87.sure_i : T.i < T.n ? T.i : 0;
    const uint8_t x87 = x87_site(false);
    T.site[T.n_sites++] = (site_t){ .off = (uint16_t)E->pos, .rest = (uint8_t)(T.n - i), .x87 = x87, .ip = rec.in[i].ip };
}
static void leave_if(int cond, unsigned kind, uint32_t ip)
{
    if (T.n_exits >= JIT16_MAX * 2u) { T.failed = true; return; }
    T.exit[T.n_exits++] = (exit_t){ (uint16_t)arm_branch_slot(E), (uint8_t)cond, (uint8_t)(T.n - 1u - (T.x87.unsure ? T.x87.sure_i : T.i)),
                                     (uint8_t)kind, ip, x87_out(false) };
}
static void again_if(int cond) { leave_if(cond, TO_AGAIN, rec.in[T.x87.unsure ? T.x87.sure_i : T.i].ip); }
static void x87_check(void)
{
    if (!T.x87.unsure) return;
    flags_lost();
    arm_e32(E, 0xEEF1, A_LR << 12 | 0xA10);             /* VMRS lr, FPSCR: invalid, x/0, overflow, underflow */
    arm_dp_imm(E, DP_AND, 1, A_PC, A_LR, T.x87.precise && !T.x87.to_int ? 15 + FPU_INEXACT : 15);
    again_if(C_NE);
    if (T.x87.to_int) T.x87.mode = 0xFF;                /* (that may have set FPU_INEXACT) */
    T.x87.unsure = T.x87.to_int = false;
}

static void forget_registers(void)
{
    memset(T.room, 0, sizeof(T.room));
    memset(T.is, 0, sizeof(T.is));
    memset(T.max, 0xFF, sizeof(T.max));
    memset(T.borrow, 0, sizeof(T.borrow));
    T.p = T.q = NOWHERE;
    T.sp_sure = false;
    T.fixed = 0;
    T.open = false;
    if (T.held) T.no_holds = T.again = true;            /* (what a helper runs may write anywhere) */
}
static void copy_room(unsigned to, unsigned from)
{
    T.room[to] = T.room[from];
    T.word_in[to] = T.word_in[from];
    T.looked[to] = T.looked[from];
}
static void wrote(unsigned g)           /* it has another value */
{
    if (g == SP) T.sp_sure = false;
    T.fixed &= (uint8_t)~(1u << g);
    T.is[g].known = false;
    T.room[g].where = UNKNOWN;
    T.max[g] = UINT32_MAX;
    T.borrow[g] = false;
    if (T.p == g || T.p == WORD_OF + g) T.p = NOWHERE;
    if (T.q == g) T.q = NOWHERE;
}
static void moved(unsigned g, int32_t by)       /* the same and by */
{
    room_t *const r = &T.room[g];
    T.went |= (uint8_t)(1u << g);
    T.by[g] += by;
    if (g == SP) T.sp_went += by;
    T.is[g].value += (uint32_t)by;
    T.max[g] = UINT32_MAX;
    T.borrow[g] = false;
    r->lo -= by;
    r->hi -= by;
    if (by > 0x100000 || by < -0x100000) wrote(g);
    if (r->lo > 0x100000 || r->lo < -0x100000) r->where = UNKNOWN;
    if (T.p == g) {
        T.p_d -= by;
        if (T.p_d > 0x100000 || T.p_d < -0x100000) T.p = NOWHERE;
    }
    if (T.q == g) {
        T.q_d -= by;
        if (T.q_d > 0x100000 || T.q_d < -0x100000) T.q = NOWHERE;
    }
}
static void wrote_part(unsigned g, uint32_t mask)       /* bits of it */
{
    const uint32_t max = T.max[g] == UINT32_MAX ? UINT32_MAX : T.max[g] | mask;
    room_t r = T.room[g];
    const uint8_t fixed = T.fixed;
    wrote(g);
    if (mask == 0xFFu) {                /* an address in it stays about where it was */
        if (!r.loose) { r.loose = true; r.lo += 255; r.hi -= 255; }
        T.room[g] = r;
        T.fixed = fixed;
        T.low |= (uint8_t)(1u << g);
    }
    T.max[g] = max == UINT32_MAX ? max : max <= 0xFFu ? 0xFFu : max <= 0xFFFFu ? 0xFFFFu : UINT32_MAX;
}

/* A register from s24 on that has it since the head of the loop, or 0: maybe
 * in the next pass. */
static unsigned held(unsigned kind, uint32_t what)
{
    if (T.no_holds) return 0;
    for (unsigned k = 0; k < T.n_holds; ++k)
        if (T.hold[k].kind == kind && T.hold[k].what == what) return k < T.held && !T.hold[k].lost ? 24u + k : 0;
    if (T.n_holds < HOLDS) {
        T.hold[T.n_holds++] = (__typeof__(T.hold[0])){ .kind = (uint8_t)kind, .what = what };
        T.again = true;
    }
    return 0;
}
static void to_s(unsigned s, int r) { arm_e32(E, (uint16_t)(0xEE00u | s >> 1), (uint16_t)(r << 12 | 0xA10 | (s & 1u) << 7)); }
static void from_s(int r, unsigned s) { arm_e32(E, (uint16_t)(0xEE10u | s >> 1), (uint16_t)(r << 12 | 0xA10 | (s & 1u) << 7)); }
static void add_imm(int d, int n, int32_t k)            /* no flags */
{
    if (!k) { if (d != n) arm_mov(E, d, n); return; }
    if (!FLAGS_STAY && d == n && d < 8 && k > -256 && k < 256) { arm_dp_imm(E, k < 0 ? DP_SUB : DP_ADD, 1, d, n, (uint32_t)(k < 0 ? -k : k)); return; }
    if (k > -4096 && k < 4096) { if (k < 0) arm_subw(E, d, n, (uint32_t)-k); else arm_addw(E, d, n, (uint32_t)k); return; }
    if (arm_dp_imm(E, DP_ADD, 0, d, n, (uint32_t)k) || arm_dp_imm(E, DP_SUB, 0, d, n, (uint32_t)-k)) return;
    const int t = d == n ? A_R12 : d;
    arm_mov32(E, t, (uint32_t)k);
    arm_dp_reg(E, DP_ADD, 0, d, n, t, SH_LSL, 0);
}
static void constant(int h, uint32_t v)
{
    if (h < 8 && v <= 255u && !FLAGS_STAY) arm_e16(E, (uint16_t)(0x2000u | (unsigned)h << 8 | v));
    else arm_mov32(E, h, v);
}
static void sext(int d, int m, int size)
{
    if (d < 8 && m < 8) arm_e16(E, (uint16_t)((size == 8 ? 0xB240u : 0xB200u) | m << 3 | d));
    else arm_e32(E, size == 8 ? 0xFA4F : 0xFA0F, (uint16_t)(0xF080u | d << 8 | m));
}
static void zext(int d, int m, int size) { if (size == 8) arm_ubfx(E, d, m, 0, 8); else arm_uxth(E, d, m); }
static void mrs(int d) { arm_e32(E, 0xF3EF, (uint16_t)(0x8000u | d << 8)); }
static void msr(int n) { arm_e32(E, (uint16_t)(0xF380u | n), 0x8800); }
static void cmp_imm(int n, uint32_t k)                  /* k: a modified immediate */
{
    if (!arm_dp_imm(E, DP_SUB, 1, A_PC, n, k)) T.failed = true;
}

/* ---- memory ---- */
enum { AT_LINEAR, AT_CHECKED, AT_HOST, AT_TABLE };
/* [r11, reg] to be checked; [r11, reg]; [reg, #off]; [reg, index, LSL #shift] */
typedef struct { uint8_t how, reg, index, shift; int32_t off; uint8_t where; } place_t;
enum { L8, L16, L32, L8S, L16S, S8, S16, S32 };

static void encode(int kind, int t, const place_t *p)
{
    if (T.unchecked) {
        T.unchecked = false;
        const bool waits = (T.i > T.quiet_from && T.i < T.quiet_to) || T.carry_waits;
        if (!T.only_host && !T.stored) flags_lost();
        site_before();
        if (waits && T.only_host && T.n_sites)          /* jit32_leave() gets them */
            T.site[T.n_sites - 1u].x87 |= (uint8_t)((T.carry_waits ? T.hostin : T.host) << 6);
    }
    static const uint16_t base[8] = { 0xF810, 0xF830, 0xF850, 0xF910, 0xF930, 0xF800, 0xF820, 0xF840 };
    static const uint8_t plain[8] = { LS_LDRB, LS_LDRH, LS_LDR, 0, 0, LS_STRB, LS_STRH, LS_STR };
    const bool sx = kind == L8S || kind == L16S;
    if (p->how == AT_HOST) {
        if (p->off < 0) arm_e32(E, (uint16_t)(base[kind] | p->reg), (uint16_t)(t << 12 | 0xC00 | -p->off));
        else if (sx) arm_e32(E, (uint16_t)(base[kind] | 0x80u | p->reg), (uint16_t)(t << 12 | p->off));
        else arm_ls_imm(E, plain[kind], t, p->reg, (uint32_t)p->off);
    } else if (p->how == AT_TABLE) {
        if (!p->shift && !sx) arm_ls_reg(E, plain[kind], t, p->reg, p->index);
        else arm_e32(E, (uint16_t)(base[kind] | p->reg), (uint16_t)(t << 12 | p->shift << 4 | p->index));
    } else {
        arm_e32(E, (uint16_t)(base[kind] | A_R11), (uint16_t)(t << 12 | p->reg));
    }
}

static bool in_extended(uint32_t a) { return a - EXT < jit32_extended - 16u; }
static bool in_window(uint32_t a) { return a - jit32_window < jit32_window_size; }
/* Where it was, if a trace can go there directly */
static unsigned part_of(uint32_t a, bool store)
{
    if (a < LOW_DATA - REACH) return LOW;
    return store ? in_window(a) ? WINDOW : UNKNOWN : in_extended(a) ? EXTENDED : UNKNOWN;
}

/* Flags: is register reg + d there (reach: and REACH bytes more)? */
static void compare_address(int reg, int32_t d, unsigned where, bool reach)
{
    flags_lost();
    if (d) { add_imm(A_R12, reg, d); reg = A_R12; }
    if (where == LOW) { cmp_imm(reg, LOW_DATA - (reach ? REACH : 0)); return; }
    if (!arm_dp_imm(E, DP_SUB, 0, A_R12, reg, where == WINDOW ? jit32_window : EXT)) T.failed = true;
    if (where == WINDOW) cmp_imm(A_R12, jit32_window_size);
    else {
        T.counter_lost = true;
        arm_dp_reg(E, DP_SUB, 1, A_PC, A_R12, A_R6, SH_LSL, 0);
    }
}
/* The room behind and before register + d after that */
static room_t room_at(unsigned where, bool loose, int32_t d)
{
    return (room_t){ (uint8_t)where, loose, where == LOW ? d : d - 256, d + REACH };
}
static bool known(unsigned g, int32_t d, bool store)
{
    const room_t *const r = &T.room[g];
    return (r->where == WINDOW || r->where == LOW || (r->where == EXTENDED && !store)) && d >= r->lo && d < r->hi;
}
static void wanted(unsigned g, int32_t d, int32_t size, unsigned where)
{
    want_t *const w = &T.want[g];
    if (!(T.fixed >> g & 1u)) return;
    const int32_t lo = d + T.by[g], hi = lo + size;
    if (w->where && w->where != where && (w->where >= LOW || where >= LOW)) w->clash = true;
    if (!w->where || lo < w->lo) w->lo = lo;
    if (!w->where || hi > w->hi) w->hi = hi;
    if (where > w->where) w->where = (uint8_t)where;
}
static void check(unsigned g, int32_t d, unsigned where)
{
    compare_address(R(g), d, where, true);
    again_if(C_CS);
    wanted(g, d, 0, where);
    T.room[g] = room_at(where, false, d);
}

/* ---- loops ---- */
/* What wanted() has gathered in the first pass is checked before the loop.
 * That holds for all passes of a batch, which are few: SUBS r8 ends in the
 * check again. False: not for register g. */
static bool stays(unsigned g, int32_t *down, int32_t *up)
{
    const want_t *const w = &T.want[g];
    if (!w->where || w->clash || (T.low & T.went & 1u << g) || !(T.fixed >> g & 1u)) return false;
    if (T.by[g] > 0x1000 || T.by[g] < -0x1000) return false;
    const int32_t all = T.by[g] * (int32_t)((paged ? JIT32P_RUN : JIT32_RUN) / T.n - 1u), loose = T.low >> g & 1u ? 255 : 0;
    *down = (all < 0 ? -all : 0) + loose;
    *up = (all > 0 ? all : 0) + loose;
    return w->hi - w->lo + *down + *up < (paged ? PAGE_REACH : REACH - 0x100);
}
static void miss_if(int cond) { leave_if(cond, TO_MISS, rec.head); }
/* t to the VGA's memory: vga_direct, so far (planes: what is never lent) */
static bool planar(void) { return vga_direct.shift != 0; }
static uint32_t video_size(void) { return planar() ? VGA_LENT_FROM / 4u : 0x10000u; }
static void check_before(unsigned g, int32_t down, int32_t up, bool loose)
{
    const want_t *const w = &T.want[g];
    room_t *const r = &T.room[g];
    if (w->where == VIDEO) {
        const int32_t lo = w->lo - down;
        const uint32_t bound = (video_size() - (uint32_t)(w->hi + up - lo)) & 0xFF00u;
        if (lo) add_imm(A_R12, R(g), lo);
        arm_dp_imm(E, DP_SUB, 0, A_R12, lo ? A_R12 : R(g), 0xA0000u);
        cmp_imm(A_R12, bound);
        miss_if(C_CS);
        *r = (room_t){ VIDEO, loose, lo + down, lo + (int32_t)(video_size() - bound) - up };
        return;
    }
    const int32_t lo = down <= 256 && w->where != LOW ? w->lo : w->lo - down;
    compare_address(R(g), lo, w->where, true);
    miss_if(C_CS);
    *r = room_at(w->where, loose, lo);
    r->lo += down;
    r->hi -= up;
}

/* ---- memory with paging ---- */
static bool soft_tail(const pm32_insn_t *in, uint32_t value);
static void load_soft(int h, const pm32_insn_t *in);
static bool constant_address(const pm32_insn_t *in, uint32_t *a);
/* What an instruction does to register g: 0 nothing, 1 it moves it by *by, 2 more */
static unsigned effect(const pm32_insn_t *in, unsigned g, int32_t *by)
{
    const bool wide = in->a.width == 32;
    const bool to_a = in->a.kind == PM32_REG && (in->a.width == 8 ? in->a.reg & 3u : in->a.reg) == g;
    *by = 0;
    switch (in->op) {
    case PM32_ALU:
        if (!to_a || in->sub >= ALU_CMP) return 0;
        if (!wide || in->b.kind != PM32_IMM || (in->sub != ALU_ADD && in->sub != ALU_SUB)) return 2;
        *by = (int32_t)(in->sub == ALU_ADD ? in->b.imm : 0u - in->b.imm);
        return 1;
    case PM32_INCDEC:
        if (!to_a) return 0;
        *by = in->sub ? -1 : 1;
        return wide ? 1 : 2;
    case PM32_LEA:
        if (!to_a) return 0;
        *by = (int32_t)in->ea.disp;
        return in->ea.base == g && in->ea.index == PM32_NO_REG && !in->ea.scale ? 1 : 2;
    case PM32_PUSH: case PM32_CALL: case PM32_CALL_IND:
        *by = -4;
        return g == SP;
    case PM32_POP:
        if (to_a) return 2;
        *by = 4;
        return g == SP;
    case PM32_RET:
        *by = (int32_t)(4u + in->a.imm);
        return g == SP;
    case PM32_LOOP: *by = -1; return g == CX;
    case PM32_BIT: return to_a && in->sub ? 2 : 0;
    case PM32_XCHG: return to_a || (in->b.kind == PM32_REG && (in->b.width == 8 ? in->b.reg & 3u : in->b.reg) == g) ? 2 : 0;
    case PM32_LEAVE: case PM32_STACK: case PM32_STRING: case PM32_MULDIV: case PM32_CBW: case PM32_CWD: case PM32_XLAT:
    case PM32_IO: case PM32_FPU: case PM32_FLAGS:
        return in->op == PM32_FPU ? 2u * (g == AX && in->sub == (7 | 4 << 3) && in->a.kind == PM32_REG) : in->op == PM32_FLAGS || in->op == PM32_CBW || in->op == PM32_XLAT || in->op == PM32_IO ? 2u * (g == AX) :
               in->op == PM32_MULDIV || in->op == PM32_CWD ? 2u * (g == AX || g == DX) :
               in->op == PM32_LEAVE ? 2u * (g == SP || g == BP) : 2;
    default: return to_a ? 2 : 0;
    }
}
/* The displacement of instruction k's access by register g alone */
static bool access_by(unsigned k, unsigned g, int32_t *d)
{
    const pm32_insn_t *const in = &rec.in[k];
    if (in->op != PM32_LEA && memory_operand(in) && in->ea.base == g && in->ea.index == PM32_NO_REG && !in->ea.scale && !rec.slow[k]) {
        *d = (int32_t)in->ea.disp;
        return true;
    }
    if (g == BP && in->op == PM32_LEAVE && !rec.slow_stack[k]) { *d = 0; return true; }
    if (g != SP || rec.slow_stack[k]) return false;
    switch (in->op) {
    case PM32_PUSH: case PM32_CALL: case PM32_CALL_IND: *d = -4; return true;
    case PM32_POP: case PM32_RET: *d = 0; return true;
    case PM32_STACK: *d = in->sub == 0x60 ? -32 : 0; return true;
    default: return false;
    }
}
/* The lowest displacement near d that register g is used with from here on */
static int32_t lowest(unsigned g, int32_t d)
{
    int32_t lo = d, hi = d, by = 0;
    for (unsigned k = T.i; k < T.n; ++k) {
        int32_t at, step;
        if (access_by(k, g, &at) && (at += by) > hi - (PAGE_REACH - 64) && at < lo + PAGE_REACH - 64) {     /* (64: PUSHAD) */
            if (at < lo) lo = at;
            if (at > hi) hi = at;
        }
        const unsigned what = effect(&rec.in[k], g, &step);
        if (what == 2u) break;
        by += step;
    }
    return lo;
}
/* In a loop, even two accesses can reuse a pointer from the entry guard. */
static unsigned favourite(void)
{
    unsigned best = NOWHERE, most = rec.next[T.n - 1u] == rec.head ? 1u : 2u;
    for (unsigned g = 0; g < 8u; ++g) {
        unsigned n = 0;
        int32_t d;
        for (unsigned k = 0; k < T.n; ++k) n += access_by(k, g, &d);
        if (n > most) { most = n; best = g; }
    }
    return best;
}

/* r0 = the word of the table for the offset in reg (not r0). Flags are lost;
 * lr is, unless T.lr_stays. An access must follow that goes by it, or
 * T.check_look be set: f32p_trap(). */
static void look(int reg)
{
    T.p = NOWHERE;
    arm_e32(E, (uint16_t)(0xF3A0u | (unsigned)reg), 0x300B);            /* USAT r0, #11, reg, ASR #12 */
    arm_e32(E, 0xF85B, 0x0020);                                         /* LDR r0, [r11, r0, LSL #2] */
    if (f32p_traps && !T.check_look) { T.unchecked = true; return; }
    cmp_imm(A_R0, F32P_BAD);
    if (T.lr_stays) { arm_e16(E, 0xBF24); arm_e16(E, MOV_R0_LR); }      /* ITT HS */
    else arm_e16(E, 0xBF28);                                            /* IT HS */
    call_out(f32pj_look, true);
    site_before();
}
static void add_to_r0(int reg) { arm_e16(E, (uint16_t)(0x4400u | (unsigned)reg << 3)); }      /* no flags */
/* The word in r0 is for room[g]: kept, if it is used again */
static void keep_word(unsigned g, bool pin)
{
    unsigned x = 0;
    T.word_in[g] = 0;
    if (!pin && !T.keep[T.i]) return;
    for (unsigned pass = 0; !x && pass < 2u; ++pass)
        for (unsigned k = 0; k < 8u && !x; ++k) {
            bool used = T.pinned >> k & 1u;
            for (unsigned j = 0; j < 8u && !used && !pass; ++j) used = T.room[j].where == PAGE && T.word_in[j] == 24u + k;
            if (!used) x = 24u + k;
        }
    if (!x) return;
    for (unsigned j = 0; j < 8u; ++j) if (T.word_in[j] == x) T.word_in[j] = 0;
    arm_e32(E, (uint16_t)(0xEE00u | (x >> 1)), (uint16_t)(0x0A10u | (x & 1u) << 7));  /* VMOV s, r0 */
    T.word_in[g] = (uint8_t)x;
    if (pin) T.pinned |= (uint8_t)(1u << (x - 24u));
}
/* room[g] from here on: d and what comes near it. r0 has its word then. */
static void look_room(unsigned g, int32_t d)
{
    const int32_t lo = lowest(g, d);
    if (lo) add_imm(A_R12, R(g), lo);
    look(lo ? A_R12 : R(g));
    T.room[g] = (room_t){ PAGE, false, lo, lo + PAGE_REACH };
    T.looked[g] = (uint8_t)T.i;
    T.p = (uint8_t)(WORD_OF + g);
    if (T.q == g) T.q = NOWHERE;        /* (that was for other pages) */
    keep_word(g, false);
    T.lo_at = lo ? E->pos : UINT32_MAX;
}
/* Is this the last access by register g before it has another value? */
static bool once(unsigned g)
{
    int32_t d;
    for (unsigned k = T.i;;) {
        if (effect(&rec.in[k], g, &d) == 2u || ++k == T.n) return true;
        if (access_by(k, g, &d)) return false;
    }
}
static bool page_known(unsigned g, int32_t d) { return T.room[g].where == PAGE && d >= T.room[g].lo && d < T.room[g].hi; }
/* A host address near register g + d, which is in reg then; where that is from it */
static int32_t point_page(unsigned g, int32_t d, bool exactly, int *reg)
{
    int32_t off = d - T.q_d;
    wanted(g, d, 0, PAGE);
    if (!page_known(g, d)) look_room(g, d);
    if (T.q == g && (exactly ? !off : off >= -255 && off < 4096)) { *reg = A_R6; return off; }
    *reg = A_R0;
    off = d - T.p_d;
    if (T.p == g && (exactly ? !off : off >= -255 && off < 4096)) return off;
    if (T.p == g) {
        add_imm(A_R0, A_R0, off);
        T.p_d = d;
        return 0;
    }
    if (T.q == g) add_imm(A_R0, A_R6, d - T.q_d);
    else {
        if (T.p != WORD_OF + g) {
            const unsigned x = T.word_in[g];
            if (x) {
                arm_e32(E, (uint16_t)(0xEE10u | (x >> 1)), (uint16_t)(0x0A10u | (x & 1u) << 7));        /* VMOV r0, s */
                T.p = (uint8_t)(WORD_OF + g);
            } else {
                if (T.looked[g] < T.i && !T.keep[T.looked[g]]) T.keep[T.looked[g]] = T.again = true;
                look_room(g, d);
            }
        }
        const bool near = d >= -255 && d < 4096 && !(exactly && d);
        const int32_t lo = T.room[g].lo;
        if (!near && T.lo_at == E->pos && (d == lo || !exactly)) {      /* r12 is register g + lo */
            const int to = g == T.favourite ? A_R6 : A_R0;
            arm_dp_reg(E, DP_ADD, 0, to, A_R0, A_R12, SH_LSL, 0);
            if (to == A_R6) { T.q = (uint8_t)g; T.q_d = lo; }
            else { T.p = (uint8_t)g; T.p_d = lo; }
            *reg = to;
            return d - lo;
        }
        if (g == T.favourite) {
            arm_dp_reg(E, DP_ADD, 0, A_R6, A_R0, R(g), SH_LSL, 0);
            T.q = (uint8_t)g;
            T.q_d = 0;
            if (near) { *reg = A_R6; return d; }
            add_imm(A_R0, A_R6, d);
        } else {
            add_to_r0(R(g));
            T.p = (uint8_t)g;
            T.p_d = 0;
            if (near) return d;
            add_imm(A_R0, A_R0, d);
        }
    }
    T.p = (uint8_t)g;
    T.p_d = d;
    return 0;
}

/* As check_before(). r0 has the word then. */
static void look_before(unsigned g, int32_t down, int32_t up, bool loose)
{
    const want_t *const w = &T.want[g];
    const int32_t lo = w->lo - down;
    if (lo) add_imm(A_R12, R(g), lo);
    T.check_look = true;
    look(lo ? A_R12 : R(g));
    T.check_look = false;
    T.room[g] = (room_t){ PAGE, loose, lo + down, lo + PAGE_REACH - up };
    T.looked[g] = 0;
    keep_word(g, true);
    if (g == T.favourite) {
        arm_dp_reg(E, DP_ADD, 0, A_R6, A_R0, R(g), SH_LSL, 0);
        T.q = (uint8_t)g;
        T.q_d = 0;
    }
}
/* The end of a loop: r6 as it was when that began */
static void restore_pointer(unsigned g)
{
    if (T.q == g) add_imm(A_R6, A_R6, -T.q_d);
    else {
        const unsigned x = T.word_in[g];
        arm_e32(E, (uint16_t)(0xEE10u | (x >> 1)), (uint16_t)(0x0A10u | (x & 1u) << 7));       /* VMOV r0, s */
        arm_dp_reg(E, DP_ADD, 0, A_R6, A_R0, R(g), SH_LSL, 0);
    }
}

/* The host's address of a constant one, if the traces may rely on it; else 0 */
static uint32_t plain_at(uint32_t a, uint32_t size, bool store)
{
    uint32_t host = 0;
    if (a + size <= a || J->resets >= 4u) return 0;
    for (uint32_t k = a >> 12; k <= (a + size - 1u) >> 12; ++k) {
        bool writable;
        if (!k || k >= PAGES) return 0;
        const uint32_t at = f32p_plain(k << 12, &writable);
        if (!at || (host && at != host) || (J->plain[k] && J->plain[k] != at) || (store && (!writable || BIT(J->code_page, k)))) return 0;
        host = at;
    }
    for (uint32_t k = a >> 12; k <= (a + size - 1u) >> 12; ++k) {
        J->plain[k] = host;
        SET(J->known_page, k);
        if (store) SET(J->stored_page, k);
        f32p_used(k << 12, store);
    }
    return host + a;
}
static int32_t point_plain(uint32_t host, bool exactly)         /* by r0 */
{
    const int32_t off = (int32_t)host - T.p_d;
    if (T.p == ABSOLUTE && (exactly ? !off : off >= -255 && off < 4096)) return off;
    if (T.p == ABSOLUTE && off > -4096 && off < 4096) add_imm(A_R0, A_R0, off);
    else arm_mov32(E, A_R0, host);
    T.p = ABSOLUTE;
    T.p_d = (int32_t)host;
    return 0;
}
/* Does this instruction's operand need C each time? Or now and then, and the
 * word of the table is for this access alone (many: there are more): jit32_trapped(). */
static bool slow_page(bool many)
{
    const pm32_insn_t *const in = &rec.in[T.i];
    const unsigned g = in->ea.base;
    if (is_mixed(in->ip)) return true;
    if (rec.slow[T.i] != AT_EDGE || many || !f32p_traps) return rec.slow[T.i];
    return in->ea.index == PM32_NO_REG && g != PM32_NO_REG && !in->ea.scale && !page_known(g, (int32_t)in->ea.disp) && (g == T.favourite || !once(g));
}

/* A table at d, and register g has a small number: only its bytes change, or
 * did when this was recorded (MOV BH, DH; MOV BL, [ESI]; MOV AL, [EBX + d]).
 * One check for all such loads then, if there are more, and no look(). */
static bool small_number(unsigned g, int32_t d, unsigned size)
{
    if ((uint32_t)d < 0x1000u || (uint32_t)d >= PAGES << 12) return false;
    if (T.max[g] <= 0xFFFFu) return plain_at((uint32_t)d, T.max[g] + size, false) != 0;
    if (rec.ea[T.i] - (uint32_t)d > 0xFFFFu) return false;
    unsigned n = 0;
    for (unsigned k = T.i; k < T.n; ++k) {
        const pm32_insn_t *const in = &rec.in[k];
        int32_t at;
        if (access_by(k, g, &at)) n += (uint32_t)at >= 0x1000u && (uint32_t)at < PAGES << 12;
        if (effect(in, g, &at) && !(in->op == PM32_MOV && in->a.width == 8)) break;
    }
    if (n < 2u || !plain_at((uint32_t)d, 0xFFFFu + size, false)) return false;
    flags_lost();
    cmp_imm(R(g), JIT32_SMALL);
    arm_e16(E, 0xBF28);                                                 /* IT HS */
    call_out(f32pj_look, true);
    site_before();
    T.max[g] = 0xFFFFu;
    return true;
}

/* As locate(). certain: it is read and written. */
static place_t locate_page(const pm32_insn_t *in, unsigned size, bool store, bool certain)
{
    unsigned base = in->ea.base, index = in->ea.index;
    const unsigned scale = in->ea.scale;
    int32_t d = (int32_t)in->ea.disp;
    const bool slow = slow_page(certain);
    uint32_t a;
    int reg;
    if (constant_address(in, &a)) {
        const uint32_t host = plain_at(a, size, store || certain);
        if (host) { const int32_t off = point_plain(host, false); return (place_t){ AT_HOST, A_R0, 0, 0, off, 0 }; }
        base = PM32_NO_REG;
        d = (int32_t)a;
    }
    if (index == PM32_NO_REG && base != PM32_NO_REG && scale) { index = base; base = PM32_NO_REG; }     /* (as XRIP: it is scaled) */
    const int to = slow ? A_R0 : A_R12;                 /* the offset, unless a register has it */
    if (slow) T.p = NOWHERE;
    const bool soft = d && soft_tail(in, in->ea.disp);
    if (!soft && !slow && !store && !certain && index == PM32_NO_REG && base != PM32_NO_REG && small_number(base, d, size)) {
        index = base;
        base = PM32_NO_REG;
    }
    if (soft) {
        load_soft(to, in);
        if (base != PM32_NO_REG) arm_dp_reg(E, DP_ADD, 0, to, to, R(base), SH_LSL, 0);
        if (index != PM32_NO_REG) arm_dp_reg(E, DP_ADD, 0, to, to, R(index), SH_LSL, (int)scale);
        reg = to;
    } else if (index == PM32_NO_REG && base != PM32_NO_REG) {
        if (!slow && !certain && base != T.favourite && !page_known(base, d) && once(base)) {
            wanted(base, d, 0, PAGE);
            if (d) add_imm(A_R12, R(base), d);
            look(reg = d ? A_R12 : R(base));
            return (place_t){ AT_TABLE, A_R0, (uint8_t)reg, 0, 0, 0 };
        }
        if (!slow) {
            const int32_t off = point_page(base, d, false, &reg);
            return (place_t){ AT_HOST, (uint8_t)reg, 0, 0, off, 0 };
        }
        reg = R(base);
        if (d) add_imm(reg = A_R0, R(base), d);
    } else if (index == PM32_NO_REG) arm_mov32(E, reg = to, (uint32_t)d);
    else {
        const uint32_t bound = T.max[index] >> (31u - scale) ? UINT32_MAX : T.max[index] << scale;
        if (!slow && base == PM32_NO_REG && T.borrow[index] && !store && !certain) {
            const uint32_t less = 1u << scale, host = (uint32_t)d >= less ? plain_at((uint32_t)d - less, less + size, false) : 0;
            if (host) {
                point_plain(host + less, true);
                return (place_t){ AT_TABLE, A_R0, (uint8_t)R(index), (uint8_t)scale, 0, 0 };
            }
        }
        if (!slow && base == PM32_NO_REG && bound < 0x400000u) {
            const uint32_t host = plain_at((uint32_t)d, bound + size, store || certain);
            if (host) {
                point_plain(host, true);
                if (!certain) return (place_t){ AT_TABLE, A_R0, (uint8_t)R(index), (uint8_t)scale, 0, 0 };
                T.p = NOWHERE;
                arm_dp_reg(E, DP_ADD, 0, A_R0, A_R0, R(index), SH_LSL, (int)scale);
                return (place_t){ AT_HOST, A_R0, 0, 0, 0, 0 };
            }
        }
        if (!slow && !certain && base != PM32_NO_REG && bound < 0x800u && page_known(base, d) && page_known(base, d + (int32_t)bound)) {
            (void)point_page(base, d, true, &reg);
            return (place_t){ AT_TABLE, (uint8_t)reg, (uint8_t)R(index), (uint8_t)scale, 0, 0 };
        }
        if (base != PM32_NO_REG) arm_dp_reg(E, DP_ADD, 0, to, R(base), R(index), SH_LSL, (int)scale);
        else if (scale) arm_shift_imm(E, SH_LSL, to, R(index), (int)scale);
        else arm_mov(E, to, R(index));
        if (d > -4096 && d < 4096) add_imm(to, to, d);
        else {
            const int t = slow ? A_R12 : A_R0;
            if (!slow) T.p = NOWHERE;
            arm_mov32(E, t, (uint32_t)d);
            arm_dp_reg(E, DP_ADD, 0, to, to, t, SH_LSL, 0);
        }
        reg = to;
    }
    if (slow) return (place_t){ AT_LINEAR, (uint8_t)reg, 0, 0, 0, 0 };
    look(reg);
    if (!certain) return (place_t){ AT_TABLE, A_R0, (uint8_t)reg, 0, 0, 0 };
    add_to_r0(reg);
    return (place_t){ AT_HOST, A_R0, 0, 0, 0, 0 };
}
/* What has no word in the table: C does it, if it has none now either. An
 * exception, or the end of the trace by a store: the interpreter does it. */
static void access_slow(int kind, int t, int reg)
{
    flags_lost();
    arm_e32(E, (uint16_t)(0xF3A0u | (unsigned)reg), 0x3C0B);            /* USAT r12, #11, reg, ASR #12 */
    arm_e32(E, 0xF85B, 0xC02C);                                         /* LDR r12, [r11, r12, LSL #2] */
    cmp_imm(A_R12, F32P_BAD);
    const bool lost = kind >= S8 && t == A_LR;          /* by BL: r12 has it then */
    arm_e16(E, lost ? 0xBF32 : 0xBF34);         /* ITEE LO, ITE LO */
    arm_e32(E, (uint16_t)((kind == L8 ? 0xF810u : kind == L16 ? 0xF830u : kind == L32 ? 0xF850u : kind == L8S ? 0xF910u :
                           kind == L16S ? 0xF930u : kind == S8 ? 0xF800u : kind == S16 ? 0xF820u : 0xF840u) | A_R12),
            (uint16_t)(t << 12 | reg));
    if (lost) arm_e16(E, 0x46F4);
    call_out(H->slow, true);
    site_before();
    if (t == A_R0) T.p = NOWHERE;
}

/* Is register g the base of a later access, of a store? */
static bool used_again(unsigned g, bool *store)
{
    bool again = false;
    for (unsigned k = T.i + 1u; k < T.n; ++k) {
        const pm32_insn_t *const in = &rec.in[k];
        const pm32_operand_t *const m = memory_operand(in);
        if (g == SP && (in->op == PM32_PUSH || in->op == PM32_CALL || in->op == PM32_CALL_IND || (in->op == PM32_STACK && in->sub == 0x60))) { *store = true; return true; }
        if (g == SP && (in->op == PM32_POP || in->op == PM32_RET)) { again = true; continue; }
        if (m && in->op != PM32_LEA && in->ea.base == g &&
            (in->ea.index == PM32_NO_REG || T.max[in->ea.index] <= 0xFFFFu)) {
            again = true;
            if (m == &in->a && !(in->op == PM32_ALU && in->sub >= ALU_CMP)) { *store = true; return true; }
        }
        if (in->a.kind == PM32_REG && (in->a.width == 8 ? in->a.reg & 3u : in->a.reg) == g && in->op != PM32_PUSH &&
            !(in->op == PM32_ALU && (in->sub >= ALU_CMP || (in->b.kind == PM32_IMM && (in->sub == ALU_ADD || in->sub == ALU_SUB)))) &&
            in->op != PM32_INCDEC)
            break;
        if (in->op == PM32_STRING || in->op == PM32_MULDIV || in->op == PM32_STACK) break;
    }
    return again;
}

/* r0 = a host address near register g + d (g: ABSOLUTE for a constant one);
 * where that is from it */
static int32_t point(unsigned g, int32_t d, bool exactly)
{
    if (T.p == g) {
        const int32_t off = d - T.p_d;
        if (!off || (!exactly && off >= -255 && off < 4096)) return off;
        if (off > -4096 && off < 4096) {
            add_imm(A_R0, A_R0, off);
            T.p_d = d;
            return 0;
        }
    }
    T.p = (uint8_t)g;
    if (g == ABSOLUTE) {
        /* one instruction, if what an immediate of ADD leaves is an offset */
        const uint32_t low = (uint32_t)d < 0x100u ? 0u : (1u << (24u - (unsigned)__builtin_clz((uint32_t)d))) - 1u;
        const int32_t left = (int32_t)((uint32_t)d & low), over = left - (int32_t)low - 1;
        const int32_t off = !exactly && over >= -255 && left && !T.for_float ? over : left;
        if ((!off || (!exactly && off < (T.for_float ? 1024 : 4096))) && arm_dp_imm(E, DP_ADD, 0, A_R0, A_R11, (uint32_t)(d - off))) {
            T.p_d = d - off;
            return off;
        }
        arm_mov32(E, A_R0, 0x11000000u + (uint32_t)d);
        T.p_d = d;
        return 0;
    }
    if (d >= -255 && d < 4096 && !(exactly && d)) {
        arm_dp_reg(E, DP_ADD, 0, A_R0, A_R11, R(g), SH_LSL, 0);
        T.p_d = 0;
        return d;
    }
    add_imm(A_R0, R(g), d);
    arm_dp_reg(E, DP_ADD, 0, A_R0, A_R0, A_R11, SH_LSL, 0);
    T.p_d = d;
    return 0;
}

/* The last four bytes of the instruction are a constant that is patched */
static bool soft_tail(const pm32_insn_t *in, uint32_t value)
{
    if (!J->n_soft || in->len < 5u || !is_soft(in->ip + in->len - 4u)) return false;
    uint32_t v;
    memcpy(&v, CODE(in->ip + in->len - 4u), 4);
    return v == value;
}
static void load_soft(int h, const pm32_insn_t *in)
{
    T.soft_read = true;
    const unsigned s = paged ? 0 : held(HOLD_SOFT, in->ip + in->len - 4u);
    if (s) { from_s(h, s); return; }
    arm_mov32(E, h, code_host + in->ip + in->len - 4u);
    arm_ls_imm(E, LS_LDR, h, h, 0);
}

/* A constant address? */
static bool constant_address(const pm32_insn_t *in, uint32_t *a)
{
    const unsigned base = in->ea.base;
    if (in->ea.index != PM32_NO_REG || in->ea.scale || (base != PM32_NO_REG && !T.is[base].known) ||
        (in->ea.disp && soft_tail(in, in->ea.disp)))
        return false;
    *a = in->ea.disp + (base != PM32_NO_REG ? T.is[base].value : 0);
    return true;
}

/* Where the operand is. Before anything of the instruction is done: it may
 * leave the trace. certain: it must be checked. */
static place_t locate(const pm32_insn_t *in, bool store, bool certain)
{
    unsigned base = in->ea.base, index = in->ea.index;
    unsigned scale = in->ea.scale;
    int32_t d = (int32_t)in->ea.disp;
    const uint32_t seen = rec.ea[T.i];
    uint32_t a;
    if (base != PM32_NO_REG && constant_address(in, &a)) { base = PM32_NO_REG; d = (int32_t)a; }
    unsigned where = part_of(seen, store);
    bool stores = false;
    if (index == PM32_NO_REG && base != PM32_NO_REG && scale) { index = base; base = PM32_NO_REG; }     /* (as XRIP: it is scaled) */
    if (d && soft_tail(in, in->ea.disp)) {
        load_soft(A_R0, in);
        T.p = NOWHERE;
        if (base != PM32_NO_REG) arm_dp_reg(E, DP_ADD, 0, A_R0, A_R0, R(base), SH_LSL, 0);
        if (index != PM32_NO_REG) arm_dp_reg(E, DP_ADD, 0, A_R0, A_R0, R(index), SH_LSL, (int)scale);
        goto linear;
    }
    if (index != PM32_NO_REG && base != PM32_NO_REG && !scale && T.max[base] < T.max[index]) {
        const unsigned g = base; base = index; index = g;
    }
    const uint32_t bound = index == PM32_NO_REG ? 0 : T.max[index] >> (31u - scale) ? UINT32_MAX : T.max[index] << scale;
    if (base == PM32_NO_REG) {
        a = (uint32_t)d;
        if (bound < 0x1000000u && a < 0x1000000u &&
            part_of(a, store) != UNKNOWN && part_of(a, store) == part_of(a + bound, store)) {
            const int32_t off = point(ABSOLUTE, d, index != PM32_NO_REG);
            if (index == PM32_NO_REG) return (place_t){ AT_HOST, A_R0, 0, 0, off };
            return (place_t){ AT_TABLE, A_R0, (uint8_t)R(index), (uint8_t)scale, 0 };
        }
        T.p = NOWHERE;
        if (index == PM32_NO_REG) arm_mov32(E, A_R0, a);
        else {
            if (d) { arm_mov32(E, A_R12, a); arm_dp_reg(E, DP_ADD, 0, A_R0, A_R12, R(index), SH_LSL, (int)scale); }
            else arm_dp_reg(E, DP_ORR, 0, A_R0, A_PC, R(index), SH_LSL, (int)scale);
        }
        goto linear;
    }
    if (bound < 0x2000u) {
        if (where) {
            wanted(base, d, 0, where);
            if (bound) wanted(base, d + (int32_t)bound, 0, where);
        }
        const bool both = known(base, d, store) && (!bound || known(base, d + (int32_t)bound, store));
        if (!both && where && (certain || used_again(base, &stores))) {
            if (stores && where == EXTENDED && in_window(seen)) where = WINDOW;
            check(base, d, where);
        }
        if (known(base, d, store) && (!bound || known(base, d + (int32_t)bound, store))) {
            if (index == PM32_NO_REG) {
                if (!d) return (place_t){ T.p == base ? AT_HOST : AT_CHECKED, (uint8_t)(T.p == base ? A_R0 : R(base)), 0, 0,
                                          T.p == base ? point(base, 0, false) : 0 };
                const int32_t off = point(base, d, false);
                return (place_t){ AT_HOST, A_R0, 0, 0, off };
            }
            point(base, d, true);
            return (place_t){ AT_TABLE, A_R0, (uint8_t)R(index), (uint8_t)scale, 0 };
        }
    }
    if (index == PM32_NO_REG && !d) {
        if (!certain) return (place_t){ AT_LINEAR, (uint8_t)R(base), 0, 0, 0, (uint8_t)where };
        check(base, 0, where);
        return (place_t){ AT_CHECKED, (uint8_t)R(base), 0, 0, 0 };
    }
    T.p = NOWHERE;
    if (index == PM32_NO_REG) add_imm(A_R0, R(base), d);
    else {
        arm_dp_reg(E, DP_ADD, 0, A_R0, R(base), R(index), SH_LSL, (int)scale);
        if (d > -4096 && d < 4096) add_imm(A_R0, A_R0, d);
        else { arm_mov32(E, A_R12, (uint32_t)d); arm_dp_reg(E, DP_ADD, 0, A_R0, A_R0, A_R12, SH_LSL, 0); }
    }
linear:
    if (certain) {
        compare_address(A_R0, 0, where, false);
        again_if(C_CS);
        return (place_t){ AT_CHECKED, A_R0, 0, 0, 0 };
    }
    return (place_t){ AT_LINEAR, A_R0, 0, 0, 0, (uint8_t)where };
}

/* The operand was in extended memory, but where a store needs a look: is
 * there code at that address? The carry tells. r0 has the address then, r12
 * and lr are lost. */
static bool near_code(void) { return in_extended(rec.ea[T.i]); }
static void clean_address(int reg)
{
    if (reg != A_R0) arm_mov(E, A_R0, reg);
    T.p = NOWHERE;
    call_out(f32j_clean, true);
}
static void access(int kind, int t, const place_t *p)
{
    if (p->how != AT_LINEAR) { encode(kind, t, p); return; }
    if (paged) { access_slow(kind, t, p->reg); return; }
    if (kind >= S8 && t != A_LR && !p->where && near_code()) clean_address(p->reg);
    else compare_address(p->reg, 0, p->where ? p->where : kind >= S8 ? WINDOW : EXTENDED, false);
    const bool lost = kind >= S8 && t == A_LR;          /* by BL: r12 has it then */
    arm_e16(E, lost ? 0xBF32 : 0xBF34);         /* ITEE LO, ITE LO */
    encode(kind, t, p);
    if (lost) arm_e16(E, 0x46F4);
    call_out(H->slow, true);
    if (kind >= S8) site_here();
}

static unsigned size_of(int kind) { return kind == L32 || kind == S32 ? 4u : kind == L8 || kind == L8S || kind == S8 ? 1u : 2u; }
static place_t locate_any(const pm32_insn_t *in, int kind, bool store, bool certain)
{
    return paged ? locate_page(in, size_of(kind), store, certain) : locate(in, store, certain);
}
static void load_video_base(void)
{
    arm_mov32(E, A_R0, (uint32_t)(uintptr_t)(planar() ? &vga_direct.planar : &vga_direct.linear));
    arm_ls_imm(E, LS_LDR, A_R0, A_R0, 0);
}
/* r0 has the base; address: register reg + d. r12 is lost, r0 may be. */
static void put_video(int size, int t, int reg, int32_t d)
{
    if (!d && (!planar() || size == 8)) {
        encode(size == 8 ? S8 : size == 16 ? S16 : S32, t, &(place_t){ AT_TABLE, A_R0, (uint8_t)reg, planar() ? 2 : 0, 0 });
        return;
    }
    arm_dp_reg(E, DP_ADD, 0, A_R12, A_R0, reg, SH_LSL, planar() ? 2 : 0);
    d <<= planar() ? 2 : 0;
    if (d < -240 || d > 4080) { add_imm(A_R12, A_R12, d); d = 0; }     /* (-4096 < d) */
    if (!planar() || size == 8) {
        encode(size == 8 ? S8 : size == 16 ? S16 : S32, t, &(place_t){ AT_HOST, A_R12, 0, 0, d });
        return;
    }
    encode(S8, t, &(place_t){ AT_HOST, A_R12, 0, 0, d });               /* its bytes are 4 apart */
    for (int k = 1; k < size / 8; ++k) {
        arm_lsr(E, A_R0, t, 8 * k);
        encode(S8, A_R0, &(place_t){ AT_HOST, A_R12, 0, 0, d + 4 * k });
    }
    T.p = NOWHERE;
}
static bool in_video(uint32_t a) { return a - 0xA0000u < 0x10000u; }
/* False: the address must be looked at. */
/* r0 is the base then */
static bool open_video(const pm32_insn_t *in, int size)
{
    const unsigned g = in->ea.base;
    const int32_t d = (int32_t)in->ea.disp;
    if (g == PM32_NO_REG || in->ea.index != PM32_NO_REG || in->ea.scale || d < -0x400 || d > 0x400 ||
        (d && soft_tail(in, in->ea.disp)))
        return false;
    wanted(g, d, size / 8, VIDEO);
    if (!T.open || T.room[g].where != VIDEO || d < T.room[g].lo || d + size / 8 > T.room[g].hi) return false;
    if (T.p != VIDEO_BASE) {
        const unsigned s = held(HOLD_VIDEO, 0);
        if (s) from_s(A_R0, s); else load_video_base();
    }
    T.p = VIDEO_BASE;
    return true;
}
/* A read of planes sets the latch, and which of them it is can change: that is
 * for f32j_vread8() to find out. So is all the rest that may be there instead. */
static bool load_video(const pm32_insn_t *in, int kind, int t)
{
    const int32_t d = (int32_t)in->ea.disp;
    if (planar() || !open_video(in, (int)size_of(kind) * 8)) return false;
    if (d) { add_imm(A_R12, R(in->ea.base), d); encode(kind, t, &(place_t){ AT_TABLE, A_R0, A_R12, 0, 0, 0 }); }
    else encode(kind, t, &(place_t){ AT_TABLE, A_R0, (uint8_t)R(in->ea.base), 0, 0, 0 });
    if (t == A_R0) T.p = NOWHERE;
    return true;
}
static void load(const pm32_insn_t *in, int kind, int t)
{
    const bool video = !paged && in_video(rec.ea[T.i]);
    if (video && load_video(in, kind, t)) return;
    const place_t p = locate_any(in, kind, false, false);
    if (!video || p.how != AT_LINEAR) { access(kind, t, &p); return; }
    if (p.reg != A_R0) arm_mov(E, A_R0, p.reg);
    T.p = NOWHERE;
    call_out(size_of(kind) == 1u ? f32j_vread8 : size_of(kind) == 2u ? f32j_vread16 : f32j_vread32, true);
    if (kind == L8S || kind == L16S) sext(t, A_R12, kind == L8S ? 8 : 16);
    else if (t != A_R12) arm_mov(E, t, A_R12);
}
static void store_video(int size, int t, int reg)       /* to register reg, if that is the VGA's */
{
    if (T.n_stubs >= JIT16_MAX) { T.failed = true; return; }
    stub_t *const s = &T.stub[T.n_stubs++];
    flags_lost();
    arm_dp_imm(E, DP_SUB, 0, A_R12, reg, 0xA0000u);
    cmp_imm(A_R12, size == 8 ? video_size() : video_size() - 0x100u);
    s->outside = (uint16_t)arm_branch_slot(E);
    load_video_base();
    cmp_imm(A_R0, 0);
    s->closed = (uint16_t)arm_branch_slot(E);
    if (reg == A_R0) { reg = A_R12; arm_dp_imm(E, DP_ADD, 0, reg, reg, 0xA0000u); }
    put_video(size, t, reg, 0);
    s->back = (uint16_t)E->pos;
    s->t = (uint8_t)t;
    s->size = (uint8_t)size;
    s->rest = (uint8_t)(T.n - 1u - T.i);
    s->x87 = x87_site(true);
    s->ip = rec.next[T.i];
    T.p = NOWHERE;
}
/* The last of a trace: the branch back has no EIP behind it as others do;
 * what compact() leaves out there is the ADD of the next stub. */
static void put_stubs(void)
{
    for (unsigned k = 0; k < T.n_stubs; ++k) {
        const stub_t *const s = &T.stub[k];
        if (!arm_patch_branch(E, s->outside, E->pos, C_CS) || !arm_patch_branch(E, s->closed, E->pos, C_EQ)) T.failed = true;
        arm_dp_imm(E, DP_ADD, 0, A_R0, A_R12, 0xA0000u);
        arm_mov(E, A_R12, s->t);
        call_out(s->size == 8 ? f32j_vga8 : s->size == 16 ? f32j_vga16 : f32j_vga32, true);
        if (T.n_sites >= JIT32_SITES) { T.failed = true; return; }
        T.site[T.n_sites++] = (site_t){ .off = (uint16_t)E->pos, .rest = s->rest, .x87 = s->x87, .ip = s->ip };
        const uint32_t back = arm_branch_slot(E);
        if (!arm_patch_branch(E, back, s->back, C_AL)) T.failed = true;
    }
}
/* The constant that this instruction patches has its address in a register
 * (Doom: MOV EAX, address; MOV [EAX], EBX, and the trace begins between
 * them): it is that one, or the interpreter does it. */
static void know_address(const pm32_insn_t *in)
{
    const unsigned g = in->ea.base;
    if (in->op != PM32_MOV || g == PM32_NO_REG || T.is[g].known || in->ea.index != PM32_NO_REG || in->ea.scale ||
        !is_soft(rec.ea[T.i]) || (in->ea.disp && soft_tail(in, in->ea.disp)))
        return;
    const uint32_t v = rec.ea[T.i] - in->ea.disp;
    flags_lost();
    arm_mov32(E, A_R12, v);
    arm_dp_reg(E, DP_SUB, 1, A_PC, R(g), A_R12, SH_LSL, 0);
    again_if(C_NE);
    T.is[g].known = true;
    T.is[g].value = v;
}
static void store(const pm32_insn_t *in, int size, int t)
{
    if (t == A_R0 || t == A_R12) { T.failed = true; return; }
    if (!paged && in_video(rec.ea[T.i]) && open_video(in, size)) {
        put_video(size, t, R(in->ea.base), (int32_t)in->ea.disp);
        return;
    }
    T.counter_lost = true;
    uint32_t a;
    if (size == 32) know_address(in);
    if (size == 32 && constant_address(in, &a) && is_soft(a)) {     /* its traces read it where it is */
        for (unsigned k = 0; k < J->n_soft; ++k) if (J->soft[k] == a) J->soft_direct |= 1u << k;
        for (unsigned k = 0; k < T.n_holds; ++k)
            if (T.hold[k].kind == HOLD_SOFT && T.hold[k].what == a && !T.hold[k].lost) T.hold[k].lost = T.again = true;
        const int32_t off = paged ? point_plain(code_host + a, false) : point(ABSOLUTE, (int32_t)a, false);
        encode(S32, t, &(place_t){ AT_HOST, A_R0, 0, 0, off });
        return;
    }
    T.lr_stays = t == A_LR;
    const place_t p = locate_any(in, size == 8 ? S8 : size == 16 ? S16 : S32, true, false);
    T.lr_stays = false;
    if (!paged && p.how == AT_LINEAR && in_video(rec.ea[T.i])) {
        store_video(size, t, p.reg);
        return;
    }
    access(size == 8 ? S8 : size == 16 ? S16 : S32, t, &p);
}

/* f does it, or leaves it to the interpreter; after x87_spill() */
static void step_by(void (*f)(void))
{
    T.soft_read = true;
    call_out(f, true);
    word(rec.in[T.i].ip);
    site_here();
    for (unsigned p = 0; p < 8u; ++p) if (T.x87.now.in[p] < 8u) T.x87.now.in[p] = 0;    /* (s16 to s23 stay) */
    T.x87.mode = 0;
    forget_registers();
    T.host = HOST_NONE;
}
static void step(void)
{
    x87_spill();
    step_by(H->step);
}

/* ---- operands ---- */
/* A register whose low bits are the value: a guest register, or t. exact:
 * zero-extended */
static int value(const pm32_insn_t *in, const pm32_operand_t *o, int size, int t, bool exact)
{
    if (o->kind == PM32_MEM) { load(in, size == 8 ? L8 : size == 16 ? L16 : L32, t); return t; }
    if (o->kind == PM32_IMM) {
        if (size == 32 && soft_tail(in, o->imm)) load_soft(t, in);
        else arm_mov32(E, t, size == 32 ? o->imm : o->imm & (size == 8 ? 0xFFu : 0xFFFFu));
        return t;
    }
    if (size == 32) return R(o->reg);
    if (size == 8 && (o->reg & 4u)) { arm_ubfx(E, t, R(o->reg & 3u), 8, 8); return t; }
    if (!exact || T.max[o->reg] <= (size == 8 ? 0xFFu : 0xFFFFu)) return R(o->reg);
    zext(t, R(o->reg), size);
    return t;
}
/* The low bits of h into a register; h keeps */
static void put(const pm32_operand_t *o, int size, int h)
{
    if (size == 32) {
        if (h != R(o->reg)) arm_mov(E, R(o->reg), h);
        wrote(o->reg);
        return;
    }
    const unsigned g = size == 8 ? o->reg & 3u : o->reg;
    arm_bfi(E, R(g), h, size == 8 && (o->reg & 4u) ? 8 : 0, size);
    wrote_part(g, size == 16 || (o->reg & 4u) ? 0xFFFFu : 0xFFu);
}
/* May a value of so many bits replace the whole register? */
static bool whole(const pm32_operand_t *o, int size)
{
    return o->kind == PM32_REG && (size == 16 ? T.max[o->reg] <= 0xFFFFu : size == 8 && o->reg < 4u && T.max[o->reg] <= 0xFFu);
}

/* ---- flags ---- */
/* Between the instruction that sets the host's flags and the one that reads
 * them: no address to check (as far as is known: flags_lost()), nothing that
 * needs flags itself */
static bool leaves_flags(unsigned j)
{
    const pm32_insn_t *const in = &rec.in[j];
    if (memory_operand(in) && in->op != PM32_LEA)
        return !T.loud[j] && (in->op == PM32_MOV || in->op == PM32_MOVZX || in->op == PM32_MOVSX);
    switch (in->op) {
    case PM32_MOV: case PM32_LEA: case PM32_MOVZX: case PM32_MOVSX: case PM32_NOP: case PM32_NOT: case PM32_CLD: return true;
    case PM32_XCHG: case PM32_CBW: case PM32_CWD: return in->width == 32 && in->a.width != 8;
    default: return false;
    }
}
/* ADC or SBB of a register and memory: does the read leave the host's flags alone? */
static bool carry_can_wait(unsigned j)
{
    const pm32_insn_t *const in = &rec.in[j];
    return paged && f32p_traps && !T.loud[j] && in->op == PM32_ALU && (in->sub == ALU_ADC || in->sub == ALU_SBB) &&
           in->a.width == 32 && in->a.kind == PM32_REG && in->b.kind == PM32_MEM;
}
/* This instruction sets flags; ok: those that are x86's in the host then,
 * sense HOST_*. Must they be in memory, too? */
static bool must_store(unsigned ok, int sense, unsigned defines)
{
    unsigned live = T.need[T.i] & defines;
    bool clean = true;
    T.quiet_from = T.quiet_to = T.i;
    for (unsigned j = T.i + 1u; j < T.n && live; ++j) {
        const pm32_insn_t *const in = &rec.in[j];
        unsigned d, u;
        insn_flags(in, &d, &u);
        const bool cc = in->op == PM32_JCC || (in->op == PM32_SETCC && in->a.kind == PM32_REG);
        if (u & live) {
            if (!clean || (u & ~ok) || (cc && (in->sub >> 1) == 3 && sense == HOST_ADD) ||
                !(cc || (in->op == PM32_ALU && in->a.width == 32 && (!memory_operand(in) || carry_can_wait(j)))))
                return true;
            T.quiet_to = j;
        } else if (u & ~ok) clean = false;      /* (it takes the others from memory) */
        if (T.exit_need[j] & live) return true;
        if (!cc && !leaves_flags(j)) clean = false;
        live &= ~d;
    }
    return live & T.end_need;
}
static bool must_keep(unsigned ok, int sense, unsigned defines)
{
    const bool store = must_store(ok, sense, defines);
    T.only_host = !store && defines == F_ALL;
    T.stored = store;
    return store;
}
static void operands(int a, int b) { arm_strd(E, a, b, A_SP, K_DST); }
/* The host's flags and the result, at bit 31, for the interpreter; r12 is lost */
static void keep(int sense, int res, int size, bool with_operands, bool old_carry)
{
    mrs(A_R12);
    if (sense == HOST_SUB) arm_dp_imm(E, DP_EOR, 0, A_R12, A_R12, 0x20000000u);
    if (old_carry) {
        const int t = res == A_LR ? A_R0 : A_LR;
        if (t == A_R0) T.p = NOWHERE;
        arm_ls_imm(E, LS_LDR, t, A_SP, K_NZ);
        arm_ubfx(E, t, t, 29, 1);
        arm_bfi(E, A_R12, t, 29, 1);
    }
    arm_dp_imm(E, DP_ORR, 0, A_R12, A_R12, (size == 8 ? 1u : size == 16 ? 4u : 0u) | (with_operands ? 8u : 2u));
    arm_strd(E, A_R12, res, A_SP, K_NZ);
}
static void host_flags(int sense, unsigned ok) { T.host = (uint8_t)sense; T.host_ok = (uint8_t)ok; }

/* The host's condition for the x86 one; the flags come from memory if they must */
static int condition(unsigned cc)
{
    const unsigned kind = cc >> 1, u = cond_flags(cc);
    int cond;
    if (!T.host || (u & ~T.host_ok) || (kind == 3 && T.host == HOST_ADD)) {
        arm_ls_imm(E, LS_LDR, A_R12, A_SP, K_NZ);
        if (kind == 3) {
            arm_dp_imm(E, DP_AND, 1, A_PC, A_R12, 0x60000000u);
            T.host = HOST_NONE;
            return C_NE ^ (int)(cc & 1u);
        }
        msr(A_R12);
        host_flags(HOST_ADD, F_C | F_Z | F_S | F_O);
        T.only_host = false;
        T.stored = true;
    }
    if (T.host == HOST_SUB) {
        static const uint8_t map[8] = { C_VS, C_CC, C_EQ, C_LS, C_MI, 0, C_LT, C_LE };
        cond = map[kind];
    } else {
        static const uint8_t map[8] = { C_VS, C_CS, C_EQ, 0, C_MI, 0, C_LT, C_LE };
        cond = map[kind];
    }
    return cond ^ (int)(cc & 1u);
}
/* x86's C into the host's, as ADC or SBC wants it; r12 is lost */
static void carry_in(bool sub)
{
    const int want = sub ? HOST_SUB : HOST_ADD;
    if (T.hostin && (T.hostin_ok & F_C)) {
        if (T.hostin == want) return;
        mrs(A_R12);
        arm_dp_imm(E, DP_EOR, 0, A_R12, A_R12, 0x20000000u);
    } else {
        arm_ls_imm(E, LS_LDR, A_R12, A_SP, K_NZ);
        if (sub) arm_dp_imm(E, DP_EOR, 0, A_R12, A_R12, 0x20000000u);
    }
    msr(A_R12);
}

/* ---- arithmetic ---- */
#define FLAGS (F_C | F_Z | F_S | F_O)

/* A memory operand to be read and written: r0 or a register stays its place.
 * False: it is not where stores may go. */
static bool in_place(void) { return paged ? !slow_page(true) : part_of(rec.ea[T.i], true) || near_code(); }
static bool open_memory(const pm32_insn_t *in, int kind, int t, place_t *p)
{
    if (paged) *p = locate_page(in, size_of(kind), true, true);
    else if (part_of(rec.ea[T.i], true)) *p = locate(in, true, true);
    else if (near_code()) {
        *p = locate(in, true, false);
        if (p->how == AT_LINEAR) {
            clean_address(p->reg);
            again_if(C_CS);
            *p = (place_t){ AT_CHECKED, A_R0, 0, 0, 0 };
        }
    } else return false;
    encode(kind, t, p);
    return true;
}
static void close_memory(int size, int t, const place_t *p) { encode(size == 8 ? S8 : size == 16 ? S16 : S32, t, p); }

static void operate(int op, int s, int d, int n, int m, bool is_imm, uint32_t imm)     /* r12 may be lost */
{
    if (is_imm) {
        if (arm_dp_imm(E, op, s, d, n, imm)) return;
        if (!s && d != A_PC && (op == DP_ADD || op == DP_SUB)) { add_imm(d, n, (int32_t)(op == DP_ADD ? imm : 0u - imm)); return; }
        if (!s && op == DP_AND && arm_dp_imm(E, DP_BIC, 0, d, n, ~imm)) return;
        if (!s && op == DP_AND && d == n && imm && !(~imm & (~imm + 1u))) { arm_e32(E, 0xF36F, (uint16_t)(d << 8 | (31 - __builtin_clz(~imm)))); return; }   /* BFC */
        if (!s && op == DP_AND && d != A_PC && !(imm & (imm + 1u))) { arm_ubfx(E, d, n, 0, 32 - __builtin_clz(imm)); return; }
        arm_mov32(E, A_R12, imm);
        m = A_R12;
    }
    arm_dp_reg(E, op, s, d, n, m, SH_LSL, 0);
}

static void alu(const pm32_insn_t *in)
{
    static const uint8_t ops[9] = { DP_ADD, DP_ORR, DP_ADC, DP_SBC, DP_AND, DP_SUB, DP_EOR, DP_SUB, DP_AND };
    const int size = in->a.width, s = 32 - size, op = ops[in->sub];
    const unsigned need = T.need[T.i];
    const bool writes = in->sub < ALU_CMP, logic = op == DP_AND || op == DP_ORR || op == DP_EOR;
    const bool carry = in->sub == ALU_ADC || in->sub == ALU_SBB, sub = op == DP_SUB || op == DP_SBC;
    const bool memory = writes && in->a.kind == PM32_MEM;
    const bool same = in->a.kind == PM32_REG && in->b.kind == PM32_REG && in->a.reg == in->b.reg;
    const bool soft = in->b.kind == PM32_IMM && size == 32 && soft_tail(in, in->b.imm);
    const bool is_imm = in->b.kind == PM32_IMM && !soft;
    const uint32_t imm = size == 32 ? in->b.imm : in->b.imm & (size == 8 ? 0xFFu : 0xFFFFu);
    const int sense = sub || logic ? HOST_SUB : HOST_ADD;
    if (memory_operand(in) && !(carry_can_wait(T.i) && T.hostin && (T.hostin_ok & F_C))) T.hostin = HOST_NONE;        /* (it is looked up first) */
    if (carry && size != 32) { step(); return; }
    if (memory && !in_place()) { step(); return; }
    const bool only_host = T.only_host, stored = T.stored;                  /* the flags before this one */
    const bool kept = need && must_keep(FLAGS, sense, F_ALL);
    const bool aux = kept && !logic && (need & F_A);

    if (same && writes && (op == DP_EOR || op == DP_SUB)) {
        const unsigned g = size == 8 ? in->a.reg & 3u : in->a.reg;
        if (size == 32 || (size == 16 && T.max[g] <= 0xFFFFu) || (in->a.reg < 4u && T.max[g] <= 0xFFu)) {
            constant(R(g), 0);
            wrote(g);
            T.max[g] = 0;
        } else {
            arm_dp_imm(E, DP_BIC, 0, R(g), R(g), size == 16 ? 0xFFu : in->a.reg & 4u ? 0xFF00u : 0xFFu);
            if (size == 16) arm_dp_imm(E, DP_BIC, 0, R(g), R(g), 0xFF00u);
            wrote_part(g, size == 8 && in->a.reg < 4u ? 0xFFu : 0xFFFFu);
        }
        if (!need) return;
        arm_mov32(E, A_LR, 0);
        cmp_imm(A_LR, 0);
        if (kept) keep(HOST_SUB, A_LR, size, false, false);
        host_flags(HOST_SUB, FLAGS);
        return;
    }
    if (same && op == DP_SBC && !need) {                /* the borrow, 0 or -1 */
        const unsigned g = in->a.reg;
        const int d = R(g);
        if (T.hostin && (T.hostin_ok & F_C)) {
            arm_dp_reg(E, DP_SBC, 0, d, d, d, SH_LSL, 0);
            if (T.hostin == HOST_ADD) arm_dp_reg(E, DP_ORN, 0, d, A_PC, d, SH_LSL, 0);
        } else {
            arm_ls_imm(E, LS_LDR, A_R12, A_SP, K_NZ);
            arm_e32(E, 0xF34C, (uint16_t)(0x7040u | (unsigned)d << 8));        /* SBFX d, r12, #29, #1 */
        }
        wrote(g);
        T.borrow[g] = true;
        return;
    }
    if (!writes && !need) {                             /* (the latches of the VGA want the read) */
        if (memory_operand(in)) load(in, size == 8 ? L8 : size == 16 ? L16 : L32, A_LR);
        return;
    }

    if (size == 32) {
        place_t p;
        int ha, hb = A_R12;
        if (memory) {
            open_memory(in, L32, A_LR, &p);
            ha = A_LR;
            if (soft) load_soft(A_R12, in);
            else if (!is_imm) hb = R(in->b.reg);
        } else if (in->a.kind == PM32_MEM) {
            load(in, L32, A_LR);
            ha = A_LR;
            if (soft) load_soft(A_R12, in);
            else if (!is_imm) hb = R(in->b.reg);
        } else {
            ha = R(in->a.reg);
            if (in->b.kind == PM32_MEM) {
                const bool its_only_host = T.only_host, its_stored = T.stored;
                T.carry_waits = carry && T.hostin;
                if (T.carry_waits) { T.only_host = only_host; T.stored = stored; }     /* (an exit at the read is before it) */
                load(in, L32, A_LR);
                T.carry_waits = false;
                T.only_host = its_only_host;
                T.stored = its_stored;
                hb = A_LR;
            } else if (soft) load_soft(A_R12, in);
            else if (!is_imm) hb = R(in->b.reg);
        }
        const int d = !writes || memory ? A_LR : ha;
        if (aux) {
            int b = hb;
            if (is_imm) { arm_mov32(E, A_R12, imm); b = A_R12; }
            operands(ha, b);
        }
        if (carry) {
            if (hb == A_R12 && !is_imm) { arm_mov(E, A_R0, hb); hb = A_R0; T.p = NOWHERE; if (memory) { T.failed = true; return; } }
            carry_in(sub);
            operate(op, need != 0, d, ha, hb, is_imm, imm);
        } else if (logic) {
            if (same) { if (need) cmp_imm(ha, 0); }     /* AND, OR, TEST with itself */
            else if (need && !kept && !(need & ~(F_Z | F_S))) {
                operate(op, 1, writes ? d : A_PC, ha, hb, is_imm, imm);
                host_flags(HOST_SUB, F_Z | F_S);
            } else {
                operate(op, 0, d, ha, hb, is_imm, imm);
                if (need) cmp_imm(d, 0);
            }
        } else if (!writes && !kept) {
            operate(DP_SUB, 1, A_PC, ha, hb, is_imm, imm);
        } else {
            operate(op, need != 0 ? 1 : 0, d, ha, hb, is_imm, imm);
        }
        const int res = logic && same ? ha : d;
        if (memory) close_memory(32, A_LR, &p);
        if (kept) keep(sense, res, 32, aux, false);
        if (need && !(logic && !same && !kept && !(need & ~(F_Z | F_S)))) host_flags(sense, FLAGS);
        if (memory || !writes || (logic && same)) return;
        const unsigned g = in->a.reg;
        if (is_imm && !carry && !logic) { moved(g, (int32_t)(sub ? 0u - imm : imm)); return; }
        const uint32_t max = is_imm && op == DP_AND ? (imm < T.max[g] ? imm : T.max[g]) :
                             op == DP_AND && in->b.kind == PM32_REG && T.max[in->b.reg] < T.max[g] ? T.max[in->b.reg] :
                             op == DP_AND ? T.max[g] : UINT32_MAX;
        wrote(g);
        T.max[g] = max;
        return;
    }

    /* 8 and 16 bits */
    if (!need && in->a.kind == PM32_REG && is_imm && logic) {   /* in place */
        const unsigned g = size == 8 ? in->a.reg & 3u : in->a.reg, up = size == 8 && in->a.reg >= 4u ? 8 : 0;
        const uint32_t k = (op == DP_AND ? ~imm & (size == 8 ? 0xFFu : 0xFFFFu) : imm) << up;
        if (!k) return;
        if (arm_dp_imm(E, op == DP_AND ? DP_BIC : op, 0, R(g), R(g), k)) {
            const uint32_t max = T.max[g];
            wrote_part(g, size == 16 || up ? 0xFFFFu : 0xFFu);
            if (op == DP_AND) T.max[g] = !up && max <= (size == 8 ? 0xFFu : 0xFFFFu) && imm < max ? imm : max;
            return;
        }
    }
    unsigned next = T.i;
    if (need && !kept) next = T.quiet_to;
    const unsigned kind = next > T.i && next < T.n && rec.in[next].op == PM32_JCC ? rec.in[next].sub >> 1 : 8;
    if (!writes && need && !kept && !(need & ~(F_C | F_Z)) && kind >= 1 && kind <= 3 &&
        (in->sub == ALU_CMP || same || need == F_Z)) {  /* unsigned */
        if (in->sub == ALU_TEST && is_imm && in->a.kind == PM32_REG) {
            const uint32_t k = size == 8 && in->a.reg >= 4u ? imm << 8 : imm;
            operate(DP_AND, 1, A_PC, R(size == 8 ? in->a.reg & 3u : in->a.reg), 0, true, k);
        } else if (in->sub == ALU_TEST) {
            if (same) { cmp_imm(value(in, &in->a, size, A_LR, true), 0); host_flags(HOST_SUB, F_C | F_Z); return; }
            const int ha = value(in, &in->a, size, A_LR, true);
            const int hb = is_imm ? 0 : value(in, &in->b, size, A_R12, true);
            operate(DP_AND, 1, A_PC, ha, hb, is_imm, imm);
        } else {
            int ha, hb = 0;
            if (in->b.kind == PM32_MEM) { hb = value(in, &in->b, size, A_LR, true); ha = value(in, &in->a, size, A_R12, true); }
            else { ha = value(in, &in->a, size, A_LR, true); if (!is_imm) hb = value(in, &in->b, size, A_R12, true); }
            operate(DP_SUB, 1, A_PC, ha, hb, is_imm, imm);
        }
        host_flags(HOST_SUB, in->sub == ALU_TEST ? F_Z : F_C | F_Z);
        return;
    }
    {
        place_t p;
        int ha, hb = 0;
        const int kind_of_load = size == 8 ? L8 : L16;
        if (memory) {
            open_memory(in, kind_of_load, A_LR, &p);
            ha = A_LR;
            if (!is_imm) hb = value(in, &in->b, size, A_R12, false);
        } else if (in->b.kind == PM32_MEM) {
            hb = value(in, &in->b, size, A_LR, false);
            ha = value(in, &in->a, size, A_R12, false);
        } else {
            ha = value(in, &in->a, size, A_LR, false);
            if (!is_imm) hb = same ? ha : value(in, &in->b, size, A_R12, false);
        }
        if (!need) {
            operate(op, 0, A_LR, ha, hb, is_imm, imm);
            if (memory) close_memory(size, A_LR, &p); else put(&in->a, size, A_LR);
            return;
        }
        if (aux) {                                       /* both at bit 31 */
            if (ha == A_R12) { arm_mov(E, A_R0, ha); ha = A_R0; T.p = NOWHERE; }
            if (is_imm) arm_mov32(E, A_R12, imm << s); else arm_lsl(E, A_R12, hb, s);
            arm_lsl(E, A_LR, ha, s);
            operands(A_LR, A_R12);
            arm_dp_reg(E, op, 1, A_LR, A_LR, A_R12, SH_LSL, 0);
        } else {
            if (hb == A_LR) { arm_mov(E, A_R0, hb); hb = A_R0; T.p = NOWHERE; if (memory) { T.failed = true; return; } }
            arm_lsl(E, A_LR, ha, s);
            if (is_imm) operate(op, !logic, A_LR, A_LR, 0, true, imm << s);
            else arm_dp_reg(E, op, !logic, A_LR, A_LR, hb, SH_LSL, s);
            if (logic) cmp_imm(A_LR, 0);
        }
        if (memory) { arm_lsr(E, A_R12, A_LR, s); close_memory(size, A_R12, &p); }
        if (kept) keep(sense, A_LR, size, aux, false);
        host_flags(sense, FLAGS);
        if (!writes || memory) return;
        arm_lsr(E, A_LR, A_LR, s);
        put(&in->a, size, A_LR);
    }
}

static void inc_dec(const pm32_insn_t *in)
{
    const int size = in->a.width, s = 32 - size, op = in->sub ? DP_SUB : DP_ADD, sense = in->sub ? HOST_SUB : HOST_ADD;
    const unsigned need = T.need[T.i] & (F_ALL & ~F_C), ok = F_Z | F_S | F_O;
    const bool memory = in->a.kind == PM32_MEM;
    if (memory && !in_place()) { step(); return; }
    const bool kept = must_keep(ok, HOST_SUB, F_ALL & ~F_C), aux = kept && (need & F_A);
    place_t p;
    int h = 0;
    if (T.i == T.counter) { p = locate(in, true, true); h = A_R6; }
    else if (memory) { open_memory(in, size == 8 ? L8 : size == 16 ? L16 : L32, A_LR, &p); h = A_LR; }
    else if (size != 32) h = value(in, &in->a, size, A_LR, false);
    else h = R(in->a.reg);
    if (!need) {
        const int d = size == 32 ? h : A_LR;
        add_imm(d, h, in->sub ? -1 : 1);
        if (memory) close_memory(size, d, &p);
        else if (size != 32) put(&in->a, size, d);
        else moved(in->a.reg, in->sub ? -1 : 1);
        return;
    }
    int d = h;
    if (size != 32) { arm_lsl(E, A_LR, h, s); d = A_LR; }
    if (aux) { arm_mov32(E, A_R12, 1u << s); operands(d, A_R12); }
    arm_dp_imm(E, op, 1, d, d, 1u << s);
    if (memory) {
        if (size != 32) arm_lsr(E, A_R12, d, s);
        close_memory(size, size != 32 ? A_R12 : d, &p);
    }
    if (kept) keep(sense, d, size, aux, (T.need[T.i] & F_C) != 0);
    host_flags(HOST_SUB, ok);
    if (memory) return;
    if (size != 32) { arm_lsr(E, A_LR, A_LR, s); put(&in->a, size, A_LR); }
    else moved(in->a.reg, in->sub ? -1 : 1);
}

static void negate(const pm32_insn_t *in)
{
    const int size = in->a.width, s = 32 - size;
    const unsigned need = T.need[T.i];
    if (in->a.kind == PM32_MEM) { step(); return; }
    const bool kept = need && must_keep(FLAGS, HOST_SUB, F_ALL), aux = kept && (need & F_A);
    int h = value(in, &in->a, size, A_LR, false);
    if (!need) {
        const int d = size == 32 ? h : A_LR;
        arm_dp_imm(E, DP_RSB, 0, d, h, 0);
        put(&in->a, size, d);
        return;
    }
    if (size != 32) { arm_lsl(E, A_LR, h, s); h = A_LR; }
    if (aux) { arm_mov32(E, A_R12, 0); operands(A_R12, h); }
    arm_dp_imm(E, DP_RSB, 1, h, h, 0);
    if (kept) keep(HOST_SUB, h, size, aux, false);
    host_flags(HOST_SUB, FLAGS);
    if (size != 32) arm_lsr(E, A_LR, A_LR, s);
    put(&in->a, size, h);
}

static void shift(const pm32_insn_t *in)
{
    const int size = in->a.width, s = 32 - size;
    const bool by_imm = in->b.kind == PM32_IMM, memory = in->a.kind == PM32_MEM, wide = size == 32;
    const unsigned n = in->b.imm & 31u;
    if (by_imm && !n) { if (memory) step(); return; }
    if (in->sub == 2 || in->sub == 3) { step(); return; }
    const unsigned need = T.need[T.i] & (in->sub < 4 ? F_C | F_O : F_ALL);
    if (need && (!by_imm || (in->sub < 4 && (memory || !wide)))) { step(); return; }
    if (memory && !in_place()) { step(); return; }
    const int sh = in->sub == 4 ? SH_LSL : in->sub == 5 ? SH_LSR : SH_ASR;
    const bool rotates = in->sub < 4;
    const bool tested = need && !rotates && !(need & F_C) && in->sub != 4 && !(in->sub == 5 && n == 1u);        /* C is not wanted: V = 0 */
    const bool kept = need && !rotates && must_keep(tested ? FLAGS & ~F_C : F_C | F_Z | F_S, tested ? HOST_SUB : HOST_ADD, F_ALL);
    if (kept && (!wide || memory)) { step(); return; }
    place_t p;
    int h;
    if (memory) { open_memory(in, size == 8 ? L8 : size == 16 ? L16 : L32, A_LR, &p); h = A_LR; }
    else h = value(in, &in->a, size, A_LR, in->sub == 5);
    int d = wide && !memory ? h : A_LR;
    if (in->sub < 4) {                                  /* rotates */
        if (!wide) {
            if (size == 8) { zext(A_LR, h, 8); arm_dp_reg(E, DP_ORR, 0, A_LR, A_LR, A_LR, SH_LSL, 8); }
            else arm_uxth(E, A_LR, h);
            arm_dp_reg(E, DP_ORR, 0, A_LR, A_LR, A_LR, SH_LSL, 16);
            h = A_LR;
        }
        if (by_imm) {
            const unsigned k = in->sub ? n : 32u - n;
            arm_shift_imm(E, SH_ROR, d, h, (int)k);
            if (need) {                                 /* C is the top bit (ROL: the lowest one); V: is the next one another? */
                if (!in->sub) arm_shift_imm(E, SH_ROR, A_LR, d, 1);
                arm_lsr(E, A_LR, in->sub ? d : A_LR, 30);
                arm_dp_reg(E, DP_EOR, 0, A_LR, A_LR, A_LR, SH_LSR, 1);
                arm_ls_imm(E, LS_LDR, A_R12, A_SP, K_NZ);
                arm_bfi(E, A_R12, A_LR, 28, 2);
                arm_ls_imm(E, LS_STR, A_R12, A_SP, K_NZ);
                T.host = HOST_NONE;
            }
        } else {
            arm_dp_imm(E, DP_AND, 0, A_R12, R(CX), 31);
            if (!in->sub) arm_dp_imm(E, DP_RSB, 0, A_R12, A_R12, 32);
            arm_shift_reg(E, SH_ROR, d, h, A_R12);
        }
    } else if (!by_imm) {
        arm_dp_imm(E, DP_AND, 0, A_R12, R(CX), 31);
        if (in->sub == 7 && !wide) { sext(A_LR, h, size); h = A_LR; }
        arm_shift_reg(E, sh, d, h, A_R12);
    } else if (!need) {
        if (in->sub == 7 && !wide) { sext(A_LR, h, size); h = A_LR; }
        arm_shift_imm(E, sh, d, h, (int)n);
    } else {
        if (!wide && in->sub == 4) { arm_lsl(E, A_LR, h, s); h = A_LR; }
        else if (!wide && in->sub == 7) { sext(A_LR, h, size); h = A_LR; }
        if (tested) {
            arm_shift_imm(E, sh, d, h, (int)n);
            cmp_imm(d, 0);
            if (kept) keep(HOST_SUB, d, 32, false, false);
            host_flags(HOST_SUB, FLAGS & ~F_C);
        } else {
            arm_dp_reg(E, DP_ORR, 1, d, A_PC, h, sh, (int)n);
            if (kept) {
                mrs(A_R12);
                if (in->sub == 4) {                     /* V = C ^ N */
                    arm_dp_reg(E, DP_EOR, 0, A_LR, A_R12, A_R12, SH_LSL, 2);
                    arm_lsr(E, A_LR, A_LR, 31);
                    arm_bfi(E, A_R12, A_LR, 28, 1);
                } else if (in->sub == 5 && n == 1u) {   /* the sign it had */
                    arm_ubfx(E, A_LR, d, 30, 1);
                    arm_bfi(E, A_R12, A_LR, 28, 1);
                } else arm_dp_imm(E, DP_BIC, 0, A_R12, A_R12, 0x10000000u);
                arm_dp_imm(E, DP_ORR, 0, A_R12, A_R12, 2);
                arm_strd(E, A_R12, d, A_SP, K_NZ);
            }
            host_flags(HOST_ADD, F_C | F_Z | F_S);
        }
        if (!wide && in->sub == 4) arm_lsr(E, A_LR, A_LR, s);
    }
    if (memory) { close_memory(size, A_LR, &p); return; }
    if (!wide) { put(&in->a, size, A_LR); return; }
    const uint32_t max = in->sub == 5 && by_imm ? T.max[in->a.reg] >> n : UINT32_MAX;
    wrote(in->a.reg);
    T.max[in->a.reg] = max;
}

/* BT, BTS, BTR, BTC: only C changes */
static void bit(const pm32_insn_t *in)
{
    const bool by_imm = in->b.kind == PM32_IMM;
    const unsigned n = in->b.imm & 31u;
    if (in->a.width != 32 || (in->a.kind == PM32_MEM && (in->sub || !by_imm))) { step(); return; }
    const bool need = T.need[T.i] & F_C, kept = need && must_keep(F_C, HOST_ADD, F_C);
    const int a = value(in, &in->a, 32, A_LR, false);
    if (!need && !in->sub) return;
    if (by_imm) {
        if (need && n) arm_lsr(E, A_LR, a, (int)n);
        else if (need && a != A_LR) arm_mov(E, A_LR, a);
        if (in->sub) arm_dp_imm(E, in->sub == 1 ? DP_ORR : in->sub == 2 ? DP_BIC : DP_EOR, 0, a, a, 1u << n);
    } else {
        arm_dp_imm(E, DP_AND, 0, A_R12, R(in->b.reg), 31);
        arm_shift_reg(E, SH_ROR, A_LR, a, A_R12);       /* the bit is bit 0 */
        if (in->sub) {
            arm_dp_imm(E, in->sub == 1 ? DP_ORR : in->sub == 2 ? DP_BIC : DP_EOR, 0, a, A_LR, 1);
            arm_dp_imm(E, DP_RSB, 0, A_R12, A_R12, 32);
            arm_shift_reg(E, SH_ROR, a, a, A_R12);
        }
    }
    if (in->sub) wrote(in->a.reg);
    if (!need) return;
    if (kept) {
        arm_ls_imm(E, LS_LDR, A_R12, A_SP, K_NZ);
        arm_bfi(E, A_R12, A_LR, 29, 1);
        arm_ls_imm(E, LS_STR, A_R12, A_SP, K_NZ);
    }
    arm_dp_reg(E, DP_ORR, 1, A_LR, A_PC, A_LR, SH_LSR, 1);
    host_flags(HOST_ADD, F_C);
}

static void double_shift(const pm32_insn_t *in)
{
    if (T.need[T.i] || in->a.kind != PM32_REG || in->a.width != 32 || in->c.kind != PM32_IMM) { step(); return; }
    const int n = (int)(in->c.imm & 31u), a = R(in->a.reg), b = R(in->b.reg);
    if (!n) return;
    const bool left = in->op == PM32_SHLD;
    arm_shift_imm(E, left ? SH_LSL : SH_LSR, A_R12, a, n);
    arm_dp_reg(E, DP_ORR, 0, a, A_R12, b, left ? SH_LSR : SH_LSL, 32 - n);
    wrote(in->a.reg);
}

static void multiply(const pm32_insn_t *in)
{
    if (T.need[T.i] & (F_C | F_O)) { step(); return; }
    if (in->op == PM32_IMUL) {
        const int size = in->a.width;
        const int hb = value(in, &in->b, size, A_LR, false);
        int hc = R(in->a.reg);
        if (in->c.kind == PM32_IMM) hc = value(in, &in->c, size, A_R12, false);
        const int d = size == 32 ? R(in->a.reg) : A_LR;
        arm_mul(E, d, hb, hc);
        put(&in->a, size, d);
        return;
    }
    if (in->a.width != 32) { step(); return; }
    if (in->sub > 5) {
        x87_spill();
        arm_mov(E, A_R0, value(in, &in->a, 32, A_LR, false));
        step_by(in->sub == 6 ? H->div : H->idiv);
        return;
    }
    const int h = value(in, &in->a, 32, A_LR, false);
    arm_e32(E, (uint16_t)((in->sub == 4 ? 0xFBA0u : 0xFB80u) | (unsigned)R(AX)), (uint16_t)(R(AX) << 12 | R(DX) << 8 | h));
    wrote(AX);
    wrote(DX);
}

/* ---- moves ---- */
static void lea(const pm32_insn_t *in)
{
    const unsigned g = in->a.reg;
    unsigned base = in->ea.base, index = in->ea.index, scale = in->ea.scale;
    const int32_t d = (int32_t)in->ea.disp;
    const int h = R(g);
    if (index == PM32_NO_REG && base != PM32_NO_REG && scale) { index = base; base = PM32_NO_REG; }
    if (d && soft_tail(in, in->ea.disp)) {
        load_soft(A_R12, in);
        if (base != PM32_NO_REG) arm_dp_reg(E, DP_ADD, 0, A_R12, A_R12, R(base), SH_LSL, 0);
        if (index != PM32_NO_REG) arm_dp_reg(E, DP_ADD, 0, A_R12, A_R12, R(index), SH_LSL, (int)scale);
        arm_mov(E, h, A_R12);
        wrote(g);
        return;
    }
    if (index == PM32_NO_REG) {
        if (base == PM32_NO_REG) { constant(h, (uint32_t)d); wrote(g); T.max[g] = (uint32_t)d; T.is[g].known = true; T.is[g].value = (uint32_t)d; return; }
        add_imm(h, R(base), d);
        if (base == g) moved(g, d);
        else {
            wrote(g);
            if (T.room[base].where) {
                copy_room(g, base);
                moved(g, d);
            }
        }
        return;
    }
    if (base != PM32_NO_REG) arm_dp_reg(E, DP_ADD, 0, h, R(base), R(index), SH_LSL, (int)scale);
    else if (scale) arm_shift_imm(E, SH_LSL, h, R(index), (int)scale);
    else if (h != R(index)) arm_mov(E, h, R(index));
    add_imm(h, h, d);
    wrote(g);
}

static void move(const pm32_insn_t *in)
{
    const int size = in->a.width;
    if (in->a.kind == PM32_MEM) {
        if (in->b.kind == PM32_IMM) {
            const place_t p = locate_any(in, size == 8 ? S8 : size == 16 ? S16 : S32, true, false);
            const bool soft = size == 32 && soft_tail(in, in->b.imm);
            if (soft) load_soft(A_LR, in); else arm_mov32(E, A_LR, size == 32 ? in->b.imm : in->b.imm & 0xFFFFu);
            access(size == 8 ? S8 : size == 16 ? S16 : S32, A_LR, &p);
            return;
        }
        const int h = value(in, &in->b, size, A_LR, false);
        store(in, size, h);
        return;
    }
    const unsigned g = size == 8 ? in->a.reg & 3u : in->a.reg;
    if (size == 32) {
        if (in->b.kind == PM32_IMM) {
            const bool soft = soft_tail(in, in->b.imm);
            if (soft) load_soft(R(g), in); else constant(R(g), in->b.imm);
            wrote(g);
            if (!soft) { T.max[g] = in->b.imm; T.is[g].known = true; T.is[g].value = in->b.imm; }
        } else if (in->b.kind == PM32_MEM) {
            load(in, L32, R(g));
            wrote(g);
        } else if (in->b.reg != g) {
            arm_mov(E, R(g), R(in->b.reg));
            wrote(g);
            T.max[g] = T.max[in->b.reg];
            copy_room(g, in->b.reg);
            T.is[g] = T.is[in->b.reg];
        }
        return;
    }
    if (whole(&in->a, size)) {                          /* the upper bits are 0 */
        if (in->b.kind == PM32_MEM) load(in, size == 8 ? L8 : L16, R(g));
        else if (in->b.kind == PM32_IMM) constant(R(g), in->b.imm & (size == 8 ? 0xFFu : 0xFFFFu));
        else if (size == 8 && in->b.reg >= 4u) arm_ubfx(E, R(g), R(in->b.reg & 3u), 8, 8);
        else zext(R(g), R(in->b.reg), size);
        wrote(g);
        T.max[g] = size == 8 ? 0xFFu : 0xFFFFu;
        return;
    }
    if (in->b.kind == PM32_IMM && size == 8) {
        const unsigned up = in->a.reg & 4u ? 8 : 0;
        if ((in->b.imm & 0xFFu) == 0xFFu) arm_dp_imm(E, DP_ORR, 0, R(g), R(g), 0xFFu << up);
        else {
            arm_dp_imm(E, DP_BIC, 0, R(g), R(g), 0xFFu << up);
            if (in->b.imm & 0xFFu) arm_dp_imm(E, DP_ORR, 0, R(g), R(g), (in->b.imm & 0xFFu) << up);
        }
        wrote_part(g, up ? 0xFFFFu : 0xFFu);
        return;
    }
    put(&in->a, size, value(in, &in->b, size, A_LR, false));
}

static void extend(const pm32_insn_t *in)
{
    const int from = in->b.width, to = in->a.width;
    const bool sx = in->op == PM32_MOVSX;
    const unsigned g = in->a.reg;
    const int d = to == 32 ? R(g) : A_LR;
    if (in->b.kind == PM32_MEM) load(in, sx ? from == 8 ? L8S : L16S : from == 8 ? L8 : L16, d);
    else if (from == 8 && in->b.reg >= 4u) {
        if (sx) arm_sbfx(E, d, R(in->b.reg & 3u), 8, 8); else arm_ubfx(E, d, R(in->b.reg & 3u), 8, 8);
    } else if (sx) sext(d, R(in->b.reg), from);
    else zext(d, R(in->b.reg), from);
    if (to != 32) { put(&in->a, 16, d); return; }
    wrote(g);
    if (!sx) T.max[g] = from == 8 ? 0xFFu : 0xFFFFu;
}

/* ---- x87 ---- */
enum { VADD, VMUL, VSUB = 4, VSUBR, VDIV, VDIVR };
enum { VMOV, VABS, VNEG, FROM_INT, TO_INT, VCMP };
static void v3(int op, unsigned d, unsigned n, unsigned m)      /* s registers */
{
    if (op == VSUBR || op == VDIVR) { const unsigned t = n; n = m; m = t; --op; }
    const unsigned code = op == VADD || op == VSUB ? 0xEE30u : op == VMUL ? 0xEE20u : 0xEE80u;
    arm_e32(E, (uint16_t)(code | (d & 1u) << 6 | n >> 1), (uint16_t)(d >> 1 << 12 | 0xA00u | (n & 1u) << 7 | (op == VSUB ? 0x40u : 0) | (m & 1u) << 5 | m >> 1));
}
static void v2(unsigned op, unsigned d, unsigned m)
{
    static const uint16_t hw1[6] = { 0xEEB0, 0xEEB0, 0xEEB1, 0xEEB8, 0xEEBD, 0xEEB4 }, hw2[6] = { 0xA40, 0xAC0, 0xA40, 0xAC0, 0xA40, 0xA40 };
    arm_e32(E, (uint16_t)(hw1[op] | (d & 1u) << 6), (uint16_t)(d >> 1 << 12 | hw2[op] | (m & 1u) << 5 | m >> 1));
}
static void vmsr(int r) { arm_e32(E, 0xEEE1, (uint16_t)(r << 12 | 0xA10)); }

#define NOW (T.x87.now)
static unsigned st(unsigned i) { return (NOW.top + i) & 7u; }
static void x87_drop(unsigned p) { NOW.in[p] = 0; NOW.dirty &= (uint8_t)~(1u << p); }
/* One of s9 to s23 (from 1) for a value; those of the registers in keep
 * stay. r12 may be lost, with x87_check() lr and the flags. C keeps s16 to
 * s23 only; those that traces with paging call rarely save the others. */
static unsigned x87_free(unsigned keep)
{
    unsigned used = 0, kept = 0;
    for (;; x87_check()) {
        used = 0;
        for (unsigned p = 0; p < 8u; ++p) {
            used |= 1u << NOW.in[p];
            if (T.x87.unsure && (T.x87.sure.dirty >> p & 1u)) used |= 1u << T.x87.sure.in[p];
            if (keep >> p & 1u) kept |= 1u << NOW.in[p];
        }
        for (unsigned k = 15; k >= (paged ? 1u : 8u); --k) if (!(used >> k & 1u)) return k;
        if (!T.x87.unsure) break;
    }
    for (unsigned q = 0; q < 8u; ++q) {
        const unsigned k = NOW.in[q];
        if (kept >> k & 1u) continue;
        for (unsigned p = 0; p < 8u; ++p) {
            if (NOW.in[p] != k) continue;
            if (NOW.dirty >> p & 1u) x87_ls(true, k, p);
            x87_drop(p);
        }
        return k;
    }
    T.failed = true;
    return 15;
}
/* The s register that has register p of the x87. r12 may be lost. */
static unsigned x87_reg(unsigned p, unsigned keep)
{
    if (!NOW.in[p]) {
        const unsigned k = x87_free(keep);
        x87_ls(false, k, p);
        NOW.in[p] = (uint8_t)k;
    }
    return NOW.in[p] + 8u;
}
static void x87_set(unsigned p, unsigned k) { NOW.in[p] = (uint8_t)k; NOW.dirty |= (uint8_t)(1u << p); }
static void x87_pop(unsigned n)
{
    while (n--) {
#ifndef JIT16_EXACT             /* nothing reads what is above TOP */
        x87_drop(NOW.top);
#endif
        NOW.top = (uint8_t)st(1);
    }
}
static void x87_push(unsigned k)        /* what register k has */
{
    NOW.top = (uint8_t)st(7);
    x87_set(NOW.top, k);
}
static void x87_unsure(void)            /* before the state is another */
{
    if (T.x87.unsure) return;
    T.x87.unsure = true;
    T.x87.sure = NOW;
    T.x87.sure_i = (uint8_t)T.i;
}
static void x87_mode(void)
{
    const uint8_t mode = T.x87.rounding | (T.x87.precise ? 4u : 0u);
    if (T.x87.mode == mode) return;
    x87_check();
    T.x87.mode = mode;
    arm_mov32(E, A_LR, (T.x87.rounding & 1u) << 23 | (T.x87.rounding >> 1 & 1u) << 22);
    vmsr(A_LR);
}

/* The registers that instruction k reads or writes, a bit for each */
static unsigned x87_touches(unsigned k)
{
    const pm32_insn_t *const in = &rec.in[k];
    const unsigned op = in->sub & 7u, group = in->sub >> 3 & 7u, top = rec.x87[k] >> 16 & 7u;
    const unsigned st0 = 1u << top, pushed = 1u << ((top + 7u) & 7u), sti = 1u << ((top + in->a.reg) & 7u);
    if (in->sub == PM32_FPU_WAIT) return 0;
    if (in->a.kind == PM32_MEM) {
        if (!(op & 1u)) return st0;
        if (group == 0 || (group == 5 && op != 1u)) return pushed;
        return op == 1u && (group == 5 || group == 7) ? 0u : st0;
    }
    if (op == 1u) return group == 0 ? pushed | sti : group == 1 ? st0 | sti : group == 5 ? pushed : st0;
    return op == 7u && group == 4 ? 0u : st0 | sti;
}
/* Are they floats before instruction k, and after it? Another register may be
 * none: what a caller left there. A trace writes no bit of FPU_WIDE. */
static bool x87_floats(unsigned k)
{
    const uint32_t before = rec.x87[k], after = k + 1u < T.n ? rec.x87[k + 1u] : 0u;
    return before != UINT32_MAX && !((before | after) & x87_touches(k));
}
/* Is the state what the trace was recorded with? All registers that it uses are floats. */
static void enter_x87(void)
{
    uint32_t state = rec.x87[T.i];
    unsigned used = 0, k = T.i;
    for (unsigned n = T.n; n && (k < T.n || rec.next[T.n - 1u] == rec.head); --n, ++k) {
        if (k >= T.n) k = 0;
        if (rec.in[k].op != PM32_FPU) continue;
        if (!x87_floats(k)) break;
        used |= x87_touches(k);
    }
    flags_lost();
    arm_ls_imm(E, LS_LDR, A_R12, A_SP, K_FPU);
    arm_ls_imm(E, LS_LDR, A_LR, A_R12, FPU_WIDE);
    if (used != 0xFFu) {
        arm_dp_imm(E, DP_BIC, 0, A_LR, A_LR, ~used & 0xFFu);
        state &= ~(uint32_t)(~used & 0xFFu);
    }
    if (!arm_dp_imm(E, DP_SUB, 1, A_PC, A_LR, state)) {
        arm_mov32(E, A_R12, state);
        arm_dp_reg(E, DP_SUB, 1, A_PC, A_LR, A_R12, SH_LSL, 0);
    }
    again_if(C_NE);
    const bool by_c = T.x87.by_c;
    memset(&T.x87, 0, sizeof(T.x87));
    T.x87.by_c = by_c;
    T.x87.on = true;
    NOW.top = NOW.was_top = state >> 16 & 7u;
    T.x87.precise = state >> 8 & 0xFFu;
    T.x87.rounding = (uint8_t)(state >> 24);
    T.x87.mode = 0xFF;
    x87_mode();
}
/* An operand of more than 32 bits: may locate_long() have it? */
static bool long_here(bool store)
{
    return paged ? !slow_page(true) : part_of(rec.ea[T.i], store) != UNKNOWN;
}
/* May the host do it? As fast32_m33.S, and what is all in registers. */
static bool x87_here(const pm32_insn_t *in)
{
    const unsigned op = in->sub & 7u, group = in->sub >> 3 & 7u, i = in->a.reg;
    const bool last = T.i + 1u == T.n;
    if (!x87_floats(T.i)) return false;
    if (in->sub == PM32_FPU_WAIT) return true;
    if (in->a.kind == PM32_MEM) switch (op) {
        case 0: return true;
        case 1: return group == 0 || group == 2 || group == 3 || group == 7 || (group == 5 && !last);
        case 2: case 6: return true;
        case 3: return group == 0 || group == 2 || group == 3 || ((group == 5 || group == 7) && long_here(group == 7));
        case 4: return long_here(false);
        case 5: return (group == 0 || group == 2 || group == 3) && long_here(group != 0);
        default: return group == 0 || ((group == 5 || group == 7) && long_here(group == 7));
    }
    switch (op) {
    case 0: return true;
    case 1: return group < 2u || (group == 4 && i < 2u) || (group == 5 && (i == 0 || i == 6));
    case 2: return group == 5 && i == 1;
    case 4: return (group & 6u) != 2u;
    case 5: return group >= 2u && group <= 5u;
    case 6: return group == 3 ? i == 1 : group != 2;
    case 7: return group == 4 && i == 0;
    default: return false;
    }
}

/* A float in memory to an s register. r0 is lost, and lr. */
static void load_float(const pm32_insn_t *in, unsigned s)
{
    const unsigned sites = T.n_sites;
    T.for_float = true;
    load(in, L32, A_LR);
    T.for_float = false;
    if (E->pos >= 4u && sites == T.n_sites && T.p == ABSOLUTE && !((rec.ea[T.i] | code_host) & 3u)) {   /* LDR lr, [r0, #d] */
        uint16_t w[2];
        memcpy(w, T.code + E->pos - 4u, 4);
        const bool below = w[0] == 0xF850u && (w[1] & 0xFF00u) == 0xEC00u;
        const unsigned d = w[1] & (below ? 0xFFu : 0xFFFu);
        if ((below || (w[0] == 0xF8D0u && w[1] >> 12 == A_LR)) && d < 1024u && !(d & 3u)) {
            E->pos -= 4u;                               /* VLDR (which wants an aligned address) */
            arm_e32(E, (uint16_t)((below ? 0xED10u : 0xED90u) | (s & 1u) << 6), (uint16_t)(s >> 1 << 12 | 0xA00u | d / 4u));
            return;
        }
    }
    to_s(s, A_LR);
}
/* r0 = the host's address of an operand that has more than 32 bits */
static void locate_long(const pm32_insn_t *in, unsigned size, bool store)
{
    T.check_look = true;                                /* (by a helper, often) */
    const place_t p = paged ? locate_page(in, size, store, false) : locate(in, store, true);
    T.check_look = false;
    if (p.how == AT_HOST) {
        if (p.reg == A_R0 && !p.off) return;
        add_imm(A_R0, p.reg, p.off);
    } else if (p.how == AT_TABLE) arm_dp_reg(E, DP_ADD, 0, A_R0, p.reg, p.index, SH_LSL, p.shift);
    else if (p.how == AT_CHECKED) arm_dp_reg(E, DP_ADD, 0, A_R0, A_R11, p.reg, SH_LSL, 0);
    else T.failed = true;
    T.p = NOWHERE;
}
/* What is no float: the interpreter does it. r12 and lr are lost. */
static void load_long(const pm32_insn_t *in, bool real80, unsigned s)
{
    locate_long(in, real80 ? 10 : 8, false);
    call_out(real80 ? H->fld80 : H->fld64, true);
    again_if(C_NE);
    to_s(s, A_R12);
}
static void from_lr(unsigned s) { to_s(s, A_LR); v2(FROM_INT, s, s); }
/* A float has all bits of the integer in lr, or the interpreter does it. r12 is lost. */
static void float_has_it(void)
{
    flags_lost();
    arm_dp_imm(E, DP_ADD, 0, A_R12, A_LR, 0x1000000u);
    cmp_imm(A_R12, 0x2000000u);
    again_if(C_CS);
}
static void load_int(const pm32_insn_t *in, int kind, unsigned s)
{
    load(in, kind, A_LR);
    if (kind == L32) float_has_it();
    from_lr(s);
}
/* ST(to) = ST0 op a value in s register b; its registers of the x87 are in
 * keep. What is no exact single, and more than inexact, goes to C. */
static void x87_arith(int op, unsigned to, unsigned b, unsigned keep, unsigned pops)
{
    const unsigned a = x87_reg(st(0), keep), k = x87_free(keep | 1u << st(0));
    x87_unsure();
    v3(op, k + 8u, a, b);
    x87_set(to, k);
    x87_pop(pops);
}
static void x87_compare(unsigned b, unsigned keep, unsigned pops)
{
    const unsigned a = x87_reg(st(0), keep);
    flags_lost();
    v2(VCMP, a, b);
    call_out(H->compared, true);
    x87_pop(pops);
}
/* C does it (x87_trace.inl), without a way through the interpreter. False:
 * that has to do it. All of the state is in struct FPU before and after. */
static bool x87_by_c(const pm32_insn_t *in)
{
    const unsigned op = in->sub & 7u, group = in->sub >> 3 & 7u, i = in->a.reg;
    const bool memory = in->a.kind == PM32_MEM, stores = memory && (op == 1 || op == 3 || op == 5) && group;
    uint32_t a, code = op | group << 3 | (memory ? 0x200u : (uint32_t)i << 6);
    if (in->sub == PM32_FPU_WAIT || (!memory && (op == 7 || op == 3))) return false;
    if (memory) {
        if (stores ? op == 7 || (group != 2 && group != 3) || !(paged ? !slow_page(true) : part_of(rec.ea[T.i], true) != UNKNOWN)
                   : (op & 3u) == 3u && group) return false;
        if (!stores && (op == 4 || op == 5) && !long_here(false) &&
            !(paged && constant_address(in, &a) && plain_at(a, 8, false))) return false;
    } else if (op == 1 ? !(group < 2 || (group == 4 && i < 2) || (group == 5 && i < 7)) : op == 2 ? group != 5 || i != 1 :
               op == 4 ? (group & 6u) == 2 : op == 5 ? group < 2 || group > 5 : op == 6 && (group == 2 || (group == 3 && i != 1))) return false;
    x87_spill();
    if (memory) {
        if (stores || op == 4 || op == 5) {
            T.check_look = true;
            const place_t p = paged ? locate_page(in, op == 5 || op == 4 ? 8 : 4, stores, stores) : locate(in, stores, true);
            T.check_look = false;
            if (p.how == AT_HOST) { if (p.reg != A_R0 || p.off) add_imm(A_R0, p.reg, p.off); }
            else if (p.how == AT_TABLE) arm_dp_reg(E, DP_ADD, 0, A_R0, p.reg, p.index, SH_LSL, p.shift);
            else if (p.how == AT_CHECKED) arm_dp_reg(E, DP_ADD, 0, A_R0, A_R11, p.reg, SH_LSL, 0);
            else { T.failed = true; return true; }
            if (stores) to_s(0, A_R0);
            else {
                arm_ls_imm(E, LS_LDR, A_LR, A_R0, 0);
                arm_ls_imm(E, LS_LDR, A_R12, A_R0, 4);
                to_s(0, A_LR);
                to_s(1, A_R12);
            }
        } else {
            load(in, op >= 6 ? L16S : L32, A_LR);
            to_s(0, A_LR);
        }
        T.p = NOWHERE;
    }
    arm_mov32(E, A_R12, code);
    step_by(H->x87);
    T.x87.on = false;
    T.x87.by_c = true;
    return true;
}
/* FNSTSW AX, where C has the state */
static void x87_status(void)
{
    x87_spill();
    arm_ls_imm(E, LS_LDR, A_R12, A_SP, K_FPU);
    arm_ls_imm(E, LS_LDRH, A_LR, A_R12, FPU_SW);
    arm_ls_imm(E, LS_LDRB, A_R12, A_R12, FPU_TOP);
    arm_bfi(E, A_LR, A_R12, 11, 3);
    arm_bfi(E, R(AX), A_LR, 0, 16);
    wrote_part(AX, 0xFFFFu);
    T.x87.on = false;
}
static void x87(const pm32_insn_t *in)
{
    const unsigned op = in->sub & 7u, group = in->sub >> 3 & 7u, i = in->a.reg;
    const uint32_t state = rec.x87[T.i];
    if (T.x87.on && (state & ~0xFFu) != ((uint32_t)T.x87.precise << 8 | (uint32_t)NOW.top << 16 | (uint32_t)T.x87.rounding << 24)) {
        T.failed = true;        /* (never) */
        return;
    }
    if (!x87_here(in)) {
        if (T.x87.by_c && in->sub == (7 | 4 << 3) && in->a.kind == PM32_REG && !in->a.reg) { x87_status(); return; }
        if (T.x87.by_c && in->sub == PM32_FPU_WAIT) return;
        if (x87_by_c(in)) return;
        step();
        T.x87.on = false;
        return;
    }
    if (!T.x87.on) enter_x87();
    T.x87.pops = 0;
    if (in->sub == PM32_FPU_WAIT) return;
    if (in->a.kind == PM32_MEM) {
        if (paged && slow_page(false)) x87_check();          /* (some devices do more at a read) */
        if (!(op & 1u)) {
            const bool compares = (group & 6u) == 2u;
            if (!compares) x87_mode();
            if (op == 0) load_float(in, 0);
            else if (op == 4) load_long(in, false, 0);
            else load_int(in, op == 2 ? L32 : L16S, 0);
            if (compares) x87_compare(0, 0, group & 1u);
            else x87_arith((int)group, st(0), 0, 0, 0);
        } else if (group == 0) {                        /* FLD, FILD */
            const unsigned k = x87_free(0);
            if (op == 1) load_float(in, k + 8u);
            else if (op == 5) load_long(in, false, k + 8u);
            else load_int(in, op == 3 ? L32 : L16S, k + 8u);
            x87_push(k);
        } else if (group == 5 && op != 1) {             /* FLD, 80 bits; FILD, 64 bits */
            const unsigned k = x87_free(0);
            if (op == 3) load_long(in, true, k + 8u);
            else {
                locate_long(in, 8, false);
                arm_ls_imm(E, LS_LDR, A_LR, A_R0, 0);
                arm_ls_imm(E, LS_LDR, A_R12, A_R0, 4);
                flags_lost();
                arm_dp_reg(E, DP_SUB, 1, A_PC, A_R12, A_LR, SH_ASR, 31);
                again_if(C_NE);
                float_has_it();
                from_lr(k + 8u);
            }
            x87_push(k);
        } else if (op == 7) {                           /* FISTP, 64 bits */
            x87_mode();
            if (T.x87.precise) x87_check();
            const unsigned s = x87_reg(st(0), 0);
            locate_long(in, 8, true);
            T.x87.to_int = T.x87.precise;
            x87_unsure();
            v2(TO_INT, 0, s);
            x87_check();
            from_s(A_LR, 0);
            arm_ls_imm(E, LS_STR, A_LR, A_R0, 0);
            arm_shift_imm(E, SH_ASR, A_LR, A_LR, 31);
            arm_ls_imm(E, LS_STR, A_LR, A_R0, 4);
            x87_pop(1);
        } else if (op == 5 || (op == 3 && group == 7)) {        /* FST, FSTP, 64 bits; FSTP, 80 bits */
            const unsigned s = x87_reg(st(0), 0);
            x87_check();
            locate_long(in, op == 5 ? 8 : 10, true);
            from_s(A_R12, s);
            call_out(op == 5 ? H->fst64 : H->fst80, true);
            again_if(C_NE);
            x87_pop(group & 1u);
        } else if (group == 5) {                        /* FLDCW: only the value it had */
            const uint32_t cw = rec.cw[T.i + 1u];
            x87_check();
            load(in, L16, A_LR);
            flags_lost();
            arm_mov32(E, A_R12, cw);
            arm_dp_reg(E, DP_SUB, 1, A_PC, A_LR, A_R12, SH_LSL, 0);
            again_if(C_NE);
            T.x87.precise = cw >> 8 & 3u;
            T.x87.rounding = cw >> 10 & 3u;
            arm_ls_imm(E, LS_LDR, A_R12, A_SP, K_FPU);
            arm_ls_imm(E, LS_STRH, A_LR, A_R12, FPU_CW);
            arm_mov32(E, A_LR, (T.x87.rounding & 1u) << 23 | (T.x87.rounding >> 1 & 1u) << 22 | (T.x87.precise ? 0u : FPU_INEXACT));
            arm_ls_imm(E, LS_STR, A_LR, A_R12, FPU_MODE);
            arm_mov32(E, A_LR, T.x87.precise);
            arm_ls_imm(E, LS_STRB, A_LR, A_R12, FPU_WIDE + 1);
            arm_mov32(E, A_LR, T.x87.rounding);
            arm_ls_imm(E, LS_STRB, A_LR, A_R12, FPU_TOP + 1);
        } else if (group == 7) {                        /* FNSTCW */
            x87_check();
            arm_ls_imm(E, LS_LDR, A_LR, A_SP, K_FPU);
            arm_ls_imm(E, LS_LDRH, A_LR, A_LR, FPU_CW);
            store(in, 16, A_LR);
        } else {                                        /* FST, FIST */
            if (op == 3) x87_mode();
            if (op == 3 && T.x87.precise) x87_check();
            const unsigned s = x87_reg(st(0), 0);
            if (op == 3) { T.x87.to_int = T.x87.precise; x87_unsure(); v2(TO_INT, 0, s); }
            x87_check();
            from_s(A_LR, op == 3 ? 0u : s);
            T.x87.pops = group & 1u;
            store(in, 32, A_LR);
            T.x87.pops = 0;
            x87_pop(group & 1u);
        }
        return;
    }
    const unsigned p = st(i), bit = 1u << p;
    switch (op) {
    case 0: case 4: case 6: {
        const bool compares = group == 2 || group == 3;
        if (!compares) x87_mode();
        const unsigned s = x87_reg(p, 1u << st(0));
        if (compares) x87_compare(s, bit, op == 6 ? 2u : group & 1u);
        else x87_arith((int)group, op ? p : st(0), s, bit, op == 6);
        break;
    }
    case 2: x87_compare(x87_reg(p, 1u << st(0)), bit, 2); break;
    case 1:
        if (group == 0) x87_push(x87_reg(p, 0) - 8u);
        else if (group == 1) {
            const unsigned a = x87_reg(p, 1u << st(0)) - 8u, b = x87_reg(st(0), bit) - 8u;
            x87_set(p, b);
            x87_set(st(0), a);
        } else if (group == 4) {
            const unsigned s = x87_reg(st(0), 0), k = x87_free(1u << st(0));
            v2(i ? VABS : VNEG, k + 8u, s);
            x87_set(st(0), k);
        } else {
            const unsigned k = x87_free(0), s = k + 8u;
            if (i) { arm_mov32(E, A_LR, 0); to_s(s, A_LR); }
            else arm_e32(E, (uint16_t)(0xEEB7u | (s & 1u) << 6), (uint16_t)(s >> 1 << 12 | 0xA00u));   /* 1.0 */
            x87_push(k);
        }
        break;
    case 5:
        if (group > 3u) { x87_compare(x87_reg(p, 1u << st(0)), bit, group & 1u); break; }
        if (i) x87_set(p, x87_reg(st(0), 0) - 8u);
        x87_pop(group & 1u);
        break;
    default:                                            /* FNSTSW AX */
        x87_check();
        arm_ls_imm(E, LS_LDR, A_R12, A_SP, K_FPU);
        arm_ls_imm(E, LS_LDRH, A_LR, A_R12, FPU_SW);
        arm_mov32(E, A_R12, NOW.top);
        arm_bfi(E, A_LR, A_R12, 11, 3);
        arm_bfi(E, R(AX), A_LR, 0, 16);
        wrote_part(AX, 0xFFFFu);
        break;
    }
}

/* ---- the stack ---- */
/* A stack segment with SP is as one with ESP as long as ESP is within it. */
#define SP_FAR 0x200
static void sure(void)
{
    if (!stack_narrow || (T.sp_sure && T.sp_went > -(SP_FAR - 64) && T.sp_went < SP_FAR - 64)) return;
    flags_lost();
    T.p = NOWHERE;
    arm_dp_imm(E, DP_SUB, 0, A_R0, R(SP), SP_FAR);
    cmp_imm(A_R0, 0x10000u - 2u * SP_FAR);
    again_if(C_CS);
    T.sp_sure = true;
    T.sp_went = 0;
}
/* Is ESP (EBP) + d there, a linear address with stack_base in d? */
static bool stack_known(unsigned g, int32_t d, bool store)
{
    const uint32_t at = rec.sp[T.i] - stack_base + (uint32_t)d;
    unsigned where = part_of(at, store);
    if (where) wanted(g, d, 0, where);
    if (known(g, d, store)) return true;
    if (!where) return false;
    bool stores = false;
    if (g == SP) used_again(g, &stores);
    if (stores && where == EXTENDED && in_window(at)) where = WINDOW;
    check(g, d, where);
    return true;
}
static place_t on_stack(unsigned g, bool ok)
{
    if (!stack_base) return (place_t){ ok ? AT_CHECKED : AT_LINEAR, (uint8_t)R(g), 0, 0, 0 };
    if (ok) { const int32_t off = point(g, (int32_t)stack_base, false); return (place_t){ AT_HOST, A_R0, 0, 0, off }; }
    T.p = NOWHERE;
    add_imm(A_R0, R(g), (int32_t)stack_base);
    return (place_t){ AT_LINEAR, A_R0, 0, 0, 0 };
}
/* Does this instruction look where its page of the stack is, each time? */
static bool slow_here(void) { return paged && (rec.slow_stack[T.i] || is_mixed(rec.in[T.i].ip)); }
/* ESP + d with paging, for a load or store of h */
static void access_stack(int kind, int h, int32_t d)
{
    if (slow_here()) {
        T.p = NOWHERE;
        add_imm(A_R0, R(SP), d);
        access_slow(kind, h, A_R0);
        return;
    }
    int reg;
    T.lr_stays = kind == S32 && h == A_LR;
    const int32_t off = point_page(SP, d, false, &reg);
    T.lr_stays = false;
    encode(kind, h, &(place_t){ AT_HOST, (uint8_t)reg, 0, 0, off, 0 });
}
static void push(int h)
{
    if (paged) {                        /* (first the access: it may not happen) */
        access_stack(S32, h, -4);
        add_imm(R(SP), R(SP), -4);
        moved(SP, -4);
        return;
    }
    const bool ok = stack_known(SP, (int32_t)stack_base - 4, true);
    add_imm(R(SP), R(SP), -4);
    moved(SP, -4);
    const place_t p = on_stack(SP, ok);
    access(S32, h, &p);
}
static void pop(int h, uint32_t more)
{
    if (paged) access_stack(L32, h, 0);
    else {
        const bool ok = stack_known(SP, (int32_t)stack_base, false);
        const place_t p = on_stack(SP, ok);
        access(L32, h, &p);
    }
    if (h == A_R0) T.p = NOWHERE;
    add_imm(R(SP), R(SP), (int32_t)(4u + more));
    moved(SP, (int32_t)(4u + more));
}

/* The EIP in r0 must be the recorded one */
static void expect(uint32_t ip, unsigned kind)
{
    arm_mov32(E, A_R12, ip);
    arm_dp_reg(E, DP_SUB, 1, A_PC, A_R0, A_R12, SH_LSL, 0);
    leave_if(C_NE, kind, rec.in[T.i].ip);
}

static void translate_insn(const pm32_insn_t *in)
{
    T.hostin = T.host;
    T.hostin_ok = T.host_ok;
    if (T.i > T.quiet_to) T.quiet_to = T.i;
    if (in->op != PM32_JCC && in->op != PM32_SETCC && !FLAGS_STAY) T.host = HOST_NONE;
    const uint32_t fall = in->ip + in->len;
    const bool last = T.i + 1u == T.n;
    if (in->op != PM32_FPU) x87_check();
    switch (in->op) {
    case PM32_NOP: break;
    case PM32_ALU: alu(in); break;
    case PM32_INCDEC: inc_dec(in); break;
    case PM32_NEG: negate(in); break;
    case PM32_SHIFT: shift(in); break;
    case PM32_SHLD: case PM32_SHRD: double_shift(in); break;
    case PM32_BIT: bit(in); break;
    case PM32_IMUL: case PM32_MULDIV: multiply(in); break;
    case PM32_MOV: move(in); break;
    case PM32_MOVZX: case PM32_MOVSX: extend(in); break;
    case PM32_LEA: lea(in); break;
    case PM32_NOT: {
        const int size = in->a.width;
        if (in->a.kind == PM32_MEM) { step(); break; }
        const int h = value(in, &in->a, size, A_LR, false), d = size == 32 ? h : A_LR;
        arm_dp_reg(E, DP_ORN, 0, d, A_PC, h, SH_LSL, 0);
        put(&in->a, size, d);
        break;
    }
    case PM32_IO:
        if (in->a.kind != PM32_REG || (in->width != 8 && (in->width != 16 || !in->sub))) step();
        else {
            x87_spill();
            arm_uxth(E, A_R0, R(DX));
            step_by(!in->sub ? H->in8 : in->width == 8 ? H->out8 : H->out16);
        }
        break;
    case PM32_XCHG: {
        if (in->a.kind == PM32_MEM || in->b.kind == PM32_MEM || in->a.width != 32) { step(); break; }
        const unsigned a = in->a.reg, b = in->b.reg;
        if (a == b) break;
        arm_mov(E, A_R12, R(a));
        arm_mov(E, R(a), R(b));
        arm_mov(E, R(b), A_R12);
        const uint32_t max = T.max[a];
        T.fixed &= (uint8_t)~(1u << a | 1u << b);
        T.is[a].known = T.is[b].known = false;
        const room_t room = T.room[a];
        const uint8_t word = T.word_in[a], looked = T.looked[a];
        T.max[a] = T.max[b]; copy_room(a, b);
        T.max[b] = max; T.room[b] = room; T.word_in[b] = word; T.looked[b] = looked;
        if (T.p == a || T.p == b || T.p == WORD_OF + a || T.p == WORD_OF + b) T.p = NOWHERE;
        if (T.q == a || T.q == b) T.q = NOWHERE;
        break;
    }
    case PM32_CBW:
        if (in->width != 32) { step(); break; }
        sext(R(AX), R(AX), 16);
        wrote(AX);
        break;
    case PM32_CWD:
        if (in->width != 32) { step(); break; }
        arm_shift_imm(E, SH_ASR, R(DX), R(AX), 31);
        wrote(DX);
        break;
    case PM32_SETCC: {
        const int cond = condition(in->sub);
        arm_e16(E, (uint16_t)(0xBF00u | (unsigned)cond << 4 | (cond & 1 ? 4u : 0xCu)));     /* ITE */
        arm_dp_imm(E, DP_ORR, 0, A_LR, A_PC, 1);
        arm_dp_imm(E, DP_ORR, 0, A_LR, A_PC, 0);
        if (in->a.kind == PM32_MEM) { store(in, 8, A_LR); T.host = HOST_NONE; }
        else if (whole(&in->a, 8)) { arm_mov(E, R(in->a.reg), A_LR); wrote(in->a.reg); T.max[in->a.reg] = 1; }
        else put(&in->a, 8, A_LR);
        break;
    }
    case PM32_PUSH: {
        int h;
        if (paged && rec.slow[T.i]) { step(); break; }  /* (a device is read, and the trace may end by the stack) */
        sure();
        if (in->a.kind == PM32_REG && in->a.reg == SP) { arm_mov(E, A_LR, R(SP)); h = A_LR; }
        else h = value(in, &in->a, 32, A_LR, false);
        push(h);
        break;
    }
    case PM32_POP:
        if (in->a.kind != PM32_REG || in->a.reg == SP) { step(); break; }
        sure();
        pop(R(in->a.reg), 0);
        wrote(in->a.reg);
        break;
    case PM32_LEAVE: {
        if (stack_narrow) { step(); break; }
        const bool ok = !paged && stack_known(BP, (int32_t)stack_base, false), slow = slow_here();
        place_t p = { 0 };
        if (slow) {
            T.p = NOWHERE;
            arm_mov(E, A_R0, R(BP));
            access_slow(L32, A_LR, A_R0);
        } else if (paged) {
            int reg;
            const int32_t off = point_page(BP, 0, false, &reg);
            p = (place_t){ AT_HOST, (uint8_t)reg, 0, 0, off, 0 };
        } else p = on_stack(BP, ok);
        if (!slow) access(L32, A_LR, &p);
        add_imm(R(SP), R(BP), 4);
        wrote(SP);
        if (T.room[BP].where) { copy_room(SP, BP); moved(SP, 4); }
        arm_mov(E, R(BP), A_LR);
        wrote(BP);
        break;
    }
    case PM32_STACK: {                                  /* PUSHAD, POPAD */
        const bool all = in->sub == 0x60;
        const int32_t low = all ? -32 : 0;
        const unsigned where = paged ? slow_here() ? UNKNOWN : PAGE : part_of(rec.sp[T.i] + (uint32_t)low, all);
        if ((!all && in->sub != 0x61) || !where) { step(); break; }     /* (ENTER) */
        sure();
        const int32_t d = low + (int32_t)stack_base;
        int by = A_R0;
        if (paged) {
            if (page_known(SP, d) && !page_known(SP, d + 28)) T.room[SP].where = UNKNOWN;
            point_page(SP, d, true, &by);
        } else {
            if (!known(SP, d, all) || !known(SP, d + 28, all)) check(SP, d, where);
            point(SP, d, true);
        }
        for (unsigned g = 0; g < 8; ++g)
            if (all || g != SP) encode(all ? S32 : L32, R(g), &(place_t){ AT_HOST, (uint8_t)by, 0, 0, 4 * (int32_t)(7u - g) });
        if (!all) for (unsigned g = 0; g < 8; ++g) if (g != SP) wrote(g);
        const bool high = !all && stack_narrow;         /* the high half of ESP comes from there */
        if (high) encode(L32, A_LR, &(place_t){ AT_HOST, A_R0, 0, 0, 12 });
        add_imm(R(SP), R(SP), all ? -32 : 32);
        moved(SP, all ? -32 : 32);
        if (high) {
            arm_bfi(E, A_LR, R(SP), 0, 16);
            arm_mov(E, R(SP), A_LR);
            wrote(SP);
        }
        break;
    }
    case PM32_CALL:
        sure();
        arm_mov32(E, A_LR, fall);
        push(A_LR);
        break;
    case PM32_CALL_IND: {
        if (paged && rec.slow[T.i]) { T.failed = true; break; }
        sure();
        const int h = value(in, &in->a, 32, A_LR, false);
        arm_mov(E, A_R0, h);
        T.p = NOWHERE;
        expect(rec.next[T.i], TO_AGAIN);
        arm_mov32(E, A_LR, fall);
        push(A_LR);
        break;
    }
    case PM32_JMP: break;
    case PM32_JMP_IND: {
        const int h = value(in, &in->a, 32, A_LR, false);
        arm_mov(E, A_R0, h);
        x87_spill();
        call_out(H->go, false);
        T.left = true;
        break;
    }
    case PM32_RET:
        sure();
        pop(A_R0, in->a.imm);
        if (last && rec.next[T.i] != rec.head) {
            x87_spill();
            call_out(H->go, false);
            T.left = true;
        } else expect(rec.next[T.i], TO_R0);
        break;
    case PM32_JCC: {
        if (in->target == fall) break;
        const bool taken = rec.next[T.i] == in->target;
        const int cond = condition(in->sub);
        leave_if(taken ? cond ^ 1 : cond, TO_LINK, taken ? fall : in->target);
        break;
    }
    case PM32_LOOP: {
        arm_dp_imm(E, DP_SUB, 1, R(CX), R(CX), 1);
        moved(CX, -1);
        if (in->target == fall) break;
        const bool taken = rec.next[T.i] == in->target;
        leave_if(taken ? C_EQ : C_NE, TO_LINK, taken ? fall : in->target);
        break;
    }
    case PM32_CLD:                                      /* (leaves_flags(): not by the interpreter) */
        arm_ls_imm(E, LS_LDR, A_R12, A_SP, K_CPU);
        arm_ls_imm(E, LS_LDR, A_LR, A_R12, (uint32_t)offsetof(CPU, flags));
        arm_dp_imm(E, DP_BIC, 0, A_LR, A_LR, 0x400u);
        arm_ls_imm(E, LS_STR, A_LR, A_R12, (uint32_t)offsetof(CPU, flags));
        break;
    case PM32_FPU: x87(in); break;
    case PM32_STRING:                   /* REP MOVS and STOS, bytes or doublewords: f32p_moves() */
        if (paged && in->rep == 0xF3 && in->segment == PM32_NO_REG && in->addr_width == 32 && in->width != 16 &&
            ((in->sub & ~1u) == 0xA4 || (in->sub & ~1u) == 0xAA)) {
            x87_spill();
            arm_mov32(E, A_R0, (in->width == 32 ? 2u : 0u) | ((in->sub & ~1u) == 0xAA ? 4u : 0u));
            step_by(H->moves);
        } else step();
        break;
    default: step(); break;
    }
}

/* flags read after each instruction, backwards along the path */
static void live_flags(void)
{
    const uint32_t end = rec.next[T.n - 1u];
    const bool loop = end == rec.head;
    unsigned live = loop ? 0 : flags_read_at(end, 2);
    T.end_need = (uint8_t)live;
    for (unsigned pass = 0; pass < 2u; ++pass) {
        const unsigned first = live;
        for (unsigned i = T.n; i--;) {
            const pm32_insn_t *const in = &rec.in[i];
            const uint32_t fall = in->ip + in->len;
            unsigned d, u;
            insn_flags(in, &d, &u);
            if (!pass) {
                T.exit_need[i] = 0;
                if (in->op == PM32_JCC || in->op == PM32_LOOP)
                    T.exit_need[i] = (uint8_t)flags_read_at(rec.next[i] == in->target ? fall : in->target, 2);
                else if (in->op == PM32_RET || in->op == PM32_CALL_IND || in->op == PM32_JMP_IND)
                    T.exit_need[i] = F_END;
            }
            live |= T.exit_need[i];
            T.need[i] = (uint8_t)live;
            live = (live & ~d) | u;
        }
        if (loop) T.end_need = (uint8_t)live;
        if (!loop || first == live) break;
    }
}

/* A flat loop with one RAM write, no helpers and no bounds checks in the
 * body can borrow r6 after the entry checks. Store through on every turn:
 * even a load that aliases the counter must see the latest value. */
static unsigned loop_counter(void)
{
    unsigned at = T.n;
    for (unsigned i = 0; i < T.n; ++i) {
        const pm32_insn_t *const in = &rec.in[i];
        switch (in->op) {
        case PM32_INCDEC:
            if (in->a.kind != PM32_MEM) break;
            if (at != T.n || in->a.width != 32 || in->ea.base != PM32_NO_REG ||
                in->ea.index != PM32_NO_REG || in->ea.scale || soft_tail(in, in->ea.disp) ||
                !part_of(in->ea.disp, true)) return T.n;
            at = i;
            break;
        case PM32_MOV:
            if (in->a.kind == PM32_MEM && (in->b.kind != PM32_REG || !in_video(rec.ea[i]))) return T.n;
            break;
        case PM32_ALU: case PM32_SHIFT: case PM32_SHLD: case PM32_SHRD:
            if (in->a.kind == PM32_MEM) return T.n;
            break;
        case PM32_MOVZX: case PM32_MOVSX: case PM32_LEA: case PM32_NOP:
        case PM32_JCC: case PM32_JMP: case PM32_LOOP: break;
        default: return T.n;
        }
    }
    return at;
}

/* Narrow branches stay within the trace. compact() expects an EIP after a
 * wide unconditional branch to a trace, even one back to our own header. */
static void loop_branch(uint32_t target, int cond)
{
    const uint32_t back = E->pos + 4u - target;
    const uint32_t mask = cond == C_AL ? 0x7FFu : 0xFFu;
    if (back <= mask + 1u) {
        const uint32_t op = cond == C_AL ? 0xE000u : 0xD000u | (unsigned)cond << 8;
        arm_e16(E, (uint16_t)(op | ((0u - back) >> 1 & mask)));
    } else {
        const uint32_t at = arm_branch_slot(E);
        if (!arm_patch_branch(E, at, target, cond)) T.failed = true;
        if (cond == C_AL) word(rec.head);
    }
}

/* All of it, from the start. before: registers whose addresses are checked
 * before the loop, down[] and up[] beyond what it wants */
static void translate(unsigned before, const int32_t *down, const int32_t *up)
{
    const uint32_t end = rec.next[T.n - 1u];
    const uint8_t low = T.low;
    memset(&T.host, 0, __builtin_offsetof(__typeof__(T), call) - __builtin_offsetof(__typeof__(T), host));
    T.failed = T.left = T.again = false;
    memset(&T.x87, 0, sizeof(T.x87));
    T.n_outs = 0;
    T.lo_at = UINT32_MAX;
    T.e = (arm_emit_t){ .buf = T.code, .cap = sizeof(T.code) };
    T.i = 0;
    T.held = 0;
    forget_registers();
    /* SUBS.W r8, #n; IT MI; BLMI f32j_refill */
    arm_e32(E, 0xF1B8, (uint16_t)(0x0800u | T.n));
    arm_e16(E, 0xBF48);
    call_out(H->refill, true);
    for (unsigned g = 0; g < 8u; ++g)
        if (before >> g & 1u) {
            if (paged) { look_before(g, down[g], up[g], low >> g & 1u); continue; }
            check_before(g, down[g], up[g], low >> g & 1u);
            T.open |= T.want[g].where == VIDEO;
        }
    if (T.open) {
        load_video_base();
        cmp_imm(A_R0, 0);
        miss_if(C_EQ);
    }
    T.held = T.no_holds ? 0 : T.n_holds;
    for (unsigned pass = 0; pass < 2u; ++pass)          /* (the base is in r0) */
        for (unsigned k = 0; k < T.held; ++k) {
            if (T.hold[k].lost || (T.hold[k].kind == HOLD_VIDEO) == pass) continue;
            if (!pass && !T.open) T.failed = true;      /* (never) */
            if (pass) {
                arm_mov32(E, A_R0, code_host + T.hold[k].what);
                arm_ls_imm(E, LS_LDR, A_R0, A_R0, 0);
            }
            to_s(24u + k, A_R0);
        }
    const unsigned entry_exits = T.n_exits;
    T.counter_lost = false;
    if (T.counter < T.n) {
        arm_mov32(E, A_R0, (uint32_t)(uintptr_t)fast_memory + rec.in[T.counter].ea.disp);
        arm_ls_imm(E, LS_LDR, A_R6, A_R0, 0);
        T.p = NOWHERE;
    }
    T.fixed = 0xFF;
    const unsigned pointer = T.q;
    const uint32_t body = E->pos;
    for (T.i = 0; T.i < T.n; ++T.i) {
        const pm32_insn_t *const in = &rec.in[T.i];
        T.soft_read = false;
        translate_insn(in);
        if (T.unchecked) T.failed = true;               /* (never) */
        /* A patch that this trace would not see must kill it. */
        for (unsigned k = 0; k < J->n_soft; ++k)
            if (J->soft[k] + 4u > in->ip && J->soft[k] < in->ip + in->len &&
                !(T.soft_read && J->soft[k] == in->ip + in->len - 4u)) {
                if (J->soft_direct >> k & 1u) { T.failed = true; return; }
                const unsigned last = --J->n_soft;
                J->soft_direct |= (J->soft_direct >> last & 1u) << k;
                J->soft_direct &= ~(1u << last);
                J->soft_kills[k] = J->soft_kills[last];
                J->soft[k--] = J->soft[last];
            }
    }
    const bool counter = T.counter < T.n;
    if (counter && (T.counter_lost || T.n_calls != 1u || T.n_stubs)) {
        T.counter = T.n;
        T.again = true;
        return;
    }
    if (!T.left) {
        x87_spill();
        if (end == rec.head) {                          /* SUBS.W r8, #n; BPL body; else as from outside */
            if (pointer < 8u) restore_pointer(pointer);
            arm_e32(E, 0xF1B8, (uint16_t)(0x0800u | T.n));
            loop_branch(body, C_PL);
            if (counter) arm_mov32(E, A_R6, jit32_extended - MARGIN);
            arm_dp_imm(E, DP_ADD, 0, A_R8, A_R8, T.n);
            loop_branch(0, C_AL);
        } else {
            call_out(rec.refused ? H->again : H->link, true);
            word(end);
        }
    }
    uint32_t miss = 0;
    for (unsigned k = 0; k < T.n_exits; ++k) {
        const exit_t *const x = &T.exit[k];
        /* All TO_MISS checks precede the body, with the same EIP, count and x87 state. */
        if (x->kind == TO_MISS) {
            if (miss) {
                if (!arm_patch_branch(E, x->pos, miss, x->cond)) T.failed = true;
                continue;
            }
            miss = E->pos;
        }
        const unsigned rest = x->rest + (x->kind == TO_AGAIN || x->kind == TO_MISS);
        if (!arm_patch_branch(E, x->pos, E->pos, x->cond)) T.failed = true;
        if (counter && k >= entry_exits) arm_mov32(E, A_R6, jit32_extended - MARGIN);
        if (paged && x->kind == TO_AGAIN && !is_often(x->ip) && T.n_sites + T.n_stubs < JIT32_SITES && T.n_outs < X87_OUTS) {
            call_out(f32pj_leave, true);                /* (most of them never run) */
            T.site[T.n_sites++] = (site_t){ .off = (uint16_t)E->pos, .rest = (uint8_t)rest, .x87 = out_number(&x->x87), .ip = x->ip };
            continue;
        }
        x87_write(&x->x87);
        if (rest) arm_dp_imm(E, DP_ADD, 0, A_R8, A_R8, rest);
        call_out(x->kind == TO_R0 ? H->go : x->kind == TO_AGAIN ? H->again : x->kind == TO_MISS ? H->miss : H->link,
                 x->kind != TO_R0);
        if (x->kind != TO_R0) word(x->ip);
    }
    put_stubs();
}

bool jit32_record_end(bool stuck)
{
    rec.on = false;
    rec.refused |= stuck;
    if (!rec.n || rec.spoiled || stale) return false;
    jit32_stats.attempts++;
    if (!wins_room(5u + rec.n * 5u / 2u)) return false;
    T.n = rec.n;
    for (unsigned i = 0; i < rec.n; ++i)                /* constants that were patched since */
        if (is_soft(rec.in[i].ip + rec.in[i].len - 4u)) {
            const uint32_t ip = rec.in[i].ip;
            if (!pm32_decode(CODE(ip), 15, ip, &rec.in[i])) return false;
            own_address(&rec.in[i]);
        }
    live_flags();
    memset(T.loud, 0, sizeof(T.loud));
    memset(T.want, 0, sizeof(T.want));
    memset(T.keep, 0, sizeof(T.keep));
    T.favourite = (uint8_t)(paged ? favourite() : NOWHERE);
    T.low = 0;
    T.n_holds = T.held = 0;
    T.no_holds = rec.next[T.n - 1u] != rec.head;
    T.for_float = false;
    int32_t down[8], up[8];
    unsigned before = 0;
    T.counter = T.n;
    translate(0, down, up);
    if (rec.next[T.n - 1u] == rec.head && !T.left) {
        for (unsigned g = 0; g < 8u; ++g)
            if (stays(g, &down[g], &up[g]) && (T.want[g].where != VIDEO || vga_direct.base)) before |= 1u << g;
        if (is_mixed(rec.head)) before = 0;
    }
    if (!paged && !T.no_holds && !T.left) T.counter = loop_counter();
    if (before || T.counter < T.n) {
        memset(T.loud, 0, sizeof(T.loud));
        memset(T.keep, 0, sizeof(T.keep));
        translate(before, down, up);
    }
    for (unsigned pass = 0; T.again && !T.failed; ++pass) {
        if (pass >= 3u) {
            memset(T.loud, 1, sizeof(T.loud));
            memset(T.keep, 1, sizeof(T.keep));
        }
        translate(before, down, up);
    }
    if (E->pos & 2u) arm_e16(E, 0xBF00);
    range_t range[RANGES];
    unsigned n_ranges = 0;
    for (unsigned i = 0; i < T.n; ++i) {
        const uint32_t lo = rec.in[i].ip, hi = lo + rec.in[i].len;
        if (n_ranges && range[n_ranges - 1u].hi == lo) range[n_ranges - 1u].hi = hi;
        else if (n_ranges < RANGES) range[n_ranges++] = (range_t){ lo, hi };
        else return false;
    }
    const uint32_t len = E->pos, code_words = (len + HEAD) / 4u;
    const uint32_t fact_words = FACT_WORDS(FACTS_SIZE(n_ranges, T.n_sites, T.n_outs)), words = MOST(code_words, fact_words);
    if (T.failed || E->full || !wins_room(words)) return false;
    unsigned id = 0;
    while (HEATS[id] != FREE) ++id;
    trace_t *const t = TRACE_AT(n_traces);
    for (unsigned r = 0; r < n_ranges; ++r) {
        t->range[r] = range[r];
        mark(range[r].lo, range[r].hi);
    }
    t->n_ranges = (uint8_t)n_ranges;
    t->base = rec.head_cs;
    t->ip = rec.head;
    t->len = (uint16_t)len;
    t->n = (uint8_t)T.n;
    t->live = 1;
    t->misses = 0;
    t->holds = false;
    t->loop = rec.next[T.n - 1u] == rec.head;
    for (unsigned k = 0; k < T.held; ++k) t->holds |= T.hold[k].kind == HOLD_SOFT;
    t->n_sites = (uint8_t)T.n_sites;
    t->n_outs = (uint8_t)T.n_outs;
    memcpy(SITES(t), T.site, T.n_sites * sizeof(site_t));
    memcpy(OUTS(t), T.out, T.n_outs * sizeof(x87_out_t));
    const uint32_t at = host_at(start[n_traces]) + HEAD;
    put_code(at - 8u, id);
    put_code(at - 4u, rec.head);
    memcpy((void *)(uintptr_t)at, T.code, len);
    memset((void *)(uintptr_t)(at + len), 0, 4u * (words - code_words));        /* (compact() reads it) */
    for (unsigned k = 0; k < T.n_calls; ++k)
        put_code(at + T.call[k].pos, branch_bits(at + T.call[k].pos, T.call[k].to, T.call[k].link));
    xlat_sync_code((void *)(uintptr_t)(at - 8u), len + 8u);
    number[n_traces] = (uint16_t)id;
    placed(words);
    J->bare_hi = 0;
    const uint32_t heat = rec.jumps * T.n * JIT16_WORTH / 128u;
    HEATS[id] = (uint16_t)(heat < 0x9000u ? heat : 0x9000u);
    if (max_traces > JIT16_TRACES) end_at(rec.head);
    enter(rec.head_cs, rec.head, at | 1u);
    jit32_stats.traces++;
    jit32_stats.insns += T.n;
    jit32_stats.bytes += len;
    jit32_stats.live++;
#ifdef SHELF_STRESS                             /* (a test: some of them leave each time) */
    static uint32_t dice = 1;
    for (unsigned k = 0; k < n_traces; ++k) if ((dice = dice * 1103515245u + 12345u) >> 30 == 0) number[k] |= GOES;
    compact();
#endif
    return true;
}

/* ---- from outside ---- */
static void reset(void)
{
    stale = false;
    forget_traces();
    memset(J->plain, 0, sizeof(J->plain));
    memset(J->known_page, 0, sizeof(J->known_page));
    memset(J->code_page, 0, sizeof(J->code_page));
    memset(J->stored_page, 0, sizeof(J->stored_page));
    J->same = true;
    J->strange = 0;
    J->soft_direct = 0;
    J->code_lo = UINT32_MAX;
    J->code_hi = 0;
    jit32_code_size = 0;
    jit32_window = EXT;
    jit32_window_size = jit32_extended > MARGIN ? jit32_extended - MARGIN : 0;
}
void jit32_start(uint8_t *where, uint32_t size, bool with_paging)
{
    paged = with_paging;
    H = paged ? &paged_helpers : &flat_helpers;
    code_host = (uint32_t)(uintptr_t)fast_memory;
    piece_size = 0;
    J = size >= 2048u ? jit16_memory(JIT32_MEMORY) : NULL;
    stack_key = slots_key = stack_base = 0;
    stack_narrow = false;
    if (!J) return;
    memset(J, 0, sizeof(*J));
    shelf_size = (JIT32_MEMORY - sizeof(*J) - SHELF_SLOTS * 4u - 8u) & ~7u;
    shelf = (uint32_t *)(void *)(((uintptr_t)(J + 1) + 7u) & ~(uintptr_t)7u);
    home = where;
    home_size = size;
    use_room(where, size);
    reset();
}
/* The traces have their place elsewhere from here on; none is on the stack. */
static void move_to(uint8_t *where, uint32_t size);
void jit32_move(uint8_t *where, uint32_t size)
{
    if (!J) return;
#if F32_PAST_PAGES
    near_leaves();
#endif
    near_room = 0;
    move_to(where, size);
}
#if F32_PAST_PAGES
uint32_t jit32_near_most(void)
{
#ifdef XLAT_HOST_TEST
    return 16u;
#else
    return J && paged ? near_most : 0u;
#endif
}
bool jit32_roomy(uint32_t bytes) { return J && 4u * start[n_traces] + bytes < arena_size + near_room; }
uint8_t *jit32_near(uint32_t pages)
{
    near_leaves();
    if (!J || !paged) return NULL;
#ifdef XLAT_HOST_TEST                           /* (its arena is too small for that) */
    near_room = 0;
    move_to(banks_at, banks_size);
    return pages && pages <= 16u ? (uint8_t *)0x20050000u : NULL;
#else
    if (near_room != pages * 4096u) {
        near_room = pages * 4096u;
        move_to(banks_at, banks_size);
    }
    return near_at;
#endif
}
#endif
static void move_to(uint8_t *where, uint32_t size)
{
    if (n_traces) jit32_stats.flushes++;
    use_room(where, size);
    if (stale) { reset(); return; }
    forget_traces();
    J->soft_direct = 0;
}
#ifndef JIT32_ENOUGH                            /* bytes of traces, to ask for more room */
#define JIT32_ENOUGH (arena_size / 4u * 3u)
#endif
bool jit32_full(void) { return J && 4u * start[n_traces] > JIT32_ENOUGH; }
void jit32_flush(void)
{
    if (!J) return;
    if (!jit32_running) { reset(); return; }
    /* No trace is entered from here on, and one that waits ends after it. */
    memset(SLOTS, 0xFF, (N_SLOTS + JIT16_PROBES - 1u) * sizeof(jit16_slot_t));
    jit32_killed = 1;
    rec.spoiled = stale = true;
}
void jit32_stop(void)
{
#if F32_PAST_PAGES
    near_leaves();
#endif
    near_room = 0;
    jit32_flush();
    J = NULL;
    shelf = NULL;
    jit32_code_size = 0;
}
bool JIT32_SRAM(jit32_ready)(uint32_t extended)
{
    if (extended != jit32_extended) {
        jit32_extended = extended;
        stale = true;
    }
    if (!J) {
        jit32_window = EXT;
        jit32_window_size = extended - MARGIN;
        return false;
    }
    if (stale) reset();
    return true;
}
static __attribute__((noinline)) void cool_down(void)
{
    ticks = PERIOD;
    tick(0);
    for (unsigned k = 0; k < n_traces; ++k) TRACE_AT(k)->misses >>= 1;
}
void JIT32_SRAM(jit32_tick)(uint32_t count)
{
    ticks += count > 1024u ? count / 1024u : 1u;
    if (ticks >= PERIOD && J) cool_down();
}
void jit32_abandon(void) { if (J) rec.on = false; }
#if F32_PAST_PAGES
struct jit32_score *jit32_scores(void) { return J && paged ? J->score : NULL; }
void jit32_known(uint32_t *pages)       /* the physical pages whose address traces have, a bit for each */
{
    for (uint32_t k = 0; k < PAGES; ++k)
        if (BIT(J->known_page, k)) {
            const uint32_t p = (J->plain[k] + (k << 12) - (uint32_t)(uintptr_t)fast_memory) >> 12;
            if (p < PAGES) SET(pages, p);
        }
}
#endif

/* Are all pages that traces know as they were? */
static bool pages_same(void)
{
    for (uint32_t k = 0; k < PAGES; ++k) {
        if (!J->known_page[k >> 5]) { k |= 31u; continue; }
        if (!BIT(J->known_page, k)) continue;
        if (f32p_known(k, J->plain[k], BIT(J->stored_page, k))) continue;
        bool writable;
        if (f32p_plain(k << 12, &writable) != J->plain[k] || (BIT(J->stored_page, k) && !writable)) return false;
        if (!BIT(J->code_page, k)) f32p_used(k << 12, BIT(J->stored_page, k));
    }
    return true;
}
void *jit32_piece(uint32_t host, uint32_t offset, uint32_t size, uint32_t epoch)
{
    if (!J || stale || (host & 0xFFFu) || size <= CODE_TAIL || host + offset - (uint32_t)(uintptr_t)fast_memory < EXT) return NULL;
    if (host != code_host) {
        if (n_traces && ++J->strange < JIT32_PATIENCE) return NULL;
        code_host = host;
        rec.spoiled = true;
        reset();
        J->epoch = epoch;
    } else if (J->epoch != epoch) {
        J->epoch = epoch;
        J->same = pages_same();
        if (J->same) J->strange = 0;
        else if (++J->strange >= 16u) {                 /* they do not come back */
            rec.spoiled = true;
            reset();
            if (J->resets < 255u) J->resets++;
        }
    }
    piece_from = offset;
    piece_size = size;
    return J->same ? SLOTS : NULL;
}
/* fast32 has another stack segment from here on. Often twice for each
 * interrupt (a DOS extender's handlers), and for some ten instructions: the
 * traces stay, and so do the tags of their slots. There are no traces for
 * the new one (jit32_traces()) until it has run JIT32_STAYS instructions:
 * then jit32_stack_stays() gives all tags its key. */
void jit32_stack(uint32_t base, uint32_t mask)
{
    if (!J) return;
    uint32_t key = 0;
    if (base || mask + 1u) {
        unsigned k = 0;
        while (k < J->n_stacks && (J->stack[k].base != base || J->stack[k].mask != mask)) ++k;
        if (k == J->n_stacks && k + 1u < STACKS) {
            J->stack[k].base = base;
            J->stack[k].mask = mask;
            J->n_stacks++;
        }
        key = (k + 1u) << 28;
    }
    stack_key = key;
    stack_base = base;
    stack_narrow = mask + 1u != 0u;
}
void jit32_stack_stays(void)
{
    const uint32_t change = stack_key ^ slots_key;
    if (!J || !change || stack_key == NO_KEY) return;
    for (jit16_slot_t *s = SLOTS; s != SLOTS + N_SLOTS + JIT16_PROBES - 1u; ++s)
        if (s->tag < GONE) s->tag ^= change;
    slots_key = stack_key;
}
bool JIT32_SRAM(jit32_traces)(void) { return stack_key == slots_key; }

#if defined(XLAT_HOST_TEST)
#include <stdio.h>
void jit32_dump(const char *name)
{
    FILE *f = fopen(name, "w");
    for (unsigned k = 0; k < n_traces; ++k) {
        const trace_t *const t = TRACE_AT(k);
        fprintf(f, "%x %x %08X %u insns heat %u%s", (unsigned)host_at(start[k]) + HEAD, t->len, t->ip, t->n,
                HEATS[number[k]], !t->live ? " dead" : t->base ? " stack" : "");
        for (unsigned r = 0; r < t->n_ranges; ++r) fprintf(f, " %X-%X", (unsigned)RANGE(t, r).lo, (unsigned)RANGE(t, r).hi);
        fputc('\n', f);
    }
    fclose(f);
    char code[256];
    snprintf(code, sizeof(code), "%s.bin", name);
    if (!(f = fopen(code, "wb"))) return;
    for (unsigned i = 0; i < n_banks; ++i) fwrite((void *)(uintptr_t)(bank[i].host + 4u * bank[i].from), 4, bank[i].to - bank[i].from, f);
    fclose(f);
}
#endif
#endif
