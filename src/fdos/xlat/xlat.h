/*
 * murm386 x86 -> ARM Thumb-2 region translator (FDOS xlat).
 * See docs/FDOS-JIT-architecture.md.
 *
 * Public interface used by the XRIP adapter. Code runs at synchronized
 * burst boundaries. FDOS can also prepare regions before starting a child.
 */
#ifndef FDOS_XLAT_H
#define FDOS_XLAT_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef XLAT_PRECOMPILE
#ifdef XLAT_HOST_TEST
#define XLAT_PRECOMPILE 1
#else
#define XLAT_PRECOMPILE 0
#endif
#endif

/* Paging builds cannot reserve SRAM in RAM_4_EXT. Keep the old compiler
 * there, with the hardware bridge itself still enabled. */
#if XLAT_HW_PREEMPT && XRIP_IRQ_BRIDGE && defined(NO_PAGING) && \
    defined(__ARM_ARCH_8M_MAIN__) && !defined(XLAT_HOST_TEST)
#define XLAT_STACKFUL 1
bool xlat_preempt_available(void);
bool xlat_preempt_run(void (*fn)(void *), void *arg,
                      const volatile uint8_t *intr, const volatile uint32_t *clock);
void xlat_preempt_discard(void);
uint32_t xlat_preempt_time(const volatile uint32_t *clock);
#else
#define XLAT_STACKFUL 0
static inline void xlat_preempt_discard(void) {}
#endif

#ifndef XLAT_LINK_PRIMARY_SRAM
#define XLAT_LINK_PRIMARY_SRAM 1
#endif

#ifndef XLAT_IRQ_EVENT_GATE
#define XLAT_IRQ_EVENT_GATE 1
#endif
#if XLAT_IRQ_EVENT_GATE && XRIP_IRQ_BRIDGE && defined(__ARM_ARCH_8M_MAIN__) && !defined(XLAT_HOST_TEST)
#define XLAT_EVENT_GATE 1
#else
#define XLAT_EVENT_GATE 0
#endif

/*
 * Guest state shared with the generated code. The generated code addresses
 * the fields by the XLAT_RT_* offsets below, so the layout is fixed.
 *
 * Flags use the XRIP lazy representation unchanged: lazy_op == 0 means
 * eflags holds all arithmetic flags; otherwise lazy_result/dst/src/cf
 * describe the last ALU operation (src inverted for SUB, values shifted so
 * the operand sign is bit 31; lazy_op = kind << 5 | shift).
 */
typedef struct xlat_rt {
    uint8_t *mem;                  /* fast (conventional) guest memory */
    uint32_t mem_size;             /* bytes reachable through mem, 0: none */
    uint32_t seg_base[4];          /* ES, CS, SS, DS (XRIP reges..regds) */
    int32_t budget;                /* guest instructions until the next clock check */
    const volatile uint8_t *intr;  /* pending IRQ (or a constant 0 when IF=0) */
    uint32_t *gpr;                 /* EAX, ECX, EDX, EBX, ESP, EBP, ESI, EDI */
    uint32_t lazy_result;
    uint32_t lazy_dst;
    uint32_t lazy_src;
    uint32_t eflags;               /* x86 FLAGS image; read only for the translator */
    uint8_t lazy_op;
    uint8_t lazy_cf;
    uint16_t cs;                   /* CS selector */
    uint32_t ip;                   /* in: entry IP; out: guest IP at exit */
    uint32_t exit_kind;            /* XLAT_EXIT_* of the last region exit */
    const volatile uint32_t *clock;  /* microseconds, the clock of get_uticks() */
    uint32_t deadline;             /* the burst ends once *clock reaches it */
    uint32_t extra;                /* budget added at clock checks (instructions) */
    const uint8_t *code_map;       /* xlat_code_map (set by xlat_run) */
    uint32_t fn_key;               /* CS:IP of a hot CALL target, or UINT32_MAX */
    /* Set by xlat_run() (the caller need not): the link table the region
     * exits look the next region up in (xlat_emit_trampoline), a reserved
     * zero gate word, the stamp written to last[region] on a linked
     * entry, the running region (index) and the linked entries made. */
    const void *link;
    uint32_t dispatch_ready;     /* zero; preserves generated ABI */
    uint32_t seq;
    uint32_t *last;
    uint32_t cur;
    uint32_t links;
    uint32_t sp;                   /* ESP while generated code runs (the trampoline
                                      copies it from and back to gpr[4]) */
    /* Upper memory the generated code reads and writes through mem as
     * well: [XLAT_UMB_BASE, XLAT_UMB_BASE + XLAT_UMB_MARGIN + umb_room)
     * is at mem + linear (0: none). An access of up to XLAT_UMB_MARGIN + 1
     * bytes is checked by its last byte: the first XLAT_UMB_MARGIN bytes
     * of the window are left to XRIP. Not the VGA aperture A0000-BFFFF. */
    uint32_t umb_room;
    /* Exact checks behind xlat_code_map (xlat_rt_gap): a write into a
     * marked block within [gap_lo, gap_hi) touches no translated x86 code;
     * one meeting [hit_lo, hit_hi) does (a run of some region). Both are
     * reset when a region is installed; empty when lo >= hi. */
    uint32_t gap_lo, gap_hi;
    uint32_t hit_lo, hit_hi;
    uint32_t wall_deadline;       /* nonzero: independent real-time deadline */
    uint32_t budget_limit;        /* total instruction credit, 0 unlimited */
    uint32_t link_alt;            /* secondary link matches, before budget check */
    uint32_t gap2_lo, gap2_hi;    /* second exact negative range, checked in ARM */
#if XLAT_EVENT_GATE
    uint32_t dispatch_gate;      /* zero or XLAT_IRQ_BLOCKED */
    uint32_t back_deadline;       /* actual deadline or a timestamp already due */
#endif
#if XLAT_LINK_PRIMARY_SRAM
    uint32_t link_secondary_delta; /* secondary base minus primary base, modulo 2^32 */
#endif
} xlat_rt_t;

/* The two fields are stop gates, not cache invalidation or rate accounting.
 * Producers can only close them. Reopening publishes the normal values
 * BEFORE sampling the request latch. SC atomics also cover a producer on
 * core1 racing an IF change or a new runtime entry on core0. */
#if XLAT_EVENT_GATE
#define XLAT_IRQ_BLOCKED UINT32_MAX
_Static_assert(__atomic_always_lock_free(4, 0) && __atomic_always_lock_free(1, 0),
               "JIT IRQ gate needs lock-free SRAM accesses");
static inline void xlat_irq_close(xlat_rt_t *rt, uint32_t now)
{
    __atomic_store_n(&rt->dispatch_gate, XLAT_IRQ_BLOCKED, __ATOMIC_SEQ_CST);
    __atomic_store_n(&rt->back_deadline, now, __ATOMIC_SEQ_CST);
}
static inline void xlat_irq_refresh(xlat_rt_t *rt)
{
    /* Avoid publishing either field again when it already has the desired value.
     * The request sample must still follow the last possible publication. */
    if (__atomic_load_n(&rt->dispatch_gate, __ATOMIC_RELAXED) != 0u)
        __atomic_store_n(&rt->dispatch_gate, 0u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&rt->back_deadline, __ATOMIC_RELAXED) != rt->deadline)
        __atomic_store_n(&rt->back_deadline, rt->deadline, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(rt->intr, __ATOMIC_SEQ_CST))
        xlat_irq_close(rt, *rt->clock);
}
/* At burst entry xlat_run publishes the open gate and deadline before
 * any generated code runs. Publish only the IRQ source there; inside a
 * running region an IF change must refresh the gates immediately. */
static inline void xlat_irq_source(xlat_rt_t *rt, const volatile uint8_t *intr,
                                   bool refresh)
{
    if (__atomic_load_n(&rt->intr, __ATOMIC_RELAXED) != intr) {
        __atomic_store_n(&rt->intr, intr, __ATOMIC_SEQ_CST);
        if (refresh)
            xlat_irq_refresh(rt);
    }
}
#else
static inline void xlat_irq_refresh(xlat_rt_t *rt) { (void)rt; }
static inline void xlat_irq_source(xlat_rt_t *rt, const volatile uint8_t *intr,
                                   bool refresh)
{
    (void)refresh;
    rt->intr = intr;
}
#endif

#define XLAT_UMB_BASE   0xC0000u
#define XLAT_UMB_MARGIN 127u

#define XLAT_RT_MEM          0
#define XLAT_RT_MEM_SIZE     4
#define XLAT_RT_SEG_BASE     8
#define XLAT_RT_BUDGET      24
#define XLAT_RT_INTR        28
#define XLAT_RT_GPR         32
#define XLAT_RT_RESULT      36
#define XLAT_RT_DST         40
#define XLAT_RT_SRC         44
#define XLAT_RT_EFLAGS      48
#define XLAT_RT_OP          52
#define XLAT_RT_CF          53
#define XLAT_RT_CS          54
#define XLAT_RT_IP          56
#define XLAT_RT_EXIT_KIND   60
#define XLAT_RT_CLOCK       64
#define XLAT_RT_DEADLINE    68
#define XLAT_RT_EXTRA       72
#define XLAT_RT_CODE_MAP    76
#define XLAT_RT_LINK        84
#define XLAT_RT_DISPATCH_READY 88
#define XLAT_RT_SEQ         92
#define XLAT_RT_LAST        96
#define XLAT_RT_CUR        100
#define XLAT_RT_LINKS      104
#define XLAT_RT_SP         108
#define XLAT_RT_UMB        112
#define XLAT_RT_GAP_LO     116
#define XLAT_RT_GAP_HI     120
#define XLAT_RT_HIT_LO     124
#define XLAT_RT_HIT_HI     128
#define XLAT_RT_LINK_ALT   140
#define XLAT_RT_GAP2_LO    144
#define XLAT_RT_GAP2_HI    148
#if XLAT_EVENT_GATE
#define XLAT_RT_DISPATCH_GATE 152
#define XLAT_RT_BACK_DEADLINE  156
#else
#define XLAT_RT_DISPATCH_GATE XLAT_RT_DISPATCH_READY
#define XLAT_RT_BACK_DEADLINE  XLAT_RT_DEADLINE
#endif

#if UINTPTR_MAX == 0xffffffffu
_Static_assert(__builtin_offsetof(xlat_rt_t, mem_size) == XLAT_RT_MEM_SIZE &&
               __builtin_offsetof(xlat_rt_t, seg_base) == XLAT_RT_SEG_BASE &&
               __builtin_offsetof(xlat_rt_t, budget) == XLAT_RT_BUDGET &&
               __builtin_offsetof(xlat_rt_t, intr) == XLAT_RT_INTR &&
               __builtin_offsetof(xlat_rt_t, gpr) == XLAT_RT_GPR &&
               __builtin_offsetof(xlat_rt_t, lazy_result) == XLAT_RT_RESULT &&
               __builtin_offsetof(xlat_rt_t, lazy_dst) == XLAT_RT_DST &&
               __builtin_offsetof(xlat_rt_t, lazy_src) == XLAT_RT_SRC &&
               __builtin_offsetof(xlat_rt_t, eflags) == XLAT_RT_EFLAGS &&
               __builtin_offsetof(xlat_rt_t, lazy_op) == XLAT_RT_OP &&
               __builtin_offsetof(xlat_rt_t, lazy_cf) == XLAT_RT_CF &&
               __builtin_offsetof(xlat_rt_t, cs) == XLAT_RT_CS &&
               __builtin_offsetof(xlat_rt_t, ip) == XLAT_RT_IP &&
               __builtin_offsetof(xlat_rt_t, exit_kind) == XLAT_RT_EXIT_KIND &&
               __builtin_offsetof(xlat_rt_t, clock) == XLAT_RT_CLOCK &&
               __builtin_offsetof(xlat_rt_t, deadline) == XLAT_RT_DEADLINE &&
               __builtin_offsetof(xlat_rt_t, extra) == XLAT_RT_EXTRA &&
               __builtin_offsetof(xlat_rt_t, code_map) == XLAT_RT_CODE_MAP &&
               __builtin_offsetof(xlat_rt_t, link) == XLAT_RT_LINK &&
               __builtin_offsetof(xlat_rt_t, dispatch_ready) == XLAT_RT_DISPATCH_READY &&
               __builtin_offsetof(xlat_rt_t, seq) == XLAT_RT_SEQ &&
               __builtin_offsetof(xlat_rt_t, last) == XLAT_RT_LAST &&
               __builtin_offsetof(xlat_rt_t, cur) == XLAT_RT_CUR &&
               __builtin_offsetof(xlat_rt_t, links) == XLAT_RT_LINKS &&
               __builtin_offsetof(xlat_rt_t, sp) == XLAT_RT_SP &&
               __builtin_offsetof(xlat_rt_t, umb_room) == XLAT_RT_UMB &&
               __builtin_offsetof(xlat_rt_t, gap_lo) == XLAT_RT_GAP_LO &&
               __builtin_offsetof(xlat_rt_t, gap_hi) == XLAT_RT_GAP_HI &&
               __builtin_offsetof(xlat_rt_t, hit_lo) == XLAT_RT_HIT_LO &&
               __builtin_offsetof(xlat_rt_t, hit_hi) == XLAT_RT_HIT_HI &&
               __builtin_offsetof(xlat_rt_t, link_alt) == XLAT_RT_LINK_ALT &&
               __builtin_offsetof(xlat_rt_t, gap2_lo) == XLAT_RT_GAP2_LO &&
               __builtin_offsetof(xlat_rt_t, gap2_hi) == XLAT_RT_GAP2_HI,
               "xlat_rt_t layout is used by generated code");
#if XLAT_EVENT_GATE
_Static_assert(__builtin_offsetof(xlat_rt_t, dispatch_gate) == XLAT_RT_DISPATCH_GATE &&
               __builtin_offsetof(xlat_rt_t, back_deadline) == XLAT_RT_BACK_DEADLINE,
               "JIT IRQ gate offsets");
#endif
#endif

enum {
    XLAT_EXIT_BRANCH = 0,   /* control left the region (target not translated) */
    XLAT_EXIT_BUDGET = 1,   /* burst time used up or IRQ pending, at a back edge */
    XLAT_EXIT_SIDE = 2,     /* memory operand outside fast and upper memory, or a write to the region's code */
    XLAT_EXIT_STOP = 3,     /* after an interpreted instruction the state needs XRIP (mode, CS, IRQ...) */
    XLAT_EXIT_COUNT = 4,
    XLAT_EXIT_FAR_CALL = XLAT_EXIT_COUNT  /* far/indirect call miss, counted as a branch */
};

/* XLAT_LOG: why xlat_run() returned without running a region
 * (xlat_run_miss), counted by xlat_enter() per burst start and cut. */
enum {
    XLAT_MISS_OTHER,     /* before the loop: no cache yet, HLE budget sentinel */
    XLAT_MISS_FLUSH,     /* a flush was pending */
    XLAT_MISS_DEADLINE,  /* the burst deadline had passed */
    XLAT_MISS_INTR,      /* an IRQ was pending */
    XLAT_MISS_HLE,       /* an HLE binding refused; XRIP runs the function */
    XLAT_MISS_NOENTRY,   /* no entry at CS:IP */
    XLAT_MISS_DEAD,      /* entry of a region that is not live (not cold) */
    XLAT_MISS_COLD,      /* entry of a region given back to XRIP */
    XLAT_MISS_COUNT
};
#define XLAT_MISS_KEYS 16u
typedef struct {
    uint32_t key;        /* CS << 16 | IP */
    uint32_t n;          /* misses at a cut (upper bound, space-saving) */
    uint32_t err;        /* n - err is a guaranteed minimum */
    uint8_t why;         /* the last XLAT_MISS_* */
    uint8_t map;         /* xlat_entry_map bit set (hashed) */
    uint8_t ldtarget;    /* xlat_load_target() (precompiled image entry) */
} xlat_miss_key_t;

/* xlat_enter() outcomes, at a burst start (S_*) and at a cut (C_*) */
enum {
    XLAT_ENTER_S_RAN, XLAT_ENTER_S_NONE, XLAT_ENTER_S_MOMENT, XLAT_ENTER_S_MODE, XLAT_ENTER_S_BUSY,
    XLAT_ENTER_C_RAN, XLAT_ENTER_C_NONE, XLAT_ENTER_C_MOMENT, XLAT_ENTER_C_MODE,
    XLAT_ENTER_COUNT
};

typedef struct xlat_stats {
    uint32_t entries;           /* region executions */
    uint32_t translations;      /* regions built */
    uint32_t rejects;           /* hot entry points that could not be translated */
    uint32_t invalidations;     /* regions dropped because their x86 bytes changed */
    uint32_t flushes;           /* whole-cache resets */
    uint32_t evictions;         /* regions dropped to make room (ring, slots) */
    uint32_t slot_evictions;    /* of those: for a region slot (all 64 held) */
    uint32_t ring_retries;      /* translations that did not fit at the ring head */
    uint32_t gap_calls;         /* xlat_rt_gap(): exact write checks the cached gap/hit missed */
    uint32_t retries;           /* rejected burst starts tried again (still hot) */
    uint32_t retries_built;     /* of those: built */
    uint32_t translate_us;      /* time in the translator (xlat_translate, eviction) */
    uint32_t translate_max_us;
    uint32_t compile_defers;    /* compiler slices paused (not rejected) */
    uint32_t compile_resumes;   /* work continued from a previous slice */
    uint32_t compile_cancel;    /* unpublished job discarded on memory change */
    uint32_t compile_queue_drops; /* requests denied or displaced by a higher priority */
#if XLAT_STACKFUL && XLAT_LOG
    /* Cumulative PSP results. IRQ is sampled in Handler mode, not after
     * returning to MSP where a new request could have arrived. */
    uint32_t psp_done, psp_irq, psp_other, psp_start_cancel;
#endif
    uint32_t disk_irq_yields;   /* ISR service points in native FDOS reads */
    uint32_t fn_regions;        /* regions without a loop (traces, function regions) */
    uint32_t exit_built;        /* of those: built at a hot region exit target */
    uint32_t entries_added;     /* regions translated again with one more entry point */
    uint32_t links;             /* region entries through the link table (no GPR spill) */
#if XLAT_LOG
    uint32_t link_refill, link_refill_try; /* prepared / eligible refill attempts */
#endif
    uint32_t exits[XLAT_EXIT_COUNT];
    uint32_t guest_insns;       /* approximate guest instructions run natively */
    uint32_t code_bytes;        /* current code-cache use */
    uint32_t alloc_failed;      /* no PSRAM span for the cache: translator off */
    uint32_t stack_skips;       /* translations postponed: core-0 stack too low */
    uint32_t interp;            /* instructions run by XRIP from inside a region */
    uint32_t side_interp;       /* of those: accesses outside fast memory or onto the code */
    uint32_t int_direct, int_leaf; /* software INT / native BIOS escape without decoding */
    uint32_t local_checks, local_invalid;
    uint32_t local_candidates, gap_candidates, rom_dispatch;
    uint32_t string_calls, string_elems, shadow_pop;
    uint32_t fast_string_calls, fast_string_elems, shadow_fast, gap_reuse;
    uint32_t rep_yield, shadow_umb, shadow_mem_miss, shadow_irq_miss;
    uint32_t thunk_int, thunk_retf, link_alt, bios_flags_umb;
    uint32_t bus_read, bus_write, bus_smc, bus_write_miss, bus_pop, bus_rmw;
    uint32_t string_preempt, bios_write_leaf, bios_cursor_local;
#if XLAT_LOG
    uint32_t dos_query_local, dos_clock_local;
#endif
    uint32_t scalar_resume, scalar_dispatch, scalar_refused, scalar_stop;
    uint32_t compiled_code_bytes, compiled_source_bytes;
    uint32_t epoch_start, epoch_helper, revalidations, revalidate_bytes;
    uint32_t service_clean, service_foreign, host_local, host_unknown;
    uint32_t cuts;              /* XRIP bursts ended at a marked branch target */
    uint32_t cut_entries;       /* of those: translated code was entered */
    uint32_t cold;              /* regions given back to XRIP (too short per entry) */
    /* XLAT_LOG: CPU bursts timed by the adapter (time in us, instructions),
     * without bursts that ran nested bursts (native INT handlers); and the
     * device service after each burst (pc_service_impl). Histograms by
     * duration: < 50, 100, 200, 400, 800, 1600, 3200 us, longer. */
    uint32_t xrip_bursts, xlat_bursts;   /* XRIP only / with translated code */
    uint64_t xrip_tail;         /* XRIP instructions in bursts with translated code */
    uint32_t enter_why[XLAT_ENTER_COUNT];  /* xlat_enter() outcomes (XLAT_LOG) */
    uint32_t start_miss[XLAT_MISS_COUNT];  /* S_NONE by XLAT_MISS_* (XLAT_LOG) */
    uint32_t cut_miss[XLAT_MISS_COUNT];    /* C_NONE by XLAT_MISS_* (XLAT_LOG) */
    uint32_t cut_disarms;       /* XLAT_CUT_MISSES reached: no cuts until the burst ends */
    xlat_miss_key_t miss_key[XLAT_MISS_KEYS];
    uint64_t xrip_us, xrip_insns, xlat_us, xlat_insns;
    uint64_t mix_xrip_us, mix_xrip_insns;  /* of xlat_us / xlat_insns: inside run_instructions() */
    uint32_t xrip_hist[8], xlat_hist[8];
    uint32_t svc_n, svc_max, svc_hist[8];
    uint64_t svc_us;
} xlat_stats_t;

extern xlat_stats_t xlat_stats;
extern uint8_t xlat_run_miss;     /* XLAT_LOG: XLAT_MISS_* of the last xlat_run() */
#if XLAT_LOG
/* xlat_enter(): xlat_run() ran nothing at key (linear); cut: at a marked
 * branch target, else at a burst start. */
void xlat_note_miss(uint32_t key, uint32_t linear, bool cut);
#endif

/*
 * Length of a CPU burst that runs translated code, in microseconds of the
 * clock rt->clock. XRIP bursts are 4096 instructions; translated code runs
 * them several times faster, and counting its instructions alone would make
 * the device service after each burst (pc_service) run several times as
 * often per unit of real time. So translated code runs until the burst's
 * deadline: the instruction budget only sets how often the clock is read
 * (every XLAT_SLICE_CHECK instructions once the first rt->budget is used).
 * The default is about the time XRIP needs for 4096 instructions (the XLAT_LOG
 * line "B" shows the measured value).
 */
#ifndef XLAT_SLICE_US
#define XLAT_SLICE_US 400u
#endif
#define XLAT_SLICE_CHECK 256
#define XLAT_XRIP_CHECK 128u

/*
 * Run translated code for the guest state in rt, starting at rt->cs:rt->ip.
 * Returns false and leaves rt untouched when no translation applies (the
 * caller interprets). Returns true after running at least one region; rt
 * then holds the new IP, flags and budget, and the registers have been
 * written back to rt->gpr. Instructions run: initial budget + rt->extra -
 * rt->budget (the caller sets extra to 0).
 *
 * Preconditions (checked by the caller): real mode, 16-bit code, TF clear,
 * no pending IRQ with IF set, not halted, rt->mem_size != 0.
 */
bool xlat_run(xlat_rt_t *rt);
/* Credit from completed guest CPU bursts, excluding compiler time. */
void xlat_compile_credit(uint32_t guest_us);

#if XLAT_PRECOMPILE
struct CPU;
void xrip_precompile_exec(struct CPU *cpu, uint32_t linear, uint32_t size);
/* False: temporarily unsafe; retry at a later CPU boundary. True: consumed
 * (including unsupported images / no available arena). */
bool xlat_precompile_image(uint8_t *mem, uint32_t mem_size, uint32_t key,
                           uint32_t linear, uint32_t size, const volatile uint32_t *clock);
enum { XLAT_LOAD_EXEC, XLAT_LOAD_OVERLAY, XLAT_LOAD_READ };
void xlat_load_register(uint32_t linear, uint32_t size, unsigned kind);
void xlat_load_exec(uint32_t linear, uint32_t size, uint32_t key);
void xlat_load_reset(void);
void xlat_load_service(uint8_t *mem, uint32_t mem_size, uint32_t key,
                       const volatile uint32_t *clock);
extern bool xlat_load_exec_pending;
extern uint8_t xlat_load_pages[128]; /* one bit per 1 KiB below 1 MiB */
static inline bool xlat_load_page_test(uint32_t linear)
{
    return linear < 0x100000u &&
           (xlat_load_pages[linear >> 13] & (1u << ((linear >> 10) & 7u)));
}
bool xlat_load_target(uint32_t linear); /* exact range after page filter */
#endif

/* When translated code runs (JITMODE, INT 2Fh AX=E30Ah).
 * ALWAYS: as soon as a region exists. NEVER: the interpreter runs all.
 * FASTER: with FAST16_JIT, fast16 and its traces (fast16_jit.c). Without: a
 * region that runs from PSRAM slower than fast16 would is dropped after
 * XLAT_JUDGE_US of it (it is large, or its code and data do not fit the XIP
 * cache); what runs from SRAM stays. */
#ifndef FAST16_JIT
#define FAST16_JIT 0
#endif
enum { XLAT_POLICY_ALWAYS, XLAT_POLICY_NEVER, XLAT_POLICY_FASTER, XLAT_POLICIES };
extern uint8_t xlat_policy;

#if FAST16_STATS
typedef struct {
    uint32_t start_us, compile0_us;
    uint64_t fast_us, fast_insns;       /* fast16 */
    uint64_t xrip_us, xrip_insns;       /* what it left: with the native DOS and BIOS calls */
    uint64_t jit_us, jit_insns;         /* xlat_run(), with the compiler's slices */
    uint64_t fast32_us, fast32_insns;   /* FAST32: flat protected-mode code */
    uint32_t record_us;                 /* FAST16_JIT: recording and translating traces */
    uint32_t jit_enters, jit_misses, irqs, left_shift;
    /* Of these: fast32 with a stack segment that is not flat, protected-mode
     * code that neither interpreter takes, I/O */
    uint64_t own_us, own_insns, far_us, far_insns, port_us;
    uint32_t ports, stacks;
    volatile uint32_t synth_us;         /* the OPL, in a timer IRQ on core 0: within all others */
    uint32_t service_us, services, poll_us;     /* pc_service_impl(); of it the platform's poll */
    uint32_t room_us, rooms;            /* display memory was lent to the traces (vga_lend()) */
    uint32_t codes;                     /* so many times with a copy of the code of lent_code.h */
    uint64_t cached, hits;              /* accesses to PSRAM and flash, of both cores; found in the XIP cache */
    uint32_t card_sectors, card_commands, card_us;      /* read from the SD card (sdcard.c), past its caches */
} fast16_stats_t;
extern fast16_stats_t fast16_stats;
void fast16_stats_reset(bool all);        /* all: also the last program */
void fast16_stats_cache(void);          /* adds the counters of the XIP cache, before they are full */
/* What the bus did while fast32 ran (src/mem_cost.c): numbers 96 to 101 */
void fast16_bus_begin(void);
void fast16_bus_end(uint32_t us);
void fast16_bus_reset(void);
uint32_t fast16_bus_number(unsigned idx, uint64_t all_us);
/* A number for JITMODE (fast16_stats_live()), and for the tops which opcode or INT: of the
 * last DOS program that ran for FAST16_STATS_LONG us or more, if any. */
#define FAST16_STATS_LONG 3000000u
#define FAST16_STATS_COUNT 132u
#define FAST16_STATS_MEMORY 2720u       /* in PSRAM, with the traces' (NULL before that is there) */
void *fast16_stats_memory(void);
bool fast16_stats_number(unsigned idx, uint32_t *value, unsigned *code);
void fast16_stats_exec_start(void);
void fast16_stats_exec_end(const char *path);
#endif

#if FAST32
/* The interpreter of flat protected-mode code (fast32_m33.S) shares SRAM with
 * the traces of fast16 and the L1 of the older translator: fast32_load()
 * puts it there when a program runs enough protected-mode code; it stays
 * until the DOS program ends or JITMODE 0 comes. */
extern bool fast32_loaded;
bool fast32_keeps(void);        /* paging on or off does not unload it */
bool fast32_load(uint32_t now);         /* now: instructions run so far */
/* The interpreter of flat code with its traces, or that for paging and
 * segments with a base (fast32p_m33.S), or neither: more of fast16 and its
 * traces for 16-bit code (Win16 programs under WINN). */
enum { FAST32_FLAT, FAST32_PAGED, FAST32_16 };
extern bool fast32_paged, fast32_16;    /* the one that is loaded */
extern uint8_t fast32_asked;
bool fast32_other(unsigned variant);
extern uint32_t fast32_ran[2];          /* instructions since the last look, by run_protected(): 32-bit code, 16-bit */
#ifndef FAST32_MANY
#define FAST32_MANY 150000u
#endif
extern uint32_t fast32_sixteen_many;    /* so many of 16-bit code before its variant comes */
void fast32_look(void);                 /* when fast32_ran has them */
void fast32_tables_away(void);
static inline bool fast32_variant(bool paged)
{
    if (paged != fast32_paged || fast32_16) return fast32_other(paged);
    fast32_asked = 0;
    return true;
}
#define F32P_TABLE_BYTES 8192u          /* the last of the arena, for fast32p */
void fast32p_start(void);               /* fast32p.inl: it is in place */
void fast32_unload(void);
#else
#define fast32_unload() ((void)0)
#endif

/* Drop every translation; defer recycling while a trampoline is active. */
void xlat_flush(void);
void xlat_paging(void);                 /* CR0.PG has another value */
/* DOS process termination: also return the PM32 tail to the RM16 ring. */
void xlat_process_exit(void);

/* Invalidate code in guest DOS memory returned to the MCB allocator.
 * Safe inside a native handler called by a translated region. */
void xlat_forget_range(uint32_t linear, uint32_t len);

/* The memory block was taken away (machine reset clears the PSRAM span
 * table): forget it; the next hot spot allocates a new one. */
void xlat_release(void);

/* A synchronous native child can borrow the idle translator's PSRAM.
 * Keep IRQ bursts from allocating it again until the outermost return. */
void xlat_native_enter(void);
void xlat_native_leave(void);
void xlat_native_guests(void);          /* it runs guest programs itself (WINN) */
void xlat_native_tells(void);           /* and tells dos_jit_note_write() of the code it writes */

void xlat_set_policy(uint8_t policy);   /* JITMODE, at run time */
void xlat_release_due(void);
/* all the JIT memory allocated now, bytes, or what XMS lacks for it */
uint32_t xlat_block_size(bool all);
/* The native stack arena is wanted (task.c), and is free again. */
#if FAST16_JIT
bool xlat_stacks_enter(void);
void xlat_stacks_leave(void);
#else
#define xlat_stacks_enter() true
#define xlat_stacks_leave() ((void)0)
#endif

/* JIT memory, set at run time (JITMEM, INT 2Fh AX=E302h). Both
 * live in one span of the native PSRAM pool, which XMS shares.
 * They are the older translator's: with FAST16_JIT it runs in JITMODE 0
 * only, and the traces (JITMODE 2) have a block of a fixed size instead.
 * An arena of 0 is no JIT memory in any mode: the interpreters only.
 * arena: the RM16 ring including the PM32 loan, bytes; 0: no JIT memory.
 * pm32:  cap of the PM32 ring loaned from it, bytes; 0: PM32 off.
 * The current block is returned to the pool at once, or when the native
 * call in progress returns; the next hot spot allocates the new sizes. */
#define XLAT_ARENA_MIN  (64u * 1024u)
#define XLAT_ARENA_MAX  (8u * 1024u * 1024u)
#define XLAT_PM32_MAX   (1024u * 1024u)
typedef struct {
    uint32_t arena, pm32;           /* configured */
    uint32_t arena_now, pm32_now;   /* allocated now, 0 if none */
    bool pending;                   /* release deferred */
} xlat_arena_info_t;
bool xlat_set_arenas(uint32_t arena, uint32_t pm32);
void xlat_get_arenas(xlat_arena_info_t *out);
/* The build defaults (XLAT_ARENA_KB, XLAT_PM32_ARENA_KB). */
void xlat_default_arenas(uint32_t *arena, uint32_t *pm32);
#if XLAT_PM32
uint32_t xlat_pm32_arena_cap(void);
#endif

/* XLAT_LOG builds: append the collected regions and counters to
 * SD_DATA_DIR/xlat.log. Only at a safe point (a DOS program has ended). */
void xlat_log_write(uint16_t psp, const char *name);
/* XLAT_LOG builds: Win+F9 opens, then closes a measurement window in the
 * buffered log (see xlat_cache.c). The request may come from any core0
 * context; the service runs between CPU slices. */
void xlat_log_mark_request(void);
void xlat_log_window(bool start);  /* INT 2Fh AX=E308h, XLAT_LOG builds */
#define XRIP_OP_HIST 513u
/* Not in AUDIO_TRACE builds nor with CMake XRIP_OP_HIST=OFF: 4 KiB of
 * main SRAM (with the log's copy),
 * which the larger-L1 layouts need for the heap, and a count per XRIP
 * instruction in a build that times audio. */
#if defined(XLAT_LOG) && XLAT_LOG && !(defined(AUDIO_TRACE) && AUDIO_TRACE) && \
    !(defined(XRIP_OP_HIST_OFF) && XRIP_OP_HIST_OFF)
#define XRIP_OP_HIST_ON 1
#else
#define XRIP_OP_HIST_ON 0
#endif
extern uint32_t xrip_op_hist[XRIP_OP_HIST];  /* XRIP_OP_HIST_ON: XRIP opcodes, see cpu.c */
void xlat_log_mark_service(void);

/* Provided by the CPU side: the guest bytes [linear, linear + len) are at
 * rt->mem + linear, readable directly (conventional memory, and upper
 * memory / ROM / HMA where they are direct PSRAM, not VGA or an EMS
 * window). Only code is fetched this way: translated memory accesses past
 * rt->mem_size still go to XRIP. */
bool xlat_code_direct(uint32_t linear, uint32_t len);

/* An instruction of the running region (rt->cur) went to XRIP for a memory
 * access outside fast memory (side): counted per region (xlat_run drops
 * regions that mostly do that, as cold ones). */
void xlat_note_side(const xlat_rt_t *rt);

/* XLAT_LOG: time outside translated code, by CS:IP (key cs << 16 | ip):
 * XRIP instructions run at the end of a burst (weight: how many), the
 * instructions translated code hands to XRIP (xlat_interp_one): those it has
 * no translation for (interp) and the memory accesses outside fast memory or
 * into translated code (side). Logged
 * as P lines at a program's exit. */
enum { XLAT_PROF_XRIP, XLAT_PROF_INTERP, XLAT_PROF_SIDE, XLAT_PROF_KINDS };
/* Exact XRIP instruction counts by 256-byte linear page of the burst end
 * (XLAT_LOG; the space-saving top list above only bounds them). */
void xlat_prof_page(uint32_t linear, uint32_t weight);
void xlat_prof_note(unsigned kind, uint32_t key, uint32_t linear, const uint8_t *mem,
                    uint32_t mem_size, uint32_t weight);

/* Provided by the CPU adapter (and by tools/xlat_test): execute the one
 * instruction at rt->cs:rt->ip with the interpreter, rt->gpr and the lazy
 * flags in rt being the current state, and update rt (IP, flags, FLAGS image,
 * segment bases, IRQ pointer). flags bit 0: the instruction may write
 * memory, recheck the region's code; bit 2: statistics only (a side access).
 * Returns 1 if the region may go on; 2 if CS changed (rt->cs and
 * rt->seg_base[1] updated) and the dispatcher may continue there; 0 if XRIP
 * must take over (mode, TF, IRQ, HLT, stack low, or the region's code changed). */
#define XLAT_XI_INT3     8u
#define XLAT_XI_INT_IMM 16u
#define XLAT_XI_INT_MASK (XLAT_XI_INT3 | XLAT_XI_INT_IMM)
/* Decoded helpers, in XO_INTERP's sub and the ordinary thunk payload.
 * Not interpreted as flags for XLAT_XI_STRING or XLAT_XI_STI_POP. */
#define XLAT_XI_OUTS       0x20u
#define XLAT_XI_IRET       0x40u
#define XLAT_XI_OUTS_WORD  0x80u
#define XLAT_XI_DIRECT_MASK (XLAT_XI_INT_MASK | XLAT_XI_OUTS | XLAT_XI_IRET)
/* Bits 8..11 carry the decoded length; bit 15 is the continuation.
 * The low bits of a native string call encode operands, not INT flags. */
#define XLAT_XI_STRING     0x1000u
#define XLAT_XI_STI_POP    0x2000u
#define XLAT_XS_STOS       1u
#define XLAT_XS_REP        2u
#define XLAT_XS_SIZE_SHIFT 3u
#define XLAT_XS_SEG_SHIFT  5u
uint32_t xlat_interp_one(xlat_rt_t *rt, uint32_t flags);

/* Try a checked nonblocking native ROM entry at rt->cs:ip after a
 * translated far transfer. False: no guest instruction executed. */
bool xlat_try_native_escape(xlat_rt_t *rt);

/* Dynamic three-byte INT/RETF thunks in conventional RAM. No saved
 * source or assumed vector; check the live bytes at each dispatch. */
static inline unsigned xlat_thunk_kind(const xlat_rt_t *rt, uint32_t key)
{
#if defined(XLAT_HOST_TEST)
    (void)rt; (void)key;
#else
    const uint16_t ip = (uint16_t)key;
    const uint32_t a = ((key >> 16) << 4) + ip;
    if (a >= rt->mem_size)
        return 0;
    if (rt->mem[a] == 0xcdu && ip <= 0xfffdu &&
        rt->mem_size - a >= 3u && rt->mem[a + 2u] == 0xcbu)
        return 1;
    if (rt->mem[a] == 0xcbu && ip >= 2u && rt->mem[a - 2u] == 0xcdu)
        return 2;
#endif
    return 0;
}
bool xlat_try_native_thunk(xlat_rt_t *rt, unsigned kind);

/* For xlat_interp_one(): consume pending address-specific writes and
 * reject a running region that was invalidated. */
bool xlat_region_still_valid(xlat_rt_t *rt);

/* Native stack left (bytes) and the margin needed before translating or
 * interpreting from translated code. */
uint32_t xlat_stack_free(void);
#define XLAT_STACK_NEEDED 1024u

/*
 * Entry points XRIP's taken branches (jump_relative: Jcc, JMP, CALL, LOOP)
 * look up: a hashed bit per linear address of a loop head or region entry.
 * A set bit ends the interpreter burst early so the adapter can enter the
 * translated code (xrip_step_cpu); a false hit only costs a lookup.
 */
#include "xlat_write.h"

/* Hot CALL targets (near, far, r/m) seen by XRIP: a target reaching
 * XLAT_CALL_HOT calls in its slot requests a cut (the caller sets
 * rt->fn_key), so a function without a loop can get a region. Further
 * cuts are spaced out until the cache acknowledges the request; later
 * calls reach it through xlat_entry_map, its return sites get regions as hot
 * region exit targets (xlat_run). Cleared with the cache. XLAT_TRACES: CMake
 * XLAT_TRACES (regions without a loop, xlat_internal.h). */
#ifndef XLAT_TRACES
#define XLAT_TRACES 1
#endif
#define XLAT_CALL_SLOTS 128u
#define XLAT_CALL_HOT   32u
#define XLAT_CALL_RESCAN 8u
#define XLAT_CALL_ACK   UINT8_MAX
extern uint32_t xlat_call_key[XLAT_CALL_SLOTS];
extern uint8_t xlat_call_count[XLAT_CALL_SLOTS];
extern bool xlat_call_queue_blocked;
static inline bool xlat_call_hot(uint32_t linear)
{
    if (!XLAT_TRACES || xlat_call_queue_blocked)
        return false;
    const uint32_t h = (linear * 0x9e3779b1u) >> 25;
    if (xlat_call_key[h] != linear) {
        xlat_call_key[h] = linear;
        xlat_call_count[h] = 1;
        return false;
    }
    const uint32_t n = xlat_call_count[h];
    if (n == XLAT_CALL_ACK)
        return false;
    const uint8_t next = n + 1 == XLAT_CALL_HOT + XLAT_CALL_RESCAN ? XLAT_CALL_HOT : n + 1;
    xlat_call_count[h] = next;
    return next == XLAT_CALL_HOT;
}

static inline void xlat_call_ack(uint32_t linear)
{
    const uint32_t h = (linear * 0x9e3779b1u) >> 25;
    if (xlat_call_key[h] == linear)
        xlat_call_count[h] = XLAT_CALL_ACK;
}

static inline void xlat_call_rearm(uint32_t linear)
{
    const uint32_t h = (linear * 0x9e3779b1u) >> 25;
    if (xlat_call_key[h] == linear && xlat_call_count[h] == XLAT_CALL_ACK)
        xlat_call_count[h] = XLAT_CALL_HOT - 1;
}

#define XLAT_MAP_BITS 8192u
extern uint8_t xlat_entry_map[XLAT_MAP_BITS / 8];
static inline uint32_t xlat_map_index(uint32_t linear)
{
    return (linear ^ (linear >> 13)) & (XLAT_MAP_BITS - 1u);
}
static inline bool xlat_map_test(uint32_t linear)
{
    const uint32_t i = xlat_map_index(linear);
    if ((xlat_entry_map[i >> 3] >> (i & 7u)) & 1u)
        return true;
#if XLAT_PRECOMPILE
    if (xlat_load_page_test(linear))
        return xlat_load_target(linear);
#endif
    return false;
}

/* XLAT_LOG: histogram bucket of a duration in us (see xlat_stats_t). */
static inline uint32_t xlat_us_bucket(uint32_t us)
{
    uint32_t b = 0;
    for (uint32_t lim = 50; b < 7 && us >= lim; lim <<= 1)
        ++b;
    return b;
}

/* XLAT_LOG: the device service after a CPU burst took us microseconds. */
void xlat_note_service(uint32_t us);

/* Helper called by generated code: x86 condition code cc on the lazy flags. */
uint32_t xlat_rt_cond(xlat_rt_t *rt, uint32_t cc);

/* Flags left pending by generated code: lazy_op has XLAT_LAZY_PENDING set,
 * lazy_dst / lazy_src hold the operands (<< shift; LOGIC: the result in
 * both) of the operation lazy_op & 0x7e, the result and CF are not stored
 * (CF is, with XLAT_LAZY_KEEP_CF). While generated code runs, lazy_cf is
 * also CF when lazy_op is 0 (xlat_run, the helpers keep it so): INC / DEC
 * and ADC / SBB read it there.
 * xlat_rt_pending() completes the lazy state (XRIP's kinds never set the
 * bit). xlat_run() returns, and the helpers read, completed flags only. */
#define XLAT_LAZY_PENDING 0x80u
#define XLAT_LAZY_KEEP_CF 0x01u   /* pending INC / DEC: lazy_cf is its CF already */
void xlat_rt_pending(xlat_rt_t *rt);

/* The thunk's interpreter call: xlat_rt_pending(), then xlat_interp_one(). */
uint32_t xlat_interp_call(xlat_rt_t *rt, uint32_t flags);

/* Helper called by generated code: shift / rotate (group 2) of value with
 * XRIP's flag results in rt. ctl = operation | 16-bit << 3 | count << 8. */
uint32_t xlat_rt_shift(xlat_rt_t *rt, uint32_t value, uint32_t ctl);

/* Helper called by generated code: MUL / IMUL / DIV / IDIV as XRIP; see
 * xlat_cache.c for ctl and axdx. High word of the result: 1 on #DE. */
uint64_t xlat_rt_muldiv(xlat_rt_t *rt, uint32_t ctl, uint32_t operand, uint32_t axdx);

/* Helper called by generated code (PUSHF, LAHF, SAHF): resolves the lazy
 * flags in rt as XRIP's flags_now() and returns rt->eflags. */
uint32_t xlat_rt_resolve(xlat_rt_t *rt);

/* Helper for POPF: TF, IOPL or NT changes fall back to XRIP;
 * IF changes alone do not create an interrupt shadow. */
uint32_t xlat_rt_popf(xlat_rt_t *rt, uint32_t value);

/* Helper called by generated code for REP MOVS / REP STOS (DF clear): the
 * whole run at once when it is in direct memory (fast or upper, xlat_rt_t),
 * neither offset wraps and the destination holds no translated code
 * (xlat_code_map). src: linear address of DS:SI (MOVS) or the value (STOS),
 * dst: of ES:DI, ctl: CX | bytes << 16 | XLAT_REP_STOS | the source
 * segment << XLAT_REP_SEG_SHIFT. Returns elements transferred (possibly
 * partial at an IRQ/deadline), or 0 before any write. Caller updates SI,
 * DI and CX. Each internal chunk has at most XLAT_REP_CHUNK elements. */
#define XLAT_REP_CHUNK 256u
#define XLAT_REP_STOS      (1u << 19)
#define XLAT_REP_SEG_SHIFT 20
/* Low half: completed elements. A partial run with this bit set must
 * yield at the REP IP, not enter the synchronized memory helper. */
#define XLAT_REP_YIELD (1u << 16)
uint32_t xlat_rt_rep(xlat_rt_t *rt, uint32_t src, uint32_t dst, uint32_t ctl);
/* Explicit operands: no GPR spill, decoder or XRIP state synchronization.
 * A zero/partial count leaves the remaining elements for the slow path. */
uint32_t xlat_rt_string_fast(xlat_rt_t *rt, uint32_t src, uint32_t dst, uint32_t ctl);
/* The decoded scalar memory path: same XRIP bus reads, without its CPU
 * context. Writes are admitted only for verified direct RAM or VGA.
 * 0: refused before effects; 1: done; 2: done, redispatch after SMC. */
#define XLAT_MEM_REDISPATCH 2u
uint32_t xlat_bus_read(uint32_t address, unsigned bytes);
uint32_t xlat_rt_bus_write(xlat_rt_t *rt, uint32_t address, uint32_t value, unsigned bytes);
uint32_t xlat_rt_bus_add(xlat_rt_t *rt, uint32_t address, uint32_t value, unsigned bytes);
uint32_t xlat_rt_bus_pop(xlat_rt_t *rt, uint32_t release, uint32_t far_ret);
uint32_t xlat_rt_string_ready(xlat_rt_t *rt);
/* Only called for accesses wholly within A0000..BFFFF. */
uint32_t xlat_vga_read(uint32_t address, unsigned bytes);
void xlat_vga_write(uint32_t address, uint32_t value, unsigned bytes);
/* STI + POP DS/ES, direct stack only. Returns the XLAT_IO_* status,
 * or zero before changing any state (synchronized fallback). */
uint32_t xlat_rt_sti_pop(xlat_rt_t *rt, uint32_t seg);

/* A write of [addr, last] by generated code into a block xlat_code_map
 * marks (the trampoline's checks, when rt->gap / rt->hit do not decide):
 * 1 when it meets the x86 bytes of a live region (rt->hit set to that
 * run), else 0 (rt->gap set to the gap around it, within its 4 KiB). */
uint32_t xlat_rt_gap(uint32_t addr, uint32_t last, xlat_rt_t *rt);

/* Helper called by generated code for an x87 instruction (and FWAIT), the
 * memory operand's linear address already checked (fast memory, no
 * translated code there). Provided by the CPU core (fpu_exec1/2 as XRIP's
 * escape): returns 0 when XRIP must do it instead (CR0.EM/TS: #NM); nothing
 * is done then. FNSTSW AX writes rt->gpr[0]'s low half. */
#define XLAT_FPU_MEM   0x200u     /* ctl: op | group << 3 | rm << 6 | ... */
#define XLAT_FPU_WAIT  0x400u
uint32_t xlat_rt_fpu(xlat_rt_t *rt, uint32_t ctl, uint32_t addr);

/* I/O and IF helper. Unsafe OUT falls back before any side effect.
 * XLAT_IO_BOUNDARY means the instruction completed and XRIP must take over
 * at the next IP (pending IRQ or STI shadow). SET_IF is only for POPF. */
#define XLAT_IO_OUT    0x00100000u
#define XLAT_IO_CLI    0x00200000u
#define XLAT_IO_STI    0x00400000u
#define XLAT_IO_SET_IF 0x00800000u
#define XLAT_IO_DONE   0x00010000u
#define XLAT_IO_BOUNDARY 0x00020000u
uint32_t xlat_rt_io(xlat_rt_t *rt, uint32_t ctl, uint32_t value);

#ifdef __cplusplus
}
#endif

#endif
