/*
 * murm386 xlat: resident translation cache and burst-boundary dispatcher.
 *
 * Everything lives in one block allocated on first use: tables, the
 * translator's working context and the code arena. On the device the block is
 * a native PSRAM span (the pool ELF applications run from), not heap: the
 * SRAM heap is small and pico malloc() panics instead of returning NULL. If no
 * span is available the translator stays off.
 *
 * The arena after the trampoline is a ring: each region takes one chunk (its
 * code, then the copies of its x86 bytes), placed at the ring head. A
 * translation that does not fit in the free space at the head reports the
 * size it needs; just the chunks in that many bytes ahead of the head are
 * evicted (from the ring start when the arena ends sooner), the oldest
 * translations first. Evicting a region drops its entries and rebuilds the entry and code maps
 * from the regions left. Only xlat_flush() drops everything.
 *
 * Hot spots are found by sampling: xlat_run() is called at the start of every
 * XRIP burst, and an entry point seen there XLAT_HOT_THRESHOLD times in a row
 * (same hash slot) is translated. A region that ran to its budget stops at a
 * back edge, i.e. at a region entry, so the next burst re-enters it at once.
 */
#include <string.h>

#include "xlat_internal.h"
#if FAST16_JIT
#include "../../xrip386/fast16_jit.h"
#include "../../vga.h"
#include "../../xrip386/lent_code.h"
#if VGA_LENDS
#if defined(XLAT_HOST_TEST)
#include "hardware/structs/timer.h"
#else
#include "hardware/timer.h"
#endif
#define ROOM_COPY VGA_LENT_BYTES        /* of the display memory lent to the traces */
#else
#define ROOM_COPY 0u
#endif
#endif
#include <limits.h>
#if XLAT_PM32
#include "pm32_cache.h"
#endif
#if XLAT_MPU
#include "pm32_mpu.h"
#endif
#if XLAT_WORKLOAD_PROFILE
#include "workload.h"
#endif
#include "../../xrip386/click_profile.h"
#include "stream_trace.h"
#if PC_SAMPLE && !defined(XLAT_HOST_TEST)
#include "../../pcsample.h"
#endif

xlat_stats_t xlat_stats;
uint8_t xlat_run_miss;
uint8_t xlat_policy = XLAT_POLICY_DEFAULT;
#if XLAT_LOG
#define RUN_MISS(w) (xlat_run_miss = (uint8_t)(w))
#else
#define RUN_MISS(w) ((void)0)
#endif

typedef struct {
    uint32_t cs_base;
    uint32_t chunk_lo, chunk_hi;   /* L2 code, source copies, relocation records */
    uint32_t data_off;
#if XLAT_SRAM_ARENA_SIZE
    uint32_t code_len, sram_off, sram_heat, sram_cost;
    /* Hash buckets of this region's published entries. Both link banks
     * use the same hash; no reverse index maintenance on the hot path. */
    uint32_t sram_link_mask[XLAT_LINK_SLOTS / 32u];
    uint16_t n_reloc;
#endif
    uint32_t lo, span;
    uint16_t cs;
    uint16_t n_runs;
    uint16_t ip;           /* the entry point it was built from */
    uint8_t held;          /* the slot holds a chunk (live, cold or invalidated) */
    uint8_t live;
    uint8_t cold;          /* dropped: too little runs per entry (see xlat_run) */
    uint8_t fn;            /* a region without a loop (trace): the fewest native
                              instructions an entry runs (charged on entry) */
    uint32_t entries;
    uint32_t insns;        /* instructions charged at its back edges */
    uint32_t us;           /* time inside it (rt->clock), entries included */
    uint32_t judged_us, judged_insns;  /* XLAT_POLICY_FASTER: us, insns at the last look */
    uint32_t sides;        /* instructions sent to XRIP for memory outside fast memory */
    uint32_t exits[XLAT_EXIT_COUNT];
    uint32_t mem_size;     /* rt->mem_size it was built for (reads compare with it) */
    uint8_t trace_min;     /* xlat_translate's trace_min it was built with */
    uint8_t n_extra;       /* entry points added (add_entry) */
    uint16_t extra[XLAT_EXTRA_MAX];
#if XLAT_PRECOMPILE && XLAT_LOG
    bool precompiled;
    uint32_t startup_seq;
#endif
} region_t;

#define XLAT_PAGES 4096u   /* XLAT_LOG: xlat_prof_page() pages (256 bytes) of the first MiB */

typedef struct {
    uint32_t key;          /* cs << 16 | ip */
    uint32_t code_off;     /* arena offset of the entry label */
    uint16_t region;
    uint8_t used;          /* E_* */
} entry_t;

/* entry_t.used: E_FREE ends a probe chain, E_DEAD (an evicted region's
 * entry) does not; E_MARK: set in xlat_entry_map. */
enum { E_FREE = 0, E_DEAD = 1, E_LIVE = 2, E_MARK = 4 };

typedef struct {
    uint32_t key;
    uint8_t count;         /* samples in a row; after a reject: samples since */
    uint8_t reject;        /* HOT_* */
    uint8_t why;           /* XLAT_RJ_* of the reject */
} hot_t;

/* HOT_RETRY allows another request after XLAT_REJECT_RETRY more samples.
 * HOT_FINAL leaves the entry to XRIP. */
enum { HOT_NONE = 0, HOT_RETRY = 1, HOT_FINAL = 2 };

/* In order of increasing priority, FIFO within each priority. */
enum { COMPILE_BURST, COMPILE_RETRY, COMPILE_EXIT, COMPILE_CALL };

typedef struct {
    uint32_t key;
    uint8_t kind, why;
} compile_request_t;



/* XLAT_LOG: hot entry points that got no region, the most often seen kept. */
#define XLAT_REJ_SLOTS 16
#define XLAT_REJ_BYTES 32
typedef struct {
    uint32_t key;
    uint32_t hits;          /* bursts that started there afterwards */
    uint8_t why, n, n_interp, used;
    uint8_t b[XLAT_REJ_BYTES];
} rej_t;

/* PSRAM directory: one bit per held region for each guest 4-KiB page.
 * The span is conservative; the source runs decide exact overlap. */
#define REGION_PAGE_SHIFT 12u
#define REGION_PAGE_COUNT (0x110000u >> REGION_PAGE_SHIFT)
#define REGION_WORDS ((XLAT_MAX_REGIONS + 31u) / 32u)

#if XLAT_HLE
#define HLE_HINTS 32u
#define HLE_WAYS 4u
#define HLE_SETS (HLE_HINTS / HLE_WAYS)
typedef struct {
    uint32_t key;
    uint8_t kind;           /* 0: empty; otherwise catalogue ID */
    uint8_t len;            /* exact protected byte count, existing padding */
#if XLAT_MPU
    /* While the MPU region with this token covers the body, a call needs
     * no signature comparison (see xlat_rt_hle_link). */
    uint8_t mpu_slot, mpu_heat;
    uint32_t mpu_token;
#endif
} hle_binding_t;
#endif

typedef struct {
    xlat_arena_t arena;
#if XLAT_PM32
    uint32_t rm16_full_size; /* zero while no tail is loaned */
    bool pm32_return;
#endif
#if FAST16_JIT && FAST16_STATS
    void *stats;            /* fast16_stats_memory(), in the same span */
#endif
    region_t region[XLAT_MAX_REGIONS];
    uint32_t page_regions[REGION_PAGE_COUNT][REGION_WORDS];
#if !XLAT_LINK_STAMPS_SRAM
    uint32_t last[XLAT_MAX_REGIONS];  /* PSRAM fallback for small SRAM builds */
#endif
#if XLAT_LINK_PRIMARY_SRAM
    xlat_link_t link[XLAT_LINK_SLOTS];    /* secondary bank only */
#else
    xlat_link_t link[XLAT_LINK_ENTRIES];  /* both banks, contiguous */
#endif
    uint32_t seq;           /* xlat_run() region entries so far */
    uint32_t ring_lo;       /* first byte after the trampoline */
    uint32_t head;          /* where the next chunk goes */
    uint32_t free_end;      /* cached window_end(), zero means recompute */
    uint32_t held_bytes;    /* sum of all held chunks, including invalidated */
    uint32_t free_slots[REGION_WORDS];
#if XLAT_SRAM_ARENA_SIZE
    uint32_t sram_slots[REGION_WORDS];
    uint32_t sram_start, sram_head, sram_used;
    uint32_t sram_copies, sram_evictions, sram_promotions, sram_fail, sram_copy_us;
    int32_t sram_credit;
    uint32_t sram_promote_us, sram_scan_us, sram_reloc_us, sram_link_us;
    uint32_t sram_link_checks;
#endif
#if XLAT_PRECOMPILE
    xlat_image_t image;
#endif
#if XLAT_HLE
    hle_binding_t hle_bindings[HLE_HINTS];
    uint32_t hle_sets_used;  /* conservative bitmap, cleared on cache reset */
#if XLAT_LOG || defined(XLAT_HOST_TEST)
    uint32_t hle_linked;
#endif
#if XLAT_LOG
    uint32_t hle_registered, hle_prepared, hle_calls, hle_insns, hle_refused, hle_us;
    uint32_t hle_kind_calls[XLAT_HLE_KINDS], hle_kind_us[XLAT_HLE_KINDS];
    uint32_t hle_huff_insns, hle_huff_bytes;
    uint32_t hle_stale;
#endif
#endif
    uint8_t *mem;
    uint32_t mem_size;      /* guest memory of the last xlat_run() */
    entry_t entry[XLAT_ENTRY_SLOTS];
    hot_t hot[XLAT_HOT_SLOTS];       /* burst-start samples */
    hot_t exit_hot[XLAT_HOT_SLOTS];  /* untranslated region exit targets */
    xlat_region_out_t out;  /* translator output, kept here to spare the stack */
    void *ctx;              /* translator working memory */
    compile_request_t queue[XLAT_COMPILE_QUEUE];
    unsigned queued;
    uint8_t compile_blocked;       /* priorities denied since the last dequeue */
    int32_t compile_credit;        /* microseconds of guest work, debt if negative */
    uint32_t compile_burst;        /* at most one compiler job per CPU burst */
    /* One unpublished region owns the free arena window. Lives in PSRAM. */
    struct {
        xlat_rt_t rt;
        compile_request_t request;
        uint32_t need, old_lo;
        uint16_t ip, extra[XLAT_EXTRA_MAX];
        int trace_min, n_extra, attempt, old_slot;
        bool pending, started;
#if XLAT_STACKFUL
        bool result, full;  /* written by the PSP worker, never caller MSP */
#endif
#if XLAT_LOG
        uint32_t quanta, us;
#endif
    } job;
#if XLAT_LOG
#if XLAT_PRECOMPILE
    uint32_t startup_used;
#endif
    /* Per-length counts for successful runtime publications, including ones without T dumps.
     * state_t is allocated in PSRAM; no new resident SRAM tables. */
    struct {
        uint32_t built, first, quanta, us, arm, final_us;
    } compile_len[XLAT_MAX_INSNS + 1];
    char *log;              /* text kept until the next safe point (xlat_log_write) */
    uint32_t log_len;
    uint32_t log_lost;      /* bytes that did not fit */
    uint32_t log_skipped;   /* region dumps left out (XLAT_LOG_RESERVE) */
    rej_t rej[XLAT_REJ_SLOTS];
    uint32_t rej_why[XLAT_RJ_COUNT];
    uint32_t page[XLAT_PAGES + 1];  /* xlat_prof_page: 256-byte pages of 1 MiB, then above */
    /* Region counters at the window start (xlat_log_mark_service): the C
     * lines at its end are the window's own counts. */
    struct {
        uint32_t entries, insns, us, sides, exits[XLAT_EXIT_COUNT];
    } base[XLAT_MAX_REGIONS];
    bool base_on;
#endif
} state_t;

#ifndef XLAT_LOG
#define XLAT_LOG 0
#endif
#define XLAT_LOG_SIZE (XLAT_LOG ? 32768u : 0u)
#if XLAT_LOG && PC_SAMPLE && !defined(XLAT_HOST_TEST)
#define XLAT_PC_LOG_EXTRA 8192u
#else
#define XLAT_PC_LOG_EXTRA 0u
#endif
#if XRIP_CLICK_PROFILE
#define XLAT_CLICK_LOG_EXTRA 8192u
#else
#define XLAT_CLICK_LOG_EXTRA 0u
#endif
#if AUDIO_TRACE
#include "audio_trace.h"
#if defined(NO_PAGING)
/* ~30 lines + the events, then the guest I/O ring as "AU io" lines */
#define XLAT_AUDIO_LOG_EXTRA (4096u + AT_IO * AT_IO_LINE)
#else
#define XLAT_AUDIO_LOG_EXTRA 4096u /* ~30 lines + the events */
#endif
#else
#define XLAT_AUDIO_LOG_EXTRA 0u
#endif
/* The region dumps (T lines, C lines of evicted regions) stop this far
 * from the end: the summary at the program's exit always fits. */
#define XLAT_LOG_RESERVE (8192u + XLAT_MAX_INSNS * 112u)

#define ALIGN8(n) (((n) + 7u) & ~(size_t)7u)

#if XLAT_ARENA_SIZE > 0x800000
#error "XLAT_ARENA_SIZE: the B.W / BL from the arena end to the trampoline reach 16 MiB"
#endif

static state_t *st;
static bool disabled;
/* Run-time sizes (xlat_set_arenas); the build options are the defaults. */
/* KiB in 16 bits: 5 bytes of SRAM with release_pending. */
static uint16_t cfg_arena_kb = XLAT_ARENA_SIZE >> 10;
#define cfg_arena ((uint32_t)cfg_arena_kb << 10)
_Static_assert((XLAT_ARENA_MAX >> 10) <= 0xffffu && (XLAT_ARENA_SIZE & 1023u) == 0, "cfg_arena_kb");
#if XLAT_PM32
#ifndef XLAT_PM32_ARENA_SIZE
#define XLAT_PM32_ARENA_SIZE (256u * 1024u)
#endif
static uint16_t cfg_pm32_kb = XLAT_PM32_ARENA_SIZE >> 10;
uint32_t xlat_pm32_arena_cap(void) { return (uint32_t)cfg_pm32_kb << 10; }
#endif
static bool release_pending;
static unsigned native_depth;
static unsigned native_guests;  /* the depth of the one that runs guest programs itself, or 0 */
static bool native_tells;       /* it tells of the code that it writes: xlat_native_tells() */
#if XLAT_LINK_PRIMARY_SRAM
/* Authoritative primary bank, not a copy of the PSRAM table. Main SRAM
 * (ordinary BSS), deliberately outside RAM_4_EXT and its stack reserve. */
static xlat_link_t primary_sram[XLAT_LINK_SLOTS] __attribute__((aligned(16)));
#endif
static inline __attribute__((always_inline)) xlat_link_t *link_bank(unsigned bank)
{
#if XLAT_LINK_PRIMARY_SRAM
    return bank ? st->link : primary_sram;
#else
    return st->link + bank * XLAT_LINK_SLOTS;
#endif
}

static void clear_links(void)
{
    for (unsigned bank = 0; bank < 2u; ++bank) {
        xlat_link_t *l = link_bank(bank);
        for (unsigned slot = 0; slot < XLAT_LINK_SLOTS; ++slot)
            l[slot].key = UINT32_MAX;
    }
}
#if XLAT_LINK_STAMPS_SRAM
/* One frequently written word per region, shared by direct and linked
 * entries. Keep it off XIP; the full 32-bit sequence and LRU semantics
 * are unchanged. This is not part of the RAM_4_EXT code arena. */
static uint32_t last_sram[XLAT_MAX_REGIONS];
#endif
static inline __attribute__((always_inline)) uint32_t *region_last(void)
{
#if XLAT_LINK_STAMPS_SRAM
    return last_sram;
#else
    return st->last;
#endif
}
#if XLAT_SRAM_ARENA_SIZE
#if defined(XLAT_HOST_TEST)
static uint8_t *sram_arena;  /* executable mapping supplied by host test */
#else
static uint8_t sram_arena[XLAT_SRAM_ARENA_SIZE]
#ifdef MURM_EXT_HOST
    __attribute__((section(".bss.ext_host_jit"), aligned(8)));
#elif XLAT_L1_MAIN_RAM
    __attribute__((aligned(8)));     /* main SRAM (XLAT_L1_MAIN_RAM) */
#else
    __attribute__((section(".bss.ram_4_ext.xlat_arena"), aligned(8)));
#endif
#endif
#endif
/* Non-NULL only while xlat_run owns this runtime state. */
static xlat_rt_t *gap_rt;
static bool flush_pending;
static void gap_reset(void);
#if XLAT_PRECOMPILE
#include "xlat_load_registry.h"
#endif
/* Secondary negative cache. The existing ARM fast path still uses its
 * single hot gap; a miss here need not walk any PSRAM region metadata. */
#define GAP_RECENT 8u
static struct { uint32_t lo, hi; } gap_recent[GAP_RECENT];
static unsigned gap_next;

#if !FAST16_JIT || defined(XLAT_HOST_TEST)      /* (else fast16_jit.c has it) */
uint8_t xlat_entry_map[XLAT_MAP_BITS / 8];
#endif
uint8_t xlat_code_map[XLAT_CODE_MAP_BYTES];
uint32_t xlat_write_lo, xlat_write_hi;
uint32_t xlat_call_key[XLAT_CALL_SLOTS];
uint8_t xlat_call_count[XLAT_CALL_SLOTS];
bool xlat_call_queue_blocked;

#if defined(XLAT_HOST_TEST)
void *xlat_test_calloc(size_t size);   /* executable, zeroed */
void *xlat_test_near(size_t size);     /* the same, in the reach of a BL from the program */
#include <sys/mman.h>
/* (whole pages: any use of a block after it was given back is a fault) */
static uint8_t *test_block;
static size_t test_block_size;
static void *XLAT_ALLOC(size_t size)
{
    test_block_size = size;
    return test_block = xlat_test_calloc(size);
}
static void XLAT_FREE(void)
{
    if (test_block) mprotect(test_block, (test_block_size + 4095u) & ~4095u, PROT_NONE);
    test_block = NULL;
}
#if FAST16_JIT
#define TEST_STACKS (256u * 1024u)
bool xlat_test_stacks;                  /* a native program has its stack there */
static void *test_stacks(uint32_t size, bool back)
{
    static uint8_t *arena;
    if (!arena) arena = xlat_test_calloc(TEST_STACKS);
    if (back || xlat_test_stacks || size > TEST_STACKS) {
        if (back) mprotect(arena, TEST_STACKS, PROT_NONE);
        return NULL;
    }
    mprotect(arena, TEST_STACKS, PROT_READ | PROT_WRITE);
    return arena;
}
#define fdos_native_stack_arena_idle(size) test_stacks(size, false)
#endif
static uint32_t stack_free(void)
{
    return 0xffffffffu;
}
#else
#include "core0_stack.h"
#include "board_config.h"
#include "../psram_alloc.h"
#include "../psram_layout.h"

/* Span owner: not a segment any DOS process can have. */
#define XLAT_SPAN_OWNER 0xffffu

static void *XLAT_ALLOC(size_t size)
{
    fdos_psram_span *span =
        fdos_native_span_reserve(XLAT_SPAN_OWNER, (uint32_t)((size + 1023u) & ~(size_t)1023u));
    if (!span)
        return NULL;
    return (void *)((uintptr_t)PSRAM_BASE_ADDR + FDOS_XMS_EMB_BASE_PHYS + span->base);
}
static void XLAT_FREE(void)
{
    fdos_native_span_release_owner(XLAT_SPAN_OWNER);
}

/* Native stack left below SP, as native_stack_free() in task.c: the core-0
 * stack bounds, or MSPLIM where native DOS/WINN switched stacks. */
static uint32_t stack_free(void)
{
    uint32_t sp, floor = (uint32_t)core0_stack_floor_runtime;
    __asm volatile("mov %0, sp" : "=r"(sp));
    if (sp < floor || sp > core0_stack_top_runtime) {
        __asm volatile("mrs %0, msplim" : "=r"(floor));
        if (!floor)
            return 0;
    }
    return sp > floor ? sp - floor : 0;
}
#endif

/* Translating needs about 0.5 KiB of stack beyond xlat_run(); keep the same
 * margin the DOS EXEC guard keeps for whatever runs after us
 * (XLAT_STACK_NEEDED, xlat.h). */
uint32_t XLAT_SRAM9_FN(xlat_stack_free)(void)
{
    return stack_free();
}

#if XLAT_PM32
static __attribute__((noinline)) bool ready(bool optional);
/* Loan only a tail of the existing RM16 span, never a second XMS span.
 * Keep 64 KiB for RM16 plus its independent SRAM mirror. The PM32 request
 * is a cap, not an all-or-nothing size or a power-of-two requirement. */
void *xlat_pm32_alloc(size_t metadata, uint32_t minimum, uint32_t *arena_size)
{
    const uint32_t rm16_min=64u*1024u;
    if (gap_rt || flush_pending || release_pending || !arena_size || *arena_size<minimum ||
        (!st && !ready(true)) || st->rm16_full_size || st->arena.size<rm16_min)
        return NULL;
    const size_t room=(st->arena.size-rm16_min)&~(size_t)7u;
    if (metadata>room || minimum>room-metadata)
        return NULL;
    uint32_t size=(uint32_t)((room-metadata)&~(size_t)7u);
    if (size>*arena_size) size=*arena_size;
    if (size<minimum) return NULL;
    const size_t bytes=ALIGN8(metadata+size);
    const uint32_t new_size=(st->arena.size-(uint32_t)bytes)&~7u;
    st->rm16_full_size=st->arena.size;
    st->arena.size=new_size;
#if FAST16_JIT
    jit16_lent=true;
#endif
    /* Cancel suspended compiler work and discard all RM16 code pointers
     * before exposing the tail. PM32 is not published yet. */
    xlat_flush();
    *arena_size=size;
    return st->arena.base+new_size;
}
uint8_t *xlat_pm32_sram(uint32_t *size)
{
    *size=0;
#if XLAT_SRAM_ARENA_SIZE
    if(st && st->rm16_full_size && !gap_rt && !st->sram_start) {
        *size=XLAT_SRAM_ARENA_SIZE;
        return sram_arena;
    }
#endif
    return NULL;
}
#endif

#if FAST16_JIT
/* The L1 for the traces of fast16 (fast16_jit.c): while no PM32 code is in it
 * (jit16_lent) and this translator is off (JITMODE 2). They mark their x86
 * code in xlat_code_map: whoever clears that calls jit16_flush(). */
bool jit16_lent;
#if VGA_LENDS
static void traces_home(uint8_t *l1, uint32_t size);
static void room_wait_anew(void);
#else
#define traces_home(l1, size) ((void)0)
#define room_wait_anew() ((void)0)
#define traces_room_back() ((void)0)
#endif
static uint8_t *jit16_home(void)
{
#if defined(XLAT_HOST_TEST)
    static uint8_t *code;               /* in the reach of a BL */
    if (!code) code = xlat_test_near(XLAT_SRAM_ARENA_SIZE);
#elif XLAT_SRAM_ARENA_SIZE
    uint8_t *const code = sram_arena;
#else
    uint8_t *const code = NULL;
#endif
    traces_home(code, XLAT_SRAM_ARENA_SIZE);
    room_wait_anew();
    return code;
}
uint8_t *jit16_arena(uint32_t *size)
{
    xlat_release_due();                 /* the older translator's block */
    *size = XLAT_SRAM_ARENA_SIZE;
    return jit16_home();
}
#if FAST32
#if defined(XLAT_HOST_TEST)
void fast32_test_arena(int which);      /* tools/fast16_test/stub/fast32_arena.h */
#endif
bool fast32_loaded, fast32_paged, fast32_16;
#define FAST32_TRACES (fast32_loaded && !fast32_16)     /* those of jit32_...(), not of jit16_...() */
#if VGA_LENDS
/* ---- the last part of the display memory for the traces instead of the L1 ----
 * When the traces fill the L1 and nothing shows that part. It goes back when
 * something does, or the guest is there so often that the copy in PSRAM costs
 * more than the traces gain, then each time for longer. */
#define ROOM_BUSY 200u                  /* accesses in a ms */
#ifndef ROOM_WAIT
#define ROOM_WAIT (1u << 20)            /* us */
#define ROOM_WAIT_MAX (64u << 20)
#endif
static uint32_t room_next, room_wait, room_from, room_less;     /* us */
#if FAST16_STATS
static uint32_t room_at;
#endif
static bool room_lent, room_never;
static uint8_t *traces_block;
static uint8_t *room_copy(void) { return traces_block + JIT32_MEMORY; }
static uint32_t room_begins;            /* in the display memory */
static uint8_t *room_l1;                /* what the traces have otherwise */
static uint32_t room_l1_size;
#if LENDS_CODE
#define LENT_LEAST 0x20000u             /* what the traces must have beside it */
#if defined(LENT_CODE_TEST)
unsigned lent_codes;
#endif
/* The functions of lent_code.h to there. A BL or B.W out of them would go
 * wrong: none, then. (What is between the functions reads as instructions, too,
 * but not as such ones) */
static bool lend_code(uint8_t *place, uint32_t size)
{
    const uint32_t by = (uint32_t)(uintptr_t)place - (uint32_t)(uintptr_t)__start_lent_text;
    const uint16_t *const code = (const uint16_t *)(const void *)place;
    xlat_memcpy(place, __start_lent_text, size);
    for (uint32_t k = 0; k + 1u < size / 2u; ++k) {
        const uint32_t a = code[k];
        if (a < 0xE800u) continue;                                      /* 16 bits */
        const uint32_t b = code[++k];
        if (a >> 11 != 0x1Eu || (b & 0x9000u) != 0x9000u || ((k & 1u) && b == 0xFFFFu)) continue;       /* (0xFFFFFnnn) */
        const uint32_t s = a >> 10 & 1u, i1 = ~(b >> 13 ^ s) & 1u, i2 = ~(b >> 11 ^ s) & 1u;
        const int32_t to = (int32_t)((s << 24 | i1 << 23 | i2 << 22 | (a & 0x3FFu) << 12 | (b & 0x7FFu) << 1) << 7) >> 7;
        if (2u * k + 2u + (uint32_t)to >= size) return false;
    }
    xlat_sync_code(place, size);
    fast32p_lent(by);
#if defined(LENT_CODE_TEST)
    lent_codes++;
#endif
    return true;
}
#endif
/* Other traces, from here on, or in another place */
static void traces_home(uint8_t *l1, uint32_t size)
{
    room_l1 = l1;
    room_l1_size = size;
}
static void room_wait_anew(void)
{
    room_wait = ROOM_WAIT;
    room_next = timer_hw->timerawl + (ROOM_WAIT >> 2);
}
static void traces_room_back(void)
{
    if (!room_lent) return;
#if LENDS_CODE
    if (lent_code) fast32p_lent(0);
#endif
    if (FAST32_TRACES) jit32_move(room_l1, room_l1_size);
    else jit16_move(room_l1, room_l1_size);
    vga_take_back();
    room_lent = false;
    room_next = timer_hw->timerawl + room_wait;
    if (room_wait < ROOM_WAIT_MAX) room_wait *= 2u;
}
static void lend_room(uint32_t now)
{
    uint32_t size;
    uint8_t *const place = vga_lend(room_copy(), &size);
    if (!place) return;
    room_begins = 0x40000u - size;
    room_from = room_less = now;
    room_lent = true;
#if FAST16_STATS
    room_at = now;
    fast16_stats.rooms++;
#endif
#if LENDS_CODE
    const uint32_t code = ((uint32_t)(__stop_lent_text - __start_lent_text) + 7u) & ~7u;      /* (constants are read relative to a PC that is a multiple of 4) */
    if (fast32_loaded && fast32_paged && size >= LENT_LEAST + code && lend_code(place + size - code, code)) {
        size -= code;
#if FAST16_STATS
        fast16_stats.codes++;
#endif
    }
#endif
    if (FAST32_TRACES) jit32_move(place, size);
    else jit16_move(place, size);
}
/* run_guest(), when vga_lent_look is set and no trace is on the stack */
void traces_room(void)
{
    vga_lent_look = false;
    if (!fast32_loaded && (!jit16_on || jit16_lent)) return;
    const uint32_t now = timer_hw->timerawl;
    if (room_lent) {
        bool busy = false;
#if FAST16_STATS
        fast16_stats.room_us += now - room_at;
        room_at = now;
#endif
        if (now - room_from > 100000u) {
            busy = vga_lent_accesses > (now - room_from) / 1000u * ROOM_BUSY;
            vga_lent_accesses = 0;
            room_from = now;
        }
        const uint32_t begins = vga_can_lend();
        if (busy || room_never || !begins || begins > room_begins) traces_room_back();
        else if (begins == room_begins) room_less = now;
        else if (now - room_less > ROOM_WAIT) {         /* mode 13h since then: there is more */
            const uint32_t wait = room_wait;
            traces_room_back();
            room_wait = wait;
            room_next = now;
            lend_room(now);
        }
        return;
    }
    if (room_never) return;
    if (!vga_can_lend()) {              /* it is shown, maybe for each third frame only */
        if ((int32_t)(room_next - now) < (int32_t)room_wait) room_next = now + room_wait;
        return;
    }
    if ((int32_t)(now - room_next) >= 0 && (FAST32_TRACES ? jit32_full() : jit16_full())) lend_room(now);
}
void vga_make_whole(bool for_good)
{
    room_never |= for_good;
    vga_lent_look = true;
    room_next = timer_hw->timerawl + room_wait;
    if (!jit16_busy) traces_room_back();        /* (else a trace may be on the stack, and it goes soon) */
}
#endif
static void fast32_traces(uint8_t *l1, uint32_t size)
{
    const uint32_t room = xlat_policy == XLAT_POLICY_FASTER ? size : 0u;
    if (fast32_16) jit16_protected_start(l1, native_guests && !native_tells ? 0u : room);
    else jit32_start(l1, room, fast32_paged);
    traces_home(l1, size);
}
/* The traces have what the interpreter leaves of the L1. */
static void fast32_flat(void)
{
#if defined(XLAT_HOST_TEST)
    static uint8_t *code;
    if (!code) code = xlat_test_near(JIT32_TEST_ARENA);
    uint8_t *const l1 = code;
    const uint32_t l1_size = JIT32_TEST_ARENA;
    fast32_test_arena(1);
#else
    extern uint8_t __fast32_start__[], __fast32_own__[], __fast32f_end__[], __fast32f_source__[];
    const uint32_t size = (uint32_t)(__fast32f_end__ - __fast32_own__);
    uint8_t *const l1 = sram_arena + ALIGN8((uint32_t)(__fast32f_end__ - __fast32_start__));
    const uint32_t l1_size = (uint32_t)(sram_arena + XLAT_SRAM_ARENA_SIZE - l1);
    xlat_memcpy(__fast32_own__, __fast32f_source__, size);
    xlat_sync_code(__fast32_own__, size);
#endif
    fast32_traces(l1, l1_size);
}
/* As that, for 16-bit code */
static void fast32_sixteen(void)
{
#if defined(XLAT_HOST_TEST)
#ifndef JIT16_TEST_ARENA
#define JIT16_TEST_ARENA JIT32_TEST_ARENA
#endif
    static uint8_t *code;
    if (!code) code = xlat_test_near(JIT16_TEST_ARENA);
    fast32_test_arena(4);
    fast32_traces(code, JIT16_TEST_ARENA);
#else
    extern uint8_t __fast32_start__[], __fast32_own__[], __fast32s_end__[], __fast32s_source__[];
    const uint32_t size = (uint32_t)(__fast32s_end__ - __fast32_own__);
    uint8_t *const l1 = sram_arena + ALIGN8((uint32_t)(__fast32s_end__ - __fast32_start__));
    xlat_memcpy(__fast32_own__, __fast32s_source__, size);
    xlat_sync_code(__fast32_own__, size);
    fast32_traces(l1, (uint32_t)(sram_arena + XLAT_SRAM_ARENA_SIZE - l1));
#endif
}
static void fast32_traces_stop(void)
{
    if (fast32_16) jit16_protected_stop();
    else jit32_stop();
}
uint8_t fast32_asked;
uint32_t fast32_ran[2];
uint32_t fast32_sixteen_many;
bool fast32_other(unsigned variant)
{
    /* Each time costs a copy of the code: not for a few instructions */
    if (jit16_busy || (variant != FAST32_16 && ++fast32_asked < 16u)) return false;
    fast32_asked = 0;
    fast32_tables_away();
    traces_room_back();
    fast32_traces_stop();
    if (fast32_16 && fast32_sixteen_many < 64u * FAST32_MANY) fast32_sixteen_many *= 2u;  /* (it goes again) */
    fast32_paged = variant == FAST32_PAGED;
    fast32_16 = variant == FAST32_16;
    fast32_ran[0] = fast32_ran[1] = 0;
    if (variant != FAST32_PAGED) {
        if (fast32_16) fast32_sixteen();
        else fast32_flat();
        return true;
    }
#if defined(XLAT_HOST_TEST)
#ifndef JIT32_TEST_PAGED
#define JIT32_TEST_PAGED JIT32_TEST_ARENA
#endif
    static uint8_t *code;
    if (!code) code = xlat_test_near(JIT32_TEST_PAGED);
    fast32_test_arena(2);
    fast32_traces(code, JIT32_TEST_PAGED);
#else
    extern uint8_t __fast32_start__[], __fast32_own__[], __fast32p_end__[], __fast32p_source__[], __xlat_arena_end__[];
    const uint32_t size = (uint32_t)(__fast32p_end__ - __fast32_own__);
    xlat_memcpy(__fast32_own__, __fast32p_source__, size);
    xlat_sync_code(__fast32_own__, size);
    uint8_t *const l1 = sram_arena + ALIGN8((uint32_t)(__fast32p_end__ - __fast32_start__));
    fast32_traces(l1, (uint32_t)(__xlat_arena_end__ - F32P_TABLE_BYTES - l1));  /* (f32p_pages is there) */
#endif
    fast32p_start();
    return true;
}
/* run_guest(), no trace on the stack: for nearly only 16-bit code of
 * protected mode its own variant. (32-bit code brings the others back.) */
void fast32_look(void)
{
    const uint32_t other = fast32_ran[0], own = fast32_ran[1];
    if (other / 8u + own < fast32_sixteen_many) return;
    fast32_ran[0] = fast32_ran[1] = 0;
    if (!fast32_16 && own / 7u > other) fast32_other(FAST32_16);
}
bool fast32_load(uint32_t now)
{
    /* Real-mode programs that only visit protected mode keep the traces:
     * of the instructions since the first of 64 calls (up to 1024 each)
     * a quarter must be protected-mode code. */
    static uint32_t from, calls;
    if (!calls++)
        from = now;
    if (calls < 64u)
        return false;
    calls = 0;
    if (now - from > 4u * 64u * 1024u)
        return false;
    if (gap_rt || jit16_busy)           /* code there is still on the stack */
        return false;
    traces_room_back();
    jit16_lent = true;
    jit16_flush();
#if !defined(XLAT_HOST_TEST)
    extern uint8_t __fast32_start__[], __fast32_own__[], __fast32_source__[];
    const uint32_t size = (uint32_t)(__fast32_own__ - __fast32_start__);        /* what both have */
    xlat_memcpy(__fast32_start__, __fast32_source__, size);
    xlat_sync_code(__fast32_start__, size);
#endif
    fast32_paged = fast32_16 = false;
    fast32_ran[0] = fast32_ran[1] = 0;
    fast32_sixteen_many = native_guests ? FAST32_MANY / 16u : FAST32_MANY;  /* (WINN: a Win16 program, most likely) */
    fast32_flat();
    room_wait_anew();
    return fast32_loaded = true;
}
/* The traces come back. The arena of PM32 (JITMODE 0) keeps them out. */
void fast32_unload(void)
{
    if (!fast32_loaded)
        return;
    traces_room_back();
    fast32_loaded = false;
    fast32_traces_stop();
    fast32_16 = false;
#if defined(XLAT_HOST_TEST)
    fast32_test_arena(0);
#endif
#if XLAT_PM32
    if (st && st->rm16_full_size) return;
#endif
    jit16_lent = false;
    jit16_home();
    jit16_flush();
}
#endif
/* and what it need not have in SRAM */
/* JITMODE 2: the traces have this block, and the older translator has no
 * memory (st is NULL; not so in XLAT_LOG builds, whose log is there too).
 * JITMODE 0: the other way round. 1: neither (or this, for FAST16_STATS). */
static uint8_t *traces_block;
/* It is where the native programs have their stacks, not in XMS, while none
 * of them runs (xlat_stacks_enter()). */
static bool traces_in_stacks;
#if FAST32                      /* the traces of either, and the display memory's copy */
#define TRACES_FAST32 (JIT32_MEMORY + ROOM_COPY)
#else
#define TRACES_FAST32 0u
#endif
#define TRACES_MEMORY (ALIGN8(jit16_memory_size) > TRACES_FAST32 ? ALIGN8(jit16_memory_size) : TRACES_FAST32)
#if FAST16_STATS
#define TRACES_BLOCK (TRACES_MEMORY + FAST16_STATS_MEMORY)
void *fast16_stats_memory(void)
{
    return st ? st->stats : traces_block ? traces_block + TRACES_MEMORY : NULL;
}
#else
#define TRACES_BLOCK TRACES_MEMORY
#endif
#if !defined(XLAT_HOST_TEST)
_Static_assert(TRACES_FAST32 + 4096u + FDOS_NATIVE_SPAN_TABLE_SIZE <= ARM_ELF_NATIVE_STACK_ARENA_SIZE, "psram_layout.h");
#endif
/* What a native program that runs guest programs (WINN) must have left */
#define NATIVE_SPARE (1024u << 10)
void *jit16_memory(uint32_t size)
{
    (void)size;
    if (traces_block) return traces_block;
    if (xlat_policy == XLAT_POLICY_ALWAYS || native_depth > native_guests || disabled || release_pending || !cfg_arena)
        return NULL;
#if !defined(XLAT_HOST_TEST)
    if (native_depth && fdos_native_span_largest() < TRACES_BLOCK + NATIVE_SPARE) {
        disabled = true;
        return NULL;
    }
#endif
    traces_block = fdos_native_stack_arena_idle(TRACES_BLOCK);
    traces_in_stacks = traces_block != NULL;
    if (!traces_block) traces_block = XLAT_ALLOC(TRACES_BLOCK);
    if (!traces_block) {
        disabled = true;                /* until xlat_release() */
        xlat_stats.alloc_failed = 1;
        return NULL;
    }
#if FAST16_STATS
    xlat_memset(traces_block + TRACES_MEMORY, 0, FAST16_STATS_MEMORY);
#endif
    return traces_block;
}
#endif

/* rt->cur when no region runs */
#define NO_REGION UINT32_MAX

void xlat_sync_code(void *start, uint32_t len)
{
#if defined(XLAT_HOST_TEST)
    __builtin___clear_cache((char *)start, (char *)start + len);
#else
    /* Cortex-M33: no instruction cache in the core; make the stores visible
     * and drop prefetched instructions. */
    (void)start;
    (void)len;
    __asm volatile("dsb 0xf\n\tisb 0xf" ::: "memory");
#endif
}

/* lazy_cf is CF when the flags are resolved (xlat.h) */
static inline void cf_mirror(xlat_rt_t *rt)
{
    if (!rt->lazy_op)
        rt->lazy_cf = (uint8_t)(rt->eflags & 1u);
}

static uint32_t hash32(uint32_t key)
{
    return key * 0x9e3779b1u;
}

#if XLAT_HLE
static uint32_t hle_linear(uint32_t key)
{
    return ((key >> 16) << 4) + (uint16_t)key;
}

static void hle_mark(const hle_binding_t *binding)
{
#if XLAT_PM32
    pm32_cache_rm16_changed();
#endif
    const uint32_t at = hle_linear(binding->key);
    const uint32_t m = xlat_map_index(at);
    xlat_entry_map[m >> 3] |= (uint8_t)(1u << (m & 7u));
    /* As for translated source, mark starts of writes up to 16 bytes. */
    const uint32_t from = at >= 15u ? at - 15u : 0u;
    for (uint32_t b = from >> XLAT_CODE_BLOCK_SHIFT;
         b <= (at + binding->len - 1u) >> XLAT_CODE_BLOCK_SHIFT && b < XLAT_CODE_MAP_BYTES * 8u;
         ++b)
        xlat_code_map[b >> 3] |= (uint8_t)(1u << (b & 7u));
#if FAST16_JIT
    jit16_marked(from, at + binding->len);
#endif
}

static unsigned hle_set(uint32_t key)
{
    return xlat_link_hash(key) & (HLE_SETS - 1u);
}

static hle_binding_t *hle_find(uint32_t key)
{
    const unsigned set = hle_set(key);
    if (!(st->hle_sets_used & (1u << set)))
        return NULL;
    hle_binding_t *const row = &st->hle_bindings[set * HLE_WAYS];
    for (unsigned i = 0; i < HLE_WAYS; ++i)
        if (row[i].kind && row[i].key == key)
            return &row[i];
    return NULL;
}

static void hle_unlink(uint32_t key)
{
    const unsigned slot = xlat_link_hash(key);
    for (unsigned bank = 0; bank < 2; ++bank) {
        xlat_link_t *l = &link_bank(bank)[slot];
        if (l->key == key && l->region == XLAT_LINK_HLE_REGION)
            l->key = UINT32_MAX;
    }
}

static void hle_remove(hle_binding_t *b)
{
    hle_unlink(b->key);
    b->kind = 0;
}

static __attribute__((noinline)) void hle_remember(uint32_t key, unsigned kind)
{
    const unsigned set = hle_set(key);
    hle_binding_t *const row = &st->hle_bindings[set * HLE_WAYS];
    hle_binding_t *free = NULL;
    for (unsigned i = 0; i < HLE_WAYS; ++i) {
        if (row[i].kind && row[i].key == key) {
            if (row[i].kind == kind)
                return;
            free = &row[i];
            break;
        }
        if (!row[i].kind && !free)
            free = &row[i];
    }
    /* More than four colliding functions: a replaceable directory entry,
     * not a region eviction. Always discard its tagged links first. */
    if (!free)
        free = &row[(key >> 8) & (HLE_WAYS - 1u)];
    if (free->kind)
        hle_remove(free);
    free->key = key;
    free->kind = (uint8_t)kind;
    free->len = (uint8_t)xlat_hle_length(kind);
#if XLAT_MPU
    free->mpu_slot = free->mpu_heat = 0;
    free->mpu_token = 0;
#endif
    st->hle_sets_used |= 1u << set;
    hle_mark(free);
    gap_reset(); /* previously cached negative ranges may cover this code */
#if XLAT_LOG
    ++st->hle_registered;
#endif
}

static bool hle_forget(uint32_t lo, uint32_t hi)
{
    bool changed = false;
    uint32_t sets = st->hle_sets_used;
    while (sets) {
        const unsigned set = (unsigned)__builtin_ctz(sets);
        sets &= sets - 1u;
        for (unsigned i = 0; i < HLE_WAYS; ++i) {
            hle_binding_t *b = &st->hle_bindings[set * HLE_WAYS + i];
            if (!b->kind) continue;
            const uint32_t at = hle_linear(b->key);
            if (at < hi && at + b->len > lo) {
                hle_remove(b);
                changed = true;
            }
        }
    }
    return changed;
}
#endif

#if XLAT_LOG
#include <stdarg.h>
#include <stdio.h>

static void log_vprintf(uint32_t limit, const char *fmt, va_list ap)
{
    char line[256];
    int n = vsnprintf(line, sizeof(line), fmt, ap);
    if (n < 0)
        return;
    if (n > (int)sizeof(line) - 1)
        n = (int)sizeof(line) - 1;
    if (st->log_len + (uint32_t)n > limit) {
        st->log_lost += (uint32_t)n;
        return;
    }
    memcpy(st->log + st->log_len, line, (size_t)n);
    st->log_len += (uint32_t)n;
}

static void log_printf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    log_vprintf(XLAT_LOG_SIZE, fmt, ap);
    va_end(ap);
}

#if PC_SAMPLE && !defined(XLAT_HOST_TEST)
static void log_profile_printf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    log_vprintf(XLAT_LOG_SIZE + XLAT_PC_LOG_EXTRA, fmt, ap);
    va_end(ap);
}
#endif

#if AUDIO_TRACE
static void log_audio_printf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    log_vprintf(XLAT_LOG_SIZE + XLAT_PC_LOG_EXTRA + XLAT_CLICK_LOG_EXTRA + XLAT_AUDIO_LOG_EXTRA,
                fmt, ap);
    va_end(ap);
}
#endif

#if XRIP_CLICK_PROFILE
static void log_click_printf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    log_vprintf(XLAT_LOG_SIZE + XLAT_PC_LOG_EXTRA + XLAT_CLICK_LOG_EXTRA, fmt, ap);
    va_end(ap);
}
#endif

/* x86 bytes of a region, as the translator saw them: replayable offline. */
/* Room for one more region dump, keeping XLAT_LOG_RESERVE. */
static bool log_dump_room(void)
{
    if (st->log_len + XLAT_LOG_RESERVE <= XLAT_LOG_SIZE)
        return true;
    st->log_skipped++;
    return false;
}

static void log_region_code(const region_t *r)
{
    if (!log_dump_room())
        return;
    log_printf("T %04X:%04X lo=%05lX span=%lu runs=%u n=%u quanta=%lu us=%lu arm=%lu cut=%u next=%u final=%lu cont=%u\r\n",
               r->cs, r->ip, (unsigned long)r->lo, (unsigned long)r->span, r->n_runs,
               (unsigned)st->out.n_insns, (unsigned long)st->job.quanta,
               (unsigned long)st->job.us, (unsigned long)st->out.code_len,
               0u, 0u, (unsigned long)st->out.final_us, 0u);
    const uint8_t *d = st->arena.base + r->data_off;
    for (unsigned k = 0; k < r->n_runs; ++k) {
        uint32_t linear;
        __builtin_memcpy(&linear, d, 4);
        const uint32_t len = d[4] | (uint32_t)d[5] << 8;
        const uint8_t *b = d + 8;
        for (uint32_t i = 0; i < len; i += 16) {
            /* Fixed-width replay line; avoid vsnprintf on every 16 bytes. */
            static const char digits[] = "0123456789ABCDEF";
            char line[15 + 16 * 3 + 2];
            const uint32_t n = len - i < 16 ? len - i : 16;
            const uint32_t ip = linear - r->cs_base + i;
            line[0] = line[1] = ' ';
            line[6] = ':';
            for (unsigned j = 0; j < 4; ++j)
                line[2 + j] = digits[(r->cs >> (12u - 4u * j)) & 15u];
            unsigned pos = 7;
            /* %04X is a minimum width, not truncation at 16 bits. */
            unsigned shift = 28;
            while (shift > 12u && !(ip >> shift))
                shift -= 4u;
            for (;;) {
                line[pos++] = digits[(ip >> shift) & 15u];
                if (!shift)
                    break;
                shift -= 4u;
            }
            for (uint32_t j = 0; j < n; ++j) {
                const uint8_t v = b[i + j];
                line[pos++] = ' ';
                line[pos++] = digits[v >> 4];
                line[pos++] = digits[v & 15u];
            }
            line[pos++] = '\r';
            line[pos++] = '\n';
            const uint32_t bytes = pos;
            if (st->log_len + bytes > XLAT_LOG_SIZE) {
                st->log_lost += bytes;
            } else {
                memcpy(st->log + st->log_len, line, bytes);
                st->log_len += bytes;
            }
        }
        d += 8 + ((len + 3u) & ~3u);
    }
}

/* The window's own time of region k (all of it outside a window). */
static uint32_t region_us(int k)
{
    const region_t *r = &st->region[k];
    return st->base_on ? r->us - st->base[k].us : r->us;
}

static void log_region_count(const region_t *r)
{
    const int k = (int)(r - st->region);
    const bool b = st->base_on && k >= 0 && k < XLAT_MAX_REGIONS;
    const uint32_t e0 = b ? st->base[k].entries : 0, i0 = b ? st->base[k].insns : 0,
                   u0 = b ? st->base[k].us : 0, s0 = b ? st->base[k].sides : 0;
    uint32_t x0[XLAT_EXIT_COUNT];
    for (unsigned j = 0; j < XLAT_EXIT_COUNT; ++j)
        x0[j] = b ? st->base[k].exits[j] : 0;
    {
        log_printf("C %04X:%04X entries=%lu exit branch/budget/side/stop=%lu/%lu/%lu/%lu ins=%lu us=%lu sides=%lu%s\r\n",
                   r->cs, r->ip, (unsigned long)(r->entries - e0), (unsigned long)(r->exits[0] - x0[0]),
                   (unsigned long)(r->exits[1] - x0[1]), (unsigned long)(r->exits[2] - x0[2]),
                   (unsigned long)(r->exits[3] - x0[3]), (unsigned long)(r->insns - i0),
                   (unsigned long)(r->us - u0), (unsigned long)(r->sides - s0),
                   r->live ? (r->fn ? " fn" : "") : r->cold ? " (cold)" : " (invalidated)");
    }
}

/* Window start: XRIP pages and stop points from here on, region counts
 * relative to now. */
static void prof_reset(void);
static void window_reset(void)
{
    for (int k = 0; k < XLAT_MAX_REGIONS; ++k) {
        const region_t *r = &st->region[k];
        st->base[k].entries = r->entries;
        st->base[k].insns = r->insns;
        st->base[k].us = r->us;
        st->base[k].sides = r->sides;
        for (unsigned j = 0; j < XLAT_EXIT_COUNT; ++j)
            st->base[k].exits[j] = r->exits[j];
    }
    st->base_on = true;
    memset(st->page, 0, sizeof(st->page));
    prof_reset();
#if !defined(XLAT_HOST_TEST) && XRIP_OP_HIST_ON
    memset(xrip_op_hist, 0, sizeof(xrip_op_hist));
#endif
}

/* The opcodes XRIP ran (since the window start), most first: "O xx n= %"
 * (0F xx as 0Fxx; 66/67 prefixed ones also counted apart). */
static void log_xrip_ops(void)
{
#if !defined(XLAT_HOST_TEST) && XRIP_OP_HIST_ON
    static uint32_t h[XRIP_OP_HIST];
    memcpy(h, xrip_op_hist, sizeof(h));
    uint64_t total = 0;
    for (unsigned k = 0; k < 512u; ++k)
        total += h[k];
    log_printf("O xrip opcodes total=%lu prefixed66_67=%lu\r\n", (unsigned long)total,
               (unsigned long)h[512]);
    uint64_t shown = 0;
    for (int n = 0; n < 48 && total; ++n) {
        unsigned best = 0;
        for (unsigned k = 1; k < 512u; ++k)
            if (h[k] > h[best])
                best = k;
        if (!h[best])
            break;
        shown += h[best];
        log_printf("O %s%02X n=%lu %lu%% cum=%lu%%\r\n", best >= 256u ? "0F" : "", best & 0xffu,
                   (unsigned long)h[best], (unsigned long)(h[best] * 100u / total),
                   (unsigned long)(shown * 100u / total));
        h[best] = 0;
    }
#endif
}

/* The XLAT_LOG_TOP regions with the most time in them, while the log has
 * room (the summary is written before them). */
#define XLAT_LOG_TOP 40
static void log_region_counts(void)
{
    static uint32_t done[(XLAT_MAX_REGIONS + 31) / 32];   /* bits: SRAM is short */
    memset(done, 0, sizeof(done));
    int held = 0, shown = 0;
    for (int k = 0; k < XLAT_MAX_REGIONS; ++k)
        held += st->region[k].held;
    for (; shown < XLAT_LOG_TOP && st->log_len + 256u <= XLAT_LOG_SIZE; ++shown) {
        int best = -1;
        for (int k = 0; k < XLAT_MAX_REGIONS; ++k)
            if (st->region[k].held && !(done[k >> 5] >> (k & 31) & 1u) &&
                (best < 0 || region_us(k) > region_us(best)))
                best = k;
        if (best < 0)
            break;
        done[best >> 5] |= 1u << (best & 31);
        log_region_count(&st->region[best]);
    }
    if (held > shown)
        log_printf("C ... %d more regions\r\n", held - shown);
}

static void note_reject(const xlat_rt_t *rt, uint32_t key, int why)
{
    st->rej_why[why]++;
    rej_t *slot = &st->rej[0];
    for (int k = 0; k < XLAT_REJ_SLOTS; ++k) {
        rej_t *q = &st->rej[k];
        if (q->used && q->key == key) {
            slot = q;
            break;
        }
        if (!q->used || q->hits < slot->hits)
            slot = q;
        if (!q->used)
            break;
    }
    if (slot->used && slot->key == key) {
        slot->why = (uint8_t)why;
        return;
    }
    slot->key = key;
    slot->hits = 0;
    slot->used = 1;
    slot->why = (uint8_t)why;
    slot->n = st->out.n_insns;
    slot->n_interp = st->out.n_interp;
    if (why == XLAT_RJ_COVERED)
        slot->n = slot->n_interp = 0;
    const uint32_t linear = rt->seg_base[1] + (rt->ip & 0xffffu);
    for (uint32_t i = 0; i < XLAT_REJ_BYTES; ++i)
        slot->b[i] = xlat_code_direct(linear + i, 1) ? rt->mem[linear + i] : 0;
}

/* A burst started at a rejected entry point again. */
static void note_reject_hit(uint32_t key)
{
    for (int k = 0; k < XLAT_REJ_SLOTS; ++k)
        if (st->rej[k].used && st->rej[k].key == key) {
            st->rej[k].hits++;
            return;
        }
}

static void log_rejects(void)
{
    static const char *const names[XLAT_RJ_COUNT] = {
        "none", "covered", "start", "overlap", "interp", "noloop", "emit", "full"};
    log_printf("J covered=%lu start=%lu overlap=%lu interp=%lu noloop=%lu emit=%lu full=%lu\r\n",
               (unsigned long)st->rej_why[1], (unsigned long)st->rej_why[2],
               (unsigned long)st->rej_why[3], (unsigned long)st->rej_why[4],
               (unsigned long)st->rej_why[5], (unsigned long)st->rej_why[6],
               (unsigned long)st->rej_why[7]);
    for (int k = 0; k < XLAT_REJ_SLOTS; ++k) {
        const rej_t *q = &st->rej[k];
        if (!q->used)
            continue;
        char hex[XLAT_REJ_BYTES * 3 + 1];
        for (int j = 0; j < XLAT_REJ_BYTES; ++j) {
            static const char digits[] = "0123456789ABCDEF";
            hex[j * 3] = ' ';
            hex[j * 3 + 1] = digits[q->b[j] >> 4];
            hex[j * 3 + 2] = digits[q->b[j] & 15];
        }
        hex[XLAT_REJ_BYTES * 3] = 0;
        log_printf("R %04X:%04X why=%s n=%u interp=%u hits=%lu%s\r\n", (unsigned)(q->key >> 16),
                   (unsigned)(q->key & 0xffffu), names[q->why < XLAT_RJ_COUNT ? q->why : 0], q->n,
                   q->n_interp, (unsigned long)q->hits, hex);
    }
    memset(st->rej, 0, sizeof(st->rej));
    memset(st->rej_why, 0, sizeof(st->rej_why));
}

/* Where the time goes outside translated code (xlat_prof_note, xlat.h): the
 * heaviest CS:IP of each kind, counted as in the space-saving algorithm (a
 * new key takes the smallest slot and its count: counts are upper bounds). */
#define XLAT_PROF_SLOTS 24
typedef struct {
    uint32_t key, linear, count;
    uint32_t err;          /* the count it took over: the true count is at least count - err */
    uint8_t b[8];
} prof_t;
static prof_t prof[XLAT_PROF_KINDS][XLAT_PROF_SLOTS];
static uint32_t prof_total[XLAT_PROF_KINDS];

static void prof_reset(void)
{
    memset(prof, 0, sizeof(prof));
    memset(prof_total, 0, sizeof(prof_total));
}

void XLAT_HOT_FN(xlat_prof_note)(unsigned kind, uint32_t key, uint32_t linear, const uint8_t *mem,
                                 uint32_t mem_size, uint32_t weight)
{
    prof_t *const t = prof[kind];
    prof_t *min = &t[0];
    prof_total[kind] += weight;
    for (int k = 0; k < XLAT_PROF_SLOTS; ++k) {
        if (t[k].key == key && t[k].count) {
            t[k].count += weight;
            return;
        }
        if (t[k].count < min->count)
            min = &t[k];
    }
    min->key = key;
    min->linear = linear;
    min->err = min->count;
    min->count += weight;
    for (uint32_t i = 0; i < 8; ++i)
        min->b[i] = xlat_code_direct(linear + i, 1) ? mem[linear + i] : 0;
    (void)mem_size;
}

void XLAT_HOT_FN(xlat_prof_page)(uint32_t linear, uint32_t weight)
{
    if (st)
        st->page[linear < 0x100000u ? linear >> 8 : XLAT_PAGES] += weight;
}

/* The XLAT_LOG_TOP_PAGES pages XRIP ran most in. */
#define XLAT_LOG_TOP_PAGES 20
static void log_pages(void)
{
    uint64_t total = 0;
    for (uint32_t k = 0; k <= XLAT_PAGES; ++k)
        total += st->page[k];
    log_printf("X xrip pages total=%lu\r\n", (unsigned long)total);
    for (int n = 0; n < XLAT_LOG_TOP_PAGES; ++n) {
        uint32_t best = 0, best_n = 0;
        for (uint32_t k = 0; k <= XLAT_PAGES; ++k)
            if (st->page[k] > best_n) {
                best_n = st->page[k];
                best = k;
            }
        if (!best_n)
            break;
        if (best == XLAT_PAGES)
            log_printf("X >=100000 n=%lu\r\n", (unsigned long)best_n);
        else
            log_printf("X %05lX-%05lX n=%lu %lu%%\r\n", (unsigned long)(best << 8),
                       (unsigned long)((best << 8) | 0xffu), (unsigned long)best_n,
                       (unsigned long)(total ? (uint64_t)best_n * 100u / total : 0));
        st->page[best] = 0;
    }
    memset(st->page, 0, sizeof(st->page));
}

static void log_prof(void)
{
    static const char *const kinds[XLAT_PROF_KINDS] = {"xrip", "interp", "side"};
    for (unsigned kind = 0; kind < XLAT_PROF_KINDS; ++kind) {
        prof_t *const t = prof[kind];
        log_printf("P %s total=%lu\r\n", kinds[kind], (unsigned long)prof_total[kind]);
        for (int n = 0; n < XLAT_PROF_SLOTS; ++n) {
            prof_t *best = NULL;
            for (int k = 0; k < XLAT_PROF_SLOTS; ++k)
                if (t[k].count && (!best || t[k].count > best->count))
                    best = &t[k];
            if (!best)
                break;
            const uint32_t a = best->linear;
            const char *const area = a < 0xa0000u ? "" : a < 0xc0000u ? " vram" : a < 0x100000u
                                     ? " rom/umb" : " hma/xms";
            log_printf("P %s %04X:%04X %05lX n=%lu err=%lu%s %02X %02X %02X %02X %02X %02X %02X %02X\r\n",
                       kinds[kind], (unsigned)(best->key >> 16), (unsigned)(best->key & 0xffffu),
                       (unsigned long)a, (unsigned long)best->count, (unsigned long)best->err, area,
                       best->b[0], best->b[1],
                       best->b[2], best->b[3], best->b[4], best->b[5], best->b[6], best->b[7]);
            best->count = 0;
        }
    }
    memset(prof, 0, sizeof(prof));
    memset(prof_total, 0, sizeof(prof_total));
}
#else
#define log_region_code(r) ((void)0)
#define log_region_counts() ((void)0)
#define log_region_count(r) ((void)0)
#define log_dump_room() false
#define note_reject(rt, key, why) ((void)0)
#define note_reject_hit(key) ((void)0)
#define log_prof() ((void)0)
#define log_pages() ((void)0)
#endif

static void clear_compile_blocked(void)
{
    st->compile_blocked = 0;
    xlat_call_queue_blocked = false;
}

#if XLAT_PRECOMPILE && XLAT_LOG
static void note_startup_use(unsigned idx)
{
    region_t *r = &st->region[idx];
    /* The existing entry sequence also tracks entries through ARM links. */
    if (r->precompiled && region_last()[idx] != r->startup_seq) {
        r->precompiled = false;
        ++st->startup_used;
    }
}
#endif

static void reset_tables(void)
{
    xlat_preempt_discard();
    gap_reset();
    st->job.pending = false;
    st->queued = 0;
    clear_compile_blocked();
    st->compile_credit = 0;
    st->compile_burst = 0;
    log_region_counts();    /* the regions are about to go */
#if XLAT_PRECOMPILE && XLAT_LOG
    for (unsigned i = 0; i < XLAT_MAX_REGIONS; ++i)
        note_startup_use(i);
#endif
    xlat_memset(st->region, 0, sizeof(st->region));
    xlat_memset(st->page_regions, 0, sizeof(st->page_regions));
    xlat_memset(region_last(), 0, XLAT_MAX_REGIONS * sizeof(uint32_t));
    clear_links();
    xlat_memset(st->entry, 0, sizeof(st->entry));
    xlat_memset(st->exit_hot, 0, sizeof(st->exit_hot));
    xlat_memset(st->hot, 0, sizeof(st->hot));
#if XLAT_HLE
    xlat_memset(st->hle_bindings, 0, sizeof(st->hle_bindings));
    st->hle_sets_used = 0;
#endif
    xlat_memset(xlat_entry_map, 0, sizeof(xlat_entry_map));
    xlat_memset(xlat_code_map, 0, sizeof(xlat_code_map));
#if FAST16_JIT
    jit16_flush();
#endif
#if XLAT_PM32
    pm32_cache_rm16_changed();
#endif
    xlat_emit_trampoline(&st->arena);
    xlat_sync_code(st->arena.base, st->arena.code_top);
    st->ring_lo = st->head = (st->arena.code_top + 7u) & ~7u;
#if XLAT_SRAM_ARENA_SIZE
    xlat_memset(st->sram_slots, 0, sizeof(st->sram_slots));
    st->sram_used = st->sram_start = st->sram_head = 0;
    /* A flush drops positive credit but must not forgive a promotion debt. */
    if (st->sram_credit > 0)
        st->sram_credit = 0;
    if (st->ring_lo && st->ring_lo < XLAT_SRAM_ARENA_SIZE
#if XLAT_PM32
        && !st->rm16_full_size /* PM32 owns this mirror until process exit */
#endif
#if defined(XLAT_HOST_TEST)
        && sram_arena
#endif
    ) {
        /* No absolute self-references in the trampoline; internal offsets
         * and absolute firmware helper addresses are identical in L1/L2. */
        xlat_memcpy(sram_arena, st->arena.base, st->arena.code_top);
        xlat_sync_code(sram_arena, st->arena.code_top);
        st->sram_start = st->sram_head = st->ring_lo;
    }
#endif
#if PC_SAMPLE && !defined(XLAT_HOST_TEST)
    /* Only actual allocated executable arenas; no per-region hot hooks. */
    ps_set_arenas(
#if XLAT_SRAM_ARENA_SIZE
        (uint32_t)(uintptr_t)sram_arena, st->sram_start ? XLAT_SRAM_ARENA_SIZE : 0,
        st->sram_start,
#else
        0, 0, 0,
#endif
        (uint32_t)(uintptr_t)st->arena.base, st->arena.size, st->ring_lo);
#endif
    st->free_end = st->arena.size;
    st->held_bytes = 0;
    xlat_memset(st->free_slots, 0xff, sizeof(st->free_slots));
    st->free_slots[REGION_WORDS - 1] = UINT32_MAX >> ((32u - (XLAT_MAX_REGIONS & 31u)) & 31u);
    xlat_stats.code_bytes = st->ring_lo;
}

static __attribute__((noinline)) bool ready(bool optional)
{
    if (st)
        return true;
    if (native_depth || disabled || release_pending || !cfg_arena)
        return false;
    const size_t ctx_off = ALIGN8(sizeof(state_t));
    /* L2 is always in PSRAM: the arena as configured, or as large as
     * the native pool still gives (down to 32 KiB). */
    const size_t arena_off = ALIGN8(ctx_off + xlat_translate_ctx_size());
    uint32_t arena_size = cfg_arena;
    uint8_t *block;
    size_t log_off;
#if FAST16_JIT && FAST16_STATS
    const uint32_t stats_size = FAST16_STATS_MEMORY;
#else
    const uint32_t stats_size = 0;
#endif
    for (;;) {
        log_off = arena_off + arena_size + stats_size;
        block = (uint8_t *)XLAT_ALLOC(log_off + XLAT_LOG_SIZE + XLAT_PC_LOG_EXTRA +
                                      XLAT_CLICK_LOG_EXTRA + XLAT_AUDIO_LOG_EXTRA);
        if (block || arena_size <= 32768u)
            break;
        arena_size /= 2u;
    }
    if (!block) {
        disabled = !optional;
        xlat_stats.alloc_failed = 1;
        return false;
    }
    st = (state_t *)block;
    xlat_memset(st, 0, sizeof(*st));
#if XLAT_LINK_PRIMARY_SRAM
    xlat_memset(primary_sram, 0, sizeof(primary_sram));
#endif
    st->ctx = block + ctx_off;
    st->arena.base = block + arena_off;
#if XLAT_SRAM_ARENA_SIZE && defined(XLAT_HOST_TEST)
    if (!sram_arena)
        sram_arena = xlat_test_calloc(XLAT_SRAM_ARENA_SIZE);
#endif
    st->arena.size = arena_size;
#if FAST16_JIT && FAST16_STATS
    st->stats = block + arena_off + arena_size;
    xlat_memset(st->stats, 0, FAST16_STATS_MEMORY);
#endif
#if XLAT_LOG
    st->log = (char *)block + log_off;
#endif
    reset_tables();
    return true;
}

void xlat_release(void)
{
    fast32_unload();
#if FAST16_JIT
    traces_room_back();
#endif
#if XLAT_PM32
    pm32_cache_release();
#endif
#if XLAT_PRECOMPILE
    xlat_load_reset();
#endif
    xlat_preempt_discard();
    gap_reset();
    flush_pending = false;
    xlat_write_hi = 0;
    xlat_call_queue_blocked = false;
    xlat_memset(xlat_call_key, 0, sizeof(xlat_call_key));
    xlat_memset(xlat_call_count, 0, sizeof(xlat_call_count));
    xlat_memset(xlat_entry_map, 0, sizeof(xlat_entry_map));
    xlat_memset(xlat_code_map, 0, sizeof(xlat_code_map));
#if FAST16_JIT
    jit16_release();
    jit16_lent = false;
#endif
#if PC_SAMPLE && !defined(XLAT_HOST_TEST)
    ps_set_arenas(0, 0, 0, 0, 0, 0);
#endif
    st = NULL;
#if FAST16_JIT
#if defined(XLAT_HOST_TEST)
    if (traces_in_stacks) test_stacks(0, true);
#endif
    traces_block = NULL;
    traces_in_stacks = false;
#endif
    disabled = false;
}

/* Paging goes on or off. What is translated here counts on physical
 * addresses, but for the traces of fast32p: those stay (jit32_piece()). */
#if FAST16_JIT && FAST32
bool fast32_keeps(void) { return !st && fast32_loaded && fast32_paged; }
#endif
void xlat_paging(void)
{
#if FAST16_JIT && FAST32
    if (fast32_keeps()) return;
#endif
    xlat_flush();
}
void xlat_flush(void)
{
#if XLAT_PM32
    pm32_cache_flush();
#endif
    if (!st) {
#if FAST16_JIT
        xlat_write_hi = 0;
        xlat_memset(xlat_entry_map, 0, sizeof(xlat_entry_map));
        xlat_memset(xlat_code_map, 0, sizeof(xlat_code_map));
#if FAST32
        if (FAST32_TRACES) {            /* the tables are its own now */
            jit32_flush();
            return;
        }
#endif
        jit16_flush();
#endif
        return;
    }
    if (gap_rt) {
        /* FDOS can switch processes inside a helper called by the
         * trampoline. Invalidate now, but keep code and descriptors
         * until the outstanding native return addresses are gone. */
        flush_pending = true;
        for (int k = 0; k < XLAT_MAX_REGIONS; ++k)
            st->region[k].live = st->region[k].cold = 0;
        clear_links();
        xlat_memset(xlat_entry_map, 0, sizeof(xlat_entry_map));
        gap_reset();
        return;
    }
    flush_pending = false;
    xlat_write_hi = 0;
#if XLAT_PM32
    /* A DOS exit can be nested in an RM16 trampoline. Only reach this
     * point after its return. PM32 native code has no DOS callbacks. */
    if (st->pm32_return && pm32_cache_release()) {
        st->arena.size=st->rm16_full_size;
        st->rm16_full_size=0;
        st->pm32_return=false;
#if FAST16_JIT
        jit16_lent=false;
#endif
    }
#endif
    reset_tables();
    xlat_memset(xlat_call_key, 0, sizeof(xlat_call_key));
    xlat_memset(xlat_call_count, 0, sizeof(xlat_call_count));
    xlat_stats.flushes++;
}

/* Free the block, outside any native call. */
static void free_block(void)
{
#if FAST16_JIT
    const bool had = st || traces_block;
#else
    const bool had = st != NULL;
#endif
#if XLAT_PM32
    if (!pm32_cache_release())
        return;             /* PM32 native code still on the stack */
#endif
    xlat_release();
    release_pending = false;
    if (had)
        XLAT_FREE();
}

void xlat_native_enter(void)
{
    /* EXEC already discards the translations. Also give back the span
     * before the loader allocates sections. Never invalidate an active
     * return address: gap_rt protects RM16, free_block checks PM32. */
    if (++native_depth <= native_guests + 1u && !gap_rt)
        free_block();
}

/* The native program that runs now runs guest programs itself, much of the
 * time (WINN): the traces and the counters have memory again, and count from
 * here on, but for native programs that it starts. */
void xlat_native_guests(void)
{
    if (native_guests == native_depth) return;
    native_guests = native_depth;
    native_tells = false;
#if FAST16_JIT
    if (!gap_rt) disabled = false;
#if FAST16_STATS
    (void)jit16_memory(0);              /* in JITMODE 1 too */
    fast16_stats_reset(true);           /* JITMODE in a console of WINN: its counters, not the last program's */
#endif
#endif
}

/* Traces of its protected-mode programs may stay when it runs. */
void xlat_native_tells(void) { native_tells = native_guests == native_depth; }

void xlat_native_leave(void)
{
    if (native_guests > --native_depth) native_guests = 0;
#if XLAT_PM32
    /* A PM32 probe during the loan can latch allocation failure.
     * Let the next guest burst retry with the original JITMEM settings. */
    if (!native_depth && !st)
        pm32_cache_release();
#endif
}

static void give_back(void);
bool xlat_set_arenas(uint32_t arena, uint32_t pm32)
{
    if (arena && (arena < XLAT_ARENA_MIN || arena > XLAT_ARENA_MAX))
        return false;
#if XLAT_PM32
    if (pm32 > XLAT_PM32_MAX)
        return false;
    cfg_pm32_kb = (uint16_t)(pm32 >> 10);
#else
    (void)pm32;
#endif
    cfg_arena_kb = (uint16_t)(arena >> 10);
    give_back();
    return true;
}

static void give_back(void)
{
    /* A native call in progress (gap_rt) still returns into the block,
     * and PM32 native code may be on the stack: defer. */
    if (gap_rt
#if XLAT_PM32
        || !pm32_cache_release()
#endif
       ) {
        release_pending = true;
        xlat_flush();
    } else {
        free_block();
    }
}

/* JITMODE: each has its own block, or none. */
void xlat_set_policy(uint8_t policy)
{
    if (policy == xlat_policy)
        return;
    xlat_policy = policy;
    fast32_unload();
    give_back();
}

#if FAST16_JIT
/* Before a native program's stack goes to the arena. The traces get another
 * block, from XMS, if guest code runs then. False: not possible now. */
bool xlat_stacks_enter(void)
{
    if (traces_in_stacks && !gap_rt)
        free_block();
    return !traces_in_stacks;
}
/* No stack is there any more. */
void xlat_stacks_leave(void)
{
    if (!traces_block || traces_in_stacks)
        return;
#if FAST16_STATS
    /* The counters are for JITMODE, after the native program that had guest
     * programs: they go to the block that is there from now on. */
    uint8_t *const next = release_pending || gap_rt ? NULL : fdos_native_stack_arena_idle(TRACES_BLOCK);
    if (next) {
        xlat_memcpy(next + TRACES_MEMORY, traces_block + TRACES_MEMORY, FAST16_STATS_MEMORY);
        give_back();
        if (traces_block || release_pending) return;
        traces_block = next;
        traces_in_stacks = true;
        return;
    }
#endif
    give_back();
}
#endif

/* A deferred release, when xlat_run() does not come (JITMODE 1 and 2). */
void xlat_release_due(void)
{
    if (release_pending && !gap_rt)
        free_block();
}

uint32_t xlat_block_size(bool all)
{
#if FAST16_JIT
    if (all && traces_in_stacks)
        return (TRACES_BLOCK + 1023u) & ~1023u;
#endif
#if defined(XLAT_HOST_TEST)
    return test_block ? test_block_size : 0;
#else
    const fdos_psram_span *const span = fdos_native_span_next(XLAT_SPAN_OWNER, NULL);
    return span ? span->size : 0;
#endif
}

void xlat_default_arenas(uint32_t *arena, uint32_t *pm32)
{
    *arena = XLAT_ARENA_SIZE;
#if XLAT_PM32
    *pm32 = XLAT_PM32_ARENA_SIZE;
#else
    *pm32 = 0;
#endif
}

void xlat_get_arenas(xlat_arena_info_t *out)
{
    out->arena = cfg_arena;
#if XLAT_PM32
    out->arena_now = st ? (st->rm16_full_size ? st->rm16_full_size : st->arena.size) : 0;
    out->pm32 = xlat_pm32_arena_cap();
    out->pm32_now = pm32_cache_arena_size();
#else
    out->arena_now = st ? st->arena.size : 0;
    out->pm32 = out->pm32_now = 0;
#endif
    out->pending = release_pending;
}

void xlat_process_exit(void)
{
    fast32_unload();
    if (release_pending && !gap_rt) {
        free_block();
        return;
    }
#if XLAT_PM32
    if (st && st->rm16_full_size) st->pm32_return=true;
#endif
    xlat_flush();
}

static entry_t *XLAT_HOT_FN(lookup)(uint32_t key)
{
    const uint32_t h = hash32(key) >> (32 - XLAT_ENTRY_BITS);
    for (uint32_t k = 0; k < 8; ++k) {
        entry_t *e = &st->entry[(h + k) & (XLAT_ENTRY_SLOTS - 1)];
        if (e->used == E_FREE)
            return NULL;
        if (e->key == key && e->used != E_DEAD)
            return e;
    }
    return NULL;
}

static bool insert(uint32_t key, uint16_t region, uint32_t code_off, bool mark)
{
    const uint32_t h = hash32(key) >> (32 - XLAT_ENTRY_BITS);
    for (uint32_t k = 0; k < 8; ++k) {
        entry_t *e = &st->entry[(h + k) & (XLAT_ENTRY_SLOTS - 1)];
        if (e->used <= E_DEAD || e->key == key || !st->region[e->region].live) {
            /* an entry of the same key further on is shadowed (lookup takes
             * the first); it comes back if this region is evicted */
            e->key = key;
            e->code_off = code_off;
            e->region = region;
            e->used = (uint8_t)(E_LIVE | (mark ? E_MARK : 0));
            return true;
        }
    }
    return false;
}

static inline __attribute__((always_inline)) uint32_t load32(const uint8_t *p)
{
    uint32_t v;
    __builtin_memcpy(&v, p, 4);  /* one unaligned LDR */
    return v;
}

/* rt->cs:ip is in the x86 code of a live or dropped region (its runs: a
 * region may take code from far apart, e.g. called functions). */
static bool covered(const xlat_rt_t *rt)
{
    const uint32_t linear = rt->seg_base[1] + (rt->ip & 0xffffu);
    for (int k = 0; k < XLAT_MAX_REGIONS; ++k) {
        const region_t *r = &st->region[k];
        if (!(r->live || r->cold) || linear - r->lo >= r->span)
            continue;
        const uint8_t *d = st->arena.base + r->data_off;
        for (unsigned j = 0; j < r->n_runs; ++j) {
            uint32_t at;
            __builtin_memcpy(&at, d, 4);
            const uint32_t len = d[4] | (uint32_t)d[5] << 8;
            if (linear - at < len)
                return true;
            d += 8 + ((len + 3u) & ~3u);
        }
    }
    return false;
}

/* Membership follows the held chunk, including cold regions. Clear a
 * slot before reuse; invalidated chunks are filtered by live/cold. */
static void index_region(unsigned k, bool add)
{
    const region_t *r = &st->region[k];
    const uint8_t *d = st->arena.base + r->data_off;
    const uint32_t bit = 1u << (k & 31u);
    /* Only pages containing source bytes, not holes in the region span. */
    for (unsigned j = 0; j < r->n_runs; ++j) {
        const uint32_t at = load32(d);
        const uint32_t len = d[4] | (uint32_t)d[5] << 8;
        d += 8 + ((len + 3u) & ~3u);
        if (!len || at >= 0x110000u)
            continue;
        uint32_t last = (at + len - 1u) >> REGION_PAGE_SHIFT;
        if (last >= REGION_PAGE_COUNT)
            last = REGION_PAGE_COUNT - 1u;
        for (uint32_t p = at >> REGION_PAGE_SHIFT; p <= last; ++p) {
            uint32_t *w = &st->page_regions[p][k >> 5];
            if (add)
                *w |= bit;
            else
                *w &= ~bit;
        }
    }
}

typedef struct {
    uint32_t first, last, word, bits;
} region_iter_t;

static inline region_iter_t regions_in(uint32_t lo, uint32_t hi)
{
    region_iter_t it = {0, 0, REGION_WORDS, 0};
    if (hi > lo && lo < 0x110000u) {
        it.first = lo >> REGION_PAGE_SHIFT;
        it.last = (hi - 1u) >> REGION_PAGE_SHIFT;
        if (it.last >= REGION_PAGE_COUNT)
            it.last = REGION_PAGE_COUNT - 1u;
        it.word = 0;
    }
    return it;
}

/* Union the page masks a word at a time: visit each candidate once.
 * Empty slots never cause PSRAM descriptor reads. */
static inline int region_next(region_iter_t *it)
{
    while (!it->bits) {
        if (it->word == REGION_WORDS)
            return -1;
        for (uint32_t p = it->first; p <= it->last; ++p)
            it->bits |= st->page_regions[p][it->word];
        ++it->word;
    }
    const unsigned bit = (unsigned)__builtin_ctz(it->bits);
    it->bits &= it->bits - 1u;
    return (int)((it->word - 1u) * 32u + bit);
}

#if XLAT_SRAM_ARENA_SIZE
/* Only at an outer dispatch / publication boundary: no generated return
 * address may be outstanding. L2 owns every logical region and source run. */
static void sram_forget(unsigned k)
{
    region_t *r = &st->region[k];
    if (!r->sram_off)
        return;
    st->sram_used -= (uint32_t)ALIGN8(r->code_len);
    st->sram_slots[k >> 5] &= ~(1u << (k & 31u));
    r->sram_off = 0;
    r->sram_heat = 0;
}

/* Admission is paid for by actual native execution, not by dispatch count.
 * Units of credit are guest execution us: each promotion us costs 32.
 * Keep at most 1 ms of accumulated promotion credit. New translations
 * requested at runtime may only use free space without this gate. */
#define SRAM_PROMOTE_RATIO 32u
#define SRAM_CREDIT_MAX (32 * 1024)
#define SRAM_HEAT_MIN 512u
#define SRAM_HEAT_MAX (1024u * 1024u)
_Static_assert(XLAT_LINK_SLOTS % 32u == 0, "SRAM link mask layout");

static inline int32_t sram_credit_add(int32_t credit, uint32_t elapsed)
{
    /* Saturation without signed overflow, even after a very long burst. */
    const int32_t add = elapsed > INT32_MAX ? INT32_MAX : (int32_t)elapsed;
    return credit >= SRAM_CREDIT_MAX - add ? SRAM_CREDIT_MAX : credit + add;
}

static inline int32_t sram_credit_debit(int32_t credit, uint32_t spent)
{
    /* Admission starts with positive credit. Clamp only unrepresentable
     * debt; an ordinary measured overrun is carried to subsequent bursts. */
    const uint32_t cap = (uint32_t)INT32_MAX / SRAM_PROMOTE_RATIO;
    if (spent > cap)
        return -INT32_MAX;
    return credit - (int32_t)(spent * SRAM_PROMOTE_RATIO);
}

static inline uint32_t sram_heat_add(uint32_t heat, uint32_t elapsed, bool linked)
{
    /* The outer timer covers a whole native chain. Do not charge all of
     * that time to its first region. A linked chain gives only weak
     * evidence (one unit per observed outer entry, not measured us). */
    const uint32_t add = linked && elapsed ? 1u : elapsed;
    return add >= SRAM_HEAT_MAX - heat ? SRAM_HEAT_MAX : heat + add;
}

static inline uint32_t sram_estimate(const region_t *r)
{
    const uint32_t estimate = r->sram_cost ? r->sram_cost : 32u + r->code_len / 16u;
    return estimate < 32u ? 32u : estimate;
}

static inline bool sram_admit(const region_t *r, int32_t credit)
{
    const uint32_t cost = sram_estimate(r);
    /* 8x measured/estimated copy cost in PSRAM execution evidence, plus
     * a minimum threshold. Never accumulate an unlimited promotion debt. */
    return credit > 0 && cost <= (uint32_t)credit / SRAM_PROMOTE_RATIO &&
           r->sram_heat >= SRAM_HEAT_MIN && r->sram_heat / 8u >= cost;
}

/* Only the two banks for known entry hashes can contain links to k.
 * A hash collision is harmless: check the actual owning region.
 * The old code base is captured before changing sram_off. The link's
 * stamp points to the same region slot in either arena. */
static void sram_retarget(unsigned k, uint32_t old_base)
{
    const region_t *r = &st->region[k];
    const uint32_t base = (uint32_t)(uintptr_t)(r->sram_off
        ? sram_arena + r->sram_off : st->arena.base + r->chunk_lo);
    uint32_t checks = 0;
    for (unsigned w = 0; w < XLAT_LINK_SLOTS / 32u; ++w) {
        uint32_t bits = r->sram_link_mask[w];
        while (bits) {
            const unsigned slot = w * 32u + (unsigned)__builtin_ctz(bits);
            bits &= bits - 1u;
            for (unsigned bank = 0; bank < 2u; ++bank) {
                xlat_link_t *l = &link_bank(bank)[slot];
                if (l->key != UINT32_MAX && l->region == k)
                    l->code = xlat_link_move(l->code, old_base, base);
            }
            checks += 2u;
        }
    }
    st->sram_link_checks += checks;
}

/* Only a promotion backed by execution history may wrap the FIFO or
 * evict a resident. A first runtime publication may use the free tail. */
static bool sram_mirror(unsigned k, const volatile uint32_t *clock, bool promote)
{
    region_t *r = &st->region[k];
    const uint32_t len = (uint32_t)ALIGN8(r->code_len);
    if (!st->sram_start || !r->live || r->sram_off || r->n_reloc == UINT16_MAX ||
        !len || len > XLAT_SRAM_ARENA_SIZE - st->sram_start)
        return false;
    if (gap_rt && gap_rt->cur != NO_REGION)
        return false;
    uint32_t at = st->sram_head;
    if (len > XLAT_SRAM_ARENA_SIZE - at) {
        if (!promote)
            return false;
        at = st->sram_start;
    }
    const uint32_t t0 = clock ? *clock : 0;
    uint32_t link_us = 0;
    for (unsigned w = 0; w < REGION_WORDS; ++w) {
        uint32_t bits = st->sram_slots[w];
        while (bits) {
            const unsigned b = (unsigned)__builtin_ctz(bits), v = 32u * w + b;
            bits &= bits - 1u;
            region_t *old = &st->region[v];
            if (old->sram_off < at + len &&
                at < old->sram_off + (uint32_t)ALIGN8(old->code_len)) {
                if (!promote)
                    return false;
                const uint32_t old_base = (uint32_t)(uintptr_t)(sram_arena + old->sram_off);
                sram_forget(v);
                /* Fix the victim's addresses before any bytes are reused. */
                const uint32_t t = clock ? *clock : 0;
                sram_retarget(v, old_base);
                if (clock)
                    link_us += *clock - t;
                ++st->sram_evictions;
            }
        }
    }
    const uint32_t copy_t0 = clock ? *clock : 0;
    const uint32_t victim_link_us = link_us;
    const uint32_t *reloc = (const uint32_t *)(st->arena.base + r->chunk_hi - 4u * r->n_reloc);
    const bool ok = arm_relocate_region(sram_arena, at, st->arena.base + r->chunk_lo,
                                       r->code_len, reloc, r->n_reloc, st->sram_start);
    if (ok)
        xlat_sync_code(sram_arena + at, r->code_len);
    const uint32_t copy_us = clock ? *clock - copy_t0 : 0;
    if (!ok) {
        r->n_reloc = UINT16_MAX;
        ++st->sram_fail;
    } else {
        st->sram_head = at + len;
        st->sram_used += len;
        st->sram_slots[k >> 5] |= 1u << (k & 31u);
        r->sram_off = at;
        r->sram_heat = 0;
        ++st->sram_copies;
        if (promote) {
            ++st->sram_promotions;
            const uint32_t t = clock ? *clock : 0;
            sram_retarget(k, (uint32_t)(uintptr_t)(st->arena.base + r->chunk_lo));
            if (clock)
                link_us += *clock - t;
        }
    }
    if (clock) {
        const uint32_t spent = *clock - t0;
        st->sram_copy_us += spent;
        st->sram_scan_us += copy_t0 - t0 - victim_link_us;
        st->sram_reloc_us += copy_us;
        st->sram_link_us += link_us;
        if (promote)
            st->sram_promote_us += spent;
        if (ok)
            r->sram_cost = spent;
    }
    return ok;
}

/* Keep promotion accounting out of the SRAM dispatch loop. */
static __attribute__((noinline)) int32_t sram_promote(unsigned k,
                                                     const volatile uint32_t *clock,
                                                     int32_t credit)
{
    const uint32_t before = st->sram_promote_us;
    sram_mirror(k, clock, true);
    return sram_credit_debit(credit, st->sram_promote_us - before);
}
#endif

static inline __attribute__((always_inline)) uint32_t entry_code(const entry_t *e,
                                                                 const region_t *r)
{
#if XLAT_SRAM_ARENA_SIZE
    if (r->sram_off)
        return (uint32_t)(uintptr_t)(sram_arena + r->sram_off + (e->code_off - r->chunk_lo)) | 1u;
#else
    (void)r;
#endif
    return (uint32_t)(uintptr_t)(st->arena.base + e->code_off) | 1u;
}

/* The dispatcher no longer enters region k (dropped, cold or evicted). */
static void unlink_region(int k)
{
    for (unsigned bank = 0; bank < 2u; ++bank) {
        xlat_link_t *l = link_bank(bank);
        for (unsigned j = 0; j < XLAT_LINK_SLOTS; ++j)
            if (l[j].region == k)
                l[j].key = UINT32_MAX;
    }
}

/* Drop region k: its entries go (the chunk is reused when the head comes
 * to it). The maps are rebuilt by the caller (rebuild_maps). */
static void evict_storage(int k)
{
    region_t *r = &st->region[k];
#if XLAT_PRECOMPILE && XLAT_LOG
    note_startup_use((unsigned)k);
#endif
    if (log_dump_room())
        log_region_count(r);
    index_region((unsigned)k, false);
#if XLAT_LOG
    memset(&st->base[k], 0, sizeof(st->base[k]));   /* the slot's counters restart at 0 */
#endif
#if XLAT_SRAM_ARENA_SIZE
    sram_forget((unsigned)k);
#endif
    if (r->held) {
        st->held_bytes -= r->chunk_hi - r->chunk_lo;
        xlat_stats.code_bytes = st->ring_lo + st->held_bytes;
        if (r->chunk_lo == st->free_end)
            st->free_end = 0;
        st->free_slots[(unsigned)k >> 5] |= 1u << ((unsigned)k & 31u);
    }
    xlat_memset(r, 0, sizeof(*r));
    xlat_stats.evictions++;
}

static void evict(int k)
{
#if XLAT_STREAM_TRACE
    ST_REC(ST_RM16_EVICT, 0, 0, (uint32_t)st->region[k].cs << 16 | st->region[k].ip,
           st->region[k].lo, st->region[k].span, 0, 0);
#endif
    evict_storage(k);
    unlink_region(k);
    for (int j = 0; j < XLAT_ENTRY_SLOTS; ++j) {
        entry_t *e = &st->entry[j];
        if (e->used >= E_LIVE && e->region == k)
            e->used = E_DEAD;
    }
    gap_reset();
}

/* xlat_entry_map and xlat_code_map from the regions left. */
static void rebuild_maps(void)
{
#if XLAT_PM32
    pm32_cache_rm16_changed();
#endif
    xlat_memset(xlat_entry_map, 0, sizeof(xlat_entry_map));
    xlat_memset(xlat_code_map, 0, sizeof(xlat_code_map));
#if XLAT_HLE
    for (unsigned i = 0; i < HLE_HINTS; ++i) {
        hle_binding_t *b = &st->hle_bindings[i];
        if (!b->kind)
            continue;
        if (xlat_hle_matches(st->mem, st->mem_size, b->key, b->kind))
            hle_mark(b);
        else
            hle_remove(b);
    }
#endif
    for (int j = 0; j < XLAT_ENTRY_SLOTS; ++j) {
        const entry_t *e = &st->entry[j];
        if ((e->used & (E_LIVE | E_MARK)) == (E_LIVE | E_MARK) &&
            st->region[e->region].live) {
            const uint32_t m =
                xlat_map_index(st->region[e->region].cs_base + (e->key & 0xffffu));
            xlat_entry_map[m >> 3] |= (uint8_t)(1u << (m & 7u));
        }
    }
    for (int k = 0; k < XLAT_MAX_REGIONS; ++k) {
        const region_t *r = &st->region[k];
        if (!(r->live || r->cold))
            continue;
        const uint8_t *d = st->arena.base + r->data_off;
        for (unsigned j = 0; j < r->n_runs; ++j) {
            uint32_t linear;
            __builtin_memcpy(&linear, d, 4);
            const uint32_t len = d[4] | (uint32_t)d[5] << 8;
            /* the blocks a write may reach the run from (up to 16 bytes long) */
            const uint32_t from = linear >= 15u ? linear - 15u : 0u;
            for (uint32_t b = from >> XLAT_CODE_BLOCK_SHIFT;
                 b <= (linear + len - 1u) >> XLAT_CODE_BLOCK_SHIFT && b < XLAT_CODE_MAP_BYTES * 8u;
                 ++b)
                xlat_code_map[b >> 3] |= (uint8_t)(1u << (b & 7u));
#if FAST16_JIT
            jit16_marked(from, linear + len);
#endif
            d += 8 + ((len + 3u) & ~3u);
        }
    }
}

/* Compare only the intersection with saved source for a known write.
 * Unrelated bytes and regions remain valid. */
static bool region_range_changed(const region_t *r, const xlat_rt_t *rt,
                                 uint32_t lo, uint32_t hi)
{
    const uint8_t *d = st->arena.base + r->data_off;
    for (unsigned j = 0; j < r->n_runs; ++j) {
        const uint32_t at = load32(d);
        const uint32_t len = d[4] | (uint32_t)d[5] << 8;
        const uint32_t first = lo > at ? lo : at;
        const uint32_t end = hi < at + len ? hi : at + len;
        if (first < end) {
            if (rt->mem_size != r->mem_size || !xlat_code_direct(first, end - first))
                return true;
            const uint8_t *saved = d + 8 + first - at;
            for (uint32_t a = first; a < end; ++a)
                if (rt->mem[a] != *saved++)
                    return true;
        }
        d += 8 + ((len + 3u) & ~3u);
    }
    return false;
}

/* Only known guest writes reach here. Retain every link
 * whose region still matches its source bytes, even across different CS. */
static void validate_local_writes(const xlat_rt_t *rt)
{
    const uint32_t hi = xlat_write_hi;
    if (!hi)
        return;
    const uint32_t lo = xlat_write_lo;
    xlat_write_hi = 0;
    xlat_stats.local_checks++;
#if XLAT_HLE
    bool changed = hle_forget(lo, hi);
#else
    bool changed = false;
#endif
    region_iter_t it = regions_in(lo, hi);
    for (int k; (k = region_next(&it)) >= 0;) {
        region_t *r = &st->region[k];
        if (!(r->live || r->cold) || r->lo >= hi || r->lo + r->span <= lo)
            continue;
        xlat_stats.local_candidates++;
        if (!region_range_changed(r, rt, lo, hi))
            continue;
        xlat_stats.invalidations += r->live != 0;
        xlat_stats.local_invalid++;
        r->live = r->cold = 0;
        unlink_region(k);
        changed = true;
    }
    if (changed) {
        gap_reset();
        rebuild_maps();
    }
}

static uint32_t request_linear(uint32_t key)
{
    return ((key >> 16) << 4) + (uint16_t)key;
}

static compile_request_t dequeue_compile(unsigned i)
{
    const compile_request_t request = st->queue[i];
    --st->queued;
    memmove(&st->queue[i], &st->queue[i + 1],
            (st->queued - i) * sizeof(st->queue[0]));
    clear_compile_blocked();
    return request;
}

/* A hot CALL consumes its signal only once a request is accepted. Restore
 * the signal if an unfinished request is cancelled. */
static void rearm_request(compile_request_t request)
{
    if (request.kind == COMPILE_CALL)
        xlat_call_rearm(request_linear(request.key));
}

/* A DOS MCB has been freed or shrunk. Invalidate just the regions whose
 * source runs touch the returned bytes. Do not evict their chunks here:
 * INT 21h may have reached FDOS from inside a running trampoline. Its
 * region descriptors and native return addresses remain valid until exit. */
void xlat_forget_range(uint32_t linear, uint32_t len)
{
    if (!len)
        return;
#if XLAT_PRECOMPILE
    load_forget(linear, len);
#endif
    const uint32_t end = linear + len;
    for (unsigned k = 0; k < XLAT_CALL_SLOTS; ++k)
        if (xlat_call_key[k] >= linear && xlat_call_key[k] < end)
            xlat_call_count[k] = 0;
    if (!st)
        return;
    if (st->job.pending) {
        xlat_preempt_discard();
        rearm_request(st->job.request);
        st->job.pending = false;
        xlat_stats.compile_cancel++;
    }
    for (unsigned i = st->queued; i-- > 0;) {
        const uint32_t at = request_linear(st->queue[i].key);
        if (at >= linear && at < end)
            dequeue_compile(i);
    }
    for (unsigned k = 0; k < XLAT_HOT_SLOTS; ++k) {
        hot_t *h[2] = {&st->hot[k], &st->exit_hot[k]};
        for (unsigned j = 0; j < 2; ++j) {
            const uint32_t at = request_linear(h[j]->key);
            if (at >= linear && at < end)
                xlat_memset(h[j], 0, sizeof(*h[j]));
        }
    }
#if XLAT_HLE
    bool changed = hle_forget(linear, end);
#else
    bool changed = false;
#endif
    region_iter_t it = regions_in(linear, end);
    for (int k; (k = region_next(&it)) >= 0;) {
        region_t *r = &st->region[k];
        if (!(r->live || r->cold) || r->lo >= end || r->lo + r->span <= linear)
            continue;
        const uint8_t *d = st->arena.base + r->data_off;
        for (unsigned j = 0; j < r->n_runs; ++j) {
            const uint32_t at = load32(d);
            const uint32_t n = d[4] | (uint32_t)d[5] << 8;
            if (n && at < end && at + n > linear) {
                xlat_stats.invalidations += r->live != 0;
                r->live = r->cold = 0;
                unlink_region(k);
                changed = true;
                break;
            }
            d += 8 + ((n + 3u) & ~3u);
        }
    }
    if (changed) {
        gap_reset();
        rebuild_maps();
    }
}

/* Evict the regions whose chunks meet [lo, hi). */
static bool evict_range(uint32_t lo, uint32_t hi)
{
    int first = -1;
    bool batch = false;
    for (int k = 0; k < XLAT_MAX_REGIONS; ++k) {
        const region_t *r = &st->region[k];
        if (r->held && r->chunk_lo < hi && r->chunk_hi > lo) {
            if (first < 0) {
                first = k;
                continue;
            }
            if (!batch) {
                evict_storage(first);
                batch = true;
            }
            evict_storage(k);
        }
    }
    if (first < 0)
        return false;
    if (!batch) {
        evict(first);
    } else {
        /* No guest execution between storage release and table cleanup.
         * Free-slot bits are dense; avoid touching PSRAM region descriptors
         * for every entry, and avoid O(victims * table size) cleanup. */
        for (unsigned bank = 0; bank < 2u; ++bank) {
            xlat_link_t *base = link_bank(bank);
            for (unsigned j = 0; j < XLAT_LINK_SLOTS; ++j) {
                xlat_link_t *l = &base[j];
                if (l->key != UINT32_MAX && l->region < XLAT_MAX_REGIONS &&
                    (st->free_slots[l->region >> 5] & (1u << (l->region & 31u))))
                    l->key = UINT32_MAX;
            }
        }
        for (int j = 0; j < XLAT_ENTRY_SLOTS; ++j) {
            entry_t *e = &st->entry[j];
            if (e->used >= E_LIVE &&
                (st->free_slots[e->region >> 5] & (1u << (e->region & 31u))))
                e->used = E_DEAD;
        }
        gap_reset();
    }
    return true;
}

/* End of the free space from the head: the next chunk, or the arena end. */
static uint32_t window_end(void)
{
    if (st->free_end)
        return st->free_end;
    uint32_t end = st->arena.size;
    for (int k = 0; k < XLAT_MAX_REGIONS; ++k) {
        const region_t *r = &st->region[k];
        if (r->held && r->chunk_lo >= st->head && r->chunk_lo < end)
            end = r->chunk_lo;
    }
    return st->free_end = end;
}

/* A free region slot: an empty one, else an invalidated one, else the
 * region entered longest ago (a hot loop translated early stays). */
static int take_slot(bool *evicted)
{
    for (unsigned w = 0; w < REGION_WORDS; ++w) {
        const uint32_t bits = st->free_slots[w];
        if (bits)
            return (int)(w * 32u + (unsigned)__builtin_ctz(bits));
    }
    int best = -1;
    uint32_t best_d = UINT32_MAX;
    for (int k = 0; k < XLAT_MAX_REGIONS; ++k) {
        const region_t *r = &st->region[k];
        if (!r->held)
            return k;
        const uint32_t age = st->seq - region_last()[k];
        const uint32_t d = !r->live && !r->cold ? 0u : UINT32_MAX - age;
        if (best < 0 || d < best_d) {
            best_d = d;
            best = k;
        }
    }
    evict(best);
    xlat_stats.slot_evictions++;
    *evicted = true;
    return best;
}

/* Every XRIP burst (xrip_step_cpu): kept out of flash. */
void XLAT_SRAM9_FN(xlat_compile_credit)(uint32_t guest_us)
{
    if (st) {
        const uint32_t need = (uint32_t)(XLAT_COMPILE_CREDIT_US - st->compile_credit);
        st->compile_credit += (int32_t)(guest_us < need ? guest_us : need);
    }
}

static int publish_region(const xlat_rt_t *rt, uint16_t ip, int trace_min,
                          const uint16_t *extra, int n_extra, bool startup);

#if XLAT_STACKFUL
/* Only private compilation executes on PSP. The window is reserved and
 * all arguments/results live in the PSRAM job across hardware switches. */
static void translate_worker(void *arg)
{
    state_t *s = arg;
    s->job.result = xlat_translate_step(&s->arena, &s->job.rt, s->job.ip,
                                        s->job.trace_min, s->job.extra, s->job.n_extra,
                                        &s->out, &s->job.full, s->ctx, s->job.attempt != 0, NULL);
}
#endif

static int translate_at(const xlat_rt_t *rt, uint16_t ip, int trace_min, const uint16_t *extra,
                        int n_extra)
{
    xlat_region_out_t *out = &st->out;
    xlat_arena_t *const a = &st->arena;
    bool full;
    for (; st->job.attempt < 3;) {
        if (xlat_compile_irq(rt)) {
#if !XLAT_STACKFUL
            out->reject = XLAT_RJ_DEFER;
#endif
            return -1;
        }
        if (!st->job.started) {
            if (st->job.attempt) {
                const uint32_t need = (st->job.need + 7u) & ~7u;
                if (need > a->size - st->ring_lo) {
                    out->reject = XLAT_RJ_FULL;
                    break;
                }
                if (st->head + need > a->size) {
                    st->head = st->ring_lo;
                    st->free_end = 0;
                }
                if (evict_range(st->head, st->head + need))
                    rebuild_maps();  /* guest can run between slices */
            }
            a->code_top = st->head;
            a->data_bottom = window_end();
        }
#if XLAT_STACKFUL
        st->job.started = true;
        if (!xlat_preempt_run(translate_worker, st, rt->intr, rt->clock))
            return -1;  /* IRQ: preserve the exact ARM context and its output */
        full = st->job.full;
        if (st->job.result) {
            /* No guest execution between validation and publication. PSP
             * may have been interrupted even after its last source read. */
            const uint32_t t = rt->wall_deadline ? *rt->clock : 0;
            if (xlat_translate_validate(rt, st->ctx)) {
                if (rt->wall_deadline)
                    out->final_us += *rt->clock - t;
                goto built;
            }
            a->code_top = st->head;
            out->reject = XLAT_RJ_CHANGED;
        }
#else
        const bool resume = st->job.started || st->job.attempt != 0;
        st->job.started = true;
        if (xlat_translate_step(a, rt, ip, trace_min, extra, n_extra, out, &full,
                                st->ctx, resume, NULL))
            goto built;
        if (out->reject == XLAT_RJ_DEFER)
            return -1;
#endif
        if (!full)
            break;
        const uint32_t had = a->data_bottom - st->head;
        st->job.need = out->need > had ? out->need : had + 64u;
        st->job.attempt++;
        st->job.started = false;
        xlat_stats.ring_retries++;
    }
    st->job.pending = false;
    if (out->reject == XLAT_RJ_CHANGED) {
        xlat_stats.compile_cancel++;
        out->reject = XLAT_RJ_DEFER; /* not an unsupported region */
    }
    return -1;

built:
    st->job.pending = false;
    return publish_region(rt, ip, trace_min, extra, n_extra, false);
}

static int publish_region(const xlat_rt_t *rt, uint16_t ip, int trace_min,
                          const uint16_t *extra, int n_extra, bool startup)
{
    xlat_region_out_t *const out = &st->out;
    xlat_arena_t *const a = &st->arena;
    bool evicted = false;
    const uint32_t publish_t0 = rt->wall_deadline ? *rt->clock : 0;
    const int idx = take_slot(&evicted);   /* not in the new chunk: it was free */
    region_t *r = &st->region[idx];
    r->cs = rt->cs;
    r->ip = ip;
    r->cs_base = rt->seg_base[1];
    r->mem_size = rt->mem_size;
    r->trace_min = (uint8_t)trace_min;
    r->n_extra = (uint8_t)n_extra;
    for (int k = 0; k < n_extra; ++k)
        r->extra[k] = extra[k];
    r->lo = out->lo;
    r->span = out->span;
    r->n_runs = out->n_runs;
    r->fn = out->fn;
    region_last()[idx] = st->seq;    /* new: as if entered now */
    xlat_stats.fn_regions += out->fn != 0;
    /* the copies follow the code (xlat_translate keeps code_top + data
     * below data_bottom) */
    r->chunk_lo = out->code_off;
    r->data_off = a->code_top;
    r->chunk_hi = r->data_off + out->data_size;
#if XLAT_SRAM_ARENA_SIZE
    r->code_len = out->code_len;
    r->n_reloc = out->n_reloc;
    if (r->n_reloc != UINT16_MAX) {
        const uint32_t bytes = 4u * r->n_reloc;
        xlat_memcpy(a->base + r->chunk_hi, out->reloc, bytes);
        r->chunk_hi += bytes;
    }
#endif
    st->head = (r->chunk_hi + 7u) & ~7u;
    r->held = 1;
    st->free_slots[(unsigned)idx >> 5] &= ~(1u << ((unsigned)idx & 31u));
    st->held_bytes += r->chunk_hi - r->chunk_lo;
#if XLAT_PM32
    pm32_cache_rm16_changed();
#endif
    uint8_t *d = st->arena.base + r->data_off;
    for (unsigned k = 0; k < out->n_runs; ++k) {
        const uint32_t linear = r->cs_base + out->runs[k].ip;
        const uint32_t len = out->runs[k].len;
        __builtin_memcpy(d, &linear, 4);
        d[4] = (uint8_t)len;
        d[5] = (uint8_t)(len >> 8);
        d[6] = d[7] = 0;
        xlat_memcpy(d + 8, rt->mem + linear, len);
        /* the blocks a write may reach the run from (up to 16 bytes long) */
        const uint32_t from = linear >= 15u ? linear - 15u : 0u;
        for (uint32_t b = from >> XLAT_CODE_BLOCK_SHIFT;
             b <= (linear + len - 1u) >> XLAT_CODE_BLOCK_SHIFT && b < XLAT_CODE_MAP_BYTES * 8u; ++b)
            xlat_code_map[b >> 3] |= (uint8_t)(1u << (b & 7u));
#if FAST16_JIT
        jit16_marked(from, linear + len);
#endif
        d += 8 + ((len + 3u) & ~3u);
    }
    r->live = 1;
    index_region((unsigned)idx, true);
    gap_reset();           /* its bytes may be in a cached gap */
    if (evicted)
        rebuild_maps();    /* before the new marks: they are set below */
    for (unsigned k = 0; k < out->n_entries; ++k) {
        const uint32_t key = (uint32_t)rt->cs << 16 | out->entries[k].ip;
        insert(key, (uint16_t)idx, out->entries[k].code_off, out->entries[k].mark);
#if XLAT_SRAM_ARENA_SIZE
        const unsigned h = xlat_link_hash(key);
        r->sram_link_mask[h >> 5] |= 1u << (h & 31u);
#endif
        if (out->entries[k].mark) {
            const uint32_t m = xlat_map_index(r->cs_base + out->entries[k].ip);
            xlat_entry_map[m >> 3] |= (uint8_t)(1u << (m & 7u));
        }
    }
    xlat_sync_code(st->arena.base + out->code_off, out->code_len);
#if XLAT_SRAM_ARENA_SIZE
    /* EXEC explores both sides of branches, including bytes never run
     * in real mode. Keep all prepared entries executable in PSRAM.
     * xlat_run can promote them once they actually execute. */
    if (!startup)
        sram_mirror((unsigned)idx, rt->clock, false);
#else
    (void)startup;
#endif
    xlat_stats.translations++;
    xlat_stats.compiled_code_bytes += out->code_len;
    xlat_stats.compiled_source_bytes += out->data_size;
    xlat_stats.code_bytes = st->ring_lo + st->held_bytes;
    if (rt->wall_deadline)
        out->final_us += *rt->clock - publish_t0;
    return idx;
}

#if XLAT_PRECOMPILE
bool xlat_precompile_image(uint8_t *mem, uint32_t mem_size, uint32_t key,
                           uint32_t linear, uint32_t size, const volatile uint32_t *clock)
{
    const uint32_t entry = ((key >> 16) << 4) + (uint16_t)key;
    if (!load_bounds(linear, size) || entry - linear >= size)
        return true;
    /* A queued request has not borrowed compiler scratch yet. An active
     * job or deferred write must finish before reading / publishing code. */
    if (gap_rt || flush_pending || xlat_write_hi ||
        (st && st->job.pending) || stack_free() < XLAT_STACK_NEEDED)
        return false;
    if (!mem_size || !xlat_code_direct(linear, size))
        return true;

#if XLAT_LOG
    const uint32_t t0 = *clock;
#endif
    if (!ready(true))
        return true;
    if (st->mem && (st->mem != mem || st->mem_size != mem_size))
        xlat_flush();

    xlat_arena_t *const a = &st->arena;
    const uint32_t limit = window_end() & ~7u;
    xlat_image_t *const image = &st->image;
    image->lo = linear;
    image->end = linear + size;
    image->n = 1;
    image->full = false;
    image->keys[0] = key;
    xlat_memset(image->seen, 0, sizeof(image->seen));
    image->seen[(key ^ (key >> 11) ^ (key >> 22)) & (2u * XLAT_IMAGE_ROOTS - 1u)] = 1;
    const int trace_min = XLAT_TRACES ? XLAT_LINK_MIN : 0;
    unsigned tried = 0, built = 0, slots = 0;
    for (unsigned w = 0; w < REGION_WORDS; ++w)
        slots += (unsigned)__builtin_popcount(st->free_slots[w]);
#if XLAT_LOG
    const uint32_t arm0 = xlat_stats.compiled_code_bytes;
#endif
    /* Borrow the idle compiler's PSRAM scratch. No burst budget or guest
     * IRQ pointer. Pending guest IRQs are serviced at regular burst entry. */
    xlat_rt_t *const rt = &st->job.rt;
    xlat_memset(rt, 0, sizeof(*rt));
    rt->mem = mem;
    rt->mem_size = mem_size;
    rt->clock = clock;
    st->mem = mem;
    st->mem_size = mem_size;
    for (unsigned i = 0; i < image->n && st->head < limit && built < slots; ++i) {
        const uint32_t target = image->keys[i];
        const entry_t *existing = lookup(target);
        if (existing && (st->region[existing->region].live || st->region[existing->region].cold))
            continue;
        rt->cs = (uint16_t)(target >> 16);
        rt->seg_base[1] = (uint32_t)rt->cs << 4;
        rt->ip = (uint16_t)target;
#if XLAT_HLE
        const uint32_t at = hle_linear(target);
        const unsigned kind = at >= image->lo && at < image->end ?
            xlat_hle_kind(mem, mem_size < image->end ? mem_size : image->end, target) : 0;
        if (kind) {
            hle_remember(target, kind);
            ++tried;
#if XLAT_LOG
            ++st->hle_prepared;
#endif
            continue;
        }
#endif
        a->code_top = st->head;
        a->data_bottom = limit;
        bool full;
        ++tried;
        if (!xlat_translate_step(a, rt, (uint16_t)rt->ip, trace_min, NULL, 0,
                                 &st->out, &full, st->ctx, false, image)) {
            if (full)
                break;
            continue;
        }
#if XLAT_STACKFUL
        if (!xlat_translate_validate(rt, st->ctx))
            continue;
#endif
        const int idx = publish_region(rt, (uint16_t)rt->ip, trace_min, NULL, 0, true);
#if XLAT_LOG
        st->region[idx].precompiled = true;
        st->region[idx].startup_seq = st->seq;
#else
        (void)idx;
#endif
        ++built;
    }
    a->code_top = st->head;
    a->data_bottom = window_end();
#if XLAT_LOG
    ++load_attempted;
    load_regions += built;
    load_us += *clock - t0;
    if (log_dump_room())
        log_printf("A %04X:%04X load=%05lX size=%lu tried=%u regions=%u entry=%u arm=%lu us=%lu\r\n",
                   (unsigned)(key >> 16), (unsigned)(uint16_t)key, (unsigned long)linear,
                   (unsigned long)size, tried, built, (unsigned)(lookup(key) != NULL),
                   (unsigned long)(xlat_stats.compiled_code_bytes - arm0),
                   (unsigned long)(*clock - t0));
    if (log_dump_room())
        log_printf("A roots=%u root_full=%u free_slots=%u window=%lu\r\n",
                   image->n, (unsigned)image->full, slots - built,
                   (unsigned long)(st->head < limit ? limit - st->head : 0));
#else
    (void)tried;
#endif
    return true;
}

void xlat_load_service(uint8_t *mem, uint32_t mem_size, uint32_t key,
                       const volatile uint32_t *clock)
{
    const uint32_t linear = ((key >> 16) << 4) + (uint16_t)key;
    const bool exec = xlat_load_exec_pending;
    const int idx = exec ? -1 : load_find(linear);
    if (!exec && idx < 0)
        return;
    const loaded_range_t r = exec ? loaded_exec : loaded[idx];
    if (!xlat_precompile_image(mem, mem_size, exec ? loaded_key : key,
                               r.lo, r.hi - r.lo, clock)) {
#if XLAT_LOG
        ++load_deferred;
#endif
        return;
    }
#if XLAT_LOG
    ++load_consumed[r.kind];
#endif
    if (exec)
        xlat_load_exec_pending = false;
    else {
        loaded[idx].hi = 0;
        load_rebuild_pages();
    }
}
#endif

/* The live region of this CS whose x86 code holds rt->cs:ip, or -1. */
static int covering(const xlat_rt_t *rt)
{
    const uint32_t linear = rt->seg_base[1] + (rt->ip & 0xffffu);
    for (int k = 0; k < XLAT_MAX_REGIONS; ++k) {
        const region_t *r = &st->region[k];
        if (!r->live || r->cs != rt->cs || r->cs_base != rt->seg_base[1] ||
            linear - r->lo >= r->span)
            continue;
        const uint8_t *d = st->arena.base + r->data_off;
        for (unsigned j = 0; j < r->n_runs; ++j) {
            uint32_t at;
            __builtin_memcpy(&at, d, 4);
            const uint32_t len = d[4] | (uint32_t)d[5] << 8;
            if (linear - at < len)
                return k;
            d += 8 + ((len + 3u) & ~3u);
        }
    }
    return -1;
}

static unsigned hot_slot(uint32_t key)
{
    return hash32(key) >> (32 - 6);
}

static bool queue_compile(uint32_t key, uint8_t kind, uint8_t why)
{
    const unsigned priority = 1u << kind;
    if (st->compile_blocked & priority)
        return false;
    if (st->job.pending && st->job.request.key == key && st->job.request.kind >= kind)
        return true;

    unsigned replace = XLAT_COMPILE_QUEUE;
    unsigned upgrade = XLAT_COMPILE_QUEUE;
    for (unsigned i = 0; i < st->queued; ++i) {
        const compile_request_t *q = &st->queue[i];
        if (q->key == key) {
            if (q->kind >= kind)
                return true;
            /* Keep only the strongest queued request for this entry. */
            upgrade = i;
        }
        if (q->kind < kind && (replace == XLAT_COMPILE_QUEUE ||
                               q->kind <= st->queue[replace].kind))
            replace = i;
    }
    if (upgrade != XLAT_COMPILE_QUEUE) {
        dequeue_compile(upgrade);
    } else if (st->queued == XLAT_COMPILE_QUEUE) {
        xlat_stats.compile_queue_drops++;
        if (replace == XLAT_COMPILE_QUEUE) {
            st->compile_blocked |= priority;
            if (kind == COMPILE_CALL)
                xlat_call_queue_blocked = true;
            return false;
        }
        dequeue_compile(replace);
    }
    st->queue[st->queued++] = (compile_request_t){key, kind, why};
    return true;
}

/* Samples can enqueue while the compiler is occupied, out of time, or IF=0.
 * Coverage checks and all work on the arena belong to the compiler. */
static __attribute__((noinline)) void sample(uint32_t key, bool exit)
{
    if (exit && !XLAT_TRACES)
        return;
    hot_t *h = &(exit ? st->exit_hot : st->hot)[hot_slot(key)];
    if (h->key != key) {
        *h = (hot_t){.key = key, .count = 1};
        return;
    }
    if (h->reject && !exit)
        note_reject_hit(key);
    if (h->reject == HOT_FINAL)
        return;
    const unsigned threshold = h->reject == HOT_RETRY ? XLAT_REJECT_RETRY :
                               exit ? XLAT_EXIT_HOT : XLAT_HOT_THRESHOLD;
    if (h->count < threshold)
        h->count++;
    if (h->count >= threshold &&
        queue_compile(key, exit ? COMPILE_EXIT : h->reject ? COMPILE_RETRY : COMPILE_BURST, h->why))
        h->count = 0;
}

static void finish_compile(int idx, int why)
{
    const compile_request_t req = st->job.request;
    const bool exit = req.kind == COMPILE_EXIT;
    hot_t *h = &(exit ? st->exit_hot : st->hot)[hot_slot(req.key)];
    if (idx >= 0) {
        const int old = st->job.old_slot;
        if (old >= 0) {
            const region_t *r = &st->region[old];
            if (idx != old && r->held && r->chunk_lo == st->job.old_lo &&
                r->cs == st->job.rt.cs && r->ip == st->job.ip) {
                evict(old);
                rebuild_maps();
            }
            xlat_stats.entries_added++;
        } else if (exit) {
            xlat_stats.exit_built++;
        }
        xlat_stats.retries_built += req.kind == COMPILE_RETRY;
        if (h->key == req.key)
            h->reject = HOT_NONE;
        return;
    }
    if (why >= XLAT_RJ_COUNT) {
        rearm_request(req);
        return;
    }
    if (h->key == req.key) {
        h->count = 0;
        h->why = (uint8_t)why;
        h->reject = !exit && req.kind != COMPILE_RETRY &&
                    (why == XLAT_RJ_COVERED || why == XLAT_RJ_NOLOOP || why == XLAT_RJ_FULL)
                        ? HOT_RETRY : HOT_FINAL;
    }
    if (req.kind != COMPILE_RETRY) {
        xlat_stats.rejects++;
        note_reject(&st->job.rt, req.key, why);
    }
}

static void set_compile_target(int old, int trace_min)
{
    xlat_preempt_discard();
    st->job.ip = (uint16_t)st->job.request.key;
    st->job.n_extra = 0;
    st->job.trace_min = trace_min;
    st->job.attempt = 0;
    st->job.need = 0;
    st->job.started = false;
    st->job.pending = true;
    st->job.old_slot = old;
#if XLAT_LOG
    st->job.quanta = st->job.us = 0;
#endif
    if (old >= 0) {
        const region_t *r = &st->region[old];
        st->job.old_lo = r->chunk_lo;
        st->job.trace_min = r->trace_min;
        st->job.n_extra = r->n_extra + 1;
        xlat_memcpy(st->job.extra, r->extra, r->n_extra * sizeof(r->extra[0]));
        st->job.extra[r->n_extra] = st->job.ip;
        st->job.ip = r->ip;
    }
}

static void start_compile(const xlat_rt_t *rt)
{
    unsigned best = 0;
    for (unsigned i = 1; i < st->queued; ++i)
        if (st->queue[i].kind > st->queue[best].kind)
            best = i;
    const compile_request_t req = dequeue_compile(best);
    entry_t *e = lookup(req.key);
    st->job.rt = *rt;
    st->job.rt.cs = req.key >> 16;
    st->job.rt.seg_base[1] = (uint32_t)st->job.rt.cs << 4;
    st->job.rt.ip = (uint16_t)req.key;
    st->job.request = req;
    if (xlat_thunk_kind(rt, req.key))
        return;  /* dynamic thunk may have appeared since enqueue */
#if XLAT_HLE
    const unsigned kind = xlat_hle_kind(rt->mem, rt->mem_size, req.key);
    if (kind) {
        hle_remember(req.key, kind);
        return;
    }
#endif
    if (e) {
        region_t *r = &st->region[e->region];
        if (r->live || r->cold)
            return; /* another request has already covered this entry */
    }
    const bool retry = req.kind == COMPILE_RETRY;
    const bool exit = req.kind == COMPILE_EXIT;
    const bool call = req.kind == COMPILE_CALL;
    const int old = exit || call || (retry && req.why == XLAT_RJ_COVERED)
                        ? covering(&st->job.rt) : -1;
    if (retry)
        xlat_stats.retries++;
    if (old >= 0 && st->region[old].n_extra < XLAT_EXTRA_MAX) {
        set_compile_target(old, 0);
    } else if ((old >= 0 && retry) ||
               (req.kind == COMPILE_BURST && covered(&st->job.rt))) {
        finish_compile(-1, XLAT_RJ_COVERED);
    } else {
        /* A hot callee can connect two regions even when it is very short. */
        const int min = exit || call ? XLAT_LINK_MIN :
                        retry && req.why != XLAT_RJ_FULL ? XLAT_TRACE_MIN : 0;
        set_compile_target(-1, min);
    }
}

static bool compile_ready(const xlat_rt_t *rt)
{
    return (st->job.pending || st->queued) &&
           (!rt->wall_deadline ||
            (st->compile_credit >= XLAT_COMPILE_CREDIT_US && (rt->eflags & 0x200u) &&
             st->compile_burst != rt->wall_deadline))
#if XLAT_STACKFUL
           && xlat_preempt_available()
#endif
           ;
}

/* Run one job until completion or a real guest IRQ. Debit measured cost,
 * including setup and publication; no artificial compiler deadline. */
static __attribute__((noinline)) void compile_slice(const xlat_rt_t *rt)
{
    if (stack_free() < XLAT_STACK_NEEDED) {
        xlat_stats.stack_skips++;
        return;
    }
    const uint32_t t0 = *rt->clock;
#if XLAT_STREAM_TRACE
    int st_idx = -2;    /* -2: no job ran (covered, thunk, HLE) */
#endif
    st->compile_burst = rt->wall_deadline;
    if (!st->job.pending)
        start_compile(rt);
    if (st->job.pending) {
        xlat_rt_t *jrt = &st->job.rt;
        jrt->intr = rt->intr;
        jrt->clock = rt->clock;
        jrt->wall_deadline = rt->wall_deadline;
        if (st->job.started || st->job.attempt)
            xlat_stats.compile_resumes++;
        const int idx = translate_at(jrt, st->job.ip, st->job.trace_min,
                                     st->job.extra, st->job.n_extra);
#if XLAT_STREAM_TRACE
        st_idx = idx;
#endif
#if XLAT_LOG
        ++st->job.quanta;
        st->job.us += *rt->clock - t0;
        if (idx >= 0) {
            const unsigned n = st->out.n_insns;
            if (n && n <= XLAT_MAX_INSNS) {
                ++st->compile_len[n].built;
                st->compile_len[n].first += st->job.quanta == 1;
                st->compile_len[n].quanta += st->job.quanta;
                st->compile_len[n].us += st->job.us;
                st->compile_len[n].arm += st->out.code_len;
                st->compile_len[n].final_us += st->out.final_us;
            }
            log_region_code(&st->region[idx]);
        }
#endif
        if (st->job.pending) {
            xlat_stats.compile_defers++;
        } else if (idx < 0 && st->out.reject < XLAT_RJ_COUNT &&
                   st->job.old_slot >= 0 &&
                   (st->job.request.kind == COMPILE_EXIT || st->job.request.kind == COMPILE_CALL)) {
            /* When extending a region fails, try a standalone link trace. */
            set_compile_target(-1, XLAT_LINK_MIN);
        } else {
            finish_compile(idx, st->out.reject);
        }
    }
    const uint32_t us = *rt->clock - t0;
    if (rt->wall_deadline)
        st->compile_credit -= (int32_t)us * XLAT_COMPILE_RATIO;
#if XLAT_STREAM_TRACE
    {
        /* 0 built, 1.. XLAT_RJ_*, 0xfc nothing to build, 0xfd unknown, 0xfe deferred */
        unsigned why = 0xfdu;
        if (st->job.pending) why = 0xfeu;
        else if (st_idx >= 0) why = 0u;
        else if (st_idx == -2) why = 0xfcu;
        else if (st->out.reject && st->out.reject < 0xfcu) why = (unsigned)st->out.reject;
        ST_REC(ST_RM16_COMPILE, why, 0u, st->job.request.key, (uint32_t)st_idx, us,
               st->job.request.kind, 0);
    }
#endif
    xlat_stats.translate_us += us;
    if (us > xlat_stats.translate_max_us)
        xlat_stats.translate_max_us = us;
}

/* Publish a link identically at an ordinary entry or a dispatcher refill. */
static inline __attribute__((always_inline)) xlat_link_t *install_link_raw(
    uint32_t key, uint32_t region, uint32_t charge, uint32_t code, uint32_t stamp)
{
    const unsigned slot = xlat_link_hash(key);
    xlat_link_t *l = &link_bank(0)[slot];
    xlat_link_t *alt = &link_bank(1)[slot];
    /* Keep a colliding current entry in the secondary bank. */
    if (l->key != key) {
        if (l->key != UINT32_MAX)
            *alt = *l;
        else if (alt->key == key)
            alt->key = UINT32_MAX;
    }
    l->key = key;
    l->code = code;
    l->stamp = stamp;
    l->charge = (uint16_t)charge;
    l->region = (uint16_t)region;
    return l;
}

static inline __attribute__((always_inline)) xlat_link_t *install_link(
    uint32_t key, const entry_t *e, uint32_t charge, uint32_t code)
{
    return install_link_raw(key, e->region, charge, code,
                            (uint32_t)(uintptr_t)&region_last()[e->region]);
}

#if XLAT_HLE
static xlat_link_t *install_hle_link(uint32_t key, unsigned kind)
{
    return install_link_raw(key, XLAT_LINK_HLE_REGION, XLAT_LINK_HLE_CHARGE, kind, 0);
}

static bool XLAT_SRAM9_FN(hle_invoke)(xlat_rt_t *rt, unsigned kind, bool linked)
{
#if XLAT_LOG
    const uint32_t t0 = *rt->clock;
    const int32_t b0 = rt->budget;
    const uint16_t di0 = (uint16_t)rt->gpr[7];
#endif
    if (!xlat_hle_execute(rt, kind)) {
#if XLAT_LOG
        ++st->hle_refused;
#endif
        return false;
    }
    cf_mirror(rt);
#if XLAT_LOG
    const uint32_t elapsed = *rt->clock - t0;
    ++st->hle_calls;
    ++st->hle_kind_calls[kind - 1u];
    st->hle_insns += (uint32_t)(b0 - rt->budget);
    st->hle_us += elapsed;
    st->hle_kind_us[kind - 1u] += elapsed;
    if (kind == XLAT_HLE_HUFF) {
        st->hle_huff_insns += (uint32_t)(b0 - rt->budget);
        st->hle_huff_bytes += (uint16_t)((uint16_t)rt->gpr[7] - di0);
    }
#endif
#if XLAT_LOG || defined(XLAT_HOST_TEST)
    st->hle_linked += linked;
#else
    (void)linked;
#endif
    return true;
}

/* GPRs including SP have been spilled by the trampoline. No region slot
 * belongs to HLE: keep rt->cur pointing at the last actual JIT region.
 * The source bytes remain authoritative even for writes that bypass the
 * translated-code map. Do not run the original instruction on this stack. */
#if XLAT_MPU
/* Same contract as a PM32 source: the region (possibly shared, possibly
 * coalesced with PM32 sources) is armed BEFORE the comparison, and the
 * token is checked again after it. Eight checked calls before admission. */
static void hle_mpu_prepare(const xlat_rt_t *rt, hle_binding_t *b)
{
    b->mpu_slot = 0;
    b->mpu_token = 0;
    if (rt->mem != (uint8_t *)(uintptr_t)PM32_MPU_BASE)
        return;
    const uint32_t at = hle_linear(b->key);
    const uint32_t lo = at & ~31u, hi = (at + b->len + 31u) & ~31u;
    if (hi > rt->mem_size || !xlat_code_direct(lo, hi - lo))
        return;
    b->mpu_slot = (uint8_t)pm32_mpu_share(PM32_MPU_BASE + lo, PM32_MPU_BASE + hi,
                                          &b->mpu_token);
    if (b->mpu_slot)
        return;
    if (b->mpu_heat < 248u)
        ++b->mpu_heat;
    if (b->mpu_heat < PM32_MPU_WARM_CHECKS || (b->mpu_heat & 7u))
        return;
    b->mpu_slot = (uint8_t)pm32_mpu_prepare(PM32_MPU_BASE + lo, PM32_MPU_BASE + hi,
        pm32_mpu_clock, (uint32_t)b->mpu_heat * b->len, &b->mpu_token);
#if XLAT_LOG
    pm32_mpu_stats2.hle_installs += b->mpu_slot != 0;
#endif
}
#endif

bool xlat_rt_hle_link(xlat_rt_t *rt, unsigned kind)
{
    if (flush_pending || xlat_write_hi || *rt->intr || rt->budget <= 0 ||
        (rt->wall_deadline && (int32_t)(*rt->clock - rt->wall_deadline) >= 0))
        return false;
    const uint32_t key = (uint32_t)rt->cs << 16 | (uint16_t)rt->ip;
#if XLAT_MPU
    pm32_mpu_tick();
    hle_binding_t *mb = hle_find(key);
    if (mb && mb->kind != kind)
        mb = NULL;
    bool trusted = false;
    if (mb && rt->seg_base[1] == (uint32_t)rt->cs << 4) {
        if (pm32_mpu_trusted(mb->mpu_slot, mb->mpu_token)) {
            trusted = true;
            pm32_mpu_hit(mb->mpu_slot, mb->len, pm32_mpu_clock);
#if XLAT_LOG
            ++pm32_mpu_stats2.hle_hits;
            pm32_mpu_stats2.hle_saved_bytes += mb->len;
#endif
        } else {
            hle_mpu_prepare(rt, mb);
        }
    }
    if (!trusted) {
#endif
    if (rt->seg_base[1] != (uint32_t)rt->cs << 4 ||
        !xlat_hle_matches(rt->mem, rt->mem_size, key, kind)) {
        hle_binding_t *b = hle_find(key);
        if (b) hle_remove(b);
        else hle_unlink(key);
#if XLAT_LOG
        ++st->hle_stale;
#endif
        return false;
    }
#if XLAT_MPU
        /* Armed before the comparison and still live: the body matched
         * under protection, later calls skip the comparison. */
        if (mb && mb->mpu_token && !pm32_mpu_trusted(mb->mpu_slot, mb->mpu_token)) {
            mb->mpu_slot = 0;
            mb->mpu_token = 0;
            mb->mpu_heat = 0;
        }
    }
#endif
    if (stack_free() < XLAT_STACK_NEEDED || !hle_invoke(rt, kind, true)) {
        rt->exit_kind = XLAT_EXIT_STOP; /* XRIP, not another HLE attempt */
        return false;
    }
    return !flush_pending && !xlat_write_hi && !*rt->intr && rt->budget > 0 &&
           (!rt->wall_deadline || (int32_t)(*rt->clock - rt->wall_deadline) < 0);
}

#if defined(XLAT_HOST_TEST)
uint32_t xlat_hle_linked_calls(void)
{
    return st ? st->hle_linked : 0;
}
#endif
#endif

/* Resolve only a published live target or a known HLE binding. Never
 * execute guest/BIOS code with the guest GPRs still in ARM registers. */
const xlat_link_t *XLAT_HOT_FN(xlat_rt_link_refill)(xlat_rt_t *rt)
{
    if (flush_pending || xlat_write_hi || rt->budget <= XLAT_ENTRY_COST ||
        *rt->intr || (rt->wall_deadline &&
        (int32_t)(*rt->clock - rt->wall_deadline) >= 0))
        return NULL;
#if XLAT_EVENT_GATE
    if (__atomic_load_n(&rt->dispatch_gate, __ATOMIC_RELAXED) != 0u)
        return NULL;
#endif
#if XLAT_LOG
    ++xlat_stats.link_refill_try;
#endif
    const uint32_t key = (uint32_t)rt->cs << 16 | (uint16_t)rt->ip;
    const entry_t *e = lookup(key);
    if (!e) {
#if XLAT_HLE
        const hle_binding_t *b = hle_find(key);
        if (b)
            return install_hle_link(key, b->kind);
#endif
        return NULL;
    }
    region_t *r = &st->region[e->region];
    const uint32_t charge = XLAT_ENTRY_COST + r->fn;
    if (!r->live || r->cs_base != rt->seg_base[1] ||
        rt->budget <= (int32_t)charge)
        return NULL;
    if (flush_pending || xlat_write_hi || *rt->intr ||
        (rt->wall_deadline &&
         (int32_t)(*rt->clock - rt->wall_deadline) >= 0))
        return NULL;
    const uint32_t code = entry_code(e, r);
#if XLAT_LOG
    ++xlat_stats.link_refill;
#endif
    return install_link(key, e, charge, code);
}

bool XLAT_HOT_FN(xlat_run)(xlat_rt_t *rt)
{
    RUN_MISS(XLAT_MISS_OTHER);
#if XLAT_HLE
    /* The generated back edges and the outer loop replenish only after
     * exhausting budget, by at most XLAT_SLICE_CHECK. Thus the HLE charge
     * sentinel can NEVER pass the normal budget subtraction. Enforce the
     * invariant once even for non-adapter callers (e.g. host tests). */
    if (rt->budget > (int32_t)XLAT_LINK_HLE_CHARGE)
        return false;
#endif
    if (release_pending && !gap_rt)
        free_block();
    if (!st) {
        /* Allocate on a repeated burst start or a hot CALL (leave BIOS
         * POST and other cold paths to XRIP). */
        static uint32_t first_key = UINT32_MAX;
        const uint32_t key = (uint32_t)rt->cs << 16 | (rt->ip & 0xffffu);
        if (disabled || (key != first_key && rt->fn_key == UINT32_MAX)) {
            first_key = key;
            return false;
        }
        if (!ready(false))
            return false;
    }
    const int32_t start = rt->budget;
    /* A different backing is a mapping change, not a write epoch. */
    if (rt->mem != st->mem || rt->mem_size != st->mem_size) {
        if (st->mem)
            xlat_flush();
        st->mem = rt->mem;
        st->mem_size = rt->mem_size;
    }
    gap_rt = rt;
    rt->code_map = xlat_code_map;
    validate_local_writes(rt);
    const xlat_tramp_fn tramp = (xlat_tramp_fn)(uintptr_t)(
#if XLAT_SRAM_ARENA_SIZE
        st->sram_start ? sram_arena + 1 :
#endif
        st->arena.base + 1);
    rt->link = link_bank(0);
#if XLAT_LINK_PRIMARY_SRAM
    /* Integer subtraction: banks are in different allocations. The ARM
     * dispatcher adds the same modulo-2^32 delta to the primary slot. */
    rt->link_secondary_delta = (uint32_t)((uintptr_t)link_bank(1) - (uintptr_t)rt->link);
#endif
    rt->last = region_last();
    cf_mirror(rt);
    rt->cur = NO_REGION;
    rt->links = 0;
    rt->link_alt = 0;
    rt->dispatch_ready = 0;
    xlat_irq_refresh(rt);
    if (rt->fn_key != UINT32_MAX) {
        const entry_t *e = lookup(rt->fn_key);
        const region_t *r = e ? &st->region[e->region] : NULL;
#if XLAT_HLE
        const unsigned kind = !r ? xlat_hle_kind(rt->mem, rt->mem_size, rt->fn_key) : 0;
        if (kind) {
            hle_remember(rt->fn_key, kind);
            xlat_call_ack(request_linear(rt->fn_key));
        } else
#endif
        if (xlat_thunk_kind(rt, rt->fn_key) ||
            (r && (r->live || r->cold)) ||
            queue_compile(rt->fn_key, COMPILE_CALL, XLAT_RJ_NONE))
            xlat_call_ack(request_linear(rt->fn_key));
    }
    bool ran = false, serviced = false, resample = true;
#if XLAT_SRAM_ARENA_SIZE
    bool promoted = false;
    int32_t sram_credit = st->sram_credit;
#endif
    for (;;) {
        if (flush_pending) {
            RUN_MISS(XLAT_MISS_FLUSH);
            break;
        }
        if (xlat_write_hi)
            validate_local_writes(rt);
        const uint32_t key = (uint32_t)rt->cs << 16 | (uint16_t)rt->ip;
        entry_t *e = lookup(key);
        const bool live = e && st->region[e->region].live;
        const bool cold = e && st->region[e->region].cold;
        const int32_t remaining = rt->wall_deadline ? (int32_t)(rt->wall_deadline - *rt->clock)
                                                    : INT32_MAX;
        if (rt->wall_deadline && (remaining <= 0 || *rt->intr)) {
            RUN_MISS(remaining <= 0 ? XLAT_MISS_DEADLINE : XLAT_MISS_INTR);
            break;
        }
        /* On a miss, a live INT/RETF thunk needs neither source copies
         * nor a region. Execute the actual bytes before sampling/queueing. */
        const unsigned thunk = !live && !cold ? xlat_thunk_kind(rt, key) : 0;
        if (thunk && rt->budget > 0 && !*rt->intr) {
            xlat_rt_pending(rt);
            if (xlat_try_native_thunk(rt, thunk)) {
                cf_mirror(rt);
                ran = true;
                resample = true;
                if (flush_pending || rt->exit_kind == XLAT_EXIT_STOP ||
                    rt->budget <= 0 || *rt->intr)
                    break;
                continue;
            }
        }
#if XLAT_HLE
        /* Cold entry discovery only. Known links use the trampoline's
         * tagged path and skip this outer dispatcher entirely. */
        if (!live && !cold && !thunk) {
            /* A known binding needs one signature, not the catalogue scan.
             * Same bytes, same result as xlat_hle_kind. */
            const hle_binding_t *const hb = hle_find(key);
            const unsigned kind = hb && xlat_hle_matches(rt->mem, rt->mem_size, key, hb->kind) ?
                hb->kind : xlat_hle_kind(rt->mem, rt->mem_size, key);
            if (kind) {
                if (!hb || hb->kind != kind)
                    hle_remember(key, kind);
                install_hle_link(key, kind);
                if (!hle_invoke(rt, kind, false)) {
                    RUN_MISS(XLAT_MISS_HLE);
                    break; /* XRIP may execute the original function */
                }
                ran = resample = true;
                if (rt->budget <= 0 || *rt->intr)
                    break;
                continue;
            }
        }
#endif
        if (resample && !live && !cold && !thunk) {
            const bool call = ran && rt->exit_kind == XLAT_EXIT_FAR_CALL;
            const uint32_t linear = request_linear(key);
            if (call && xlat_call_hot(linear) && queue_compile(key, COMPILE_CALL, XLAT_RJ_NONE))
                xlat_call_ack(linear);
            else if (ran ? call || rt->exit_kind == XLAT_EXIT_BRANCH ||
                           rt->exit_kind == XLAT_EXIT_SIDE : key != rt->fn_key)
                sample(key, ran);
        }
        /* A far transfer or INT may have reached a native ROM entry.
         * Try the actual target before compiling or returning to XRIP. */
        const uint32_t linear = request_linear(key);
        /* Do not create a JIT burst for an isolated native callback. */
        if (ran && !live && !cold && rt->budget > 0 && !*rt->intr &&
            linear >= 0xf0000u && linear < 0x100000u) {
            xlat_rt_pending(rt);
            if (xlat_try_native_escape(rt)) {
                cf_mirror(rt);
                ran = true;
                resample = true;
                if (flush_pending || rt->exit_kind == XLAT_EXIT_STOP ||
                    rt->budget <= 0 || *rt->intr)
                    break;
                continue;
            }
        }
        /* Serve misses after sampling; on a ready path drain a full credit
         * at the burst's first entry so long-running regions cannot starve
         * the queue. Recheck the entry after any cache mutation. */
        if (!serviced && (!live || (!ran && rt->wall_deadline)) && compile_ready(rt)) {
            compile_slice(rt);
            serviced = true;
            resample = false;
            continue;
        }
        if (!live) {
            RUN_MISS(!e ? XLAT_MISS_NOENTRY : cold ? XLAT_MISS_COLD : XLAT_MISS_DEAD);
            break;
        }
        region_t *r = &st->region[e->region];
        /* A region without a loop has no back edge charging the budget:
         * at least r->fn instructions run. */
        const uint32_t charge = XLAT_ENTRY_COST + r->fn;
#if XLAT_SRAM_ARENA_SIZE
        /* Never move code from the generated link-refill helper: there may
         * still be an outstanding ARM return address in an L1 victim. */
        if (!promoted && sram_credit >= (int32_t)(32u * SRAM_PROMOTE_RATIO) &&
            !r->sram_off && r->sram_heat >= SRAM_HEAT_MIN &&
            r->n_reloc != UINT16_MAX && st->sram_start &&
            r->code_len <= XLAT_SRAM_ARENA_SIZE - st->sram_start &&
            sram_admit(r, sram_credit) && !*rt->intr &&
            (!rt->wall_deadline ||
             (int32_t)(rt->wall_deadline - *rt->clock) > (int32_t)(sram_estimate(r) + 16u))) {
            promoted = true; /* at most one attempt per outer burst */
            sram_credit = sram_promote(e->region, rt->clock, sram_credit);
            if (flush_pending || *rt->intr || (rt->wall_deadline &&
                (int32_t)(*rt->clock - rt->wall_deadline) >= 0)) {
                RUN_MISS(flush_pending ? XLAT_MISS_FLUSH : *rt->intr ? XLAT_MISS_INTR
                                                                     : XLAT_MISS_DEADLINE);
                break;
            }
        }
#endif
        const uint32_t code = entry_code(e, r);
        install_link(key, e, charge, code);
        rt->budget -= (int32_t)charge;
        const int32_t b0 = rt->budget, x0 = (int32_t)rt->extra;
        const uint32_t t0 = *rt->clock;
#if XLAT_SRAM_ARENA_SIZE
        const uint32_t links0 = rt->links;
#endif
        rt->cur = e->region;
        region_last()[e->region] = rt->seq = ++st->seq;
#if XLAT_EVENT_GATE
        /* A delayed producer may have closed either gate separately, e.g.
         * across CLI or a native callback that consumed the request. Repair
         * both at this synchronized boundary. */
        if (__atomic_load_n(&rt->dispatch_gate, __ATOMIC_RELAXED) != 0u ||
            __atomic_load_n(&rt->back_deadline, __ATOMIC_RELAXED) != rt->deadline)
            xlat_irq_refresh(rt);
#endif
        tramp(rt, code);
        /* the region it left from (entered through the link table, maybe) */
        region_t *const x = &st->region[rt->cur];
        rt->cur = NO_REGION;
        const uint32_t elapsed = *rt->clock - t0;
        r->us += elapsed;
#if XLAT_SRAM_ARENA_SIZE
        sram_credit = sram_credit_add(sram_credit, elapsed);
        if (!flush_pending && r->live && !r->sram_off && r->n_reloc != UINT16_MAX)
            r->sram_heat = sram_heat_add(r->sram_heat, elapsed, rt->links != links0);
#endif
        ran = true;
        resample = true;
        xlat_stats.entries++;
        r->entries++;
        r->insns += (uint32_t)((b0 - rt->budget) + ((int32_t)rt->extra - x0)) + r->fn;
#if XLAT_STREAM_TRACE
        ST_REC(ST_RM16, rt->exit_kind < 16u ? rt->exit_kind : 15u, 0u, key,
               (uint32_t)rt->cs << 16 | (uint16_t)rt->ip,
               (uint32_t)((b0 - rt->budget) + ((int32_t)rt->extra - x0)) + r->fn, elapsed, 0);
#endif
        /* A short region may connect much larger native regions. Its
         * length alone is not a reason to force the chain through XRIP.
         * Retain the existing guard for regions dominated by side exits. */
        if (r->live && r->entries == XLAT_COLD_ENTRIES &&
            (r->sides + r->exits[XLAT_EXIT_SIDE]) * XLAT_COLD_SIDE_RATIO > r->insns) {
            r->live = 0;
            r->cold = 1;
            gap_reset();
            unlink_region(e->region);
            xlat_stats.cold++;
        }
#if XLAT_SRAM_ARENA_SIZE
        const bool in_sram = r->sram_off != 0;
#else
        const bool in_sram = false;
#endif
        if (xlat_policy == XLAT_POLICY_FASTER && r->live && !in_sram &&
            r->us - r->judged_us >= XLAT_JUDGE_US) {
            const uint32_t us = r->us - r->judged_us, insns = r->insns - r->judged_insns;
            r->judged_us = r->us;
            r->judged_insns = r->insns;
            if (us * XLAT_INTERPRETER_MIPS > insns) {
                r->live = 0;
                r->cold = 1;
                gap_reset();
                unlink_region(e->region);
                xlat_stats.cold++;
                /* its entry points must stop XRIP's cuts */
                rebuild_maps();
            }
        }
        const uint32_t exit_kind = rt->exit_kind == XLAT_EXIT_FAR_CALL ? XLAT_EXIT_BRANCH : rt->exit_kind;
        if (exit_kind < XLAT_EXIT_COUNT) {
            xlat_stats.exits[exit_kind]++;
            x->exits[exit_kind]++;
        }
        /* STOP: XRIP must run the next instruction. */
        if (flush_pending || *rt->intr || rt->exit_kind == XLAT_EXIT_STOP)
            break;
        /* Budget used up (entry costs, short regions): the burst lasts
         * until its deadline, as in the back-edge stubs. */
        if (rt->budget <= 0) {
            uint32_t more = XLAT_SLICE_CHECK;
            if (rt->budget_limit) {
                const uint32_t granted = (uint32_t)start + rt->extra;
                if (granted >= rt->budget_limit ||
                    (int32_t)(*rt->clock - rt->wall_deadline) >= 0)
                    break;
                const uint32_t remain = rt->budget_limit - granted;
                if (more > remain)
                    more = remain;
            } else if ((int32_t)(*rt->clock - rt->deadline) >= 0) {
                break;
            }
            rt->budget += (int32_t)more;
            rt->extra += more;
        }
    }
    xlat_rt_pending(rt);    /* XRIP takes the lazy flags as they are */
    if (ran)
        xlat_stats.guest_insns += (uint32_t)(start + (int32_t)rt->extra - rt->budget);
    xlat_stats.links += rt->links;
    xlat_stats.link_alt += rt->link_alt;
    xlat_stats.entries += rt->links;
#if XLAT_SRAM_ARENA_SIZE
    st->sram_credit = sram_credit;
#endif
    gap_rt = NULL;
    if (flush_pending)
        xlat_flush();
    return ran;
}

void XLAT_HOT_FN(xlat_note_side)(const xlat_rt_t *rt)
{
    if (st && rt->cur < XLAT_MAX_REGIONS)
        st->region[rt->cur].sides++;
}

/* x86 condition cc (Jcc low nibble) on the lazy flags in rt, as XRIP's
 * condition(). Called from generated code. */
void XLAT_HOT_FN(xlat_rt_pending)(xlat_rt_t *rt)
{
    const uint32_t op = rt->lazy_op;
    if (!(op & XLAT_LAZY_PENDING))
        return;
    const uint32_t kind = (op >> 5) & 3u, shift = op & 30u;
    const uint32_t d = rt->lazy_dst, s = rt->lazy_src;
    const bool keep = (op & XLAT_LAZY_KEEP_CF) != 0;
    if (kind == FK_ADD) {
        rt->lazy_result = d + s;
        if (!keep)
            rt->lazy_cf = rt->lazy_result < d;
    } else if (kind == FK_SUB) {
        rt->lazy_result = d - s;
        if (!keep)
            rt->lazy_cf = d < s;
        rt->lazy_src = ~s & ~((1u << shift) - 1u);   /* XRIP keeps (~src) << shift */
    } else {
        rt->lazy_result = d;
        rt->lazy_cf = 0;
    }
    rt->lazy_op = (uint8_t)(op & 0x7eu);
}

uint32_t XLAT_HOT_FN(xlat_interp_call)(xlat_rt_t *rt, uint32_t flags)
{
    xlat_rt_pending(rt);
    const uint32_t r = xlat_interp_one(rt, flags);
    cf_mirror(rt);
    return r;
}

uint32_t XLAT_HOT_FN(xlat_rt_cond)(xlat_rt_t *rt, uint32_t cc)
{
    bool cf, zf, sf, of, pf;
    xlat_rt_pending(rt);
    if (rt->lazy_op) {
        const uint32_t r = rt->lazy_result, d = rt->lazy_dst, s = rt->lazy_src;
        uint32_t p = (r >> (rt->lazy_op & 31u)) & 0xffu;
        p ^= p >> 4;
        p ^= p >> 2;
        p ^= p >> 1;
        cf = rt->lazy_cf;
        zf = r == 0;
        sf = r >> 31;
        of = ((r ^ d) & (r ^ s)) >> 31;
        pf = !(p & 1u);
    } else {
        const uint32_t f = rt->eflags;
        cf = f & 1u;
        pf = f >> 2 & 1u;
        zf = f >> 6 & 1u;
        sf = f >> 7 & 1u;
        of = f >> 11 & 1u;
    }
    bool result;
    switch ((cc & 0x0fu) >> 1) {
    case 0: result = of; break;
    case 1: result = cf; break;
    case 2: result = zf; break;
    case 3: result = cf || zf; break;
    case 4: result = sf; break;
    case 5: result = pf; break;
    case 6: result = sf != of; break;
    default: result = zf || sf != of; break;
    }
    return result != (cc & 1u);
}

/* x86 flags image from the lazy state, as XRIP's resolve_flags(). */
static void resolve_rt(xlat_rt_t *rt)
{
    if (!rt->lazy_op)
        return;
    const uint32_t shift = rt->lazy_op & 31u, kind = rt->lazy_op >> 5;
    const uint32_t r = rt->lazy_result, d = rt->lazy_dst, s = rt->lazy_src;
    uint32_t p = (r >> shift) & 0xffu;
    p ^= p >> 4;
    p ^= p >> 2;
    p ^= p >> 1;
    uint32_t v = (uint32_t)rt->lazy_cf | (~p & 1u) << 2 | (uint32_t)(r == 0) << 6 |
                 (r >> 31) << 7 | (((r ^ d) & (r ^ s)) >> 31) << 11;
    uint32_t carries = d ^ s ^ r;
    if (kind == FK_SUB)
        carries = ~carries;
    if (kind != FK_LOGIC)
        v |= (carries >> shift) & 0x10u;
    rt->eflags = (rt->eflags & ~0x8d5u) | v;
    rt->lazy_op = 0;
}

uint32_t XLAT_HOT_FN(xlat_rt_resolve)(xlat_rt_t *rt)
{
    xlat_rt_pending(rt);
    resolve_rt(rt);
    return rt->eflags;
}

/* In flash as xlat_rt_rep (SRAM heap). */
uint32_t xlat_rt_popf(xlat_rt_t *rt, uint32_t value)
{
    xlat_rt_pending(rt);
    resolve_rt(rt);
    const uint32_t diff = (rt->eflags ^ value) & 0x7fd5u;
    if (diff & 0x7100u)
        return 0;       /* TF, IOPL, NT */
    if ((diff & 0x200u) && !xlat_rt_io(rt, XLAT_IO_SET_IF, value & 0x200u))
        return 0;
    rt->eflags = (rt->eflags & ~0x7fd5u) | (value & 0x7fd5u);
    rt->lazy_cf = (uint8_t)(rt->eflags & 1u);   /* resolved: lazy_cf = CF */
    return 1;
}

/* [linear, + len) is at rt->mem + linear (xlat_rt_t: fast or upper memory). */
static bool rep_direct(const xlat_rt_t *rt, uint32_t linear, uint32_t len)
{
    if (linear + len <= rt->mem_size)
        return true;
    return rt->umb_room && linear >= XLAT_UMB_BASE &&
           linear + len <= XLAT_UMB_BASE + XLAT_UMB_MARGIN + rt->umb_room;
}

/* Clear both cached ranges while the runtime state is active. */
static void gap_reset(void)
{
    if (gap_rt) {
        gap_rt->gap_lo = gap_rt->gap_hi = gap_rt->hit_lo = gap_rt->hit_hi = 0;
        gap_rt->gap2_lo = gap_rt->gap2_hi = 0;
    }
    xlat_memset(gap_recent, 0, sizeof(gap_recent));
    gap_next = 0;
}

void xlat_record_write(uint32_t linear, uint32_t len)
{
#ifndef XLAT_HOST_TEST
    uint32_t ipsr;
    __asm volatile("mrs %0, ipsr" : "=r"(ipsr));
    if (get_core_num() != 0 || ipsr)
        return; /* async modification of guest code violates the native ABI */
#endif
    if (!xlat_write_hi || linear < xlat_write_lo)
        xlat_write_lo = linear;
    if (linear + len > xlat_write_hi)
        xlat_write_hi = linear + len;
}

void XLAT_SRAM9_FN(xlat_note_host_write)(uint32_t linear, uint32_t len)
{
    /* Physical range, not a permission to write arbitrary guest memory.
     * The direct code map covers conventional RAM, UMB and HMA alike.
     * EMS backing and XMS above it cannot contain translated real-mode code. */
#ifndef XLAT_HOST_TEST
    uint32_t ipsr;
    __asm volatile("mrs %0, ipsr" : "=r"(ipsr));
    if (get_core_num() != 0 || ipsr)
        return;
#endif
    const uint32_t limit = XLAT_CODE_MAP_BYTES * 8u << XLAT_CODE_BLOCK_SHIFT;
    if (!len || linear >= limit)
        return;
    if (len > limit - linear)
        len = limit - linear;
    const uint32_t end = linear + len;
    for (uint32_t b = linear >> XLAT_CODE_BLOCK_SHIFT;
         b <= ((end - 1u) >> XLAT_CODE_BLOCK_SHIFT); ++b) {
        if (xlat_code_map[b >> 3] & (1u << (b & 7u))) {
            xlat_record_write(linear, len);
            break;
        }
    }
#if XLAT_LOG
    ++xlat_stats.host_local;
#endif
}

/* [addr, last] meets the x86 bytes of a live or cold region. Invalidated
 * chunks are retained for allocation/statistics, not for code protection.
 * Else *lo, *hi (when given) are narrowed to the gap around the write. */
static bool code_meets(uint32_t addr, uint32_t last, uint32_t *lo, uint32_t *hi,
                       uint32_t *run_lo, uint32_t *run_hi)
{
    const uint32_t wlo = lo ? *lo : addr, whi = hi ? *hi : last + 1u;
#if XLAT_HLE
    /* Include protected HLE source in the same positive/negative ranges.
     * No additional map lookup on the ordinary generated write path. */
    uint32_t sets = st->hle_sets_used;
    while (sets) {
        const unsigned set = (unsigned)__builtin_ctz(sets);
        sets &= sets - 1u;
        for (unsigned i = 0; i < HLE_WAYS; ++i) {
            const hle_binding_t *b = &st->hle_bindings[set * HLE_WAYS + i];
            if (!b->kind) continue;
            const uint32_t at = hle_linear(b->key), end = at + b->len;
            if (at >= whi || end <= wlo) continue;
            if (at <= last && end > addr) {
                *run_lo = at;
                *run_hi = end;
                return true;
            }
            if (end <= addr) {
                if (lo && end > *lo) *lo = end;
            } else if (hi && at < *hi) {
                *hi = at;
            }
        }
    }
#endif
    region_iter_t it = regions_in(wlo, whi);
    for (int k; (k = region_next(&it)) >= 0;) {
        const region_t *r = &st->region[k];
        if (!(r->live || r->cold) || r->lo >= whi || r->lo + r->span <= wlo)
            continue;
        xlat_stats.gap_candidates++;
        const uint8_t *d = st->arena.base + r->data_off;
        for (unsigned j = 0; j < r->n_runs; ++j) {
            uint32_t at;
            __builtin_memcpy(&at, d, 4);
            const uint32_t len = d[4] | (uint32_t)d[5] << 8;
            d += 8 + ((len + 3u) & ~3u);
            if (!len)
                continue;
            const uint32_t end = at + len;
            if (at <= last && end > addr) {
                *run_lo = at;
                *run_hi = end;
                return true;
            }
            if (end <= addr) {
                if (lo && end > *lo)
                    *lo = end;
            } else if (hi && at < *hi) {
                *hi = at;
            }
        }
    }
    return false;
}

/* In flash: called only for writes into marked blocks the cached gap and
 * hit do not cover. */
static inline void gap_promote(xlat_rt_t *rt, uint32_t lo, uint32_t hi)
{
    if (rt->gap_lo == lo && rt->gap_hi == hi)
        return;
    rt->gap2_lo = rt->gap_lo;
    rt->gap2_hi = rt->gap_hi;
    rt->gap_lo = lo;
    rt->gap_hi = hi;
}

uint32_t xlat_rt_gap(uint32_t addr, uint32_t last, xlat_rt_t *rt)
{
    uint32_t lo = addr & ~0xfffu, hi = (last | 0xfffu) + 1u, run_lo, run_hi;
    xlat_stats.gap_calls++;
    for (unsigned k = 0; k < GAP_RECENT; ++k) {
        if (addr >= gap_recent[k].lo && last < gap_recent[k].hi) {
            gap_promote(rt, gap_recent[k].lo, gap_recent[k].hi);
            ++xlat_stats.gap_reuse;
            return 0;
        }
    }
    if (!st || code_meets(addr, last, &lo, &hi, &run_lo, &run_hi)) {
        if (st) {
            rt->hit_lo = run_lo;
            rt->hit_hi = run_hi;
        }
        return 1;
    }
    gap_promote(rt, lo, hi);
    gap_recent[gap_next].lo = lo;
    gap_recent[gap_next].hi = hi;
    gap_next = (gap_next + 1u) & (GAP_RECENT - 1u);
    return 0;
}

/* Reuse the same exact negative cache for C memory helpers. */
static bool range_has_code(xlat_rt_t *rt, uint32_t first, uint32_t last)
{
    if ((first >= rt->gap_lo && last < rt->gap_hi) ||
        (first >= rt->gap2_lo && last < rt->gap2_hi))
        return false;
    if (rt->hit_lo < rt->hit_hi && last >= rt->hit_lo && first < rt->hit_hi)
        return true;
    return xlat_rt_gap(first, last, rt) != 0;
}

/* A fast string element can use conventional RAM or the audited VGA
 * aperture, but never bypass mapping checks for UMB/EMS/HMA. */
static bool string_ram(const xlat_rt_t *rt, uint32_t a, unsigned bytes)
{
    return rt->mem_size >= bytes && a <= rt->mem_size - bytes;
}

static bool string_vga(uint32_t a, unsigned bytes)
{
    return a >= 0xa0000u && a <= 0xc0000u - bytes;
}

static bool bus_write_ok(const xlat_rt_t *rt, uint32_t address, unsigned bytes)
{
    return (bytes == 1 || bytes == 2 || bytes == 4) &&
           address < 0x110000u && bytes <= 0x110000u - address &&
           (rep_direct(rt, address, bytes) || string_vga(address, bytes));
}

/* A decoded scalar store is already past effective-address calculation.
 * Never bypass EMS/HMA/other non-direct mappings for writes. A store to
 * live source is committed once, validated locally, then redispatched if
 * the active region was invalidated. The caller commits SP afterwards. */
uint32_t XLAT_HOT_FN(xlat_rt_bus_write)(xlat_rt_t *rt, uint32_t address, uint32_t value, unsigned bytes)
{
    /* Compute the mapping once, with the original bounds check first. */
    if ((bytes != 1u && bytes != 2u && bytes != 4u) ||
        address >= 0x110000u || bytes > 0x110000u - address) {
        ++xlat_stats.bus_write_miss;
        return 0;
    }
    const bool direct = rep_direct(rt, address, bytes);
    if (!direct && !string_vga(address, bytes)) {
        ++xlat_stats.bus_write_miss;
        return 0;
    }
    if (direct) {
        if (bytes == 1)
            rt->mem[address] = (uint8_t)value;
        else if (bytes == 2) {
            const uint16_t word = (uint16_t)value;
            __builtin_memcpy(rt->mem + address, &word, 2);
        } else
            __builtin_memcpy(rt->mem + address, &value, 4);
    } else {
        xlat_vga_write(address, value, bytes);
    }
    ++xlat_stats.bus_write;
    xlat_note_write_n(address, bytes);
    if (xlat_write_hi && !xlat_region_still_valid(rt)) {
        ++xlat_stats.bus_smc;
        return XLAT_MEM_REDISPATCH;
    }
    return 1;
}

/* Decoded ADD r/m,reg/imm: validate the write mapping before the first
 * read (VGA reads modify latches). Keep the exact XRIP lazy ADD flags;
 * the emitter can also reconstruct APSR for an immediately following Jcc. */
uint32_t xlat_rt_bus_add(xlat_rt_t *rt, uint32_t address, uint32_t value, unsigned bytes)
{
    if (!bus_write_ok(rt, address, bytes)) {
        ++xlat_stats.bus_write_miss;
        return 0;
    }
    const unsigned shift = 32u - bytes * 8u;
    const uint32_t dst = xlat_bus_read(address, bytes) << shift;
    const uint32_t src = value << shift;
    const uint32_t result = dst + src;
    const uint32_t status = xlat_rt_bus_write(rt, address, result >> shift, bytes);
    if (status) {
        rt->lazy_dst = dst;
        rt->lazy_src = src;
        rt->lazy_result = result;
        rt->lazy_op = (uint8_t)((FK_ADD << 5) | shift);
        rt->lazy_cf = result < dst;
        ++xlat_stats.bus_rmw;
    }
    return status;
}

/* The stack is 16-bit in JIT mode. The two reads of RETF deliberately
 * use separate addresses, including SP wrap, as XRIP's pop()/far_return. */
uint32_t xlat_rt_bus_pop(xlat_rt_t *rt, uint32_t release, uint32_t far_ret)
{
    uint16_t sp = (uint16_t)rt->sp;
    uint32_t value = xlat_bus_read(rt->seg_base[2] + sp, 2);
    sp = (uint16_t)(sp + 2u);
    if (far_ret) {
        value |= xlat_bus_read(rt->seg_base[2] + sp, 2) << 16;
        sp = (uint16_t)(sp + 2u);
    }
    rt->sp = (rt->sp & 0xffff0000u) | (uint16_t)(sp + release);
    ++xlat_stats.bus_pop;
    return value;
}

/* ARM r4-r10 are EAX, ECX, EDX, EBX, EBP, ESI, EDI in this order.
 * ESP is already in rt. No writes to XRIP's register file or decoder state. */
static inline __attribute__((always_inline)) uint32_t *scalar_reg(xlat_rt_t *rt, uint32_t *frame, unsigned reg)
{
    return reg == 4u ? &rt->sp : &frame[reg - (reg > 4u)];
}

static inline __attribute__((always_inline)) uint32_t scalar_get(xlat_rt_t *rt, uint32_t *frame, unsigned reg, unsigned bytes)
{
    if (bytes == 1u)
        return (uint8_t)(frame[reg & 3u] >> (reg >= 4u ? 8u : 0u));
    const uint32_t v = *scalar_reg(rt, frame, reg);
    return bytes == 2u ? (uint16_t)v : v;
}

static inline __attribute__((always_inline)) void scalar_put(xlat_rt_t *rt, uint32_t *frame, unsigned reg, unsigned bytes, uint32_t v)
{
    if (bytes == 1u) {
        const unsigned shift = reg >= 4u ? 8u : 0u;
        uint32_t *p = &frame[reg & 3u];
        *p = (*p & ~(0xffu << shift)) | ((v & 0xffu) << shift);
    } else {
        uint32_t *p = scalar_reg(rt, frame, reg);
        *p = bytes == 2u ? (*p & 0xffff0000u) | (uint16_t)v : v;
    }
}


/* Read-only string operands use the same mapping as the scalar path.
 * Keep conventional memory inline; other windows use the XRIP bus read,
 * without loading or spilling the architectural XRIP register file. */
static inline __attribute__((always_inline)) uint32_t scalar_mem_value(const uint8_t *p,
                                                                     unsigned bytes)
{
    if (bytes == 1u)
        return *p;
    if (bytes == 2u) {
        uint16_t v;
        __builtin_memcpy(&v, p, 2);
        return v;
    }
    uint32_t v;
    __builtin_memcpy(&v, p, 4);
    return v;
}

/* Elements of a REPE/REPNE CMPS/SCAS chunk between IRQ/deadline checks:
 * at about 8 cycles an element, well under 1 us. */
#define SC_STR_CHUNK 64u

/* One chunk of REPE (until_ne) or REPNE CMPS/SCAS over direct RAM:
 * elements done (0: the chunk does not fit RAM and both 64-KiB offsets,
 * or is a single element), the last pair in ab, whether the condition
 * ended the REP. One generic out-of-line copy keeps RAM_4_EXT small. */
static __attribute__((noinline, optimize("no-unswitch-loops", "no-peel-loops"))) uint32_t
XLAT_STR_HOT_FN(scalar_str_fast)(
    const xlat_rt_t *rt, uint32_t sa, uint32_t da, uint16_t si, uint16_t di, int step,
    unsigned bytes, bool scas, uint32_t acc, bool until_ne, uint32_t left,
    uint32_t ab[2], bool *stop)
{
    uint32_t n = left < SC_STR_CHUNK ? left : SC_STR_CHUNK;
    if (rt->budget_limit && (int32_t)n > rt->budget)
        n = (uint32_t)rt->budget;
    if (n < 2u)
        return 0;
    const uint32_t span = (n - 1u) * bytes;
    if (!scas && !(step > 0 ? si + span + bytes <= 0x10000u && string_ram(rt, sa, span + bytes)
                            : si >= span && string_ram(rt, sa - span, span + bytes)))
        return 0;
    if (!(step > 0 ? di + span + bytes <= 0x10000u && string_ram(rt, da, span + bytes)
                   : di >= span && string_ram(rt, da - span, span + bytes)))
        return 0;
    const uint8_t *ps = rt->mem + sa, *pd = rt->mem + da;
    uint32_t a, b, k = 0;
    bool s;
    do {
        a = scas ? acc : scalar_mem_value(ps, bytes);
        b = scalar_mem_value(pd, bytes);
        ps += step;
        pd += step;
        ++k;
        s = until_ne ? a != b : a == b;
    } while (!s && k < n);
    ab[0] = a;
    ab[1] = b;
    *stop = s;
    return k;
}

static inline uint32_t scalar_string_value(xlat_rt_t *rt, uint32_t a, unsigned bytes)
{
    if (!string_ram(rt, a, bytes))
        return xlat_bus_read(a, bytes);
    if (bytes == 1u)
        return rt->mem[a];
    if (bytes == 2u) {
        uint16_t v;
        __builtin_memcpy(&v, rt->mem + a, 2);
        return v;
    }
    uint32_t v;
    __builtin_memcpy(&v, rt->mem + a, 4);
    return v;
}

/* SCAS/CMPS/LODS, including large CX and side exits. The existing scalar
 * snapshot supplies EAX/ECX/ESI/EDI; no full XRIP state switch or opcode
 * fetch. Read both operands before committing a comparison. Materialize
 * the last comparison once, including a partial REP stopped by IRQ. */
/* Not unswitched per kind: one copy in RAM_4_EXT (the REP chunk is out of line). */
static __attribute__((noinline, optimize("no-unswitch-loops", "no-peel-loops"))) uint32_t
XLAT_STR_HOT_FN(scalar_string_read)(xlat_rt_t *rt, uint32_t *frame,
                                   const uint16_t *d, unsigned bytes)
{
    const unsigned kind = d[1] & 7u;
    const unsigned rep = (d[1] >> SC_STR_REP_SHIFT) & 3u;
    if ((kind != STR_LODS && kind != STR_CMPS && kind != STR_SCAS) || rep > 2u) {
        ++xlat_stats.scalar_refused;
        return SC_REFUSED;
    }
    const uint32_t sb = rt->seg_base[(d[1] >> SC_STR_SEG_SHIFT) & 3u];
    const uint32_t db = rt->seg_base[0];
    const int step = (rt->eflags & 0x400u) ? -(int)bytes : (int)bytes;
    const unsigned shift = 32u - bytes * 8u;
    uint32_t left = rep ? (uint16_t)frame[1] : 1u;
    uint16_t si = (uint16_t)frame[5], di = (uint16_t)frame[6];
    uint32_t a = 0, b = 0, done = 0;
    const uint32_t acc = frame[0] << shift >> shift;
    bool complete = !left;
    ++xlat_stats.fast_string_calls;
    while (left) {
        if (*rt->intr || (rt->wall_deadline &&
            (int32_t)(*rt->clock - rt->wall_deadline) >= 0) ||
            (rt->budget_limit && rt->budget <= 0))
            break;
        const uint32_t sa = sb + si, da = db + di;
        /* REPE/REPNE CMPS/SCAS over conventional RAM: up to
         * SC_STR_CHUNK elements with the IRQ, deadline and budget checks
         * above done once (reading the timer per element cost about 80
         * cycles of 86 per byte in Dhrystone's strcmp). The chunk stays
         * inside both 64-KiB offsets and inside RAM; otherwise one
         * element goes the reference way below. */
        if (rep && kind != STR_LODS && left > 1u) {
            uint32_t ab[2];
            bool stop;
            const uint32_t k = scalar_str_fast(rt, sa, da, si, di, step, bytes,
                                               kind == STR_SCAS, acc, rep == 1u, left, ab, &stop);
            if (k) {
                a = ab[0];
                b = ab[1];
                done += k;
                left -= k;
                rt->budget -= (int32_t)k;
                if (kind == STR_CMPS)
                    si = (uint16_t)(si + (int32_t)k * step);
                di = (uint16_t)(di + (int32_t)k * step);
                complete = stop || !left;
                if (complete)
                    break;
                continue;
            }
        }
        /* Two non-direct reads may have observable device ordering.
         * Retain the reference path before either read in this case. */
        if (kind == STR_CMPS && !string_ram(rt, sa, bytes) &&
            !string_ram(rt, da, bytes)) {
            if (!done) {
                ++xlat_stats.scalar_refused;
                return SC_REFUSED;
            }
            break;
        }
        a = kind == STR_SCAS ? acc : scalar_string_value(rt, sa, bytes);
        if (kind != STR_LODS)
            b = scalar_string_value(rt, da, bytes);
        if (kind != STR_SCAS)
            si = (uint16_t)(si + step);
        if (kind != STR_LODS)
            di = (uint16_t)(di + step);
        ++done;
        --left;
        if (rep)
            --rt->budget;
        /* Like string_step(): CX exhaustion or the compare condition
         * ends REP. CX=0 before entry leaves flags and registers alone. */
        complete = !left || (kind != STR_LODS &&
                   ((rep == 1u && a != b) || (rep == 2u && a == b)));
        if (complete)
            break;
    }
    if (done) {
        if (kind != STR_SCAS)
            frame[5] = (frame[5] & 0xffff0000u) | si;
        if (kind != STR_LODS)
            frame[6] = (frame[6] & 0xffff0000u) | di;
        if (rep)
            frame[1] = (frame[1] & 0xffff0000u) | (uint16_t)left;
        if (kind == STR_LODS)
            scalar_put(rt, frame, 0, bytes, a);
        else {
            /* Exact XRIP sub_flags representation, including AF/OF/PF. */
            rt->lazy_dst = a << shift;
            rt->lazy_src = (~b) << shift;
            rt->lazy_result = (a - b) << shift;
            rt->lazy_cf = a < b;
            rt->lazy_op = (uint8_t)((FK_SUB << 5) | shift);
        }
    }
    xlat_stats.fast_string_elems += done;
    rt->ip = complete ? d[5] : d[6];
    if (!complete || *rt->intr) {
        if (!complete && !*rt->intr && ((rt->budget_limit && rt->budget <= 0) ||
            (rt->wall_deadline && (int32_t)(*rt->clock - rt->wall_deadline) >= 0)))
            ++xlat_stats.rep_yield;
        ++xlat_stats.scalar_stop;
        return SC_STOP;
    }
    if (!(d[0] & SC_CONT)) {
        ++xlat_stats.scalar_dispatch;
        return SC_DISPATCH;
    }
    ++xlat_stats.scalar_resume;
    return SC_RESUME;
}

/* STI + one unprefixed string transfer. Neither STI nor its successor
 * changes arithmetic flags. No guest instruction can observe the temporary
 * IF state while the pair is in the helper; publish IF only after the
 * protected operation is committed. In the IF=1 case an IRQ can instead
 * be taken at the successor IP before it has any effects. */
static uint32_t scalar_sti_string(xlat_rt_t *rt, uint32_t *frame,
                                  const uint16_t *d, unsigned bytes)
{
    const unsigned kind = d[1] & 7u;
    const bool load = kind == STR_LODS || kind == STR_MOVS;
    const bool store = kind == STR_STOS || kind == STR_MOVS;
    const uint16_t si = (uint16_t)frame[5], di = (uint16_t)frame[6];
    const uint32_t sa = rt->seg_base[(d[1] >> SC_STR_SEG_SHIFT) & 3u] + si;
    const uint32_t da = rt->seg_base[0] + di;
    /* A source read must be side-effect-free before a possible store
     * refusal. Admit conventional RAM only for the paired source read;
     * other mappings fall back to STI and the ordinary shadow path. */
    if ((bytes != 1u && bytes != 2u) || (!load && !store) ||
        (load && !string_ram(rt, sa, bytes)) ||
        (store && !bus_write_ok(rt, da, bytes))) {
        ++xlat_stats.scalar_refused;
        return SC_REFUSED;
    }
    const bool enabled = (rt->eflags & 0x200u) != 0;
    if (enabled && *rt->intr) {
        rt->ip = (uint16_t)(d[6] + 1u);  /* STI with IF=1 creates no shadow */
        ++xlat_stats.scalar_stop;
        return SC_STOP;
    }
    const uint32_t value = load ? scalar_string_value(rt, sa, bytes) : frame[0];
    const uint32_t status = store ? xlat_rt_bus_write(rt, da, value, bytes) : 1u;
    if (!status) {   /* no guest effects, including IF */
        ++xlat_stats.scalar_refused;
        return SC_REFUSED;
    }
    const int step = (rt->eflags & 0x400u) ? -(int)bytes : (int)bytes;
    if (load)
        frame[5] = (frame[5] & 0xffff0000u) | (uint16_t)(si + step);
    if (store)
        frame[6] = (frame[6] & 0xffff0000u) | (uint16_t)(di + step);
    else
        scalar_put(rt, frame, 0, bytes, value);
    if (!enabled)
        xlat_rt_io(rt, XLAT_IO_SET_IF, 1);  /* shadow consumed, no XRIP shadow */
    rt->ip = d[5];
    ++xlat_stats.fast_string_calls;
    ++xlat_stats.fast_string_elems;
    if (*rt->intr || status == XLAT_MEM_REDISPATCH) {
        ++xlat_stats.scalar_stop;
        return SC_STOP;
    }
    if (!(d[0] & SC_CONT)) {
        ++xlat_stats.scalar_dispatch;
        return SC_DISPATCH;
    }
    ++xlat_stats.scalar_resume;
    return SC_RESUME;
}

/* Each entry is selected at emission time. Preserve the original IRQ /
 * invalid-width checks and commit protocol for every descriptor. */
static inline __attribute__((always_inline)) uint32_t scalar_begin(xlat_rt_t *rt, const uint16_t *d, unsigned bytes)
{
    if (*rt->intr) {
        rt->ip = d[6];
        ++xlat_stats.scalar_stop;
        return SC_STOP;
    }
    if (bytes > 4u) {
        ++xlat_stats.scalar_refused;
        return SC_REFUSED;
    }
    return SC_RESUME;
}

static inline __attribute__((always_inline)) uint32_t scalar_finish(xlat_rt_t *rt, unsigned ctl,
                                           uint32_t status, uint32_t next, uint32_t resume)
{
    if (!status) {
        ++xlat_stats.scalar_refused;
        return SC_REFUSED;
    }
    rt->ip = next;
    if (*rt->intr) {
        ++xlat_stats.scalar_stop;
        return SC_STOP;
    }
    if (status == XLAT_MEM_REDISPATCH || !(ctl & SC_CONT)) {
        ++xlat_stats.scalar_dispatch;
        return SC_DISPATCH;
    }
    ++xlat_stats.scalar_resume;
    return resume;
}

static inline __attribute__((always_inline)) unsigned scalar_bytes(const uint16_t *d)
{
    return 1u << ((d[0] >> 4) & 3u);
}

static inline __attribute__((always_inline)) uint32_t scalar_imm(const uint16_t *d)
{
    return d[3] | (uint32_t)d[4] << 16;
}

/* Only the common memory paths move into SRAM. String and stack groups
 * have their own compact frames; no whole 16-way selector is needed. */
uint32_t XLAT_HOT_FN(xlat_rt_scalar_load)(xlat_rt_t *rt, uint32_t *frame, const uint16_t *d, uint32_t address)
{
    const unsigned bytes = scalar_bytes(d), ctl = d[0], op = ctl & 15u, reg = (ctl >> 6) & 7u;
    const uint32_t next = d[5];
    const uint32_t begin = scalar_begin(rt, d, bytes);
    if (begin != SC_RESUME)
        return begin;
    uint32_t v = xlat_bus_read(address, bytes);
    if (op == SC_SEG_LOAD)
        rt->seg_base[reg] = (uint32_t)(uint16_t)v << 4;
    else {
        if (op == SC_MOVSX)
            v = bytes == 1u ? (uint32_t)(int32_t)(int8_t)v : (uint32_t)(int32_t)(int16_t)v;
        scalar_put(rt, frame, reg, op == SC_LOAD ? bytes : (ctl & SC_WIDE ? 4u : 2u), v);
    }
    return scalar_finish(rt, ctl, 1u, next, SC_RESUME);
}

uint32_t XLAT_HOT_FN(xlat_rt_scalar_store)(xlat_rt_t *rt, uint32_t address, uint32_t value, const uint16_t *d)
{
    const unsigned bytes = scalar_bytes(d), ctl = d[0];
    const uint32_t next = d[5];
    const uint32_t begin = scalar_begin(rt, d, bytes);
    if (begin != SC_RESUME)
        return begin;
    return scalar_finish(rt, ctl, xlat_rt_bus_write(rt, address, value, bytes), next, SC_RESUME);
}

uint32_t xlat_rt_scalar_add(xlat_rt_t *rt, uint32_t address, uint32_t value, const uint16_t *d)
{
    const unsigned bytes = scalar_bytes(d), ctl = d[0];
    const uint32_t next = d[5];
    const uint32_t begin = scalar_begin(rt, d, bytes);
    if (begin != SC_RESUME)
        return begin;
    return scalar_finish(rt, ctl, xlat_rt_bus_add(rt, address, value, bytes), next, SC_RESUME_ADD);
}

uint32_t xlat_rt_scalar_push(xlat_rt_t *rt, uint32_t *frame, const uint16_t *d)
{
    const unsigned ctl = d[0], reg = (ctl >> 6) & 7u;
    const uint32_t next = d[5];
    const uint32_t begin = scalar_begin(rt, d, scalar_bytes(d));
    if (begin != SC_RESUME)
        return begin;
    const uint16_t sp = (uint16_t)(rt->sp - 2u);
    const uint32_t v = (ctl & 15u) == SC_SEG_PUSH ? rt->seg_base[reg] >> 4 :
        (ctl & SC_IMM) ? scalar_imm(d) : scalar_get(rt, frame, reg, 2u);
    const uint32_t status = xlat_rt_bus_write(rt, rt->seg_base[2] + sp, v, 2u);
    if (status)
        rt->sp = (rt->sp & 0xffff0000u) | sp;
    return scalar_finish(rt, ctl, status, next, SC_RESUME);
}

uint32_t xlat_rt_scalar_pop(xlat_rt_t *rt, uint32_t *frame, const uint16_t *d)
{
    const unsigned ctl = d[0], op = ctl & 15u, reg = (ctl >> 6) & 7u;
    uint32_t next = d[5];
    const uint32_t begin = scalar_begin(rt, d, scalar_bytes(d));
    if (begin != SC_RESUME)
        return begin;
    const uint32_t v = xlat_rt_bus_pop(rt, scalar_imm(d), op == SC_RETF);
    if (op == SC_POP)
        scalar_put(rt, frame, reg, 2u, v);
    else if (op == SC_SEG_POP)
        rt->seg_base[reg] = (uint32_t)(uint16_t)v << 4;
    else {
        next = (uint16_t)v;
        if (op == SC_RETF) {
            rt->cs = (uint16_t)(v >> 16);
            rt->seg_base[1] = (uint32_t)rt->cs << 4;
        }
    }
    return scalar_finish(rt, ctl, 1u, next, SC_RESUME);
}

uint32_t XLAT_STR_HOT_FN(xlat_rt_scalar_str_read)(xlat_rt_t *rt, uint32_t *frame, const uint16_t *d)
{
    const unsigned bytes = scalar_bytes(d);
    const uint32_t begin = scalar_begin(rt, d, bytes);
    return begin != SC_RESUME ? begin : scalar_string_read(rt, frame, d, bytes);
}

uint32_t xlat_rt_scalar_sti_str(xlat_rt_t *rt, uint32_t *frame, const uint16_t *d)
{
    const unsigned bytes = scalar_bytes(d);
    const uint32_t begin = scalar_begin(rt, d, bytes);
    return begin != SC_RESUME ? begin : scalar_sti_string(rt, frame, d, bytes);
}

/* Check at the last possible moment before the full GPR spill. The
 * synchronized string path still rechecks CPU state and the deadline. */
uint32_t xlat_rt_string_ready(xlat_rt_t *rt)
{
    if (*rt->intr || (rt->wall_deadline &&
        (int32_t)(*rt->clock - rt->wall_deadline) >= 0) ||
        (rt->budget_limit && rt->budget <= 0)) {
        ++xlat_stats.string_preempt;
        return 0;
    }
    return 1;
}

uint32_t xlat_rt_string_fast(xlat_rt_t *rt, uint32_t src, uint32_t dst, uint32_t ctl)
{
    const uint32_t count = ctl & 0xffffu;
    const unsigned bytes = (ctl >> 16) & 7u;
    const bool stos = (ctl & XLAT_REP_STOS) != 0;
    if (bytes != 1 && bytes != 2 && bytes != 4)
        return 0;
    const int step = (rt->eflags & 0x400u) ? -(int)bytes : (int)bytes;
    const uint32_t sb = rt->seg_base[(ctl >> XLAT_REP_SEG_SHIFT) & 3u], db = rt->seg_base[0];
    uint16_t si = (uint16_t)(src - sb), di = (uint16_t)(dst - db);
    uint32_t done = 0;
    ++xlat_stats.fast_string_calls;
    while (done < count) {
        if (*rt->intr || (rt->wall_deadline &&
            (int32_t)(*rt->clock - rt->wall_deadline) >= 0) ||
            (rt->budget_limit && rt->budget <= 0))
            break;
        const uint32_t sa = sb + si, da = db + di;
        const bool dr = string_ram(rt, da, bytes);
        const bool sr = !stos && string_ram(rt, sa, bytes);
        if ((!dr && !string_vga(da, bytes)) ||
            (!stos && !sr && !string_vga(sa, bytes)))
            break;
        if ((rt->code_map[da >> (XLAT_CODE_BLOCK_SHIFT + 3u)] >>
             ((da >> XLAT_CODE_BLOCK_SHIFT) & 7u)) & 1u) {
            if (range_has_code(rt, da, da + bytes - 1u))
                break;  /* before even a VGA read: latches have side effects */
        }
        uint32_t v = src;
        if (!stos) {
            if (!sr)
                v = xlat_vga_read(sa, bytes);
            else if (bytes == 1)
                v = rt->mem[sa];
            else if (bytes == 2) {
                uint16_t w;
                __builtin_memcpy(&w, rt->mem + sa, 2);
                v = w;
            } else
                __builtin_memcpy(&v, rt->mem + sa, 4);
        }
        if (!dr)
            xlat_vga_write(da, v, bytes);
        else if (bytes == 1)
            rt->mem[da] = (uint8_t)v;
        else if (bytes == 2) {
            const uint16_t w = (uint16_t)v;
            __builtin_memcpy(rt->mem + da, &w, 2);
        } else
            __builtin_memcpy(rt->mem + da, &v, 4);
        if (!stos)
            si = (uint16_t)(si + step);
        di = (uint16_t)(di + step);
        ++done;
        --rt->budget;
    }
    xlat_stats.fast_string_elems += done;
    return done;
}

/* The protected POP is a direct stack read: no interpreter context,
 * no pending shadow is left behind after the pair. */
uint32_t xlat_rt_sti_pop(xlat_rt_t *rt, uint32_t seg)
{
    const uint32_t addr = rt->seg_base[2] + (uint16_t)rt->sp;
    if ((seg != 0 && seg != 3) || !rep_direct(rt, addr, 2)) {
        ++xlat_stats.shadow_mem_miss;
        return 0;
    }
    if (*rt->intr) {
        ++xlat_stats.shadow_irq_miss;
        return 0;
    }
    uint16_t selector;
    __builtin_memcpy(&selector, rt->mem + addr, 2);
    if (*rt->intr) {
        ++xlat_stats.shadow_irq_miss;
        return 0;   /* IF was already set: IRQ can precede POP */
    }
    if (!(rt->eflags & 0x200u) && !xlat_rt_io(rt, XLAT_IO_SET_IF, 1))
        return 0;
    rt->sp = (rt->sp & 0xffff0000u) | (uint16_t)(rt->sp + 2u);
    rt->seg_base[seg] = (uint32_t)selector << 4;
    ++xlat_stats.shadow_pop;
    ++xlat_stats.shadow_fast;
    xlat_stats.shadow_umb += addr >= rt->mem_size;
    return XLAT_IO_DONE | (*rt->intr ? XLAT_IO_BOUNDARY : 0u);
}

/* In flash, not SRAM (__time_critical_func): the SRAM heap is small, and
 * the copy itself is bound by guest memory. */
static uint32_t rep_chunk(xlat_rt_t *rt, uint32_t src, uint32_t dst, uint32_t ctl)
{
    const uint32_t n = ctl & 0xffffu, bytes = ctl >> 16 & 7u;
    const bool stos = (ctl & XLAT_REP_STOS) != 0;
    if (!n || (rt->eflags & 0x400u))
        return 0;
    const uint32_t len = n * bytes;
    if ((dst - rt->seg_base[0]) + len > 0x10000u || !rep_direct(rt, dst, len))
        return 0;
    if (!stos && ((src - rt->seg_base[ctl >> XLAT_REP_SEG_SHIFT & 3u]) + len > 0x10000u ||
                  !rep_direct(rt, src, len)))
        return 0;
    /* no translated code in the destination (as the write checks): the
     * blocks, then the bytes when a block is marked */
    for (uint32_t b = dst >> XLAT_CODE_BLOCK_SHIFT; b <= (dst + len - 1u) >> XLAT_CODE_BLOCK_SHIFT; ++b)
        if (rt->code_map[b >> 3] >> (b & 7u) & 1u) {
            if (range_has_code(rt, dst, dst + len - 1u))
                return 0;
            break;
        }
    uint8_t *d = rt->mem + dst;
    if (stos) {
        uint32_t v = bytes == 1 ? (src & 0xffu) * 0x01010101u
                     : bytes == 2 ? (src & 0xffffu) * 0x00010001u : src;
        uint32_t k = 0;
        for (; k + 4u <= len; k += 4u)
            __builtin_memcpy(d + k, &v, 4);
        for (; k < len; ++k)
            d[k] = (uint8_t)(v >> (8u * (k & 3u)));   /* the pattern goes on byte by byte */
        return 1;
    }
    const uint8_t *s = rt->mem + src;
    if (dst > src && dst < src + len) {
        /* forward overlap: element by element, each read whole before it
         * is written, as the instruction does (MOVSW at dst = src + 1
         * repeats the first byte pair, not the first byte) */
        for (uint32_t k = 0; k < len; k += bytes) {
            if (bytes == 4) {
                uint32_t w;
                __builtin_memcpy(&w, s + k, 4);
                __builtin_memcpy(d + k, &w, 4);
            } else if (bytes == 2) {
                uint16_t w;
                __builtin_memcpy(&w, s + k, 2);
                __builtin_memcpy(d + k, &w, 2);
            } else {
                d[k] = s[k];
            }
        }
        return 1;
    }
    uint32_t k = 0;
#if defined(__arm__) && defined(__thumb2__)
    /* LDM/STM require word-aligned host pointers. Equal alignment permits
     * a byte prefix; the hazardous forward-overlap case returned above.
     * For dst <= src, reading ahead is safe: no earlier store can change
     * a later source byte. Keep the same REP chunk / IRQ boundary. */
    if (len >= 32u && !(((uintptr_t)s ^ (uintptr_t)d) & 3u)) {
        for (; ((uintptr_t)(s + k) & 3u) != 0; ++k)
            d[k] = s[k];
        const uint8_t *sp = s + k;
        uint8_t *dp = d + k;
        uint32_t blocks = (len - k) >> 4;
        k += blocks << 4;
        do {
            __asm__ volatile (
                "ldmia.w %[src]!, {r0-r3}\n\t"
                "stmia.w %[dst]!, {r0-r3}"
                : [src] "+&r" (sp), [dst] "+&r" (dp)
                :
                : "r0", "r1", "r2", "r3", "memory");
        } while (--blocks);
    }
#endif
    for (; k + 4u <= len; k += 4u) {
        uint32_t w;
        __builtin_memcpy(&w, s + k, 4);
        __builtin_memcpy(d + k, &w, 4);
    }
    for (; k < len; ++k)
        d[k] = s[k];
    return 1;
}

uint32_t XLAT_STR_HOT_FN(xlat_rt_rep)(xlat_rt_t *rt, uint32_t src, uint32_t dst, uint32_t ctl)
{
    const uint32_t count = ctl & 0xffffu, bytes = ctl >> 16 & 7u;
    const bool stos = (ctl & XLAT_REP_STOS) != 0;
    uint32_t done = 0;
    while (done < count) {
        if (*rt->intr || (rt->wall_deadline &&
            (int32_t)(*rt->clock - rt->wall_deadline) >= 0) ||
            (rt->budget_limit && rt->budget <= 0))
            break;
        const uint32_t left = count - done;
        const uint32_t n = left < XLAT_REP_CHUNK ? left : XLAT_REP_CHUNK;
        if (!rep_chunk(rt, stos ? src : src + done * bytes, dst + done * bytes,
                       (ctl & ~0xffffu) | n)) {
            /* DF=1 rejects bulk at done=0. In all other cases the
             * prefix already copied ran forward. Offsets wrap in fast. */
            done += xlat_rt_string_fast(rt, stos ? src : src + done * bytes,
                                       dst + done * bytes, (ctl & ~0xffffu) | left);
            break;
        }
        /* The next iteration checks IRQ, deadline and budget before the
         * next chunk. On completion the generated REP tail checks IRQ. */
        done += n;
    }
    if (done < count && ((rt->budget_limit && rt->budget <= 0) ||
        (rt->wall_deadline && (int32_t)(*rt->clock - rt->wall_deadline) >= 0))) {
        ++xlat_stats.rep_yield;
        return done | XLAT_REP_YIELD;
    }
    return done;
}

static uint32_t szp(uint32_t value, int bits)
{
    uint32_t p = value & 0xffu;
    p ^= p >> 4;
    p ^= p >> 2;
    p ^= p >> 1;
    return (value == 0 ? 0x40u : 0u) | ((value >> (bits - 8)) & 0x80u) | (~p & 1u) << 2;
}

/* Shift / rotate group 2 (C0, C1, D0-D3) as XRIP's op_grp2_8/16. ctl:
 * bits 0-2 the operation (/reg), bit 3 16-bit, bits 8-15 the count. A
 * count of 0 (mod 32) changes nothing, not even the lazy flags; otherwise
 * the flags end up resolved in rt->eflags. Called from generated code. */
uint32_t XLAT_HOT_FN(xlat_rt_shift)(xlat_rt_t *rt, uint32_t value, uint32_t ctl)
{
    xlat_rt_pending(rt);
    const uint32_t op = ctl & 7u, bits = ctl & 8u ? 16u : 8u, mask = (1u << bits) - 1u;
    const uint32_t cnt = (ctl >> 8) & 0x1fu;
    uint32_t s = value & mask;
    if (!cnt)
        return s;
    resolve_rt(rt);
    uint32_t cf = rt->eflags & 1u, of = (rt->eflags >> 11) & 1u, flags_szp = 0;
    bool set_szp = false;
    const uint32_t top = bits - 1u;
    switch (op) {
    case 0: {   /* ROL */
        const uint32_t k = cnt & top;
        s = ((s << k) | (s >> ((bits - k) & top))) & mask;
        cf = s & 1u;
        of = cf ^ ((s >> top) & 1u);
        break;
    }
    case 1: {   /* ROR */
        const uint32_t k = cnt & top;
        s = ((s >> k) | (s << ((bits - k) & top))) & mask;
        cf = s >> top;
        of = (s >> top) ^ ((s >> (top - 1u)) & 1u);
        break;
    }
    case 2: {   /* RCL: rotate [operand:CF] */
        const uint32_t k = bits == 8 ? cnt % 9u : (cnt >= 17 ? cnt - 17 : cnt);
        const uint32_t ring = (s << 1) | cf, wide = (1u << (bits + 1)) - 1u;
        const uint32_t sh = ((ring << k) | (ring >> (bits + 1 - k))) & wide;
        s = sh >> 1;
        cf = sh & 1u;
        of = cf ^ ((s >> top) & 1u);
        break;
    }
    case 3: {   /* RCR: rotate [CF:operand] */
        const uint32_t k = bits == 8 ? cnt % 9u : (cnt >= 17 ? cnt - 17 : cnt);
        const uint32_t ring = (cf << bits) | s, wide = (1u << (bits + 1)) - 1u;
        const uint32_t sh = ((ring >> k) | (ring << (bits + 1 - k))) & wide;
        s = sh & mask;
        cf = sh >> bits;
        of = (s >> top) ^ ((s >> (top - 1u)) & 1u);
        break;
    }
    case 4:
    case 6:     /* SHL */
        cf = cnt <= bits ? (s >> (bits - cnt)) & 1u : 0u;
        s = (s << cnt) & mask;
        of = cf ^ (s >> top);
        set_szp = true;
        break;
    case 5:     /* SHR */
        of = cnt == 1 && (s >> top);
        cf = cnt <= bits ? (s >> (cnt - 1u)) & 1u : 0u;
        s >>= cnt;
        set_szp = true;
        break;
    default: {  /* SAR */
        const int32_t sv = bits == 8 ? (int32_t)(int8_t)s : (int32_t)(int16_t)s;
        cf = (s >> ((cnt <= bits ? cnt : bits) - 1u)) & 1u;
        s = (uint32_t)(sv >> cnt) & mask;
        of = 0;
        set_szp = true;
        break;
    }
    }
    uint32_t f = (rt->eflags & ~0x801u) | cf | of << 11;
    if (set_szp) {
        flags_szp = szp(s, (int)bits);
        f = (f & ~0xc4u) | flags_szp;
    }
    rt->eflags = f;
    cf_mirror(rt);
    return s;
}

/* MUL / IMUL / DIV / IDIV (F6, F7 /4-/7) and IMUL r, r/m, imm (69, 6B) as
 * XRIP. ctl: bits 0-3 the operation (4-7 as /reg, 8 the three-operand IMUL),
 * bit 4 16-bit. axdx: AX | DX << 16, or the immediate for IMUL r, r/m, imm.
 * Returns the new AX | DX << 16 (the destination for the three-operand form)
 * in the low word; the high word is 1 when DIV / IDIV fault (#DE: nothing
 * changed, XRIP runs the instruction). DIV / IDIV leave the flags alone. */
uint64_t XLAT_HOT_FN(xlat_rt_muldiv)(xlat_rt_t *rt, uint32_t ctl, uint32_t operand, uint32_t axdx)
{
    xlat_rt_pending(rt);
    const uint32_t op = ctl & 15u;
    const bool w = (ctl & 16u) != 0;
    uint32_t ax = axdx & 0xffffu, dx = axdx >> 16, out;
    bool cfof;
    switch (op) {
    case 4:     /* MUL */
        if (w) {
            const uint32_t t = (operand & 0xffffu) * ax;
            out = t;
            resolve_rt(rt);
            rt->eflags = (rt->eflags & ~0xc4u) | szp(t & 0xffffu, 16);
            cfof = (t >> 16) != 0;
        } else {
            const uint32_t t = (operand & 0xffu) * (ax & 0xffu);
            out = t | dx << 16;
            resolve_rt(rt);
            rt->eflags = (rt->eflags & ~0xc4u) | szp(t & 0xffu, 8);
            cfof = (t >> 8) != 0;
        }
        break;
    case 5:     /* IMUL */
        if (w) {
            const int32_t t = (int32_t)(int16_t)ax * (int32_t)(int16_t)operand;
            out = (uint32_t)t;
            cfof = t != (int32_t)(int16_t)t;
        } else {
            const int32_t t = (int32_t)(int8_t)ax * (int32_t)(int8_t)operand;
            out = ((uint32_t)t & 0xffffu) | dx << 16;
            cfof = (int16_t)t != (int16_t)(int8_t)t;
        }
        resolve_rt(rt);
        break;
    case 6:     /* DIV */
        if (w) {
            const uint32_t v = ax | dx << 16, d = operand & 0xffffu;
            if (!d || v / d > 0xffffu)
                return 1ull << 32;
            return (uint64_t)((v / d) | (v % d) << 16);
        } else {
            const uint32_t d = operand & 0xffu;
            if (!d || ax / d > 0xffu)
                return 1ull << 32;
            return (uint64_t)((ax / d) | (ax % d) << 8 | dx << 16);
        }
    case 7:     /* IDIV */
        if (w) {
            const int32_t v = (int32_t)(ax | dx << 16), d = (int16_t)operand;
            if (!d || (v == INT32_MIN && d == -1))
                return 1ull << 32;
            const int32_t q = v / d, r = v % d;
            if (q < -32768 || q > 32767)
                return 1ull << 32;
            return (uint64_t)(((uint32_t)q & 0xffffu) | ((uint32_t)r & 0xffffu) << 16);
        } else {
            const int32_t v = (int16_t)ax, d = (int8_t)operand;
            if (!d)
                return 1ull << 32;
            const int32_t q = v / d, r = v % d;
            if (q < -128 || q > 127)
                return 1ull << 32;
            return (uint64_t)(((uint32_t)q & 0xffu) | ((uint32_t)r & 0xffu) << 8 | dx << 16);
        }
    default: {  /* IMUL r16, r/m16, imm */
        const int32_t t = (int32_t)(int16_t)operand * (int32_t)(int16_t)axdx;
        out = (uint32_t)t & 0xffffu;
        cfof = t != (int32_t)(int16_t)t;
        resolve_rt(rt);
        break;
    }
    }
    rt->eflags = cfof ? rt->eflags | 0x801u : rt->eflags & ~0x801u;
    cf_mirror(rt);
    return out;
}

#if XLAT_LOG
#include "ff.h"
#include <malloc.h>


#if XLAT_PM32
static pm32_stats_t last_pm32; /* read only when the log is written */
#endif

/* Buffer length where the page, profile and region details of the last
 * log_collect() begin. */
static uint32_t log_details_at;

/* Print the counters of the interval and reset the per-interval ones. */
static void log_collect(void)
{
#ifndef XLAT_HOST_TEST
    {
        /* Main SRAM heap: size and the most newlib has taken from it
         * (arena never shrinks here: the high-water mark). Free bytes
         * there bound what more code can move into main SRAM. */
        extern char __end__[], __HeapLimit[];
        const struct mallinfo mi = mallinfo();
        log_printf("RAM heap=%lu heap_used_max=%lu in_use=%lu\r\n",
                   (unsigned long)(__HeapLimit - __end__), (unsigned long)mi.arena,
                   (unsigned long)mi.uordblks);
    }
    {
        /* Core0 SRAM stack (main.c paints it at boot): bytes never used. */
        extern uint32_t core0_stack_unused(uint32_t *floor, uint32_t *top);
        uint32_t lo, hi;
        const uint32_t unused = core0_stack_unused(&lo, &hi);
        log_printf("STK core0 floor=%08lX top=%08lX size=%lu never_used=%lu\r\n",
                   (unsigned long)lo, (unsigned long)hi, (unsigned long)(hi - lo),
                   (unsigned long)unused);
    }
#endif
#if XLAT_PM32
    last_pm32 = pm32_stats;
    log_printf("PM32 trans=%lu reject=%lu evict=%lu invalid=%lu checks=%lu bytes=%lu alloc_fail=%lu init_fail=%lu arena_kb=%lu\r\n",
               (unsigned long)pm32_stats.translations, (unsigned long)pm32_stats.rejected,
               (unsigned long)pm32_stats.evicted, (unsigned long)pm32_stats.invalid,
               (unsigned long)pm32_stats.checks, (unsigned long)pm32_stats.checked_bytes,
               (unsigned long)pm32_stats.alloc_failed, (unsigned long)pm32_stats.init_failed,
               (unsigned long)(pm32_cache_arena_size() >> 10));
    log_printf("PM32V space=%lu slots=%lu free=%lu us=%lu\r\n",
               (unsigned long)pm32_stats.arena_evicted, (unsigned long)pm32_stats.slot_evicted,
               (unsigned long)pm32_stats.free_placements, (unsigned long)pm32_stats.placement_us);
    log_printf("PM32R entries=%lu refill=%lu miss=%lu insns=%lu us=%lu compile_us=%lu\r\n",
               (unsigned long)pm32_stats.entries, (unsigned long)pm32_stats.refills,
               (unsigned long)pm32_stats.misses, (unsigned long)pm32_stats.insns,
               (unsigned long)pm32_stats.us, (unsigned long)pm32_stats.compile_us);
    log_printf("PM32T snapshot=%lu discover=%lu emit=%lu verify=%lu place=%lu publish=%lu\r\n",
               (unsigned long)pm32_stats.compile_phase_us[0], (unsigned long)pm32_stats.compile_phase_us[1],
               (unsigned long)pm32_stats.compile_phase_us[2], (unsigned long)pm32_stats.compile_phase_us[3],
               (unsigned long)pm32_stats.placement_us, (unsigned long)pm32_stats.compile_phase_us[4]);
    log_printf("PM32X evict_cold=%lu evict_hot=%lu recompile_cold=%lu recompile_hot=%lu\r\n",
               (unsigned long)pm32_stats.evict_cold, (unsigned long)pm32_stats.evict_hot,
               (unsigned long)pm32_stats.recompile_cold, (unsigned long)pm32_stats.recompile_hot);
    log_printf("PM32S promote=%lu hits=%lu copy_us=%lu\r\n",
               (unsigned long)pm32_stats.sram_promotions,
               (unsigned long)pm32_stats.sram_hits, (unsigned long)pm32_stats.sram_copy_us);
#if XLAT_MPU
    log_printf("PM32M hits=%lu saved_bytes=%lu installs=%lu evictions=%lu faults=%lu unavailable=%lu\r\n",
               (unsigned long)pm32_mpu_stats.hits, (unsigned long)pm32_mpu_stats.saved_bytes,
               (unsigned long)pm32_mpu_stats.installs, (unsigned long)pm32_mpu_stats.evictions,
               (unsigned long)pm32_mpu_stats.faults, (unsigned long)pm32_mpu_stats.unavailable);
#if PM32_MPU_TIMING
    log_printf("PM32T dwt=%lu pair=%lu\r\n",
               (unsigned long)pm32_mpu_dwt_status,(unsigned long)pm32_mpu_dwt_overhead);
    for(unsigned i=0;i<PM32_TIME_COUNT;i++) {
        const pm32_mpu_timing_t *t=&pm32_mpu_timing[i];
        log_printf("PM32T kind=%lu n=%lu bytes=%lu cycles_hi=%lu cycles_lo=%lu min=%lu max=%lu\r\n",
                   (unsigned long)i,(unsigned long)t->n,(unsigned long)t->bytes,
                   (unsigned long)(t->cycles>>32),(unsigned long)(uint32_t)t->cycles,
                   (unsigned long)t->min,(unsigned long)t->max);
    }
#endif
#endif
    log_printf("PM32I full=%lu fragmented=%lu slots=%lu need=%lu victims=%lu index_replace=%lu\r\n",
               (unsigned long)pm32_stats.space_full,(unsigned long)pm32_stats.space_fragmented,
               (unsigned long)pm32_stats.space_slots,(unsigned long)pm32_stats.space_need_bytes,
               (unsigned long)pm32_stats.space_victim_bytes,(unsigned long)pm32_stats.index_replaced);
    log_printf("PM32D packed=%lu refused=%lu moves=%lu bytes=%lu us=%lu max_us=%lu\r\n",
               (unsigned long)pm32_stats.compact_count,(unsigned long)pm32_stats.compact_refused,
               (unsigned long)pm32_stats.compact_moves,(unsigned long)pm32_stats.compact_bytes,
               (unsigned long)pm32_stats.compact_us,(unsigned long)pm32_stats.compact_max_us);
    log_printf("PM32C calls=%lu ran=%lu us=%lu gate_skip=%lu cut=%lu side_miss=%lu short=%lu pass_reuse=%lu\r\n",
               (unsigned long)pm32_stats.ctx_calls, (unsigned long)pm32_stats.ctx_runs,
               (unsigned long)pm32_stats.ctx_us, (unsigned long)pm32_stats.gate_skips,
               (unsigned long)pm32_stats.resume_cuts, (unsigned long)pm32_stats.side_misses,
               (unsigned long)pm32_stats.short_runs, (unsigned long)pm32_stats.pass_reuses);
    log_printf("PM32E branch=%lu budget_irq=%lu side=%lu stop=%lu mem=%lu code=%lu reject_decode=%lu reject_backend=%lu\r\n",
               (unsigned long)pm32_stats.exit_count[0], (unsigned long)pm32_stats.exit_count[1],
               (unsigned long)pm32_stats.exit_count[2], (unsigned long)pm32_stats.exit_count[3],
               (unsigned long)pm32_stats.side_memory, (unsigned long)pm32_stats.side_code,
               (unsigned long)pm32_stats.reject_decode, (unsigned long)pm32_stats.reject_native);
    log_printf("PM32A mode=%lu moment=%lu stack=%lu xrip_steps=%lu profile_lost=%lu covered=%lu kept=%lu\r\n",
               (unsigned long)pm32_stats.mode_skip, (unsigned long)pm32_stats.moment_skip,
               (unsigned long)pm32_stats.stack_skip, (unsigned long)pm32_stats.xrip_steps,
               (unsigned long)pm32_stats.profile_lost, (unsigned long)pm32_stats.covered_skips,
               (unsigned long)pm32_stats.links_kept);
    for(unsigned i=0;i<PM32_PROF_SLOTS;i++) {
        const pm32_prof_t *p=&pm32_prof[i];
        if(!p->count) continue;
        log_printf("PM32P kind=%lu eip=%08lX addr=%08lX bytes_le=%08lX count=%lu\r\n",
                   (unsigned long)p->kind,(unsigned long)p->ip,(unsigned long)p->address,
                   (unsigned long)p->bytes,(unsigned long)p->count);
    }
#endif
    /* in two parts: log_printf() formats at most 255 characters */
    log_printf("S translations=%lu rejects=%lu entries=%lu invalid=%lu flushes=%lu evict=%lu "
               "exit b/bu/s/st=%lu/%lu/%lu/%lu native=%lu code=%lu stack_skips=%lu ",
               (unsigned long)xlat_stats.translations, (unsigned long)xlat_stats.rejects,
               (unsigned long)xlat_stats.entries, (unsigned long)xlat_stats.invalidations,
               (unsigned long)xlat_stats.flushes, (unsigned long)xlat_stats.evictions,
               (unsigned long)xlat_stats.exits[0],
               (unsigned long)xlat_stats.exits[1], (unsigned long)xlat_stats.exits[2],
               (unsigned long)xlat_stats.exits[3], (unsigned long)xlat_stats.guest_insns, (unsigned long)xlat_stats.code_bytes,
               (unsigned long)xlat_stats.stack_skips);
    log_printf("interp=%lu side=%lu cuts=%lu/%lu cold=%lu fn=%lu xb=%lu xe=%lu links=%lu evs=%lu rr=%lu lost=%lu skipped=%lu\r\n",
               (unsigned long)xlat_stats.interp,
               (unsigned long)xlat_stats.side_interp, (unsigned long)xlat_stats.cut_entries,
               (unsigned long)xlat_stats.cuts, (unsigned long)xlat_stats.cold,
               (unsigned long)xlat_stats.fn_regions, (unsigned long)xlat_stats.exit_built,
               (unsigned long)xlat_stats.entries_added,
               (unsigned long)xlat_stats.links, (unsigned long)xlat_stats.slot_evictions,
               (unsigned long)xlat_stats.ring_retries, (unsigned long)st->log_lost,
               (unsigned long)st->log_skipped);
    log_printf("Q ring=%luK tus=%lu tmax=%lu retry=%lu/%lu gap=%lu defer=%lu disk_irq=%lu resume=%lu cancel=%lu qdrop=%lu\r\n",
               (unsigned long)(st->arena.size >> 10), (unsigned long)xlat_stats.translate_us,
               (unsigned long)xlat_stats.translate_max_us, (unsigned long)xlat_stats.retries_built,
               (unsigned long)xlat_stats.retries, (unsigned long)xlat_stats.gap_calls,
               (unsigned long)xlat_stats.compile_defers, (unsigned long)xlat_stats.disk_irq_yields,
               (unsigned long)xlat_stats.compile_resumes, (unsigned long)xlat_stats.compile_cancel,
               (unsigned long)xlat_stats.compile_queue_drops);
#if XLAT_PRECOMPILE
    for (unsigned i = 0; i < XLAT_MAX_REGIONS; ++i)
        note_startup_use(i);
    log_printf("A used_total=%lu\r\n", (unsigned long)st->startup_used);
    log_printf("A2 registered=%lu/%lu/%lu consumed=%lu/%lu/%lu defer=%lu dropped=%lu attempts=%lu regions=%lu us=%lu\r\n",
               (unsigned long)load_registered[0], (unsigned long)load_registered[1],
               (unsigned long)load_registered[2], (unsigned long)load_consumed[0],
               (unsigned long)load_consumed[1], (unsigned long)load_consumed[2],
               (unsigned long)load_deferred, (unsigned long)load_dropped,
               (unsigned long)load_attempted, (unsigned long)load_regions,
               (unsigned long)load_us);
    log_printf("A3 switch_matches=%lu switch_rejects=%lu switch_roots=%lu\r\n",
               (unsigned long)st->image.switch_matches,
               (unsigned long)st->image.switch_rejects,
               (unsigned long)st->image.switch_roots);
#endif
#if XLAT_SRAM_ARENA_SIZE
    log_printf("SR size=%lu tramp=%lu used=%lu copies=%lu evict=%lu promote=%lu fail=%lu us=%lu\r\n",
               (unsigned long)XLAT_SRAM_ARENA_SIZE, (unsigned long)st->sram_start,
               (unsigned long)st->sram_used, (unsigned long)st->sram_copies,
               (unsigned long)st->sram_evictions, (unsigned long)st->sram_promotions,
               (unsigned long)st->sram_fail, (unsigned long)st->sram_copy_us);
    log_printf("SR2 promote_us=%lu scan_us=%lu reloc_us=%lu link_us=%lu checks=%lu credit=%ld\r\n",
               (unsigned long)st->sram_promote_us, (unsigned long)st->sram_scan_us,
               (unsigned long)st->sram_reloc_us, (unsigned long)st->sram_link_us,
               (unsigned long)st->sram_link_checks, (long)st->sram_credit);
#endif
#if XLAT_STACKFUL
    log_printf("HW psp_done=%lu psp_irq=%lu psp_other=%lu psp_start_cancel=%lu\r\n",
               (unsigned long)xlat_stats.psp_done, (unsigned long)xlat_stats.psp_irq,
               (unsigned long)xlat_stats.psp_other, (unsigned long)xlat_stats.psp_start_cancel);
#endif
    log_printf("I int_direct=%lu bios_leaf=%lu local_checks=%lu local_invalid=%lu local_candidates=%lu gap_candidates=%lu rom_dispatch=%lu dos_query_local=%lu dos_clock_local=%lu\r\n",
               (unsigned long)xlat_stats.int_direct, (unsigned long)xlat_stats.int_leaf,
               (unsigned long)xlat_stats.local_checks, (unsigned long)xlat_stats.local_invalid,
               (unsigned long)xlat_stats.local_candidates, (unsigned long)xlat_stats.gap_candidates,
               (unsigned long)xlat_stats.rom_dispatch,
               (unsigned long)xlat_stats.dos_query_local, (unsigned long)xlat_stats.dos_clock_local);
    log_printf("N string_calls=%lu string_elems=%lu shadow_pop=%lu fast_string_calls=%lu fast_string_elems=%lu shadow_fast=%lu gap_reuse=%lu\r\n",
               (unsigned long)xlat_stats.string_calls, (unsigned long)xlat_stats.string_elems,
               (unsigned long)xlat_stats.shadow_pop, (unsigned long)xlat_stats.fast_string_calls,
               (unsigned long)xlat_stats.fast_string_elems, (unsigned long)xlat_stats.shadow_fast,
               (unsigned long)xlat_stats.gap_reuse);
    log_printf("L rep_yield=%lu shadow_umb=%lu shadow_mem_miss=%lu shadow_irq_miss=%lu thunk_int=%lu thunk_retf=%lu link_alt=%lu bios_flags_umb=%lu\r\n",
               (unsigned long)xlat_stats.rep_yield, (unsigned long)xlat_stats.shadow_umb,
               (unsigned long)xlat_stats.shadow_mem_miss, (unsigned long)xlat_stats.shadow_irq_miss,
               (unsigned long)xlat_stats.thunk_int, (unsigned long)xlat_stats.thunk_retf,
               (unsigned long)xlat_stats.link_alt, (unsigned long)xlat_stats.bios_flags_umb);
#if XLAT_HLE
#if XLAT_MPU
    log_printf("MPU extends=%lu extend_bytes=%lu shares=%lu hle_hits=%lu hle_saved_bytes=%lu hle_installs=%lu faults=%lu\r\n",
               (unsigned long)pm32_mpu_stats2.extends, (unsigned long)pm32_mpu_stats2.extend_bytes,
               (unsigned long)pm32_mpu_stats2.shares, (unsigned long)pm32_mpu_stats2.hle_hits,
               (unsigned long)pm32_mpu_stats2.hle_saved_bytes, (unsigned long)pm32_mpu_stats2.hle_installs,
               (unsigned long)pm32_mpu_stats.faults);
#endif
    log_printf("HLE registered=%lu prepared=%lu calls=%lu insns=%lu refused=%lu us=%lu\r\n",
               (unsigned long)st->hle_registered, (unsigned long)st->hle_prepared,
               (unsigned long)st->hle_calls, (unsigned long)st->hle_insns,
               (unsigned long)st->hle_refused, (unsigned long)st->hle_us);
    log_printf("HLE2 shift=%lu stack=%lu strcmp=%lu strlen=%lu\r\n",
               (unsigned long)(st->hle_kind_calls[0] + st->hle_kind_calls[1] +
                               st->hle_kind_calls[2] + st->hle_kind_calls[3]),
               (unsigned long)st->hle_kind_calls[XLAT_HLE_STACK-1u],
               (unsigned long)st->hle_kind_calls[XLAT_HLE_STRCMP-1u],
               (unsigned long)st->hle_kind_calls[XLAT_HLE_STRLEN-1u]);
    log_printf("HLE3 linked=%lu stale=%lu shift_us=%lu strcmp_us=%lu strlen_us=%lu\r\n",
               (unsigned long)st->hle_linked, (unsigned long)st->hle_stale,
               (unsigned long)(st->hle_kind_us[0] + st->hle_kind_us[1] +
                               st->hle_kind_us[2] + st->hle_kind_us[3]),
               (unsigned long)st->hle_kind_us[XLAT_HLE_STRCMP-1u],
               (unsigned long)st->hle_kind_us[XLAT_HLE_STRLEN-1u]);
    log_printf("HLE4 ldiv_near=%lu ldiv_far=%lu lrem_far=%lu ldiv_near_us=%lu ldiv_far_us=%lu lrem_far_us=%lu\r\n",
               (unsigned long)st->hle_kind_calls[XLAT_HLE_LDIV_NEAR-1u],
               (unsigned long)st->hle_kind_calls[XLAT_HLE_LDIV_FAR-1u],
               (unsigned long)st->hle_kind_calls[XLAT_HLE_LREM_FAR-1u],
               (unsigned long)st->hle_kind_us[XLAT_HLE_LDIV_NEAR-1u],
               (unsigned long)st->hle_kind_us[XLAT_HLE_LDIV_FAR-1u],
               (unsigned long)st->hle_kind_us[XLAT_HLE_LREM_FAR-1u]);
    log_printf("HLE5 huff=%lu huff_us=%lu insns=%lu bytes=%lu\r\n",
               (unsigned long)st->hle_kind_calls[XLAT_HLE_HUFF-1u],
               (unsigned long)st->hle_kind_us[XLAT_HLE_HUFF-1u],
               (unsigned long)st->hle_huff_insns, (unsigned long)st->hle_huff_bytes);
    log_printf("HLE6 strcpy_near=%lu strcpy_far=%lu strcmp_far=%lu strlen_far=%lu "
               "strcpy_near_us=%lu strcpy_far_us=%lu strcmp_far_us=%lu strlen_far_us=%lu\r\n",
               (unsigned long)st->hle_kind_calls[XLAT_HLE_STRCPY_NEAR-1u],
               (unsigned long)st->hle_kind_calls[XLAT_HLE_STRCPY_FAR-1u],
               (unsigned long)st->hle_kind_calls[XLAT_HLE_STRCMP_FAR-1u],
               (unsigned long)st->hle_kind_calls[XLAT_HLE_STRLEN_FAR-1u],
               (unsigned long)st->hle_kind_us[XLAT_HLE_STRCPY_NEAR-1u],
               (unsigned long)st->hle_kind_us[XLAT_HLE_STRCPY_FAR-1u],
               (unsigned long)st->hle_kind_us[XLAT_HLE_STRCMP_FAR-1u],
               (unsigned long)st->hle_kind_us[XLAT_HLE_STRLEN_FAR-1u]);
#endif
    log_printf("Y bus_read=%lu bus_write=%lu bus_smc=%lu bus_write_miss=%lu bus_pop=%lu bus_rmw=%lu string_preempt=%lu bios_write_leaf=%lu bios_cursor_local=%lu\r\n",
               (unsigned long)xlat_stats.bus_read, (unsigned long)xlat_stats.bus_write,
               (unsigned long)xlat_stats.bus_smc, (unsigned long)xlat_stats.bus_write_miss,
               (unsigned long)xlat_stats.bus_pop, (unsigned long)xlat_stats.bus_rmw,
               (unsigned long)xlat_stats.string_preempt,
               (unsigned long)xlat_stats.bios_write_leaf, (unsigned long)xlat_stats.bios_cursor_local);
    log_printf("Z scalar_resume=%lu scalar_dispatch=%lu scalar_refused=%lu scalar_stop=%lu compiled_code=%lu compiled_source=%lu link_refill=%lu link_refill_try=%lu\r\n",
               (unsigned long)xlat_stats.scalar_resume, (unsigned long)xlat_stats.scalar_dispatch,
               (unsigned long)xlat_stats.scalar_refused, (unsigned long)xlat_stats.scalar_stop,
               (unsigned long)xlat_stats.compiled_code_bytes, (unsigned long)xlat_stats.compiled_source_bytes,
               (unsigned long)xlat_stats.link_refill, (unsigned long)xlat_stats.link_refill_try);
    log_printf("K epoch_start=%lu epoch_helper=%lu revalidations=%lu revalidate_bytes=%lu service_clean=%lu service_foreign=%lu host_local=%lu host_unknown=%lu\r\n",
               (unsigned long)xlat_stats.epoch_start, (unsigned long)xlat_stats.epoch_helper,
               (unsigned long)xlat_stats.revalidations, (unsigned long)xlat_stats.revalidate_bytes,
               (unsigned long)xlat_stats.service_clean, (unsigned long)xlat_stats.service_foreign,
               (unsigned long)xlat_stats.host_local, (unsigned long)xlat_stats.host_unknown);
    /* CPU bursts: averages and histograms (xlat_stats_t), XRIP only / with
     * translated code; device service after the bursts. XLAT_SLICE_US is
     * meant to match the usual XRIP burst. */
    const xlat_stats_t *const b = &xlat_stats;
    log_printf("B xrip n=%lu us=%lu insns=%lu us/4096=%lu  xlat n=%lu us=%lu insns=%lu slice=%u\r\n",
               (unsigned long)b->xrip_bursts,
               (unsigned long)(b->xrip_bursts ? (uint32_t)(b->xrip_us / b->xrip_bursts) : 0),
               (unsigned long)(b->xrip_bursts ? (uint32_t)(b->xrip_insns / b->xrip_bursts) : 0),
               (unsigned long)(b->xrip_insns ? (uint32_t)(b->xrip_us * 4096u / b->xrip_insns) : 0),
               (unsigned long)b->xlat_bursts,
               (unsigned long)(b->xlat_bursts ? (uint32_t)(b->xlat_us / b->xlat_bursts) : 0),
               (unsigned long)(b->xlat_bursts ? (uint32_t)(b->xlat_insns / b->xlat_bursts) : 0),
               (unsigned)XLAT_SLICE_US);
    /* the bursts with translated code split: XRIP (run_instructions) and the
     * rest (xlat_run: translated code, helpers, the translations) */
    log_printf("M ms=%lu insns=%lu xrip ms=%lu insns=%lu rest ms=%lu insns=%lu\r\n",
               (unsigned long)(b->xlat_us / 1000u), (unsigned long)b->xlat_insns,
               (unsigned long)(b->mix_xrip_us / 1000u), (unsigned long)b->mix_xrip_insns,
               (unsigned long)((b->xlat_us - b->mix_xrip_us) / 1000u),
               (unsigned long)(b->xlat_insns - b->mix_xrip_insns));
    static const char *const hist_names[3] = {"xrip", "xlat", "svc"};
    const uint32_t *const hists[3] = {b->xrip_hist, b->xlat_hist, b->svc_hist};
    for (int k = 0; k < 3; ++k) {
        const uint32_t *h = hists[k];
        log_printf("H %s <50:%lu <100:%lu <200:%lu <400:%lu <800:%lu <1600:%lu <3200:%lu more:%lu\r\n",
                   hist_names[k], (unsigned long)h[0], (unsigned long)h[1], (unsigned long)h[2],
                   (unsigned long)h[3], (unsigned long)h[4], (unsigned long)h[5],
                   (unsigned long)h[6], (unsigned long)h[7]);
    }
    log_printf("V svc n=%lu us=%lu max=%lu\r\n", (unsigned long)b->svc_n,
               (unsigned long)(b->svc_n ? (uint32_t)(b->svc_us / b->svc_n) : 0),
               (unsigned long)b->svc_max);
    /* then the details, the region counts last: they fill what room is left */
    {
        const uint32_t *w = xlat_stats.enter_why;
        log_printf("E start ran/none/irq/mode/busy=%lu/%lu/%lu/%lu/%lu cut ran/none/irq/mode=%lu/%lu/%lu/%lu "
                   "xrip_tail=%lu\r\n",
                   (unsigned long)w[XLAT_ENTER_S_RAN], (unsigned long)w[XLAT_ENTER_S_NONE],
                   (unsigned long)w[XLAT_ENTER_S_MOMENT], (unsigned long)w[XLAT_ENTER_S_MODE],
                   (unsigned long)w[XLAT_ENTER_S_BUSY], (unsigned long)w[XLAT_ENTER_C_RAN],
                   (unsigned long)w[XLAT_ENTER_C_NONE], (unsigned long)w[XLAT_ENTER_C_MOMENT],
                   (unsigned long)w[XLAT_ENTER_C_MODE], (unsigned long)xlat_stats.xrip_tail);
        memset(xlat_stats.enter_why, 0, sizeof(xlat_stats.enter_why));
        xlat_stats.xrip_tail = 0;
    }
    {
        /* other/flush/deadline/intr/hle/noentry/dead/cold, see XLAT_MISS_* */
        _Static_assert(XLAT_MISS_COUNT == 8, "EM prints eight reasons");
        const uint32_t *m = xlat_stats.start_miss, *c = xlat_stats.cut_miss;
        log_printf("EM start=%lu/%lu/%lu/%lu/%lu/%lu/%lu/%lu cut=%lu/%lu/%lu/%lu/%lu/%lu/%lu/%lu "
                   "disarms=%lu\r\n",
                   (unsigned long)m[0], (unsigned long)m[1], (unsigned long)m[2], (unsigned long)m[3],
                   (unsigned long)m[4], (unsigned long)m[5], (unsigned long)m[6], (unsigned long)m[7],
                   (unsigned long)c[0], (unsigned long)c[1], (unsigned long)c[2], (unsigned long)c[3],
                   (unsigned long)c[4], (unsigned long)c[5], (unsigned long)c[6], (unsigned long)c[7],
                   (unsigned long)xlat_stats.cut_disarms);
        /* Cut misses by target, most first. */
        xlat_miss_key_t *const k = xlat_stats.miss_key;
        for (unsigned n = 0; n < XLAT_MISS_KEYS; ++n) {
            unsigned best = XLAT_MISS_KEYS;
            for (unsigned i = 0; i < XLAT_MISS_KEYS; ++i)
                if (k[i].n && (best == XLAT_MISS_KEYS || k[i].n > k[best].n))
                    best = i;
            if (best == XLAT_MISS_KEYS)
                break;
            log_printf("EK %04lX:%04lX n=%lu err=%lu why=%u map=%u load=%u\r\n",
                       (unsigned long)(k[best].key >> 16), (unsigned long)(k[best].key & 0xffffu),
                       (unsigned long)k[best].n, (unsigned long)k[best].err,
                       (unsigned)k[best].why, (unsigned)k[best].map, (unsigned)k[best].ldtarget);
            k[best].n = 0;
        }
        memset(xlat_stats.start_miss, 0, sizeof(xlat_stats.start_miss));
        memset(xlat_stats.cut_miss, 0, sizeof(xlat_stats.cut_miss));
        memset(xlat_stats.miss_key, 0, sizeof(xlat_stats.miss_key));
        xlat_stats.cut_disarms = 0;
    }
    /* Interval totals, including regions whose byte dumps did not fit.
     * first = completed without suspension. Retired time-cut fields are 0. */
    log_printf("D limit=%u soft=%u quantum_us=%u n:built/first/fit/quanta/us/arm/cut/cont/final_us\r\n",
               (unsigned)XLAT_MAX_INSNS, (unsigned)XLAT_MAX_INSNS, 0u);
    for (unsigned n = 1; n <= XLAT_MAX_INSNS; ++n) {
        if (!st->compile_len[n].built)
            continue;
        log_printf("D %u:%lu/%lu/%lu/%lu/%lu/%lu/%lu/%lu/%lu\r\n", n,
                   (unsigned long)st->compile_len[n].built,
                   (unsigned long)st->compile_len[n].first,
                   0ul,
                   (unsigned long)st->compile_len[n].quanta,
                   (unsigned long)st->compile_len[n].us,
                   (unsigned long)st->compile_len[n].arm,
                   0ul, 0ul,
                   (unsigned long)st->compile_len[n].final_us);
    }
    memset(st->compile_len, 0, sizeof(st->compile_len));
    log_details_at = st->log_len;
    log_pages();
    log_xrip_ops();
    log_rejects();
    log_prof();
    log_region_counts();
    xlat_stats.xrip_bursts = xlat_stats.xlat_bursts = 0;
    xlat_stats.xrip_us = xlat_stats.xrip_insns = xlat_stats.xlat_us = xlat_stats.xlat_insns = 0;
    xlat_stats.mix_xrip_us = xlat_stats.mix_xrip_insns = 0;
    memset(xlat_stats.xrip_hist, 0, sizeof(xlat_stats.xrip_hist));
    memset(xlat_stats.xlat_hist, 0, sizeof(xlat_stats.xlat_hist));
    memset(xlat_stats.svc_hist, 0, sizeof(xlat_stats.svc_hist));
    xlat_stats.svc_n = xlat_stats.svc_max = 0;
    xlat_stats.svc_us = 0;
}

/* Called by DOS when a program has ended: no guest code and no FatFs call in
 * progress, so the SD card can be written here. Appends what was collected
 * since the previous call to SD_DATA_DIR/xlat.log. */
void xlat_log_write(uint16_t psp, const char *name)
{
    static FIL lf;
    static uint32_t last_translations, last_entries;
#if XLAT_WORKLOAD_PROFILE
    /* JIT entry is off in this build: the xlat state may not exist. */
    workload_dump(psp, name);
#endif
    if (!st)
        return;
#if PC_SAMPLE && !defined(XLAT_HOST_TEST)
    const bool sampled = ps_pause();
#else
    const bool sampled = false;
#endif
#if XRIP_CLICK_PROFILE
    const bool click_samples = click_profile_pending();
#else
    const bool click_samples = false;
#endif
#if XLAT_PM32
    const bool pm32_changed = xlat_memcmp(&last_pm32, &pm32_stats, sizeof(last_pm32)) != 0;
#else
    const bool pm32_changed = false;
#endif
    if (xlat_stats.translations == last_translations && xlat_stats.entries == last_entries &&
        !st->log_len && !sampled && !click_samples && !pm32_changed)
        return;
    last_translations = xlat_stats.translations;
    last_entries = xlat_stats.entries;
    log_printf("== exit PSP %04X %s ==\r\n", psp, name);
    log_collect();
    /* The DOS guest may delete or replace the log between program exits.
     * Never retain its directory entry or a failed-open state across calls. */
    const FRESULT open = f_open(&lf, SD_DATA_DIR_SLASH "xlat.log",
                               FA_WRITE | FA_OPEN_APPEND | FA_OPEN_ALWAYS);
    if (open == FR_OK) {
        UINT bw = 0;
#if PC_SAMPLE && !defined(XLAT_HOST_TEST)
        /* Always include status, even if SysTick was never started or
         * stopped unexpectedly. Separate reserved tail, one disk write. */
        ps_dump(log_profile_printf);
#endif
#if XRIP_CLICK_PROFILE
        click_profile_dump(log_click_printf);
#endif
#if AUDIO_TRACE
        audio_trace_dump(log_audio_printf);
        audio_trace_clear();
#endif
        const FRESULT wr = f_write(&lf, st->log, st->log_len, &bw);
        const FRESULT close = f_close(&lf); /* FatFs closes and syncs */
        if (wr != FR_OK || bw != st->log_len || close != FR_OK)
            printf("xlat.log write=%d bytes=%lu/%lu close=%d\n", (int)wr,
                   (unsigned long)bw, (unsigned long)st->log_len, (int)close);
#if XRIP_CLICK_PROFILE
        else
            click_profile_clear();
#endif
    } else {
        printf("xlat.log open=%d\n", (int)open);
    }
    st->log_len = 0;
    st->log_lost = 0;
    st->log_skipped = 0;
#if PC_SAMPLE && !defined(XLAT_HOST_TEST)
    if (sampled)
        ps_restart();
#endif
}

/* Win+F9 (main.c): a measurement window inside one running program. The odd
 * press drops what was buffered so far and starts the window with a summary
 * of the counters (the cumulative ones are differenced against the end).
 * The even press ends it: the full interval, the PC profile of the window
 * when sampled. Nothing is written here: xlat_log_write appends the buffer
 * at the next program exit. Handled on core0 between CPU slices, never
 * inside translated code or while a translation job is pending. */
static volatile bool log_mark_pending;
static unsigned log_marks;

#if XLAT_LOG
void xlat_note_miss(uint32_t key, uint32_t linear, bool cut)
{
    const unsigned why = xlat_run_miss < XLAT_MISS_COUNT ? xlat_run_miss : XLAT_MISS_OTHER;
    if (!cut) {
        xlat_stats.start_miss[why]++;
        return;
    }
    xlat_stats.cut_miss[why]++;
    /* Space-saving top keys: a new key replaces the smallest count. */
    xlat_miss_key_t *const k = xlat_stats.miss_key;
    unsigned min = 0;
    for (unsigned i = 0; i < XLAT_MISS_KEYS; ++i) {
        if (k[i].n && k[i].key == key) {
            k[i].n++;
            k[i].why = (uint8_t)why;
            return;
        }
        if (k[i].n < k[min].n)
            min = i;
    }
    xlat_miss_key_t *const v = &k[min];
    const uint32_t i = xlat_map_index(linear);
    v->err = v->n;
    v->n++;
    v->key = key;
    v->why = (uint8_t)why;
    v->map = (uint8_t)((xlat_entry_map[i >> 3] >> (i & 7u)) & 1u);
#if XLAT_PRECOMPILE
    v->ldtarget = (uint8_t)(xlat_load_page_test(linear) && xlat_load_target(linear));
#else
    v->ldtarget = 0;
#endif
}
#endif

void xlat_log_mark_request(void)
{
    log_mark_pending = true;
}

/* INT 2Fh AX=E308h: a program opens (start) or closes its own window. A
 * request already pending is not undone. */
void xlat_log_window(bool start)
{
    if (log_mark_pending)
        return;
    const bool open = (log_marks & 1u) != 0;
    if (start != open)
        log_mark_pending = true;
}

void xlat_log_mark_service(void)
{
    if (!log_mark_pending || !st || gap_rt || flush_pending || st->job.pending)
        return;
    log_mark_pending = false;
    const bool start = (++log_marks & 1u) != 0;
#if PC_SAMPLE && !defined(XLAT_HOST_TEST)
    const bool sampled = ps_pause();
#endif
    if (start) {
        st->log_len = st->log_lost = st->log_skipped = 0;
        log_printf("== mark %u: window start ==\r\n", log_marks);
        log_collect();
        st->log_len = log_details_at; /* the details describe the time before */
        window_reset();
#if AUDIO_TRACE
        audio_trace_clear();
#endif
    } else {
        log_printf("== mark %u: window end ==\r\n", log_marks);
        log_collect();
        st->base_on = false;
#if PC_SAMPLE && !defined(XLAT_HOST_TEST)
        ps_dump(log_profile_printf);
#endif
#if AUDIO_TRACE
        audio_trace_dump(log_audio_printf);
        audio_trace_clear();
#endif
    }
#if PC_SAMPLE && !defined(XLAT_HOST_TEST)
    if (sampled)
        ps_restart();
#endif
}
#endif

#if XLAT_LOG
void xlat_note_service(uint32_t us)
{
    xlat_stats.svc_n++;
    xlat_stats.svc_us += us;
    if (us > xlat_stats.svc_max)
        xlat_stats.svc_max = us;
    xlat_stats.svc_hist[xlat_us_bucket(us)]++;
}
#endif

/* Called through xlat_interp_one() after an instruction that may have
 * written memory: the running region must still match its x86 bytes. */
bool XLAT_HOT_FN(xlat_region_still_valid)(xlat_rt_t *rt)
{
    if (flush_pending)
        return false;
    region_t *r = rt->cur < XLAT_MAX_REGIONS ? &st->region[rt->cur] : NULL;
    if (xlat_write_hi)
        validate_local_writes(rt);
    return !r || r->live;
}
