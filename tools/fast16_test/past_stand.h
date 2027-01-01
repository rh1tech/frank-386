/* src/xrip386/past_pages.inl under qemu-user. The guest's memory is there
 * twice, as on the board: what is closed there by the MPU is by mprotect()
 * here. And the other address is closed as long as no page is past the cache:
 * a use of either at the wrong time is a SIGSEGV. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <ucontext.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#define PAST_ALIAS 0x0E000000u
#define PAST_FRAME(n) 0u
#ifndef PAST_LINES              /* (the cycle model has the cache there) */
#define PAST_CLEAN(host) ((void)(host))
#define PAST_DROP(host) ((void)(host))
#endif
#define PAST_BARRIER() ((void)0)
#ifndef PAST_LINE               /* past_cache.h: what is dropped is lost, whoever still needed it */
static unsigned past_stand_blocks;
#define PAST_PSRAM(p) ((uintptr_t)(p) >> 24 == 0x11u)
#define PAST_AT(p) ((uint32_t *)(p))
#define PAST_LINE(at) (*(volatile uint64_t *)((at) & ~(uintptr_t)7u) = 0xDEADBEEFDEADBEEFull)
#define PAST_FENCE() ((void)past_stand_blocks++)
#endif
#define PAST_LOCK() 0u
#define PAST_UNLOCK(irq) ((void)(irq))
extern uint32_t pm32_mpu_pairs;
uint32_t pm32_mpu_pairs;
static bool past_hard;                  /* (past_pages.inl) a range without pieces, behind those with */
#define PAST_ALLOWED() true
#ifndef PAST_CLOSED
#define PAST_CLOSED PROT_NONE
#endif
#ifndef PAST_CLOCK              /* accesses of 16 to 271 clocks, by chance */
static uint32_t past_stand_clock, past_stand_chance = 1;
static uint32_t past_stand_now(void)
{
    past_stand_chance = past_stand_chance * 1664525u + 1013904223u;
    return past_stand_clock += 16u + (past_stand_chance >> 24);
}
#define PAST_CLOCK() past_stand_now()
#endif
#define PAST_CLOCK_RUNS() ((void)0)
#define PAST_DIVIDER() 4u
#define PAST_DONE() ((void)0)

#define PAST_PIECE 4096u        /* (what mprotect() can) */

void past_fault(uint32_t host, unsigned hole);
static uint32_t past_stand_hole[6][2], past_stand_size;
static unsigned past_stand_holes;
static void past_stand_protect(uint32_t from, uint32_t to, int how)
{
    if (from != to && mprotect((void *)(uintptr_t)from, to - from, how)) { perror("mprotect"); _exit(2); }
}
void pm32_mpu_open(void)
{
    for (; past_stand_holes; --past_stand_holes)
        past_stand_protect(past_stand_hole[past_stand_holes - 1u][0], past_stand_hole[past_stand_holes - 1u][1], PROT_READ | PROT_WRITE);
}
void pm32_mpu_move(unsigned hole, uint32_t lo, uint32_t hi)
{
    past_stand_protect(past_stand_hole[hole][0], past_stand_hole[hole][1], PROT_READ | PROT_WRITE);
    past_stand_hole[hole][0] = lo;
    past_stand_hole[hole][1] = hi;
    past_stand_protect(lo, hi, PROT_NONE);
}
bool pm32_mpu_shut(const uint32_t (*range)[2], unsigned n)
{
    pm32_mpu_open();
    past_stand_protect(0x11000000u + PAST_ALIAS, 0x11000000u + PAST_ALIAS + past_stand_size, PAST_CLOSED);
    for (unsigned k = pm32_mpu_pairs; k < pm32_mpu_pairs + (past_hard ? 1u : 0u); ++k)
        past_stand_protect(range[k][0] + PAST_ALIAS, range[k][1] + PAST_ALIAS, PROT_READ | PROT_WRITE);
    for (unsigned k = 0; k < pm32_mpu_pairs; k += 3u)        /* the usual addresses of a run; its others are open */
        past_stand_protect(range[k + 1u][0] + PAST_ALIAS, range[k][1] + PAST_ALIAS, PROT_READ | PROT_WRITE);
    for (; past_stand_holes < n; ++past_stand_holes) {
        past_stand_hole[past_stand_holes][0] = range[past_stand_holes][0];
        past_stand_hole[past_stand_holes][1] = range[past_stand_holes][1];
        past_stand_protect(range[past_stand_holes][0], range[past_stand_holes][1], PROT_NONE);
    }
    return true;
}
/* In a handler of SIGSEGV: was that such an access? */
static bool past_stand_fault(uint32_t address)
{
    for (unsigned k = 0; k < past_stand_holes; ++k)
        if (address - past_stand_hole[k][0] < past_stand_hole[k][1] - past_stand_hole[k][0]) {
            past_fault(address, k);
            return true;
        }
    return false;
}
/* Before the kernel gets an address (read() has no SIGSEGV) */
static void past_stand_touch(void *at, uint32_t size)
{
    if (!size) return;
    for (uint32_t k = 0; k < size; k += 4096u) (void)*((volatile uint8_t *)at + k);
    (void)*((volatile uint8_t *)at + size - 1u);
}
/* What F32P_BAD leads to: closed for all of the test. NO_TRAPS: as on a board
 * whose MPU has no room for that. */
#define F32P_TRAPS() (!getenv("NO_TRAPS"))
uint32_t f32p_trap(uint32_t pc, uint32_t address);
static unsigned long past_stand_traps;
static bool past_stand_trap(mcontext_t *m, uint32_t address)
{
    const uint32_t to = f32p_trap((uint32_t)m->arm_pc, address);
    if (!to) return false;
    m->arm_pc = to & ~1u;
    past_stand_traps++;
    return true;
}
static void *past_stand_memory(uint32_t size)           /* at 0x11000000 */
{
    if (mmap((void *)0x4FFFE000u, 0x80004000u, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0) == MAP_FAILED) return MAP_FAILED;
    /* SRAM for a run of pages: that of the test, and of jit32_near() */
    if (mmap((void *)0x20040000u, 0x20000u, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) == MAP_FAILED) return MAP_FAILED;
    const int file = (int)syscall(SYS_memfd_create, "ram", 0u);
    past_stand_size = size;
    if (file < 0 || ftruncate(file, size)) return MAP_FAILED;
    if (mmap((void *)(0x11000000u + PAST_ALIAS), size, PAST_CLOSED, MAP_SHARED | MAP_FIXED, file, 0) == MAP_FAILED) return MAP_FAILED;
    return mmap((void *)0x11000000u, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, file, 0);
}
