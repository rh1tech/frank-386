/*
 * The C side of fast32 for programs that run with paging, or whose segments
 * have a base (DPMI hosts: CWSDPMI with the programs of DJGPP): fast32p_m33.S,
 * the same interpreter with another way to memory. An offset is not a linear
 * address there: f32p_pages leads from its page to the host's memory, for
 * CS, DS and SS, which must have one base.
 *
 * A word of that table is made when an access came to C (f32p_fill()). When
 * a TLB would lose its entries (CR3 was loaded, paging went on or off) each
 * is compared with the page tables (f32p_compare()): a DPMI host does that
 * twice for an interrupt, and comes back to the same ones. All go when there
 * is another address space, base or privilege level. A page fault leaves
 * the interpreter by raise_fault(), as those of XRIP do: f32p_fault() puts
 * the state of the instruction's start in place before.
 */
uint32_t fast32p_run(uint32_t limit, CPU *cpu, uint32_t *pages, uint32_t ports);
void fast32p_sync(CPU *cpu);            /* EFLAGS, from its state */
extern uint32_t fast32p_tables[];
extern const uint32_t fast32p_x87[8];
#define F32P_LEFT (fast32p_tables[-4])
#define F32P_LIMIT (fast32p_tables[-5])
#define F32P_CODE (fast32p_tables[-21])         /* the host address of offset 0, for the code, */
#define F32P_CSIZE (fast32p_tables[-22])        /* which is in so many bytes */
#define F32P_CLO (fast32p_tables[-23])          /* from here (host address) */
#define F32P_BATCH (fast32p_tables[-24])        /* instructions left in the batch, and */
#define F32P_AT (fast32p_tables[-25])           /* where this one is, when C is called */
#define F32P_TABLE (fast32p_tables[-13])        /* as F32_TABLE, F32_CUT */
#define F32P_CUT (fast32p_tables[-14])
#define F32P_MEMORY (fast32p_tables[-30])
#define F32P_FRAME ((const uint32_t *)(uintptr_t)fast32p_tables[-28])
#include "fast16_jit.h"           /* F32P_BAD: its words */
#define F32P_PAGES 2048u        /* (F32P_TABLE_BYTES) */
#define F32P_TAIL 1024u         /* a batch of 64 instructions goes on for less than this */
#if defined(NO_PAGING) && defined(__ARM_ARCH_8M_MAIN__)
extern uint32_t __xlat_arena_end__[];
#define f32p_pages (__xlat_arena_end__ - F32P_PAGES)    /* (memmap.ld.in leaves the room) */
#else
static uint32_t f32p_pages[F32P_PAGES];
#endif
static uint32_t f32p_base, f32p_dirty, f32p_seen;       /* the parts of the table with words, of 64 each; paging_changes then */
static uint32_t f32p_from;      /* the page directory, + 1; 0: no paging, or the table has to go in any case */
static bool f32p_user, f32p_running, f32p_was_busy;
#if FAST16_JIT
static bool f32p_traces;        /* this run may have them */
static uint32_t f32p_epoch;     /* so often the page tables may have changed */
#endif

/* Its code was put in place (xlat_cache.c) */
#if F32_PAST_PAGES
static void f32p_no_watches(void);
#endif
uint32_t lent_code;
void fast32p_lent(uint32_t by)
{
    lent_code = by;
    fast32p_tables[-47] = by;           /* X_LENT */
}
#ifndef F32P_TRAPS
#if XLAT_MPU && defined(__ARM_ARCH_8M_MAIN__)
bool pm32_mpu_traps(void);
#define F32P_TRAPS() pm32_mpu_traps()
#else
#define F32P_TRAPS() false
#endif
#endif
void fast32p_start(void)
{
    F16_JIT(f32p_traps = F32P_TRAPS();)
#if F32_PAST_PAGES
    f32p_no_watches();
#endif
    f32p_dirty = UINT32_MAX;
    f32p_seen = paging_changes - 1u;
    f32p_from = 0;
    F32P_MEMORY = (uint32_t)(uintptr_t)fast_memory;
}

#if F32_PAST_PAGES
#define F32_PAST(...) __VA_ARGS__
#include "past_watch.inl"
#else
#define F32_PAST(...)
bool f32p_watched(uint32_t offset) { (void)offset; return false; }
bool f32p_sampled(uint32_t offset, uint32_t *value, uint32_t size, bool store) { (void)offset; (void)value; (void)size; (void)store; return false; }
#endif

static inline __attribute__((always_inline)) bool f32p_here(const CPU *c)
{
    return code32 && stack32 && protected_mode &&
           !(v86 | tf | halted | pending_trap | c->i286_irq_shadow) && a20_enabled &&
           segment_base[regcs] == segment_base[regds] && segment_base[regss] == segment_base[regds];
}
static inline __attribute__((always_inline)) bool f32p_ready(const CPU *c)
{
    return f32p_here(c) && !f32p_running && extended_memory == fast_memory + 0x100000u;
}

/* The host's address of a page of linear memory, or NULL: it is no plain
 * memory, or not for this privilege level. Changes nothing. */
static LENT_CODE uint8_t *f32p_page(uint32_t linear, bool *writable)
{
    *writable = true;
    if (!(cr0 & CR0_PG)) {
        const uint32_t page = linear & PAGE_MASK, above = page - HMA_START;
        if (page < fast_memory_size) return fast_memory + page;
        return above < extended_memory_size && extended_memory_size - above >= 0x1000u ? extended_memory + above : NULL;
    }
    const uint32_t directory = table_read32((cr3 & PAGE_MASK) + (linear >> 22) * 4u);
    if (!(directory & 1u)) return NULL;
    const uint32_t table = table_read32((directory & PAGE_MASK) + (linear >> 12 & 0x3FFu) * 4u);
    const bool user = USER_ACCESS;
    if (!(table & 1u) || (user && !(directory & table & 4u))) return NULL;
    *writable = !user || (directory & table & 2u);
    return direct_frame(table & PAGE_MASK);
}

static LENT_CODE void f32p_accessed(uint32_t linear)      /* by code; the page is there */
{
    const uint32_t entry = cr3 & PAGE_MASK, directory = table_read32(entry + (linear >> 22) * 4u);
    const uint32_t at = (directory & PAGE_MASK) + (linear >> 12 & 0x3FFu) * 4u, table = table_read32(at);
    if (!(directory & table & 0x20u)) {
        table_write32(entry + (linear >> 22) * 4u, directory | 0x20u);
        table_write32(at, table | 0x20u);
    }
}

/* Pages whose word is F32P_BY_C for what is around them: the one behind them is
 * elsewhere in memory, or a trace has code there (to read, then). What does
 * not cross their end goes there directly, by C. A word: the number in
 * physical memory << 16 | that of the page << 2 | 2: to write, too | 1. */
#define F32P_EDGES 16u
extern uint32_t fast32p_edges[F32P_EDGES];      /* X_EDGES in fast32_m33.S (.Ledge reads them, too) */
#define f32p_edges fast32p_edges
static inline uint32_t *f32p_edge_at(uint32_t k) { return &f32p_edges[(k ^ k >> 4) & (F32P_EDGES - 1u)]; }
static inline __attribute__((always_inline)) uint8_t *f32p_edge(uint32_t offset, uint32_t size, bool store)
{
    const uint32_t k = offset >> 12, word = *f32p_edge_at(k), bits = store ? 3u : 1u;
    return k < F32P_PAGES && (word & (0xFFFCu | bits)) == (k << 2 | bits) && (offset & 0xFFFu) + size <= 0x1000u
               ? fast_memory + ((word >> 16 << 12) | (offset & 0xFFFu)) : NULL;
}

/* Is a page of memory where that of another one is with so much more? (Both
 * addresses that memory can have will do: past_pages.inl) */
static inline bool f32p_follows(const uint8_t *page, const uint8_t *at)
{
#if F32_PAST_PAGES
    if (!page) return false;
    const uint8_t *const before = at - 0x1000u;         /* (that is a page of theirs) */
    if (IS_NEAR(before) || IS_NEAR(page)) return page == at && IS_NEAR(before) && IS_NEAR(page);
    if (past_hard) {
        const uint32_t lo = past_range[1].lo, size = past_range[1].hi - lo;
        if ((PHYSICAL(before) - lo < size) != (PHYSICAL(page) - lo < size)) return false;
    }
    return PHYSICAL(page) == PHYSICAL(at);
#else
    return page == at;
#endif
}
/* f32p_page() for f32p_fill(), and near: that is often called. The bits are
 * set at once then, without a walk for each page. */
struct f32p_entries { uint32_t *directory, *table; bool writable; };
static uint8_t *F32_PAGED(f32p_frame)(uint32_t frame)
{
    return frame < fast_size || (frame - HMA_START < extended_size && extended_size - (frame - HMA_START) >= 0x1000u)
               ? fast_memory + frame + past_by(frame) : NULL;       /* (as in f32p_ready()) */
}
static uint8_t *F32_PAGED(f32p_entries)(uint32_t linear, struct f32p_entries *e)
{
    if (!(cr0 & CR0_PG)) return f32p_page(linear, &e->writable);
    uint32_t *at = (uint32_t *)(void *)f32p_frame(cr3 & PAGE_MASK);
    if (!at) return NULL;
    const uint32_t directory = *(e->directory = at + (linear >> 22));
    if (!(directory & 1u) || !(at = (uint32_t *)(void *)f32p_frame(directory & PAGE_MASK))) return NULL;
    const uint32_t table = *(e->table = at + (linear >> 12 & 0x3FFu));
    if (!(table & 1u) || (f32p_user && !(directory & table & 4u))) return NULL;
    e->writable = !f32p_user || (directory & table & 2u);
    return f32p_frame(table & PAGE_MASK);
}
/* The word for the page of an offset, if it has none yet. The dirty bits are
 * set for good: too many of them only cost a DPMI host that swaps time. */
static void F32_PAGED(f32p_fill)(uint32_t offset)
{
    const uint32_t k = offset >> 12;
    if (k - 1u >= F32P_PAGES - 2u || f32p_pages[k] < F32P_BAD) return;
#if F32_PAST_PAGES
    if (f32p_watch(offset)) return;
#endif
    static uint8_t looks;       /* what was not there (yet) may be now, and that needs no flush */
    if (f32p_pages[k] != F32P_UNKNOWN && (++looks & 31u)) return;
    const uint32_t linear = f32p_base + (offset & PAGE_MASK), first = linear & PAGE_MASK;
    const uint32_t pages = f32p_base & 0xFFFu ? 3u : 2u;                /* that an operand may be in */
    struct f32p_entries e[3];
    uint8_t *const host = f32p_entries(first, &e[0]);
    const uint32_t physical = PHYSICAL(host);
    bool writable = host && e[0].writable, whole = writable && first + (pages << 12) > first;
    for (uint32_t n = 1; whole && n < pages; ++n)
        whole = f32p_follows(f32p_entries(first + (n << 12), &e[n]), host + (n << 12)) && e[n].writable;
#if FAST16_JIT                  /* code that has traces: C sees each write */
    whole = whole && !jit32_near_code(physical, pages << 12);
#endif
    uint32_t used = whole ? pages : 0u, bits = 0x60u;
    if (host && !whole && !(f32p_base & 0xFFFu)) {
#if FAST16_JIT
        writable = writable && !jit32_near_code(physical, 0x1000u);
#endif
        used = 1u;
        if (!writable) bits = 0x20u;
        *f32p_edge_at(k) = (uint32_t)(host - fast_memory) >> 12 << 16 | k << 2 | (writable ? 3u : 1u);
    }
    if (cr0 & CR0_PG)
        for (uint32_t n = 0; n < used; ++n) {
            if (!(*e[n].directory & 0x20u)) *e[n].directory |= 0x20u;
            if (bits & ~*e[n].table) *e[n].table |= bits;
        }
    f32p_dirty |= 1u << (k >> 6);
    const uint32_t word = (uint32_t)(uintptr_t)host + (linear - first) - (offset & PAGE_MASK);
    f32p_pages[k] = whole ? word : F32P_BY_C;
}

/* Pieces of memory that code was in since the table was empty: all their
 * pages follow each other in the host's memory. */
static struct f32p_piece { uint32_t offset, size, host; } f32p_pieces[4];
static uint8_t f32p_newest;

static __attribute__((noinline)) struct f32p_piece *f32p_new_piece(uint32_t offset)
{
    const uint32_t linear = f32p_base + offset, page = linear & PAGE_MASK;
    bool writable;
    uint8_t *host = f32p_page(page, &writable);
    if (!host) return NULL;
#if F32_PAST_PAGES
    if (PHYSICAL(host) != (uint32_t)(host - fast_memory)) {     /* no code there */
        const unsigned n = past_count;
        past_when = timer_hw->timerawl;
        past_end();
        f32p_bar(PHYSICAL(host));
        f32p_past_leaves(n);
        host = f32p_page(page, &writable);
    }
#endif
    uint32_t lo = page, hi = page + 0x1000u;            /* linear; 2 MB both ways */
    while (lo && page - lo < 0x200000u && f32p_page(lo - 0x1000u, &writable) == host - (page - lo) - 0x1000u) lo -= 0x1000u;
    while (hi && hi - page < 0x200000u && f32p_page(hi, &writable) == host + (hi - page)) hi += 0x1000u;
    if (cr0 & CR0_PG)
        for (uint32_t at = lo; at != hi; at += 0x1000u) f32p_accessed(at);
    if (lo < f32p_base && linear >= f32p_base) lo = f32p_base;          /* offsets do not wrap */
    struct f32p_piece *const p = &f32p_pieces[f32p_newest++ & 3u];
    *p = (struct f32p_piece){ lo - f32p_base, hi - lo, (uint32_t)(uintptr_t)host - (page - lo) };
    return p;
}

/* ---- the TLBs lost their entries: what is as it was? ---- */
#ifndef F32P_KEEPS              /* so often in a row: the table would have all pages that ever were used */
#define F32P_KEEPS 64u
#endif
static uint8_t f32p_kept;
/* Does a page (its number) still lead to that place in memory, with all these
 * bits in its entry and its table's? */
struct f32p_tables { const uint32_t *directory, *table; uint32_t at, bits; };
static inline __attribute__((always_inline)) bool f32p_leads(struct f32p_tables *t, uint32_t page, uint32_t physical)
{
    if (page >> 10 != t->at) {
        const uint32_t entry = t->directory[t->at = page >> 10], bits = t->bits & 0x27u;
        t->table = (entry & bits) == bits ? (const uint32_t *)(const void *)direct_frame(entry & PAGE_MASK) : NULL;
    }
    return t->table && (t->table[page & 0x3FFu] & (PAGE_MASK | t->bits)) == (physical | t->bits);
}
static LENT_CODE bool f32p_compare(void)
{
    struct f32p_tables t = { .directory = (const uint32_t *)(const void *)direct_frame(cr3 & PAGE_MASK) };
    const uint32_t first = f32p_base >> 12, user = f32p_user ? 4u : 0u, memory = (uint32_t)(uintptr_t)fast_memory;
    if (!t.directory || ++f32p_kept >= F32P_KEEPS) return false;
    t.at = UINT32_MAX;
    t.bits = 0x21u | user;
    for (struct f32p_piece *p = f32p_pieces; p != f32p_pieces + 4; ++p) {
        const uint32_t page = first + (p->offset >> 12), n = p->size >> 12, at = p->host - memory;
        for (uint32_t k = 0; k < n; ++k) if (!f32p_leads(&t, page + k, at + (k << 12))) { p->size = 0; break; }
    }
    t.at = UINT32_MAX;
    t.bits = 0x61u | user | user >> 1;                  /* accessed, dirty; for writes */
    uint32_t next = 0, last = 0;                        /* the page after the last word's leads where that word says */
    for (uint32_t parts = f32p_dirty; parts; parts &= parts - 1u) {
        const uint32_t from = (uint32_t)__builtin_ctz(parts) * 64u;
        for (uint32_t k = from; k < from + 64u; ++k) {
            const uint32_t word = f32p_pages[k], at = PHYSICAL(word + (k << 12));
            if (word >= F32P_BAD) continue;
            if (!(k == next && word == last) && !f32p_leads(&t, first + k, at)) { f32p_pages[k] = F32P_UNKNOWN; continue; }
            if (!f32p_leads(&t, first + k + 1u, at + 0x1000u)) { f32p_pages[k] = F32P_UNKNOWN; continue; }
            next = k + 1u;
            last = word;
        }
    }
    for (uint32_t *e = f32p_edges; e != f32p_edges + F32P_EDGES; ++e) {
        if (!*e) continue;
        t.bits = *e & 2u ? 0x61u | user | user >> 1 : 0x21u | user;
        t.at = UINT32_MAX;                              /* (its table may have been left for the other bits) */
        if (!f32p_leads(&t, first + (*e >> 2 & 0x3FFFu), PHYSICAL(memory + (*e >> 16 << 12)))) *e = 0;
    }
    return true;
}

/* The code goes on at an offset that is not in the piece it was in. Its
 * host address, or 0: XRIP runs what is there (or has the fault). */
uint32_t F32_LENT(f32p_code)(uint32_t offset)
{
    struct f32p_piece *p = f32p_pieces;
    while (offset - p->offset >= p->size)
        if (++p == f32p_pieces + 4) {
            p = AWAY(f32p_new_piece)(offset);
            break;
        }
    F32P_CSIZE = 0;
    if (!p || offset - p->offset + F32P_TAIL >= p->size) return 0;
    F32P_CODE = p->host - p->offset;
    F32P_CLO = p->host;
    F32P_CSIZE = p->size - F32P_TAIL;
#if FAST16_JIT
    F32P_TABLE = f32p_traces ? (uint32_t)(uintptr_t)AWAY(jit32_piece)(F32P_CODE, p->offset, p->size, f32p_epoch) : 0u;
#endif
    return F32P_CODE + offset;
}

static uint32_t f32p_compared[3];       /* REP CMPS or SCAS: the last operands; and their size, or 0 */

/* page_fault(), below one of the calls that follow here */
static void f32p_fault(void)
{
    f32p_inside = false;
    f32p_running = false;
    F32_PAST(past_held = false;)
    fast32p_sync(active_cpu);
    if (f32p_compared[2]) compare_sized(f32p_compared[0], f32p_compared[1], (uint8_t)f32p_compared[2]);
    f32p_compared[2] = 0;
    XRIP_IP = firstip = F32P_AT - F32P_CODE;
    first_esp = dwordregs[regsp];
    retired += F32P_LIMIT - F32P_LEFT - F32P_BATCH;     /* with this one, as XRIP counts it */
#if FAST16_JIT
    const uint32_t *const frame = F32P_FRAME;           /* (K_RET, K_KEPT) */
    if (frame[5]) retired -= frame[6] + jit32_rest(frame[5] + 4u);      /* the interpreter ran it for a trace */
    jit16_busy = f32p_was_busy;
    jit32_running = false;
    jit32_abandon();
#endif
}

#define F32P_READ(bits, type) \
uint32_t F32_LENT(f32p_read##bits)(uint32_t offset) \
{ \
    const uint8_t *const edge = f32p_edge(offset, sizeof(type), false); \
    if (edge) return *(const type *)(const void *)edge; \
    uint32_t v = 0; \
    if (f32p_sampled(offset, &v, sizeof(type), false)) return (type)v; \
    f32p_inside = true; \
    const type value = lent_read##bits(f32p_base + offset); \
    f32p_inside = false; \
    AWAY(f32p_fill)(offset); \
    return value; \
} \
void F32_LENT(f32p_write##bits)(uint32_t offset, type value) \
{ \
    uint8_t *const edge = f32p_edge(offset, sizeof(type), true); \
    if (edge) { *(type *)(void *)edge = value; return; } \
    uint32_t v = value; \
    if (f32p_sampled(offset, &v, sizeof(type), true)) return; \
    f32p_inside = true; \
    lent_write##bits(f32p_base + offset, value); \
    f32p_inside = false; \
    AWAY(f32p_fill)(offset); \
}
F32P_READ(8, uint8_t)
F32P_READ(16, uint16_t)
F32P_READ(32, uint32_t)
#undef F32P_READ

#if FAST16_JIT
/* ---- for the traces (fast32_jit.c): nothing here faults ---- */
uint32_t F32_LENT(f32p_look)(uint32_t offset)     /* the word for its page */
{
    AWAY(f32p_fill)(offset);
#if F32_PAST_PAGES
    const struct past_watch *const w = f32p_watch(offset);
    if (w) return w->word;
#endif
    return offset >> 12 < F32P_PAGES ? f32p_pages[offset >> 12] : F32P_BY_C;
}
#ifdef JIT32_TEST_LEAVES
void f32p_forget(void) { for (unsigned k = 1; k < F32P_PAGES - 1u; ++k) if (f32p_pages[k] < F32P_BAD) f32p_pages[k] = F32P_UNKNOWN; }
#endif
uint8_t *f32p_direct_edge(uint32_t offset, uint32_t size, bool store) { return f32p_edge(offset, size, store); }
/* The host's address of an offset less that; 0: it is no plain memory */
uint32_t f32p_plain(uint32_t offset, bool *writable)
{
    const uint32_t linear = f32p_base + offset;
    uint8_t *const page = f32p_base & 0xFFFu ? NULL : f32p_page(linear & PAGE_MASK, writable);
    /* (what is past the cache is that for a while only) */
    return page && PHYSICAL(page) == (uint32_t)(page - fast_memory) ? (uint32_t)(uintptr_t)page + (linear & 0xFFFu) - offset : 0u;
}
/* Is it known without a look at the page tables that page k still leads there (as f32p_plain() has it)? */
bool f32p_known(uint32_t k, uint32_t plain, bool store)
{
#if F32_PAST_PAGES
    const struct past_watch *const w = f32p_watch(k << 12);
    if (w) return w->word == plain;
#endif
    if (f32p_pages[k] < F32P_BAD) return f32p_pages[k] == plain;
    if (!store)
        for (unsigned n = 0; n < 4u; ++n)
            if ((k << 12) - f32p_pieces[n].offset < f32p_pieces[n].size) return f32p_pieces[n].host - f32p_pieces[n].offset == plain;
    return false;
}
void f32p_used(uint32_t offset, bool store)             /* its page has the bits for that; it is there */
{
    if (!(cr0 & CR0_PG)) return;
    const uint32_t linear = f32p_base + offset, entry = cr3 & PAGE_MASK, bits = store ? 0x60u : 0x20u;
    f32p_accessed(linear);
    const uint32_t at = (table_read32(entry + (linear >> 22) * 4u) & PAGE_MASK) + (linear >> 12 & 0x3FFu) * 4u;
    const uint32_t table = table_read32(at);
    if (bits & ~table) table_write32(at, table | bits);
}
bool F32_LENT(f32p_there)(uint32_t offset, uint32_t size, bool write)     /* can the access be done? */
{
    if (!(cr0 & CR0_PG)) return true;
    const uint32_t first = f32p_base + offset, last = first + size - 1u;
    for (uint32_t linear = first;; linear = last) {
        const uint32_t directory = table_read32((cr3 & PAGE_MASK) + (linear >> 22) * 4u);
        if (!(directory & 1u)) return false;
        const uint32_t table = table_read32((directory & PAGE_MASK) + (linear >> 12 & 0x3FFu) * 4u);
        if (!(table & 1u) || (USER_ACCESS && (!(directory & table & 4u) || (write && !(directory & table & 2u))))) return false;
        if (!((linear ^ last) & PAGE_MASK)) return true;
    }
}
/* A page of physical memory has the code of a trace from here on. */
void f32p_protect(uint32_t physical)
{
    const uint32_t host = (uint32_t)(uintptr_t)fast_memory + physical;
#if F32_PAST_PAGES
    if (f32p_watching) f32p_round_ends();
#endif
    for (uint32_t k = 1; k < F32P_PAGES - 1u; ++k)
        if (f32p_pages[k] < F32P_BAD && f32p_pages[k] + (k << 12) - host + 0x1FFFu < 0x2FFFu) f32p_pages[k] = F32P_BY_C;
    for (unsigned k = 0; k < F32P_EDGES; ++k)
        if (f32p_edges[k] >> 16 == physical >> 12) f32p_edges[k] &= ~2u;
    for (unsigned k = 0; k < TLB_SIZE; ++k)
        if (tlb[k].write != TLB_NONE && tlb[k].host + (tlb[k].write & PAGE_MASK) == host) tlb[k].write = TLB_NONE;
}
#endif

/* 16-bit protected-mode code with paging (what a DOS extender has between the
 * program and real mode) is for fast16 when all of conventional memory is
 * where it is without: looked at when the TLBs lost their entries. As
 * f32p_fill() it sets the dirty bits for good. The answer, bit 0; above it
 * paging_changes and the privilege level then. */
static uint32_t f32p_low;
static LENT_CODE bool f32p_look_low(uint32_t now)
{
    const uint32_t need = USER_ACCESS ? 7u : 1u, entry = cr3 & PAGE_MASK, directory = table_read32(entry);
    uint32_t *const table = directory & 1u ? (uint32_t *)(void *)direct_frame(directory & PAGE_MASK) : NULL;
    f32p_low = now;
    if (!table || (directory & need) != need) return false;
    for (uint32_t k = 0; k < F16_LIMIT >> 12; ++k)
        if ((table[k] & (PAGE_MASK | need)) != (k << 12 | need)) return false;
    if (!(directory & 0x20u)) table_write32(entry, directory | 0x20u);
    for (uint32_t k = 0; k < F16_LIMIT >> 12; ++k)
        if ((table[k] & 0x60u) != 0x60u) table[k] |= 0x60u;
    f32p_low = now | 1u;
    return true;
}
static inline __attribute__((always_inline)) bool f32p_low_there(void)
{
    const uint32_t now = paging_changes << 2 | (USER_ACCESS ? 2u : 0u);
    return (f32p_low & ~1u) == now ? f32p_low & 1u : LENT(f32p_look_low)(now);
}

uint32_t F32_CODE(f32p_in)(uint16_t port, uint32_t size, uint32_t ip)
{
    return f32_in(port, size, ip) | (f32p_seen != paging_changes);
}
uint32_t F32_CODE(f32p_out)(uint16_t port, uint32_t size, uint32_t ip)
{
    XRIP_IP = ip;
    port_write_sized(port, accumulator((uint8_t)size), (uint8_t)size);
    return XRIP_IP != ip || f32p_seen != paging_changes || !f32p_here(active_cpu) || active_cpu->native_done;
}

uint32_t F32_PAGED(f32p_fpu)(uint32_t opcode, uint32_t modrm, uint32_t offset)
{
    f32p_inside = true;
    const uint32_t done = f32_fpu_body(opcode, modrm, f32p_base + offset, false);
    f32p_inside = false;
    return done;
}

/* The host's address of a byte, or NULL: no plain memory. Can fault. */
static uint8_t *F32_LENT(f32p_direct_slow)(uint32_t linear, bool write)
{
    if (!(cr0 & CR0_PG)) {
        bool writable;
        uint8_t *const page = f32p_page(linear, &writable);
        return page ? page + (linear & 0xFFFu) : NULL;
    }
    const tlb_entry_t *const entry = TLB_ENTRY(linear);
    const uint32_t tag = (linear & PAGE_MASK) | USER_ACCESS;
    if ((write ? entry->write : entry->read) != tag) {
        const uint32_t at = translate(linear, write);
        if ((write ? entry->write : entry->read) != tag) {      /* a device; or it has code: XRIP sees each write */
            uint8_t *const page = direct_frame(at & PAGE_MASK);
            return page ? page + (at & 0xFFFu) : NULL;
        }
    }
    return TLB_HOST(entry, linear);
}
static inline __attribute__((always_inline)) uint8_t *f32p_direct(uint32_t linear, bool write)
{
    const uint32_t offset = linear - f32p_base, k = offset >> 12;
    if (f32p_running && k < F32P_PAGES && f32p_pages[k] < F32P_BAD) return (uint8_t *)(uintptr_t)(f32p_pages[k] + offset);
    return LENT(f32p_direct_slow)(linear, write);
}

/* REP MOVS and STOS with DF clear: up to n elements at the linear addresses si
 * and di, to the end of a page. How many; 0: only one by one. Can fault,
 * before it does anything. */
static inline __attribute__((always_inline)) uint32_t f32p_block_body(CPU *c, uint32_t kind, uint32_t size, uint32_t left, uint32_t si, uint32_t di, bool near)
{
#define active_cpu c
    const bool from = kind == 0xA4;
    uint32_t n = 0x1000u - (di & 0xFFFu);
    if (from && 0x1000u - (si & 0xFFFu) < n) n = 0x1000u - (si & 0xFFFu);
    n = n / size < left ? n / size : left;
    if (!n) return 0;
    const uint32_t bytes = n * size;
    F32_PAST(if (f32p_watching) { AWAY(f32p_noted)(di, bytes, true); if (from) AWAY(f32p_noted)(si, bytes, false); })
    uint8_t *const s = from ? f32p_direct(si, false) : NULL;
    uint8_t *const d = f32p_direct(di, true);
    if (d && !from) {
        uint32_t v = accumulator((uint8_t)size);
        if (size == 1u) v *= 0x01010101u;
        else if (size == 2u) v *= 0x00010001u;
        f32_fill(d, v, bytes);
        JIT32_NOTE(PHYSICAL(d), bytes);
        XLAT_NOTE_WRITE(PHYSICAL(d), bytes);
    } else if (d && s && !(d > s && d < s + bytes)) {
        f32_copy(d, s, bytes, near);
        JIT32_NOTE(PHYSICAL(d), bytes);
        XLAT_NOTE_WRITE(PHYSICAL(d), bytes);
    } else {
        n = 0;
        if (!d && s && bytes >= 4u) {       /* the device takes the block, or whole elements of it */
            const uint32_t screen = cr0 & CR0_PG ? translate(di, true) : di;
            if (screen - 0xA0000u < 0x10000u)
                n = pc_guest_video_write(PHYSICAL(s), s, screen, bytes & ~3u) / size;
        }
    }
    return n;
#undef active_cpu
}
static uint32_t F32_CODE(f32p_block)(CPU *c, uint32_t kind, uint32_t size, uint32_t left, uint32_t si, uint32_t di)
{
    return f32p_block_body(c, kind, size, left, si, di, false);
}
static uint32_t F32_PAGED(f32p_block_near)(CPU *c, uint32_t kind, uint32_t size, uint32_t left, uint32_t si, uint32_t di)
{
    return f32p_block_body(c, kind, size, left, si, di, true);
}

/* REP MOVS or STOS (how: 4) of all count elements of 1 << (how & 3) bytes for
 * a trace, when it is within a page of the table each: no access faults then,
 * and there is no translated code (f32p_protect()). The bytes, with bit 31 for
 * MOVS; 0: not here, and nothing has happened. */
uint32_t F32_PAGED(f32p_moves)(uint32_t how, uint32_t value, uint32_t count, uint32_t si, uint32_t di)
{
    const bool from = !(how & 4u);
    const uint32_t bytes = count << (how & 3u);
    if (count > 0x1000u || (di & 0xFFFu) + bytes > 0x1000u || di >> 12 >= F32P_PAGES || !f32p_running) return 0;
    if (f32p_pages[di >> 12] == F32P_UNKNOWN) f32p_fill(di);    /* (without a fault) */
    const uint32_t to = f32p_pages[di >> 12];
    CPU *const c = active_cpu;
#define active_cpu c
    if (to >= F32P_BAD || df || ES_BASE != f32p_base) return 0;
    uint8_t *const d = (uint8_t *)(uintptr_t)(to + di);
    if (!from) {
        f32_fill(d, how & 2u ? value : (value & 0xFFu) * 0x01010101u, bytes);
        return bytes;
    }
    if ((si & 0xFFFu) + bytes > 0x1000u || si >> 12 >= F32P_PAGES || DS_BASE != f32p_base) return 0;
    if (f32p_pages[si >> 12] == F32P_UNKNOWN) f32p_fill(si);
    const uint32_t at = f32p_pages[si >> 12];
    if (at >= F32P_BAD) return 0;
    const uint8_t *const s = (const uint8_t *)(uintptr_t)(at + si);
    if (d > s && d < s + bytes) return 0;
    f32_copy(d, s, bytes, true);
    return bytes | 1u << 31;
#undef active_cpu
}

/* As f32_string(). The registers are those of the elements that are done,
 * whenever an access can fault. */
bool F32_LENT(f32p_string)(uint32_t opcode, uint32_t rep, uint32_t wide, uint32_t max)
{
    CPU *const c = active_cpu;
#define active_cpu c
    const uint32_t size = opcode & 1u ? wide : 1u, kind = opcode & 0xFEu;
    if (rep && !dwordregs[regcx]) return true;
    uint32_t left = rep && dwordregs[regcx] < max ? dwordregs[regcx] : rep ? max : 1u;
    const uint32_t ds = DS_BASE, es = ES_BASE;
    const int32_t step = df ? -(int32_t)size : (int32_t)size;
    const bool from = kind == 0xA4 || kind == 0xA6 || kind == 0xAC, to = kind != 0xAC;
    bool stop = false;
    f32p_inside = true;
    while (left && !stop) {
        const uint32_t si = ds + dwordregs[regsi], di = es + dwordregs[regdi];  /* linear */
        if (!df && (kind == 0xA4 || kind == 0xAA)) {
            const uint32_t n = AWAY(f32p_block_near)(c, kind, size, left, si, di);
            if (n) {
                if (from) dwordregs[regsi] += n * size;
                dwordregs[regdi] += n * size;
                left -= n;
                if (rep) dwordregs[regcx] -= n;
                continue;
            }
        }
        switch (kind) {
            case 0xA4: AWAY(write_sized)(di, AWAY(read_sized)(si, (uint8_t)size), (uint8_t)size); break;
            case 0xAA: AWAY(write_sized)(di, accumulator((uint8_t)size), (uint8_t)size); break;
            case 0xAC: set_accumulator(AWAY(read_sized)(si, (uint8_t)size), (uint8_t)size); break;
            default: {
                const uint32_t a = kind == 0xA6 ? AWAY(read_sized)(si, (uint8_t)size) : accumulator((uint8_t)size);
                const uint32_t b = AWAY(read_sized)(di, (uint8_t)size);
                stop = rep && (rep == 1u ? a != b : a == b);
                f32p_compared[0] = a;
                f32p_compared[1] = b;
                f32p_compared[2] = size;
                break;
            }
        }
        if (from) dwordregs[regsi] += (uint32_t)step;
        if (to) dwordregs[regdi] += (uint32_t)step;
        --left;
        if (rep) --dwordregs[regcx];
    }
    f32p_inside = false;
    if (f32p_compared[2]) AWAY(compare_sized)(f32p_compared[0], f32p_compared[1], (uint8_t)size);
    f32p_compared[2] = 0;
    return stop || !rep || !dwordregs[regcx];
#undef active_cpu
}

/* f32_step(): REP MOVS or STOS in code that the fast interpreters do not take,
 * or with segments they do not (a DOS extender's buffer below 1 MB). As
 * string_step() counts it: an element is an instruction, and one more ends it. */
uint32_t F32_CODE(f32_rep)(CPU *c, uint32_t opcode, uint32_t max)
{
    const uint32_t size = !(opcode & 1u) ? 1u : opsize32 ? 4u : 2u, count = address_register(regcx);
    const uint32_t si = address_register(regsi), di = address_register(regdi);
    uint32_t n = 0;
    if (!count) return 1u;
    if (!addrsize32) {                          /* not past the end of 64 KB */
        const uint32_t last = opcode & 8u || di > si ? di : si, room = (0x10000u - last) / size;
        if (max > room) max = room;
    }
    if (max && !df && a20_enabled && extended_memory == fast_memory + 0x100000u)
        n = f32p_block(c, opcode & 0xFEu, size, count < max ? count : max, useseg + si, ES_BASE + di);
    if (!n) {
        string_step((uint8_t)opcode, (uint8_t)size);
        return 1u;
    }
    if (!(opcode & 8u)) add_address_register(regsi, (int32_t)(n * size));
    add_address_register(regdi, (int32_t)(n * size));
    add_address_register(regcx, -(int32_t)n);
    XRIP_IP = firstip;
    return n;
}

#if FAST16_JIT
/* Is there memory at the offsets that lead to devices by F32P_BELOW? (The
 * kernel of Windows is there, in a segment that is all of the 4 GB.) A trace
 * would not ask before it writes to them. */
static bool f32p_high;
static bool F32_LENT(f32p_leads_high)(void)
{
    const uint32_t *const directory = cr0 & CR0_PG ? (const uint32_t *)(const void *)direct_frame(cr3 & PAGE_MASK) : NULL;
    const uint32_t first = (f32p_base + 0x80000000u) >> 22;
    return directory && ((directory[first] | directory[(first + 1u) & 0x3FFu] | directory[(first + 2u) & 0x3FFu]) & 1u);
}
#endif
static uint32_t F32_PAGED(f32p_run)(uint32_t count, CPU *c, bool traces)
{
    const uint32_t base = segment_base[regds];
    const bool user = USER_ACCESS;
#if F32_PAST_PAGES
    if (f32p_watching && (past_touched || f32p_seen != paging_changes || f32p_base != base || f32p_user != user ||
                          (int32_t)(PAST_CLOCK() - f32p_round) > (int32_t)PAST_ROUND)) f32p_round_ends();
    if (past_touched) f32p_past_touched();
    if (!f32p_watching && (f32p_choosing || timer_hw->timerawl - f32p_past_since >= f32p_rest)) f32p_past_due();
#endif
    if (f32p_seen != paging_changes || f32p_base != base || f32p_user != user) {
        const uint32_t from = cr0 & CR0_PG && !(base & 0xFFFu) ? (cr3 & PAGE_MASK) | 1u : 0u;
        f32p_seen = paging_changes;
        if (!from || from != f32p_from || f32p_base != base || f32p_user != user || !LENT(f32p_compare)()) {
            f32p_kept = 0;
            f32p_from = from;
            f32p_base = base;
            f32p_user = user;
            for (uint32_t k = 0; f32p_dirty; ++k, f32p_dirty >>= 1)
                if (f32p_dirty & 1u)
                    for (uint32_t *p = f32p_pages + 64u * k, *const end = p + 64; p != end; p += 4) p[0] = p[1] = p[2] = p[3] = F32P_UNKNOWN;
            f32p_pages[0] = F32P_BELOW;
            f32p_pages[F32P_PAGES - 1u] = F32P_ABOVE;
            for (unsigned k = 0; k < 4u; ++k) f32p_pieces[k].size = 0;
            for (unsigned k = 0; k < F32P_EDGES; ++k) f32p_edges[k] = 0;
        }
        F32P_CSIZE = 0;
        F16_JIT(f32p_epoch++;)
        F16_JIT(f32p_high = f32p_traps && LENT(f32p_leads_high)();)
    }
#if FAST16_JIT
    traces = traces && !f32p_high;
    if (f32p_traces != traces || (F32P_TABLE && F32P_TABLE != (uint32_t)(uintptr_t)jit32_slots())) {    /* (F32P_TABLE comes with the code) */
        f32p_traces = traces;
        F32P_CSIZE = 0;
    }
    jit32_running = true;
#else
    (void)traces;
#endif
    F32_PAST(if (f32p_choosing && !f32p_watching) f32p_round_begins();)
    f32_x87(fast32p_tables, fast32p_x87);
    fast32p_tables[0x26] = fast32p_tables[ES_BASE == base ? 0x3E : 0x06];       /* ES:, as in f32_run() */
    f32p_running = true;
    F32_PAST(past_held = true;)
    const uint32_t ran = fast32p_run(count, c, f32p_pages, cpl <= iopl);
    F32_PAST(past_held = false;)
    f32p_running = false;
    F16_JIT(jit32_running = false;)
    retired += ran;
    return ran;
}
