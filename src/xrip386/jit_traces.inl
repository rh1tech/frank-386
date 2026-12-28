/*
 * What the traces of fast16 (fast16_jit.c) and of fast32 (fast32_jit.c) have
 * in common: finding them, their heat, room for a new one, and written code.
 * Only one of the two has traces at a time: they share the tables in SRAM.
 *
 * Before: site_t, trace_t, rec, J, CS_OF, tag_of(), and
 *   PLACE            jit16_place or jit32_place: where the tables are
 *   ROOM             bytes of the arena, at most
 *   TRACE_AT(k), RANGE(t, r), SITE(t, i)         trace k by address, what is known of it
 *   MOVE_FACTS(k, to)  that goes with its code, to word to of the arena
 *   HOT              so many jumps to an address, and its path is recorded
 *   BATCH            words that make room at once
 *   PERIOD           the heat halves after so many times 1024 instructions
 *   HEAD             bytes before the code of a trace, the first two its number
 *   STATS            jit16_stats_t
 *   UNLINKED(at, x)  the code of an exit at address at whose trace x goes
 *   SKIP(hw2, to)    halfwords of data after a branch
 *   LINEAR(base), HASH(base, ip), COUNT_HASH(base, ip)  if a trace's base has
 *                    more in it than an address
 */
#ifndef BIG_TRACES              /* with much room: so many traces and slots */
#define BIG_TRACES JIT32_TRACES
#define BIG_SLOTS JIT32_SLOTS
#endif
#ifndef LINEAR
#define LINEAR(base) (base)
#define HASH(base, ip) ((base) + (ip))
#define COUNT_HASH(base, ip) HASH(base, ip)
#endif
/* So many jumps to an address within PERIOD * 1024 instructions make a
 * trace; the heat halves then. */
#ifndef JIT16_HOT
#define JIT16_HOT 200u
#endif
#ifndef JIT16_PERIOD
#define JIT16_PERIOD 3072u
#endif
#ifndef JIT16_WORTH             /* expected heat of a new trace: times what it had */
#define JIT16_WORTH 1u
#endif
#ifndef JIT16_BATCH             /* words to make free at a time */
#define JIT16_BATCH 192u
#endif
#ifndef JIT16_MARGIN            /* quarters of an octave that a new trace must be better */
#define JIT16_MARGIN 6u
#endif
#ifndef JIT16_PAYS              /* the heat that pays for a translation */
#define JIT16_PAYS 60u
#endif
#define JIT16_LONG 24u

static uint16_t *start = jit16_start, *number = jit16_number;
static unsigned n_traces, max_traces = JIT16_TRACES;
static uint8_t *arena, *home;                   /* home: what they have when no more is lent */
static uint32_t arena_size, home_size;
struct jit_place PLACE = { jit16_tables.heat, jit16_tables.slot, (1u << JIT16_BITS) - 1u };
#define HEATS (PLACE.heat)
#define COUNTS ((uint8_t *)PLACE.slot - N_COUNTS)
#define SLOTS (PLACE.slot)
#define N_SLOTS (PLACE.slots + 1u)
#define MAX_TRACES max_traces

#define EMPTY 0xFFFFFFFFu       /* tags no CS:IP has: the search ends here, */
#define GONE  0xFFFFFFFEu       /* or goes on */
#define FREE 0xFFFFu            /* heat of a number without a trace */
#define N_COUNTS (1u << JIT16_COUNT_BITS)
#define GOES 0x8000u            /* compact() */
static jit16_slot_t *slot_of(uint32_t base, uint32_t ip)
{
    jit16_slot_t *s = &SLOTS[HASH(base, ip) & (N_SLOTS - 1u)];
    const uint32_t tag = tag_of(base, ip);
    for (unsigned k = 0; k < JIT16_PROBES && s->tag != EMPTY; ++k, ++s)
        if (s->tag == tag) return s;
    return NULL;
}
static void enter(uint32_t base, uint32_t ip, uint32_t code)
{
    jit16_slot_t *s = &SLOTS[HASH(base, ip) & (N_SLOTS - 1u)];
    for (unsigned k = 1; k < JIT16_PROBES && s->tag < GONE; ++k) ++s;
    /* (one that loses its slot is still reached by its links) */
    s->code = code;
    s->tag = tag_of(base, ip);
}

static unsigned index_at(uint32_t word)
{
    unsigned lo = 0, hi = n_traces;
    while (hi - lo > 1u) {
        const unsigned mid = (lo + hi) / 2u;
        if (start[mid] <= word) lo = mid; else hi = mid;
    }
    return lo;
}

/* The word before a return address: that may be the next trace's */
static inline uint32_t behind(uint32_t ret) { return ((ret & ~1u) - 2u - (uint32_t)(uintptr_t)arena) >> 2; }

static const site_t *site_at(uint32_t ret)
{
    const uint32_t at = (ret & ~1u) - (uint32_t)(uintptr_t)arena;
    const unsigned k = index_at(behind(ret));
    if (k < n_traces) {
        const trace_t *const t = TRACE_AT(k);
        const uint32_t off = at - 4u * start[k] - HEAD;
        unsigned lo = 0, hi = t->n_sites;
        while (hi - lo > 1u) {
            const unsigned mid = (lo + hi) / 2u;
            if (SITE(t, mid).off <= off) lo = mid; else hi = mid;
        }
        if (SITE(t, lo).off == off)
            return &SITE(t, lo);
    }
    panic("traces: no such call %08x", (unsigned)ret);
    return NULL;
}
/* ---- code ---- */
static uint32_t branch_bits(uint32_t at, uint32_t to, bool link)
{
    const uint32_t u = (to & ~1u) - (at + 4u);
    const uint32_t s = u >> 24 & 1u, j1 = (~(u >> 23) ^ s) & 1u, j2 = (~(u >> 22) ^ s) & 1u;
    const uint32_t hw1 = 0xF000u | s << 10 | (u >> 12 & 0x3FFu);
    const uint32_t hw2 = (link ? 0xD000u : 0x9000u) | j1 << 13 | j2 << 11 | (u >> 1 & 0x7FFu);
    return hw1 | hw2 << 16;
}

static void put_code(uint32_t at, uint32_t bits)
{
    memcpy((void *)(uintptr_t)at, &bits, 4);
}

static void kill(unsigned k);
/* lo to hi was written. Is a trace gone? A program writes to the same data
 * between its code again and again: no trace has J->bare_lo to J->bare_hi. */
static bool code_written(uint32_t lo, uint32_t hi)
{
    bool gone = false;
    if (lo < J->bare_lo || hi > J->bare_hi) {
        uint32_t from = 0, to = UINT32_MAX;
        for (unsigned k = 0; k < n_traces; ++k) {
            const trace_t *const t = TRACE_AT(k);
            for (unsigned r = 0; t->live && r < t->n_ranges; ++r) {
                const uint32_t first = RANGE(t, r).lo, end = RANGE(t, r).hi;
                if (first >= hi) { if (first < to) to = first; }
                else if (end <= lo) { if (end > from) from = end; }
                else { kill(k); gone = true; }
            }
        }
        J->bare_lo = from;
        J->bare_hi = to;
    }
    for (unsigned i = 0; rec.on && i <= rec.n && i < JIT16_MAX; ++i)
        if (CS_OF(i) + rec.in[i].ip < hi && CS_OF(i) + rec.in[i].ip + rec.in[i].len > lo) rec.spoiled = true;
    return gone;
}

/* ---- room for a trace ---- */
/* Heat by words, in quarters of an octave */
#define DENSITIES 64u
static unsigned density(uint32_t heat, uint32_t words)
{
    uint32_t d = heat * 16u / words;
    if (d < 4u) return d;
    unsigned e = 0;
    while (d >= 8u) { d >>= 1; ++e; }
    d += 4u * e;
    return d < DENSITIES ? d : DENSITIES - 1u;
}
static uint32_t of_density(unsigned d, uint32_t words)      /* the least heat */
{
    return ((d < 4u ? d : (d % 4u + 4u) << (d / 4u - 1u)) * words + 15u) / 16u;
}

/* Takes the traces out that are marked (their number has bit 15), moves the
 * others together. Every branch out of a trace is a BL or B.W: to a helper,
 * to its new distance; to a trace, too, or back to what it was if it goes. */
static void compact(void)
{
    uint8_t *const base = arena;
    uint16_t *const to = J->to;
    uint32_t used = 0;
    unsigned left = 0;
    for (unsigned k = 0; k < n_traces; ++k) {
        to[k] = (uint16_t)used;
        if (!(number[k] & GOES)) used += start[k + 1u] - start[k];
    }
    for (unsigned k = 0; k < n_traces; ++k) {
        if (number[k] & GOES) continue;
        uint16_t *const code = (uint16_t *)(void *)(base + 4u * start[k] + HEAD);
        const unsigned n = 2u * (start[k + 1u] - start[k]) - HEAD / 2u;
        const uint32_t delta = 4u * (start[k] - to[k]);
        for (unsigned i = 0; i + 1u < n; ++i) {
            const uint32_t hw1 = code[i];
            if (hw1 < 0xE800u) continue;
            const uint32_t hw2 = code[++i];
            if (hw1 >= 0xF800u || hw1 < 0xF000u || !(hw2 & 0x8000u) || !(hw2 & 0x1000u)) continue;
            const uint32_t s = hw1 >> 10 & 1u, i1 = ~(hw2 >> 13 ^ s) & 1u, i2 = ~(hw2 >> 11 ^ s) & 1u;
            const uint32_t at = (uint32_t)(uintptr_t)&code[i - 1u];
            uint32_t target = at + 4u + ((hw2 & 0x7FFu) << 1 | (hw1 & 0x3FFu) << 12 | i2 << 22 | i1 << 23 | (s ? 0xFF000000u : 0u));
            const uint32_t word = (target - (uint32_t)(uintptr_t)base) >> 2;
            uint32_t bits;
            if (word < start[n_traces]) {
                const unsigned x = index_at(word);
                if (number[x] & GOES) bits = UNLINKED(at - delta, base + 4u * start[x]);
                else bits = branch_bits(at - delta, target - 4u * (start[x] - to[x]), hw2 & 0x4000u);
            } else bits = branch_bits(at - delta, target, hw2 & 0x4000u);
            code[i - 1u] = (uint16_t)bits;
            code[i] = (uint16_t)(bits >> 16);
            i += SKIP(hw2, target);
        }
    }
    memset(SLOTS, 0xFF, (N_SLOTS + JIT16_PROBES - 1u) * sizeof(jit16_slot_t));
    for (unsigned k = 0; k < n_traces; ++k) {
        const uint32_t from = start[k], words = start[k + 1u] - from;
        const trace_t *const t = TRACE_AT(k);
        if (number[k] & GOES) {
            if (t->live) STATS.live--;
            HEATS[number[k] & ~GOES] = FREE;
            STATS.evicted++;
            continue;
        }
        if (t->live) {
            if (slot_of(t->base, t->ip)) HEATS[number[k]] = 0;     /* a second one */
            else enter(t->base, t->ip, (uint32_t)(uintptr_t)base + 4u * to[k] + HEAD + 1u);
        }
        memmove(base + 4u * to[k], base + 4u * from, 4u * words);
        MOVE_FACTS(k, to[k]);
        start[left] = to[k];
        number[left++] = number[k];
    }
    start[left] = (uint16_t)used;
    n_traces = left;
    xlat_sync_code(base, 4u * used);
    STATS.compactions++;
}

static uint32_t ticks;
/* A place for so many words, if the trace is worth more than what is there */
static bool wins_room(uint32_t words)
{
    if (start[n_traces] + words <= arena_size / 4u && n_traces < MAX_TRACES)
        return true;
    uint16_t in[DENSITIES], many[DENSITIES];      /* words of each density, and traces */
    memset(in, 0, sizeof(in));
    memset(many, 0, sizeof(many));
    for (unsigned k = 0; k < n_traces; ++k) {
        const uint32_t w = start[k + 1u] - start[k];
        const unsigned at = density(HEATS[number[k]], w);
        in[at] += (uint16_t)w;
        many[at]++;
    }
    uint32_t free = arena_size / 4u - start[n_traces], numbers = MAX_TRACES - n_traces;
    unsigned d = 0;                     /* what is below it must go */
    while (d < DENSITIES && (free < words || !numbers)) { free += in[d]; numbers += many[d++]; }
    const uint32_t heat = rec.jumps * rec.n * JIT16_WORTH / 128u;
    const unsigned own = density(heat, words);
    if (heat < JIT16_PAYS || own < d - 1u + JIT16_MARGIN) {
        uint32_t need = of_density(d - 1u + JIT16_MARGIN, words);
        if (need < JIT16_PAYS) need = JIT16_PAYS;
        need = need * 128u / (rec.n * JIT16_WORTH) + 1u;
        J->need[COUNT_HASH(rec.head_cs, rec.head) & (N_COUNTS - 1u)] = (uint16_t)(need < 0xFFFFu ? need : 0xFFFFu);
        STATS.cold++;
        return false;
    }
    while (d < own && (free < BATCH || numbers < BATCH / 32u)) { free += in[d]; numbers += many[d++]; }
    free = arena_size / 4u - start[n_traces];
    numbers = MAX_TRACES - n_traces;
    for (unsigned k = 0; k < n_traces && (free < BATCH || free < words || numbers < BATCH / 32u); ++k) {
        const uint32_t w = start[k + 1u] - start[k];
        if (density(HEATS[number[k]], w) < d) { number[k] |= GOES; free += w; ++numbers; }
    }
    compact();
    return true;
}

/* ---- recording ---- */
static bool record_begin(uint32_t base, uint32_t ip)
{
    const uint32_t hash = COUNT_HASH(base, ip) & (N_COUNTS - 1u);
    const uint8_t tries = J->tries[hash];
    rec.jumps = HOT + tries * 256u;
    COUNTS[hash] = 0;
    if (tries < 255u) J->tries[hash]++;
    rec.head_cs = base;
    rec.head = ip;
    rec.n = 0;
    rec.refused = rec.on = rec.spoiled = false;
    if (rec.jumps < J->need[hash] || slot_of(base, ip)) return false;
    /* no room, and it can hardly pay (for more than JIT16_LONG instructions) */
    return start[n_traces] + 2u * JIT16_MAX <= arena_size / 4u || rec.jumps >= JIT16_PAYS * 128u / JIT16_LONG;
}

static void forget_all(void)
{
    if (n_traces)
        STATS.flushes++;
    memset(SLOTS, 0xFF, (N_SLOTS + JIT16_PROBES - 1u) * sizeof(jit16_slot_t));
    memset(COUNTS, 256u - HOT, N_COUNTS);
    memset(HEATS, 0xFF, MAX_TRACES * sizeof(*HEATS));
    memset(xlat_code_map, 0, sizeof(xlat_code_map));
    jit16_unmarked();
    n_traces = 0;
    start[0] = 0;
    J->bare_hi = 0;
    STATS.live = 0;
}

/* A part of what is free for a table */
static void *part(uint8_t **at, uint32_t *left, uint32_t bytes)
{
    bytes = (bytes + 3u) & ~3u;
    if (*left >= bytes) { *left -= bytes; *at += bytes; return *at - bytes; }
    arena += bytes;
    arena_size -= bytes;
    return arena - bytes;
}
/* The arena is there; much room (lent display memory): with larger tables, in
 * what they have otherwise (home). */
static void use_room(uint8_t *where, uint32_t size)
{
    arena = where;
    arena_size = (size < ROOM ? size : ROOM) & ~3u;
    if (where != home && size >= JIT32_BIG) {
        uint8_t *at = home;
        uint32_t left = home_size;
        max_traces = BIG_TRACES;
        jit16_slot_t *const slot = (jit16_slot_t *)(void *)((uint8_t *)part(&at, &left, N_COUNTS +
                                    (BIG_SLOTS + JIT16_PROBES - 1u) * sizeof(jit16_slot_t)) + N_COUNTS);
        PLACE = (struct jit_place){ part(&at, &left, BIG_TRACES * 2u), slot, BIG_SLOTS - 1u };
        start = part(&at, &left, (BIG_TRACES + 1u) * 2u);
        number = part(&at, &left, BIG_TRACES * 2u);
    } else {
        max_traces = JIT16_TRACES;
        PLACE = (struct jit_place){ jit16_tables.heat, jit16_tables.slot, (1u << JIT16_BITS) - 1u };
        start = jit16_start;
        number = jit16_number;
    }
    n_traces = 0;
}

static void tick(uint32_t count)
{
    ticks += count > 1024u ? count / 1024u : 1u;
    if (ticks < PERIOD)
        return;
    ticks = 0;
    memset(COUNTS, 256u - HOT, N_COUNTS);
    memset(J->tries, 0, sizeof(J->tries));
    memset(J->need, 0, sizeof(J->need));
    for (unsigned k = 0; k < MAX_TRACES; ++k)
        if (HEATS[k] != FREE) HEATS[k] >>= 1;
}
