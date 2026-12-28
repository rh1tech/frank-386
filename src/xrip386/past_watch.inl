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
#define PAST_TIME_ANEW 500000u      /* if some pages are past the cache already, */
#endif
#define PAST_ROUNDS 4u              /* and so many of them at least */
#define PAST_AT_ONCE 4u             /* and so many pages in each of them: all of the others are fast */
#define PAST_SPOILT -4000           /* the sum of the looks when they are no good any more */
#define PAST_AGAIN 2u               /* looks until a new choice; twice as many until the next one */
#define PAST_AGAIN_MAX 64u
#define PAST_BAD -1500              /* the sum of a page that is out */
#define PAST_WATCHES 32u
#define PAST_ACCESSES 32u           /* to a page in a round, if they save nothing; */
#define PAST_MOST 600u              /* else (each takes some 1000 clocks); */
#define PAST_MOST_LOOK 64u          /* in a look */
#define PAST_RATE 8000              /* (more than that is chance) */

/* That of page k is at k & 31. (In the arena behind the code of fast32p) */
struct past_watch { uint32_t word, end; int32_t saved; uint16_t page, n, line[4], at; };       /* page: of offsets; 0: none */
static struct past_watch f32p_watches[PAST_WATCHES] F32_PAGED_DATA;

static uint8_t f32p_watching;       /* pages, in this round */
static uint16_t f32p_rounds;        /* since the last choice */
static uint8_t f32p_looks, f32p_again = PAST_AGAIN;
static bool f32p_choosing, f32p_anew;       /* f32p_anew: with pages past the cache */
static uint8_t f32p_next[PAST_WATCHES] F32_PAGED_DATA;
static uint32_t f32p_round;         /* PAST_CLOCK() then; and what the timing itself took is added */
#define PAST_PATH 300u              /* clocks from a trace to f32p_sample() and back */
static uint32_t f32p_past_since, f32p_past_wait = PAST_WAIT, f32p_rest = PAST_WAIT;
static int32_t f32p_balance;        /* of the pages that are past the cache */
static uint16_t f32p_barred[4];     /* 16 KB of memory that somebody uses by its usual addresses (a DMA buffer) */
static uint8_t f32p_bars;
static uint8_t f32p_returning;      /* so many of past_range[] were past the cache */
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

/* Is it past the cache? */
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
    if (f32p_by_alias(w->word, k)) f32p_balance += rate;
    if (score) {
        struct jit32_score *const s = &score[physical >> 12];
        const int32_t sum = s->sum + rate;
        s->sum = (int16_t)(sum > 32000 ? 32000 : sum < -32000 ? -32000 : sum);
        s->n++;
    }
}
static void f32p_round_ends(void)
{
    for (struct past_watch *w = f32p_watches; w != f32p_watches + PAST_WATCHES; ++w)
        if (w->page) f32p_watch_ends(w);
}
/* The next page of the table for each place, if it is of interest. (Not one
 * after the other: neighbours are used at the same time, and chance would
 * have them all.) Many accesses that are hits: no more of those. */
static __attribute__((noinline)) void f32p_round_begins(void)
{
    const struct jit32_score *const score = jit32_scores();
    const bool look = past_count && !f32p_anew;
    PAST_CLOCK_RUNS();
    for (uint32_t i = 0; i < PAST_WATCHES && (!look || f32p_watching < PAST_AT_ONCE); ++i) {
        const uint32_t place = (i + PAST_AT_ONCE * f32p_rounds) % PAST_WATCHES;
        for (uint32_t n = 0; n < F32P_PAGES / PAST_WATCHES; ++n) {
            const uint32_t k = (((uint32_t)f32p_next[place]++ + 27u * place) * PAST_WATCHES + place) & (F32P_PAGES - 1u);
            const uint32_t word = f32p_pages[k], at = word + (k << 12) - (uint32_t)(uintptr_t)fast_memory;
            if (word >= F32P_BAD || (look ? !f32p_by_alias(word, k) : !score || score[at >> 12 & 0xFFFu].sum <= PAST_BAD)) continue;
            f32p_watches[place] = (struct past_watch){ .word = word, .page = (uint16_t)k, .line = { 0xFFFFu, 0xFFFFu, 0xFFFFu, 0xFFFFu } };
            f32p_pages[k] = F32P_BY_C;
            f32p_watching++;
            break;
        }
    }
    if (f32p_rounds < 0xFFFFu) f32p_rounds++;
    f32p_round = PAST_CLOCK();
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
        t = there && !row ? 1u : store ? (row ? 15u * size / 2u : 60u) * clock : 17u * clock;
        if (!there) w->line[w->at++ & 3u] = (uint16_t)line;
    } else {
        t = t > 12u ? t - 12u : 0u;             /* less those that a hit takes */
        if (t > 100u * clock) t = 100u * clock; /* (an interrupt) */
    }
    w->saved += (int32_t)t - (int32_t)past;
    w->end = offset + size;
    f32p_round += PAST_CLOCK() - before + PAST_PATH;
    if (++w->n >= PAST_ACCESSES && (w->saved <= 0 || w->n >= (by_alias ? PAST_MOST_LOOK : PAST_MOST))) f32p_watch_ends(w);
    return true;
}
bool F32_LENT(f32p_sampled)(uint32_t offset, uint32_t *value, uint32_t size, bool store)
{
    struct past_watch *const w = f32p_watch(offset);
    return w && (offset & 0xFFFu) + size <= 0x1000u && AWAY(f32p_sample)(w, offset, value, size, store);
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
/* The runs of pages with the best sums. How many. */
static unsigned f32p_choose(const struct jit32_score *score, uint32_t (*range)[2])
{
    uint32_t known[F32P_PAGES / 32u];
    const uint32_t pages = f32p_usual(known);
    unsigned n = 0;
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
        /* And those next to it that are not bad */
        while (score[lo - 1u].sum > 0 && score[lo - 1u].n >= PAST_SAMPLES && !(known[(lo - 1u) >> 5] >> ((lo - 1u) & 31u) & 1u)) lo--;
        while (hi < pages && score[hi].sum > 0 && score[hi].n >= PAST_SAMPLES && !(known[hi >> 5] >> (hi & 31u) & 1u)) hi++;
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
    for (unsigned k = 0; k < f32p_returning; ++k) {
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
    f32p_returning = (uint8_t)n;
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
        if (past_count && f32p_looks >= f32p_again) {       /* a new choice */
            if (f32p_again < PAST_AGAIN_MAX) f32p_again *= 2u;
            f32p_past_wait = PAST_WAIT;
            f32p_anew = true;
        }
        if (!past_count || f32p_anew)           /* what it was before is worth half as much */
            for (uint32_t k = 0; k < F32P_PAGES; ++k) score[k] = (struct jit32_score){ (int16_t)(score[k].sum / 2), score[k].n / 2u };
        f32p_choosing = true;
        f32p_past_since = now;
        f32p_rounds = 0;
        return;
    }
    if (past_count && !f32p_anew ? f32p_rounds < PAST_LOOKS :
        f32p_rounds < PAST_ROUNDS || now - f32p_past_since < (f32p_anew ? PAST_TIME_ANEW : PAST_TIME)) return;
    const bool look = past_count && !f32p_anew;
    f32p_choosing = f32p_anew = false;
    f32p_past_since = now;
    f32p_rest = PAST_LOOK;
    if (look) {
        if (f32p_balance > PAST_SPOILT) {
            f32p_looks++;
            f32p_balance /= 2;
            if (f32p_looks < 2u) f32p_rest = PAST_LOOK / 2u;
        } else {
            past_end();
            past_stats.spoilt++;
            f32p_again = PAST_AGAIN;
            f32p_rest = PAST_FILL;
        }
        return;
    }
    uint32_t range[PAST_RANGES][2];
    const unsigned n = f32p_choose(score, range);
    bool same = n && n == past_count;
    for (unsigned k = 0; k < n; ++k) same = same && range[k][0] == past_range[k].lo && range[k][1] == past_range[k].hi;
    if (!same) {
        past_end();
        for (unsigned k = 0; k < n; ++k) { past_range[k].lo = range[k][0]; past_range[k].hi = range[k][1]; }
    }
    if (same || past_begin(n)) {
        f32p_looks = 0;
        f32p_balance = 0;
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
