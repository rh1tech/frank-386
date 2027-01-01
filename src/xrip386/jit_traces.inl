/*
 * What the traces of fast16 (fast16_jit.c) and of fast32 (fast32_jit.c) have
 * in common: finding them, their heat, room for a new one, and written code.
 * Only one of the two has traces at a time: they share the tables in SRAM.
 *
 * Before: site_t, trace_t, rec, J, CS_OF, tag_of(), and
 *   PLACE            jit16_place or jit32_place: where the tables are
 *   ROOM             bytes for traces, at most
 *   TRACE_AT(k), RANGE(t, r), SITE(t, i)         trace k by address, what is known of it
 *   MOVE_FACTS(k, to)  that goes with its code, to word to
 *   HOT              so many jumps to an address, and its path is recorded
 *   BATCH            words that make room at once
 *   PERIOD           the heat halves after so many times 1024 instructions
 *   HEAD             bytes before the code of a trace, the first two its number
 *   STATS            jit16_stats_t
 *   UNLINKED(at, x)  the code of an exit at address at whose trace x goes
 *   KNOWS_FULL       (or not) true: what had no room says who needs not try
 *   SKIP(hw2, to)    halfwords of data after a branch; word_at(to) is word
 *   LINEAR(base), HASH(base, ip), COUNT_HASH(base, ip)  if a trace's base has
 *                    more in it than an address
 */
#ifndef BIG_TRACES              /* with so much room lent: so many traces and slots */
#define BIG_TRACES(size) ((size) < JIT32_TIGHT ? JIT32_FEW_TRACES : JIT32_TRACES)
#define BIG_SLOTS(size) ((size) < JIT32_TIGHT ? JIT32_FEW_SLOTS : JIT32_SLOTS)
#endif
#ifndef KNOWS_FULL
#define KNOWS_FULL false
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
static uint8_t *home;                           /* what they have when no more is lent */
static uint32_t home_size, arena_size;          /* that of all banks */
/* The code of the traces is in banks of SRAM. Their words count on from one to
 * the next: start[k], and bank.from to bank.to. A trace is in one of them,
 * by number: what is left of a bank behind its last trace (used) is a hole,
 * and looks like the end of that trace. */
#define BANKS 3u
#define NO_WORD UINT32_MAX
static struct bank { uint32_t host, from, to, used; } bank[BANKS]      /* host: of word 0, if it were there */
#if !defined(XLAT_HOST_TEST) && !FAST32
    __attribute__((section(".bss.ram_4_ext.traces")))
#endif
;
static unsigned n_banks;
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

static struct bank *bank_of(uint32_t word)
{
    struct bank *b = bank;
    while (word >= b->to && b + 1 < bank + n_banks) ++b;
    return b;
}
static uint32_t host_at(uint32_t word) { return bank_of(word)->host + 4u * word; }
static uint32_t word_at(uint32_t address)
{
    for (const struct bank *b = bank; b != bank + n_banks; ++b) {
        const uint32_t word = (address - b->host) >> 2;
        if (word - b->from < b->to - b->from) return word;
    }
    return NO_WORD;
}
static uint32_t words_of(unsigned k)            /* without a hole */
{
    const uint32_t used = bank_of(start[k])->used;
    return (start[k + 1u] < used ? start[k + 1u] : used) - start[k];
}
/* From a word on: where there are so many in one bank */
static uint32_t fit(uint32_t word, uint32_t words)
{
    for (const struct bank *b = bank; b != bank + n_banks; ++b) {
        const uint32_t at = word > b->from ? word : b->from;
        if (at + words <= b->to) return at;
    }
    return NO_WORD;
}
static void placed(uint32_t words)              /* a trace, from start[n_traces] on (wins_room()) */
{
    const uint32_t end = start[n_traces] + words;
    bank_of(start[n_traces])->used = end;
    start[++n_traces] = (uint16_t)end;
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
static uint32_t behind(uint32_t ret) { return word_at((ret & ~1u) - 2u); }

static const site_t *site_at(uint32_t ret)
{
    const unsigned k = index_at(behind(ret));
    if (k < n_traces) {
        const trace_t *const t = TRACE_AT(k);
        const uint32_t off = (ret & ~1u) - host_at(start[k]) - HEAD;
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

/* So many jumps the longest trace would need to have room, by the last one
 * that had none, less a quarter (a shorter one may find a colder place): with
 * fewer nothing is recorded only to be thrown away. What is there only gets
 * hotter within a period. */
static uint32_t least_jumps;
static void needs(uint32_t jumps) { if (KNOWS_FULL) least_jumps = jumps; }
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
                else { kill(k); gone = true; needs(0); }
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
 * others together, each as far down as it fits in a bank: never up. Every
 * branch out of a trace is a BL or B.W: to a helper, to its new distance; to a
 * trace, too, or back to what it was if it goes. */
#ifndef SHELVE
#define SHELVE(k) ((void)0)
#endif
static void compact(void)
{
    uint16_t *const to = J->to;
    uint32_t end = 0, used[BANKS] = { 0 };
    unsigned left = 0;
    for (unsigned k = 0; k < n_traces; ++k) {
        if (number[k] & GOES) { SHELVE(k); continue; }
        const uint32_t words = words_of(k), at = fit(end, words);
        to[k] = (uint16_t)at;
        used[bank_of(at) - bank] = end = at + words;
    }
    for (unsigned k = 0; k < n_traces; ++k) {
        if (number[k] & GOES) continue;
        const uint32_t from = host_at(start[k]), delta = from - host_at(to[k]);
        uint16_t *const code = (uint16_t *)(uintptr_t)(from + HEAD);
        const unsigned n = 2u * words_of(k) - HEAD / 2u;
        for (unsigned i = 0; i + 1u < n; ++i) {
            const uint32_t hw1 = code[i];
            if (hw1 < 0xE800u) continue;
            const uint32_t hw2 = code[++i];
            if (hw1 >= 0xF800u || hw1 < 0xF000u || !(hw2 & 0x8000u) || !(hw2 & 0x1000u)) continue;
            const uint32_t s = hw1 >> 10 & 1u, i1 = ~(hw2 >> 13 ^ s) & 1u, i2 = ~(hw2 >> 11 ^ s) & 1u;
            const uint32_t at = (uint32_t)(uintptr_t)&code[i - 1u];
            const uint32_t target = at + 4u + ((hw2 & 0x7FFu) << 1 | (hw1 & 0x3FFu) << 12 | i2 << 22 | i1 << 23 | (s ? 0xFF000000u : 0u));
            const uint32_t word = word_at(target);
            uint32_t bits;
            if (word < start[n_traces]) {
                const unsigned x = index_at(word);
                const uint32_t was = host_at(start[x]);
                if (number[x] & GOES) bits = UNLINKED(at - delta, (uint8_t *)(uintptr_t)was);
                else bits = branch_bits(at - delta, target - was + host_at(to[x]), hw2 & 0x4000u);
            } else bits = branch_bits(at - delta, target, hw2 & 0x4000u);
            code[i - 1u] = (uint16_t)bits;
            code[i] = (uint16_t)(bits >> 16);
            i += SKIP(hw2, target);
        }
    }
    memset(SLOTS, 0xFF, (N_SLOTS + JIT16_PROBES - 1u) * sizeof(jit16_slot_t));
    for (unsigned k = 0; k < n_traces; ++k) {
        const trace_t *const t = TRACE_AT(k);
        if (number[k] & GOES) {
            if (t->live) STATS.live--;
            HEATS[number[k] & ~GOES] = FREE;
            STATS.evicted++;
            continue;
        }
        const uint32_t host = host_at(to[k]), words = words_of(k);
        if (t->live) {
            if (slot_of(t->base, t->ip)) HEATS[number[k]] = 0;     /* a second one */
            else enter(t->base, t->ip, host + HEAD + 1u);
        }
        memmove((void *)(uintptr_t)host, (void *)(uintptr_t)host_at(start[k]), 4u * words);
        MOVE_FACTS(k, to[k]);
        start[left] = to[k];                    /* (words_of() looks behind k) */
        number[left++] = number[k];
    }
    start[left] = (uint16_t)end;
    n_traces = left;
    for (unsigned i = 0; i < n_banks; ++i) {
        bank[i].used = used[i];
        if (used[i]) xlat_sync_code((void *)(uintptr_t)(bank[i].host + 4u * bank[i].from), 4u * (used[i] - bank[i].from));
    }
    STATS.compactions++;
}

static uint32_t ticks;
/* A place for so many words, if the trace is worth more than what is there */
static bool wins_room(uint32_t words)
{
    /* (what the holes take may be missing at the end: more goes then) */
    for (uint32_t want = words;; want += words) {
        const uint32_t at = n_traces < MAX_TRACES ? fit(start[n_traces], words) : NO_WORD;
        if (at != NO_WORD) {
            start[n_traces] = (uint16_t)at;
            return true;
        }
        if (!n_traces) return false;
        uint16_t in[DENSITIES], many[DENSITIES];        /* words of each density, and traces */
        memset(in, 0, sizeof(in));
        memset(many, 0, sizeof(many));
        for (unsigned k = 0; k < n_traces; ++k) {
            const uint32_t w = start[k + 1u] - start[k];
            const unsigned d = density(HEATS[number[k]], w);
            in[d] += (uint16_t)w;
            many[d]++;
        }
        uint32_t free = arena_size / 4u - start[n_traces], numbers = MAX_TRACES - n_traces;
        unsigned d = 0;                 /* what is below it must go */
        while (d < DENSITIES && (free < want || !numbers)) { free += in[d]; numbers += many[d++]; }
        if (!d) continue;
        const uint32_t heat = rec.jumps * rec.n * JIT16_WORTH / 128u;
        const unsigned own = density(heat, words);
        if (heat < JIT16_PAYS || own < d - 1u + JIT16_MARGIN) {
            const uint32_t most = 4u + JIT16_MAX * 5u / 2u;     /* (words, before it is translated) */
            uint32_t need = of_density(d - 1u + JIT16_MARGIN, words);
            if (words >= most / 2u) needs(of_density(d - 1u + JIT16_MARGIN, most) * 96u / (JIT16_MAX * JIT16_WORTH));
            if (need < JIT16_PAYS) need = JIT16_PAYS;
            need = need * 128u / (rec.n * JIT16_WORTH) + 1u;
            J->need[COUNT_HASH(rec.head_cs, rec.head) & (N_COUNTS - 1u)] = (uint16_t)(need < 0xFFFFu ? need : 0xFFFFu);
            STATS.cold++;
            return false;
        }
        while (d < own && (free < BATCH || numbers < BATCH / 32u)) { free += in[d]; numbers += many[d++]; }
        free = arena_size / 4u - start[n_traces];
        numbers = MAX_TRACES - n_traces;
        for (unsigned k = 0; k < n_traces; ++k)         /* the dead go in any case */
            if (!TRACE_AT(k)->live) { number[k] |= GOES; free += start[k + 1u] - start[k]; ++numbers; }
        for (unsigned k = 0; k < n_traces && (free < BATCH || free < want || numbers < BATCH / 32u); ++k) {
            const uint32_t w = start[k + 1u] - start[k];
            if (!(number[k] & GOES) && density(HEATS[number[k]], w) < d) { number[k] |= GOES; free += w; ++numbers; }
        }
        compact();
    }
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
    return ((!KNOWS_FULL || n_traces < MAX_TRACES) && start[n_traces] + 2u * JIT16_MAX <= arena_size / 4u) ||
           (rec.jumps >= JIT16_PAYS * 128u / JIT16_LONG && (!KNOWS_FULL || rec.jumps >= least_jumps));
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
    needs(0);
}

/* A part of what is free for a table: of the first that has so much. The
 * last one is what was lent, and has room for all of them (JIT32_BIG). */
typedef struct { uint8_t *at; uint32_t left; } span_t;
enum { SMALL, REST, LENT, SPANS };
static void *part(span_t *s, uint32_t bytes)
{
    bytes = (bytes + 3u) & ~3u;
    while (s->left < bytes) ++s;
    s->at += bytes;
    s->left -= bytes;
    return s->at - bytes;
}
#define LEAST_BANK 2048u
static void add_bank(uint8_t *where, uint32_t size)
{
    if (size > ROOM - arena_size) size = ROOM - arena_size;
    size &= ~3u;
    if (n_banks && (size < LEAST_BANK || n_banks == BANKS)) return;
    const uint32_t from = arena_size / 4u;
    arena_size += size;
    bank[n_banks++] = (struct bank){ (uint32_t)(uintptr_t)where - 4u * from, from, arena_size / 4u, from };
}
/* The first bank is there; much room (lent display memory): with larger
 * tables, in what the small ones have otherwise and in home, and what is left
 * of that is a bank, too. */
static uint8_t *banks_at;
static uint32_t banks_size, near_room;   /* what use_room() had last; bytes that memory of the guest has at the end of home */
static uint8_t *near_at;
static uint32_t near_most;              /* pages: so many could be there */
static void use_room(uint8_t *where, uint32_t size)
{
    banks_at = where;
    banks_size = size;
    near_at = NULL;
    near_most = 0;
    span_t span[SPANS] = { [LENT] = { where, size } };
    if (where != home && size >= JIT32_BIG) {
        span[SMALL] = (span_t){ (uint8_t *)jit16_tables.slot, sizeof(jit16_tables.slot) };
        span[REST] = (span_t){ home, home_size };
        const uint32_t slots = BIG_SLOTS(size);
        max_traces = BIG_TRACES(size);
        jit16_slot_t *const slot = (jit16_slot_t *)(void *)((uint8_t *)part(span + REST, N_COUNTS +
                                    (slots + JIT16_PROBES - 1u) * sizeof(jit16_slot_t)) + N_COUNTS);
        PLACE = (struct jit_place){ part(span + SMALL, max_traces * 2u), slot, slots - 1u };
        start = part(span + SMALL, (max_traces + 1u) * 2u);
        number = part(span + REST, max_traces * 2u);
    } else {
        max_traces = JIT16_TRACES;
        PLACE = (struct jit_place){ jit16_tables.heat, jit16_tables.slot, (1u << JIT16_BITS) - 1u };
        start = jit16_start;
        number = jit16_number;
    }
    n_traces = n_banks = 0;
    arena_size = 0;
    add_bank(span[LENT].at, span[LENT].left);
    if (where != home) {
        span_t *const s = span + REST;
        uint8_t *const at = (uint8_t *)(((uintptr_t)s->at + s->left - near_room) & ~(uintptr_t)4095u);
        const uintptr_t last = ((uintptr_t)s->at + s->left) & ~(uintptr_t)4095u;
        near_most = last > (uintptr_t)s->at ? (last - (uintptr_t)s->at) >> 12 : 0u;
        if (near_room && near_room >> 12 <= near_most) {
            near_at = at;
            add_bank(s->at, (uint32_t)(at - s->at));
            add_bank(at + near_room, (uint32_t)(s->at + s->left - (at + near_room)));
        } else add_bank(s->at, s->left);
    } else add_bank(span[REST].at, span[REST].left);
#if defined(XLAT_HOST_TEST)
    for (const struct bank *b = bank; b != bank + n_banks; ++b) {       /* nothing but what is theirs */
        const uintptr_t at = b->host + 4u * b->from, end = b->host + 4u * b->to;
        if (!(at >= (uintptr_t)where && end <= (uintptr_t)where + size) && !(at >= (uintptr_t)home && end <= (uintptr_t)home + home_size)) abort();
    }
#endif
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
    needs(least_jumps / 2u);
    for (unsigned k = 0; k < MAX_TRACES; ++k)
        if (HEATS[k] != FREE) HEATS[k] >>= 1;
}
