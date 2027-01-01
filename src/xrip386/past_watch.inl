/*
 * Which pages of guest memory go past the cache (past_pages.inl).
 *
 * A round: some pages of fast32p's table lose their words for a while, and C
 * does the accesses there. Each is timed, and compared with what it would
 * take past the cache. What that saves, by the time it took, is the score of
 * the page (65536: all of the time). After some hundred rounds the runs of
 * pages with the best sums are taken.
 *
 * Those are looked at, too: whether they are still mostly written to. And
 * after some of these looks the choice is made anew: a program may have been
 * at its menu. Meanwhile they stay where they are.
 *
 * When somebody uses their usual addresses, all of them are open at once. They
 * go past the cache again soon, without a choice (f32p_returns()): that takes
 * a few ms, and Quake without them is slower by a tenth.
 */
#pragma once
#include "hardware/structs/timer.h"
#ifndef PAST_CLOCK
#include "hardware/structs/qmi.h"
#define PAST_CLOCK() (*(volatile uint32_t *)0xE0001004u)        /* DWT_CYCCNT */
#define PAST_CLOCK_RUNS() ((void)(*(volatile uint32_t *)0xE000EDFCu |= 1u << 24, *(volatile uint32_t *)0xE0001000u |= 1u))
#define PAST_DIVIDER() (qmi_hw->m[1].timing & 0xFFu)            /* clocks for one of the PSRAM's */
#define PAST_DONE() __asm volatile("dsb" ::: "memory")
#endif
#ifndef PAST_LEAST
#define PAST_LEAST 4u               /* pages of a run, */
#define PAST_WORTH 256              /* and its sum, less */
#define PAST_PAGE 16                /* that for each of them */
#define PAST_GAP 200                /* or that, if little is known of it: */
#define PAST_SAMPLES 8u             /* it was timed less often (while a program loads, each page looks good once) */
#define PAST_ROUND 1500000u         /* clocks */
#define PAST_FILL 200000u           /* us for the table to get its words, */
#define PAST_WAIT 1000000u          /* and until the next rounds, if there was nothing, */
#define PAST_WAIT_MAX 64000000u     /* twice that each time; */
#define PAST_BACK 20000u            /* until those return that somebody touched; twice that each time they were */
#define PAST_SHORT 250000u          /* there for less than this, and then what is touched again does not return */
#define PAST_AGO 4000000u           /* (another program did that, or the last one was at its end) */
#define PAST_LOOK 4000000u          /* between two looks; a quarter of that before the first one, half before the second */
#define PAST_LOOKS 24u              /* rounds of a look, */
#define PAST_TIME 1500000u          /* for the rounds, */
#define PAST_TIME_ANEW 900000u      /* if some pages are past the cache already, */
#endif
#define PAST_ROUNDS 4u              /* and so many of them at least */
#define PAST_AT_ONCE 4u             /* and so many pages in each of them: all of the others are fast */
#define PAST_SPOILT -4000           /* the sum of the looks when they are no good any more */
#define PAST_AGAIN 2u               /* looks until a new choice; twice as many until the next one */
#ifndef PAST_AGAIN_MAX
#define PAST_AGAIN_MAX 16u
#endif
#ifndef PAST_EDGE
#define PAST_EDGE 4u                /* pages at each end of a run that would do, too */
#endif
#ifndef PAST_NEW_CODE
#define PAST_NEW_CODE 100u          /* traces between two looks */
#endif
#ifndef PAST_LOST
#define PAST_LOST 20                /* clocks of the PSRAM: a line that comes for a store puts another one out, which is missed later (one for a load is of use itself) */
#endif
#ifndef NEAR_PRICE              /* the run in SRAM (the same unit): */
#define NEAR_PRICE 80               /* what a page of traces is worth (the rates here are about half of what it brings), */
#define NEAR_FREE 20                /* if they do not need it, */
#define NEAR_BY_C 100               /* clocks: an access to the page at its end, or to the one before it (f32p_edge()) */
#define NEAR_WORTH 700              /* and what the run must bring beyond that */
#endif
#define NEAR_LEAST 4u               /* its pages */
#define NEAR_LOOKED 600u            /* so long a look sees its pages at least: 10 ms */
#define NEAR_TIME 300u             /* each was watched for so long: 25 ms */
#define NEAR_MOST 16u
#define PAST_BAD -1500              /* the sum of a page that is out */
#define PAST_WATCHES 32u
#define PAST_ACCESSES 32u           /* to a page in a round, if they save nothing; */
#define PAST_MOST 384u              /* else (each takes some 1000 clocks); */
#define PAST_MOST_LOOK 64u          /* in a look */
#define PAST_RATE 8000              /* (more than that is chance) */

/* That of page k is at k & 31. (In the arena behind the code of fast32p) */
struct past_watch { uint32_t word, end; int32_t saved, waits, costs; uint16_t page, n, line[4], at, near; };       /* page: of offsets; 0: none */
static struct past_watch f32p_watches[PAST_WATCHES] F32_PAGED_DATA;

static uint8_t f32p_watching;       /* pages, in this round */
static uint16_t f32p_rounds;        /* since the last choice */
static uint8_t f32p_looks, f32p_again = PAST_AGAIN;
static bool f32p_choosing, f32p_anew;       /* f32p_anew: with pages past the cache */
static uint8_t f32p_next[PAST_WATCHES] F32_PAGED_DATA;
static uint32_t f32p_round;         /* PAST_CLOCK() then; and what the timing itself took is added */
#define PAST_PATH 300u              /* clocks from a trace to f32p_sample() and back */
static uint32_t f32p_choice_at;
static unsigned long f32p_choice_from, f32p_from_there;   /* instructions, at the beginning of the round */
#define NEAR_CLOCKS(n) ((uint32_t)(n) * 21u >> 14)      /* the time they take otherwise, in 8192 clocks: some 10 each */
static uint32_t f32p_past_since, f32p_past_wait = PAST_WAIT, f32p_rest = PAST_WAIT;
static int32_t f32p_balance;        /* of the pages that are past the cache */
static uint16_t f32p_barred[4];     /* 16 KB of memory that somebody uses by its usual addresses (a DMA buffer) */
static uint8_t f32p_bars;
static uint8_t f32p_returning;      /* so many of past_range[] were past the cache; and NEAR_TOO */
#define NEAR_TOO 0x80u
static uint32_t f32p_back = PAST_BACK;
static void f32p_bar(uint32_t physical) { if (physical >> 12 < F32P_PAGES) f32p_barred[f32p_bars++ & 3u] = (uint16_t)(physical >> 14); }

static inline __attribute__((always_inline)) struct past_watch *f32p_watch(uint32_t offset)
{
    struct past_watch *const w = &f32p_watches[offset >> 12 & (PAST_WATCHES - 1u)];
    return w->page == offset >> 12 && w->page ? w : NULL;
}
bool f32p_watched(uint32_t offset) { return f32p_watch(offset) != NULL; }
static void f32p_no_watches(void)       /* the arena was something else's meanwhile */
{
    memset(f32p_watches, 0, sizeof(f32p_watches));
    memset(f32p_next, 0, sizeof(f32p_next));
    f32p_watching = 0;
}

/* Is it past the cache, or in SRAM? */
static inline bool f32p_by_alias(uint32_t word, uint32_t k) { return word + (k << 12) - (uint32_t)(uintptr_t)fast_memory >= PAST_ALIAS; }
/* A page has its word again. */
static __attribute__((noinline)) void f32p_watch_ends(struct past_watch *w)
{
    const uint32_t k = w->page, physical = PHYSICAL(w->word + (k << 12)), since = PAST_CLOCK() - f32p_round;
    const uint32_t time = since < 0x80000000u ? since : 0u;
    struct jit32_score *const score = jit32_scores();
    if (f32p_pages[k] == F32P_BY_C) f32p_pages[k] = w->word;
    w->page = 0;
    f32p_watching--;
    past_stats.timed += w->n;
    int32_t rate = w->saved * 512 / (int32_t)((time >> 7) + 8u);
    if (rate > PAST_RATE) rate = PAST_RATE;
    if (rate < -PAST_RATE) rate = -PAST_RATE;
    if (f32p_by_alias(w->word, k) && !IS_NEAR(w->word + (k << 12))) f32p_balance += rate;
    if (score) {
        struct jit32_score *const s = &score[physical >> 12];
        const int32_t sum = s->sum + rate;
        s->sum = (int16_t)(sum > 32000 ? 32000 : sum < -32000 ? -32000 : sum);
        w->near = (uint16_t)((physical >> 12) + 1u);
        s->n++;
    }
}
static int32_t near_worth;          /* what the run in SRAM would wait, when it was chosen; */
static uint32_t near_looked[2];     /* and what its pages do in the looks since then: as score's waits and time */
/* What the pages of this round waited, the cheaper way: SRAM would have none
 * of that. By the instructions meanwhile, as the watching itself makes all
 * else slower, and not by rounds: a screen is written at once and then not
 * for long. */
static void near_counts(void)
{
    struct jit32_score *const score = jit32_scores();
    const uint32_t time = NEAR_CLOCKS(retired - f32p_from_there);
    for (struct past_watch *w = f32p_watches; w != f32p_watches + PAST_WATCHES; ++w) {
        if (!w->near) continue;
        const uint32_t waits = ((uint32_t)(w->costs < w->waits ? w->costs : w->waits) + 512u) >> 10;
        if (near_on && !f32p_anew && time < 4096u && (w->near - 1u) - (near_run.lo >> 12) < (near_run.hi - near_run.lo) >> 12) {
            near_looked[0] += waits;
            near_looked[1] += time;
        } else if (score && time < 4096u) {
            struct jit32_score *const s = &score[w->near - 1u];
            if (s->time >= 0x8000u || s->waits >= 0x8000u || s->uses >= 0x8000u) { s->time /= 2u; s->waits /= 2u; s->uses /= 2u; }
            s->waits += (uint16_t)waits;
            s->uses += w->n;
            s->time += (uint16_t)time;
        }
        w->near = 0;
    }
}
static void f32p_round_ends(void)
{
    for (struct past_watch *w = f32p_watches; w != f32p_watches + PAST_WATCHES; ++w)
        if (w->page) f32p_watch_ends(w);
    near_counts();
}
/* The next page of the table for each place, if it is of interest. (Not one
 * after the other: neighbours are used at the same time, and chance would
 * have them all.) Many accesses that are hits: no more of those. */
static __attribute__((noinline)) void f32p_round_begins(void)
{
    const struct jit32_score *const score = jit32_scores();
    const bool look = (past_count || near_on) && !f32p_anew;
    const uint32_t most = look ? PAST_AT_ONCE : PAST_WATCHES;
    PAST_CLOCK_RUNS();
    near_counts();                          /* (all of the last ones had enough) */
    for (uint32_t i = 0; i < PAST_WATCHES && f32p_watching < most; ++i) {
        const uint32_t place = (i + most * f32p_rounds) % PAST_WATCHES;
        for (uint32_t n = 0; n < F32P_PAGES / PAST_WATCHES; ++n) {
            const uint32_t k = (((uint32_t)f32p_next[place]++ + 27u * place) * PAST_WATCHES + place) & (F32P_PAGES - 1u);
            const uint32_t word = f32p_pages[k];
            if (word >= F32P_BAD || (look ? !f32p_by_alias(word, k) : !score || (score[PHYSICAL(word + (k << 12)) >> 12].sum <= PAST_BAD && score[PHYSICAL(word + (k << 12)) >> 12].waits < 16u))) continue;
            f32p_watches[place] = (struct past_watch){ .word = word, .page = (uint16_t)k, .line = { 0xFFFFu, 0xFFFFu, 0xFFFFu, 0xFFFFu } };
            f32p_pages[k] = F32P_BY_C;
            f32p_watching++;
            break;
        }
    }
    if (f32p_rounds < 0xFFFFu) f32p_rounds++;
    f32p_round = PAST_CLOCK();
    f32p_from_there = retired;
}

static uint32_t F32_PAGED(f32p_timed)(uint8_t *host, uint32_t *value, uint32_t size, bool store)
{
    const uint32_t v = *value;
    uint32_t from, to, got = 0;
    PAST_DONE();
    from = PAST_CLOCK();
    if (store) {
        if (size == 4u) *(volatile uint32_t *)(void *)host = v;
        else if (size == 2u) *(volatile uint16_t *)(void *)host = (uint16_t)v;
        else *host = (uint8_t)v;
        PAST_DONE();
        to = PAST_CLOCK();
        return to - from;
    }
    got = size == 4u ? *(volatile uint32_t *)(void *)host : size == 2u ? *(volatile uint16_t *)(void *)host : *(volatile uint8_t *)host;
    PAST_DONE();
    to = PAST_CLOCK();
    *value = got;
    return to - from;
}
/* An access to a page that is watched; false: it is not. */
static bool F32_PAGED(f32p_sample)(struct past_watch *w, uint32_t offset, uint32_t *value, uint32_t size, bool store)
{
    const uint32_t clock = PAST_DIVIDER(), line = offset >> 3, before = PAST_CLOCK();
    const bool row = store && offset == w->end, by_alias = f32p_by_alias(w->word, w->page);
    uint32_t t = f32p_timed((uint8_t *)(uintptr_t)(w->word + offset), value, size, store);
    const uint32_t past = store ? (row ? 2u * size : 10u + 2u * size) * clock : (18u + 2u * size) * clock;
    if (by_alias) {                             /* this is past the cache: what would it be otherwise? */
        bool there = false;
        for (unsigned n = 0; n < 4u; ++n) there |= w->line[n] == (uint16_t)line;
        t = there && !row ? 1u : store ? (row ? (15u + PAST_LOST) * size / 2u : 60u) * clock : 17u * clock;
        if (store && !there && !row) t += PAST_LOST * clock;
        if (!there) w->line[w->at++ & 3u] = (uint16_t)line;
    } else {
        t = t > 12u ? t - 12u : 0u;             /* less those that a hit takes */
        if (t > 100u * clock) t = 100u * clock; /* (an interrupt) */
        if (store && t > 10u * clock) t += PAST_LOST * clock;
    }
    w->saved += (int32_t)t - (int32_t)past;
    w->waits += (int32_t)t;
    /* (a trace has other instructions between two stores in a row: bytes go
     * each for itself, words of 4 are mostly soon enough) */
    w->costs += (int32_t)((store ? row && size == 4u ? 11u : 14u + 2u * size : 18u + 2u * size) * clock);
    w->end = offset + size;
    f32p_round += PAST_CLOCK() - before + PAST_PATH;
    if (++w->n >= PAST_ACCESSES && ((w->saved <= 0 && w->waits < 20 * (int32_t)w->n) || w->n >= (by_alias && !f32p_anew && !IS_NEAR(w->word + (w->page << 12)) ? PAST_MOST_LOOK : PAST_MOST))) f32p_watch_ends(w);
    return true;
}
bool F32_LENT(f32p_sampled)(uint32_t offset, uint32_t *value, uint32_t size, bool store)
{
    struct past_watch *const w = f32p_watch(offset);
    return w && (offset & 0xFFFu) + size <= 0x1000u && AWAY(f32p_sample)(w, offset, value, size, store);
}

/* A block to or from a page that is watched: nobody times that, but what it
 * takes is known: words in a row. */
static void F32_PAGED(f32p_noted)(uint32_t offset, uint32_t bytes, bool store)
{
    struct past_watch *const w = f32p_watch(offset);
    if (!w) return;
    const uint32_t clock = PAST_DIVIDER(), words = (bytes + 3u) / 4u;
    const uint32_t t = (store ? (15u + PAST_LOST) * 2u * words : 10u * words + 10u) * clock;
    const uint32_t past = (store ? 8u * words + 10u : 11u * words + 15u) * clock;
    w->saved += (int32_t)t - (int32_t)past;
    w->waits += (int32_t)t;
    w->costs += (int32_t)past;
    w->end = offset + bytes;
    if (++w->n >= PAST_MOST) f32p_watch_ends(w);
}

/* The pages that have to keep their usual addresses, a bit for each. How many there are of all. */
static uint32_t f32p_usual(uint32_t *known)
{
    const uint32_t pages = (HMA_START + extended_size) >> 12 < F32P_PAGES ? (HMA_START + extended_size) >> 12 : F32P_PAGES;
    memset(known, 0, F32P_PAGES / 8u);
    jit32_known(known);                         /* those have their addresses in traces */
    for (unsigned k = 0; k < 4u; ++k) known[f32p_barred[k] >> 3] |= 15u << 4u * (f32p_barred[k] & 7u);
    for (uint32_t p = 1; p < pages; ++p)
        if ((p >= 0xA0u && p < 0x100u) || jit32_has_code(p << 12, 0x1000u)) known[p >> 5] |= 1u << (p & 31u);
    return pages;
}
/* An end of a run where both of its neighbours are in use at once: its piece
 * has one address and then the other, and each time all of it leaves the cache
 * (14000 clocks). Such an end has to be elsewhere: the pages behind it go with
 * the run, whatever their own sums are. */
#ifndef PAST_FLIPS
#define PAST_FLIPS 40u              /* so many a second are too many */
#endif
#define PAST_GLUES 32u
static uint16_t f32p_glue[PAST_GLUES];      /* those pages (physical), 0: none */
static uint8_t f32p_glues;
static uint32_t f32p_flips_since;
static bool f32p_glued(uint32_t page)
{
    for (unsigned k = 0; k < PAST_GLUES; ++k) if (f32p_glue[k] == page) return page != 0;
    return false;
}
static void f32p_flips_begin(void)
{
    for (unsigned k = 0; k < 3u * PAST_RANGES; ++k) pm32_mpu_flips_at[k] = 0;
    f32p_flips_since = timer_hw->timerawl;
}
static void near_marks(uint32_t *known)     /* no other range has these pages, or is at them */
{
    if (near_run.hi)
        for (uint32_t p = (near_run.lo >> 12) - 1u, end = near_run.hi >> 12; p <= end && p < F32P_PAGES; ++p) known[p >> 5] |= 1u << (p & 31u);
}
/* The run that waits most, less what its room is worth: true, near_run is another one. */
static __attribute__((noinline)) bool near_choose(const struct jit32_score *score)
{
    uint32_t known[F32P_PAGES / 32u], lo = 0, hi = 0;
    const uint32_t pages = f32p_usual(known);
    int32_t best = 0, now = 0;
    const int32_t price = jit32_roomy(NEAR_MOST * 4096u) ? NEAR_FREE : NEAR_PRICE;
#define NEAR_VALUE(p) ((int32_t)(score[p].time >= NEAR_TIME ? score[p].waits * 8192u / score[p].time : 0u) - price)
#define NEAR_EDGE(p) (int32_t)(score[p].uses * NEAR_BY_C * 8u / (score[p].time + 1u))
    const uint32_t most = jit32_near_most() < NEAR_MOST ? jit32_near_most() : NEAR_MOST;
    if (most < NEAR_LEAST) return false;
    if (f32p_was_busy) return false;            /* (a trace is on the stack) */
    for (uint32_t p = 1; p < pages; ++p) {
        int32_t sum = -NEAR_EDGE(p - 1u);
        for (uint32_t q = p; q < p + most && q < pages && !(known[q >> 5] >> (q & 31u) & 1u); ++q) {
            sum += NEAR_VALUE(q);
            if (sum > best && q + 1u - p >= NEAR_LEAST && sum - NEAR_EDGE(q) > best) { best = sum - NEAR_EDGE(q); lo = p; hi = q + 1u; }
        }
    }
    for (uint32_t p = near_run.lo >> 12; p < near_run.hi >> 12; ++p) {
        if (known[p >> 5] >> (p & 31u) & 1u) { now = 0; break; }
        now += NEAR_VALUE(p);
        if (p + 1u == near_run.hi >> 12) now -= NEAR_EDGE((near_run.lo >> 12) - 1u) + NEAR_EDGE(p);
    }
    near_past[near_pasts++ % NEAR_PASTS] = (struct near_past){ timer_hw->timerawl >> 10, (uint16_t)lo, (uint16_t)hi, best, now, (uint16_t)((timer_hw->timerawl - f32p_choice_at) >> 10), (uint16_t)jit32_stats.traces };
    if (now > 0 && best < now + now / 2 + NEAR_WORTH / 2) return false;       /* (a change costs all traces) */
    if (best < NEAR_WORTH) lo = hi = 0;
    if (!hi && !near_run.hi) return false;
    past_end();
    uint8_t *const at = jit32_near(hi - lo);
    if (!at) return true;
    near_run.lo = lo << 12;
    near_run.hi = hi << 12;
    near_worth = best + (int32_t)(hi - lo) * price;
    near_looked[0] = near_looked[1] = 0;
    near_run.by = (uint32_t)(uintptr_t)at - (uint32_t)(uintptr_t)fast_memory - near_run.lo;
    return true;
}
/* Two more pages for each such end, if they may. True: past_range[] is another one now, and all have their usual addresses. */
static __attribute__((noinline)) bool f32p_unflip(void)
{
    uint32_t usual[F32P_PAGES / 32u], range[PAST_RANGES][2];
    const uint32_t most = (timer_hw->timerawl - f32p_flips_since) / 1000u * PAST_FLIPS / 1000u + 8u, pages = f32p_usual(usual);
    const unsigned n = past_count;
    bool other = false;
    near_marks(usual);
    for (unsigned k = 0; k < n; ++k) {
        range[k][0] = past_range[k].lo >> 12;
        range[k][1] = past_range[k].hi >> 12;
    }
    for (unsigned k = 0; k < n; ++k)
        for (unsigned end = 0; end < 2u; ++end)
            for (unsigned i = 0; i < 2u && pm32_mpu_flips_at[3u * k + 1u + end] > most; ++i) {
                const uint32_t p = end ? range[k][1] : range[k][0] - 1u;
                bool may = p > 1u && p + 1u < pages && !(usual[p >> 5] >> (p & 31u) & 1u);
                for (unsigned m = 0; m < n; ++m)        /* (a page has to stay between two of them, and each has a piece there) */
                    if (m != k && p + 2u >= range[m][0] && p <= range[m][1] + 1u) may = false;
                if (!may) break;
                f32p_glue[f32p_glues++ % PAST_GLUES] = (uint16_t)p;
                if (end) range[k][1] = p + 1u;
                else range[k][0] = p;
                other = true;
            }
    if (!other) return false;
    past_end();
    for (unsigned k = 0; k < n; ++k) { past_range[k].lo = range[k][0] << 12; past_range[k].hi = range[k][1] << 12; }
    return true;
}
/* The runs of pages with the best sums. How many. */
static unsigned f32p_choose(const struct jit32_score *score, uint32_t (*range)[2])
{
    uint32_t known[F32P_PAGES / 32u];
    const uint32_t pages = f32p_usual(known);
    unsigned n = 0;
    near_marks(known);
    for (; n < PAST_RANGES; ++n) {
        int32_t best = PAST_WORTH, sum = 0;
        uint32_t from = 1, lo = 0, hi = 0;
        for (uint32_t p = 1; p < pages; ++p) {
            if (known[p >> 5] >> (p & 31u) & 1u) { sum = 0; from = p + 1u; continue; }
            if (sum <= 0) { sum = 0; from = p; }
            const int32_t mean = score[p].n ? score[p].sum / (int)score[p].n : 0;
            sum += score[p].n >= PAST_SAMPLES ? mean - PAST_PAGE : (mean < 0 ? mean : 0) - PAST_GAP;
            if (sum > best && p + 1u - from >= PAST_LEAST) { best = sum; lo = from; hi = p + 1u; }
        }
        if (!hi) break;
        /* (without pieces: C does what goes to the pages at its ends) */
        if (n && near_run.hi && best - NEAR_EDGE(lo - 1u) - NEAR_EDGE(hi - 1u) < PAST_WORTH) break;
        /* Even a partly used page matters at a run's edge: each crossing
         * can move the MPU hole and clean an entire page (past_fault). */
        const uint32_t least = lo > PAST_EDGE ? lo - PAST_EDGE : 0, most = hi + PAST_EDGE;      /* (not all that was used once) */
        while (lo > 1u && ((score[lo - 1u].sum > 0 && lo > least) || f32p_glued(lo - 1u)) && !(known[(lo - 1u) >> 5] >> ((lo - 1u) & 31u) & 1u)) lo--;
        while (hi < pages && ((score[hi].sum > 0 && hi < most) || f32p_glued(hi)) && !(known[hi >> 5] >> (hi & 31u) & 1u)) hi++;
        range[n][0] = lo << 12;
        range[n][1] = hi << 12;
        for (uint32_t p = lo - 1u; p <= hi && p < pages; ++p) known[p >> 5] |= 1u << (p & 31u);
    }
    return n;
}
/* What was past the cache goes there again: of each run the longest part that may. */
static __attribute__((noinline)) bool f32p_returns(void)
{
    uint32_t known[F32P_PAGES / 32u];
    unsigned n = 0;
    (void)f32p_usual(known);
    for (uint32_t p = near_run.lo >> 12; p < near_run.hi >> 12; ++p)
        if (known[p >> 5] >> (p & 31u) & 1u) { near_leaves(); break; }
    near_marks(known);
    for (unsigned k = 0; k < (f32p_returning & ~NEAR_TOO); ++k) {
        uint32_t lo = 0, hi = 0;
        for (uint32_t p = past_range[k].lo >> 12, from = p, end = past_range[k].hi >> 12; p < end; ++p) {
            if (known[p >> 5] >> (p & 31u) & 1u) from = p + 1u;
            else if (p + 1u - from > hi - lo) { lo = from; hi = p + 1u; }
        }
        if (hi - lo < PAST_LEAST) continue;
        past_range[n].lo = lo << 12;
        past_range[n++].hi = hi << 12;
    }
    f32p_returning = 0;
    return past_begin(n);
}
/* They are not past the cache any more, and nothing is wrong with them */
static void f32p_past_leaves(unsigned n)
{
    f32p_returning = (uint8_t)(n | (near_run.hi ? NEAR_TOO : 0u));
    f32p_choosing = f32p_anew = false;
    f32p_past_since = timer_hw->timerawl;
    if (past_when - past_stats.since < PAST_SHORT) {
        if (f32p_back < PAST_WAIT_MAX) f32p_back *= 2u;
    } else if (f32p_back > PAST_BACK) f32p_back /= 2u;
    f32p_rest = f32p_back;
}
/* Before fast32p looks at the page tables again; no page is watched. What
 * is past the cache may change here. */
static __attribute__((noinline)) void f32p_past_due(void)
{
    const uint32_t now = timer_hw->timerawl;
    struct jit32_score *const score = jit32_scores();
    if (!score || !(cr0 & CR0_PG)) {
        f32p_choosing = f32p_anew = false;
        f32p_past_since = now;
        return;
    }
    if (f32p_returning && f32p_returns()) {
        f32p_past_since = now;
        f32p_rest = PAST_LOOK / 4u;
        f32p_balance = 0;
        return;
    }
    if (!f32p_choosing) {
        if ((past_count || near_on) && f32p_looks >= f32p_again) {       /* a new choice */
            if (f32p_again < PAST_AGAIN_MAX) f32p_again *= 2u;
            f32p_past_wait = PAST_WAIT;
            f32p_anew = true;
        }
        if (!(past_count || near_on) || f32p_anew)          /* what it was before is worth half as much */
            for (uint32_t k = 0; k < F32P_PAGES; ++k) score[k] = (struct jit32_score){ (int16_t)(score[k].sum / 2), score[k].n / 2u, 0, 0, 0 };
        f32p_choosing = true;
        f32p_choice_from = retired;
        f32p_choice_at = now;
        f32p_past_since = now;
        f32p_rounds = 0;
        return;
    }
    if ((past_count || near_on) && !f32p_anew ? f32p_rounds < PAST_LOOKS :
        f32p_rounds < PAST_ROUNDS || now - f32p_past_since < (f32p_anew ? PAST_TIME_ANEW : PAST_TIME)) return;
    const bool look = (past_count || near_on) && !f32p_anew;
    f32p_choosing = f32p_anew = false;
    f32p_past_since = now;
    f32p_rest = PAST_LOOK;
    if (look) {
        if (f32p_balance > PAST_SPOILT) {
            f32p_looks++;
            f32p_balance /= 2;
            if (f32p_looks < 2u) f32p_rest = PAST_LOOK / 2u;
#if FAST16_JIT
            /* Much new code: the program does something else now (a game is
             * not at its menu any more), and so are its pages others. (More
             * than usual: with little room many are made again all the time) */
            static uint32_t made, usual;
            const uint32_t many = jit32_stats.traces - made;
            if (many > PAST_NEW_CODE + 2u * usual) f32p_looks = f32p_again = PAST_AGAIN;
            /* Or what is in SRAM is not of use any more (then it is not even in the table) */
            if (near_on) {
                if ((int32_t)(near_looked[0] * 8192u / (near_looked[1] > NEAR_LOOKED ? near_looked[1] : NEAR_LOOKED) * ((near_run.hi - near_run.lo) >> 12)) < near_worth / 4) {
                    f32p_looks = f32p_again = PAST_AGAIN;
                    f32p_rest = 0;
                }
                near_looked[0] /= 2u;
                near_looked[1] /= 2u;
            }
            usual = (usual + many) / 2u;
            if (usual > 300u) usual = 300u;         /* (a program that loads) */
            made = jit32_stats.traces;
#endif
            const unsigned n = past_count;
            if (f32p_unflip()) {
                if (past_begin(n)) f32p_rest = PAST_LOOK / 4u;
                f32p_looks = 0;
            }
            f32p_flips_begin();
        } else {
            past_end();
            past_stats.spoilt++;
            f32p_again = PAST_AGAIN;
            f32p_rest = PAST_FILL;
        }
        return;
    }
    uint32_t range[PAST_RANGES][2];
    const bool other = near_choose(score);
    const unsigned n = f32p_choose(score, range);
    bool same = !other && near_on == (near_run.hi != 0) && (n || near_on) && n == past_count;
    for (unsigned k = 0; k < n; ++k) same = same && range[k][0] == past_range[k].lo && range[k][1] == past_range[k].hi;
    if (!same) {
        past_end();
        for (unsigned k = 0; k < n; ++k) { past_range[k].lo = range[k][0]; past_range[k].hi = range[k][1]; }
    }
    if (same || past_begin(n)) {
        f32p_looks = 0;
        f32p_balance = 0;
        f32p_flips_begin();
        f32p_rest = PAST_LOOK / 4u;
    } else {
        f32p_rest = f32p_past_wait;
        if (f32p_past_wait < PAST_WAIT_MAX) f32p_past_wait *= 2u;
    }
}
/* Somebody used the usual addresses. */
static __attribute__((noinline)) void f32p_past_touched(void)
{
    past_settle();
    if (past_when - past_stats.since < PAST_SHORT)
        for (uint32_t n = past_stats.touched, k = n < PAST_NOTES ? n : PAST_NOTES; k > 1u; --k)     /* the others before it */
            if (PHYSICAL(past_stats.note[(n - k) % PAST_NOTES].host) >> 14 == past_where >> 14) { f32p_bar(past_where); break; }
    f32p_past_leaves(timer_hw->timerawl - past_when < PAST_AGO ? past_made : 0u);
}
