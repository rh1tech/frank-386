/*
 * Pages of guest memory that the CPU uses past the XIP cache, while the guest
 * runs with paging: what a program mostly writes to, and what is seldom in
 * the cache (a screen in memory, a z-buffer). A store that misses the cache
 * reads its line and mostly writes another one back, some 240 clocks; past
 * the cache it is 30 to 70, and no line of other memory goes for it.
 *
 * direct_frame() has the other address of such a page (PAST_ALIAS), and with
 * it the TLB of XRIP and the table of fast32p: a trace runs as before. No
 * line of these pages may be in the cache then, so nobody may use their usual
 * addresses. The MPU sees to that (pm32_mpu_shut()): whoever does it, DOS, a
 * device, real mode, comes to past_fault() before the access, and all pages
 * have their usual addresses again, without anything to write back.
 *
 * An access can cross the end of a page, and so go with the address of the
 * one to the other: a trace that looked at a page goes on by that word for
 * nearly 4 KB, a page behind it (PAGE_REACH in fast32_jit.c). PAST_PIECE bytes
 * at both ends of a run have two addresses for that, one of them closed, and
 * past_fault() changes which. (Else what crosses would have to go another way,
 * and with it each access to those pages.) With less than a page, the trace
 * would come to the closed part behind the piece at the beginning of a run,
 * and at its end to memory that is in the cache, but past that.
 * Which pages: past_watch.inl.
 */
#pragma once
#include "hardware/structs/timer.h"
/* pm32_mpu.c: nobody can use these n ranges of host addresses; an access there
 * calls past_fault() */
bool pm32_mpu_shut(const uint32_t (*range)[2], unsigned n);
void pm32_mpu_open(void);
void pm32_mpu_move(unsigned hole, uint32_t lo, uint32_t hi);

#ifndef PAST_FRAME      /* what the exception saved on the stack: r0 to r3, r12, lr, pc */
extern const uint32_t *pm32_mpu_frame;
#define PAST_FRAME(n) pm32_mpu_frame[n]
#endif
#ifndef PAST_ALIAS      /* (a test has its own) */
#define PAST_ALIAS 0x04000000u          /* XIP_NOCACHE_NOALLOC_BASE - XIP_BASE */
/* The cache writes a line back, and loses it (XIP_MAINTENANCE_BASE) */
#define PAST_CLEAN(host) (*(volatile uint8_t *)((host) + 0x08000003u) = 0)
#define PAST_DROP(host) (*(volatile uint8_t *)((host) + 0x08000002u) = 0)
#define PAST_BARRIER() __asm volatile("dsb" ::: "memory")
#endif
#ifndef PAST_PIECE
#define PAST_PIECE 4096u
#endif
#define PAST_RANGES 2u                  /* three holes for each */

static struct { uint32_t lo, hi; } past_range[PAST_RANGES];     /* physical addresses */
static volatile uint8_t past_count;     /* so many of them are past the cache */
static uint8_t past_made;               /* that were, when past_touched came */
static volatile bool past_touched;      /* somebody used the usual addresses: they are open */
static bool past_held;                  /* fast32p runs, and may have such an address in a register */
static uint32_t past_where, past_when;  /* what was touched */
#define PAST_NOTES 4u
static struct {
    uint32_t begun, touched, spoilt, moved, timed, pages, since, us;
    struct { uint32_t us, host, pc, lr; } note[PAST_NOTES];     /* the last touches: who was that */
} past_stats;

/* The physical address of a host's address */
#define PHYSICAL(host) (((uint32_t)(uintptr_t)(host) - (uint32_t)(uintptr_t)fast_memory) & 0xFFFFFFu)

static inline uint32_t past_by(uint32_t physical)
{
    for (unsigned k = 0; k < past_count; ++k)
        if (physical - past_range[k].lo < past_range[k].hi - past_range[k].lo) return PAST_ALIAS;
    return 0;
}
/* An access that does not leave its page. (Mostly the page tables are read.
 * What writes to memory tells of translated code, too) */
static LENT_CODE uint32_t past_read(uint32_t physical, uint32_t width)
{
    const uint8_t *at;
    if (physical < fast_size) at = fast_memory + physical;
    else if (physical - HMA_START < extended_size && extended_size - (physical - HMA_START) >= 4u) at = extended_memory + (physical - HMA_START);
    else return width == 1u ? physical_read8(physical) : width == 2u ? physical_read16(physical) : physical_read32(physical);
    at += past_by(physical);
    uint32_t value = 0;
    if (width == 4u) __builtin_memcpy(&value, at, 4u);
    else if (width == 2u) __builtin_memcpy(&value, at, 2u);
    else value = *at;
    return value;
}
static LENT_CODE void past_write(uint32_t physical, uint32_t value, uint32_t width)
{
    const uint32_t by = past_by(physical);
    if (by) {
        uint8_t *const at = fast_memory + physical + by;
        if (width == 4u) __builtin_memcpy(at, &value, 4u);
        else if (width == 2u) __builtin_memcpy(at, &value, 2u);
        else *at = (uint8_t)value;
    } else if (width == 1u) physical_write8(physical, (uint8_t)value);
    else if (width == 2u) physical_write16(physical, (uint16_t)value);
    else physical_write32(physical, value);
}

static uint32_t f32p_from;              /* fast32p.inl: 0: its table has to go */
static void past_forget(void)           /* each page has its usual address from here on */
{
    past_stats.us += timer_hw->timerawl - past_stats.since;
    past_count = 0;
    f32p_from = 0;
    flush_tlb();
}
/* pm32_mpu.c: an access to a closed address, in the exception. That to a page
 * which is past the cache, by its usual address: all are open again, and the
 * access is done once more. A trace may go on with the other address: see
 * past_settle(). Or a piece at the end of a run is wanted by its other one. */
void past_fault(uint32_t host, unsigned hole)
{
    if (hole % 3u) {
        const uint32_t physical = hole % 3u == 1u ? past_range[hole / 3u].lo : past_range[hole / 3u].hi;
        const uint32_t usual = (uint32_t)(uintptr_t)fast_memory + physical;
        const bool other = host - usual >= PAST_PIECE;
        if (other)
            for (uint32_t at = usual; at != usual + PAST_PIECE; at += 8u) { PAST_CLEAN(at); PAST_DROP(at); }
        PAST_BARRIER();
        pm32_mpu_move(hole, other ? usual : usual + PAST_ALIAS, (other ? usual : usual + PAST_ALIAS) + PAST_PIECE);
        past_stats.moved++;
        return;
    }
    pm32_mpu_open();
    past_where = PHYSICAL(host);
    past_when = timer_hw->timerawl;
    past_made = past_count;
    past_touched = true;
    const unsigned note = past_stats.touched++ % PAST_NOTES;
    past_stats.note[note].us = past_when;
    past_stats.note[note].host = host;
    past_stats.note[note].pc = PAST_FRAME(6);
    past_stats.note[note].lr = PAST_FRAME(5);
    if (!past_held) past_forget();
}

static void past_lines(unsigned n)      /* the cache loses them */
{
    const uint32_t memory = (uint32_t)(uintptr_t)fast_memory;
    PAST_BARRIER();
    for (unsigned k = 0; k < n; ++k)
        for (uint32_t at = memory + past_range[k].lo; at != memory + past_range[k].hi; at += 8u) {
            PAST_CLEAN(at);
            PAST_DROP(at);
        }
    PAST_BARRIER();
}
/* Nothing is on the stack that has such an address. What was read by the
 * usual ones since past_fault() may be older than the memory. */
static __attribute__((noinline)) void past_settle(void)
{
    past_touched = false;
    if (past_count) past_forget();
    past_lines(past_made);
}
static bool past_shut(unsigned n)
{
    uint32_t hole[3u * PAST_RANGES][2];
    for (unsigned k = 0; k < n; ++k) {
        const uint32_t lo = (uint32_t)(uintptr_t)fast_memory + past_range[k].lo, hi = (uint32_t)(uintptr_t)fast_memory + past_range[k].hi;
        hole[3u * k][0] = lo + PAST_PIECE;
        hole[3u * k][1] = hi;
        hole[3u * k + 1u][0] = lo;
        hole[3u * k + 1u][1] = lo + PAST_PIECE;
        hole[3u * k + 2u][0] = hi + PAST_ALIAS;
        hole[3u * k + 2u][1] = hi + PAST_ALIAS + PAST_PIECE;
    }
    return pm32_mpu_shut(hole, 3u * n);
}
/* The first n of past_range[] go past the cache. False: that cannot be. */
static bool past_begin(unsigned n)
{
    static uint8_t works;               /* 1: the MPU does what it should; 2: it does not */
    if (works == 2u || !n) return false;
    past_held = true;
    past_touched = false;
    bool shut = past_shut(n);
    if (shut && !works && past_range[0].hi - past_range[0].lo > PAST_PIECE) {   /* (a page is all piece in a test) */
        (void)*(volatile uint8_t *)(fast_memory + past_range[0].hi - 1u);
        works = past_touched ? 1u : 2u;
        past_stats.touched = 0;
        pm32_mpu_open();
        past_touched = false;
        shut = works == 1u && past_shut(n);
    }
    if (shut) {
        past_lines(n);                  /* (none can come back) */
        past_stats.begun++;
        past_stats.since = timer_hw->timerawl;
        past_stats.pages = 0;
        if (n < PAST_RANGES) past_range[1].lo = past_range[1].hi = 0;
        for (unsigned k = 0; k < n; ++k) past_stats.pages += (past_range[k].hi - past_range[k].lo) >> 12;
        f32p_from = 0;
        past_count = (uint8_t)n;
        flush_tlb();
    }
    past_held = false;
    if (past_touched) past_settle();
    return past_count != 0;
}
static void past_end(void)
{
    if (!past_count) return;
    pm32_mpu_open();
    past_forget();
}
