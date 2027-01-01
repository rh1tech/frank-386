/* Experimental ARMv8-M source write monitor. All ownership/metadata is in
 * ordinary SRAM. The fault handler never allocates, logs, or walks JIT
 * descriptors. Existing MPU regions, MAIR users and other faults are kept. */
#include "pm32_mpu.h"
#include "../../xrip386/lent_code.h"
/* Only CMake's XLAT_MPU build compiles this; the host/ARM test globs of the
 * src/fdos/xlat sources get an empty unit. */
#if defined(XLAT_MPU) && XLAT_MPU
#if !defined(__ARM_ARCH_8M_MAIN__)
#error XLAT_MPU requires Cortex-M33 (ARMv8-M Mainline)
#endif

#define REG32(a) (*(volatile uint32_t *)(uintptr_t)(a))
#define REG8(a) (*(volatile uint8_t *)(uintptr_t)(a))
#define CPUID      REG32(0xd0000000u)
#define VTOR       REG32(0xe000ed08u)
#define SHPR_MEM   REG8 (0xe000ed18u)
#define SHPR_BUS   REG8 (0xe000ed19u)
#define SHCSR      REG32(0xe000ed24u)
#define CFSR       REG32(0xe000ed28u)
#define HFSR       REG32(0xe000ed2cu)
#define MMFAR      REG32(0xe000ed34u)
#define BFAR       REG32(0xe000ed38u)
#define MPU_TYPE   REG32(0xe000ed90u)
#define MPU_CTRL   REG32(0xe000ed94u)
#define MPU_RNR    REG32(0xe000ed98u)
#define MPU_RBAR   REG32(0xe000ed9cu)
#define MPU_RLAR   REG32(0xe000eda0u)
#define MPU_MAIR(i) REG32(0xe000edc0u+4u*((i)>>2))
#define MEM_FAULT 0x82u /* DACCVIOL + MMARVALID, no stacking/fetch fault */
#define BUS_FAULT 0x8200u /* PRECISERR + BFARVALID */
#define HF_FORCED (1u<<30)
#define ATTR_CODE 0xaau  /* Normal, inner/outer WT, read allocate */
#define HW_UNUSED 0xffu

pm32_mpu_slot_t pm32_mpu_slots[PM32_MPU_SLOTS];
pm32_mpu_stats_t pm32_mpu_stats;
volatile uint32_t pm32_mpu_fault_epoch;
volatile uint32_t pm32_mpu_revocations;
pm32_mpu_stats2_t pm32_mpu_stats2 PM32_MPU_SRAM_DATA(stats2);
uint32_t pm32_mpu_clock PM32_MPU_SRAM_DATA(clock);
volatile uint32_t pm32_mpu_written[PM32_MPU_WRITE_HISTORY] PM32_MPU_SRAM_DATA(written);
volatile uint32_t pm32_mpu_written_next PM32_MPU_SRAM_DATA(written_next);

/* Without PM32 no native chain can hold a checked source page. */
__attribute__((weak)) bool pm32_mpu_fault_safe(uint32_t lo,uint32_t hi)
{
    (void)lo; (void)hi;
    return true;
}
#if PM32_MPU_TIMING
pm32_mpu_timing_t pm32_mpu_timing[PM32_TIME_COUNT];
uint32_t pm32_mpu_sample_due=1u, pm32_mpu_dwt_status, pm32_mpu_dwt_overhead;
static uint32_t sample_rng=0x12345678u;

bool pm32_mpu_sample_arm(void)
{
    /* Jitter the sampling period so repeated benchmark windows do not
     * deterministically select the same block or instruction phase. */
    sample_rng^=sample_rng<<13;
    sample_rng^=sample_rng>>17;
    sample_rng^=sample_rng<<5;
    pm32_mpu_sample_due=32u+(sample_rng&63u);
    if(pm32_mpu_dwt_status) return pm32_mpu_dwt_status==1u;
    if(CPUID!=0u) { pm32_mpu_dwt_status=2u; return false; }
    REG32(0xe000edfcu)|=1u<<24; /* DEMCR.TRCENA */
    __asm volatile("dsb sy\n isb sy" ::: "memory");
    if(REG32(0xe0001000u)&(1u<<25)) { /* DWT_CTRL.NOCYCCNT */
        pm32_mpu_dwt_status=2u; return false;
    }
    REG32(0xe0001000u)|=1u; /* CYCCNTENA; preserve other users */
    __asm volatile("dsb sy\n isb sy" ::: "memory");
    const uint32_t a=pm32_mpu_cycles();
    __asm volatile("nop\n nop\n nop\n nop" ::: "memory");
    if(pm32_mpu_cycles()==a) { pm32_mpu_dwt_status=2u; return false; }
    pm32_mpu_dwt_overhead=UINT32_MAX;
    for(unsigned i=0;i<16u;i++) {
        const uint32_t start=pm32_mpu_cycles();
        const uint32_t delta=pm32_mpu_cycles()-start;
        if(delta<pm32_mpu_dwt_overhead) pm32_mpu_dwt_overhead=delta;
    }
    pm32_mpu_dwt_status=1u;
    return true;
}
void pm32_mpu_record(unsigned kind,uint32_t cycles,uint32_t bytes)
{
    pm32_mpu_timing_t *t=&pm32_mpu_timing[kind];
    if(!t->n||cycles<t->min) t->min=cycles;
    if(cycles>t->max) t->max=cycles;
    ++t->n;
    t->bytes+=bytes;
    t->cycles+=cycles;
}
#endif
static uint32_t next_token, previous_mem, previous_hard, previous_bus;
static uint8_t attr, available, initialized; /* 0 new, 1 usable, 2 refused */
static uint32_t reserved_lo[PM32_MPU_SLOTS],reserved_hi[PM32_MPU_SLOTS];
static unsigned reserved_count;

static inline uint32_t lock(void)
{
    uint32_t primask;
    __asm volatile("mrs %0, primask\n cpsid i" : "=r"(primask) :: "memory");
    return primask;
}
static inline void unlock(uint32_t primask)
{
    __asm volatile("msr primask, %0" :: "r"(primask) : "memory");
}
static inline void sync_mpu(void)
{
    __asm volatile("dsb sy\n isb sy" ::: "memory");
}
static inline void drain(void)
{
    __asm volatile("dsb sy" ::: "memory");
}

/* RNR is shared by the MPU register aliases. Preserve the caller's RNR,
 * and revoke the software token before allowing any further stores. */
static void disable_slot(pm32_mpu_slot_t *s)
{
    s->token=0;
    ++pm32_mpu_revocations;
    drain();
    const uint32_t old=MPU_RNR;
    MPU_RNR=s->hw;
    MPU_RLAR=0;
    MPU_RNR=old;
    sync_mpu();
}

/* ---- holes: every access there comes to past_fault(). The MPU has no such
 * permission for privileged code, but an address in two regions always
 * faults: one region is all of the PSRAM's window with both of its addresses,
 * and each hole is another one. pm32_mpu_slots[] has no regions then. ---- */
#define PSRAM_LO 0x11000000u
#define PSRAM_HI 0x16000000u        /* the end of XIP_NOCACHE_NOALLOC_BASE + 32 MB */
static uint32_t hole_lo[PM32_MPU_HOLES],hole_hi[PM32_MPU_HOLES];
static volatile uint8_t holes;
static uint8_t holes_took;
__attribute__((weak)) void past_fault(uint32_t host,unsigned hole) { (void)host; (void)hole; }
const uint32_t *pm32_mpu_frame;     /* for past_fault(): the registers of who was there */

static void region(unsigned hw,uint32_t lo,uint32_t hi,uint32_t xn)
{
    MPU_RNR=hw;
    MPU_RLAR=0;
    if(lo==hi) return;
    MPU_RBAR=lo|xn;                 /* read and write, privileged only */
    MPU_RLAR=((hi-1u)&~31u)|((uint32_t)attr<<1)|1u;
}
void pm32_mpu_open(void)
{
    const uint32_t irq=lock();
    if(holes) {
        const uint32_t old=MPU_RNR;
        drain();
        available=holes_took;
        for(unsigned i=0;i<=holes;i++) region(pm32_mpu_slots[i].hw,0,0,0);
        MPU_RNR=old;
        holes=0;
        sync_mpu();
    }
    unlock(irq);
}
void pm32_mpu_move(unsigned hole,uint32_t lo,uint32_t hi)
{
    const uint32_t irq=lock(), old=MPU_RNR;
    drain();
    hole_lo[hole]=lo; hole_hi[hole]=hi;
    region(pm32_mpu_slots[hole+1u].hw,lo,hi,1u);
    MPU_RNR=old;
    sync_mpu();
    unlock(irq);
}

/* ---- traps: a trace of fast32p goes by its table of pages without a look at
 * the word, and one that leads to no memory gives addresses where nothing is
 * (F32P_BAD in fast16_jit.h). A load there is a precise bus fault by itself. A
 * store would be an imprecise one, much later, so a region that is read-only
 * makes it a fault of the MPU. pm32_mpu_traps() tries all of that first. ---- */
#define TRAPS_LO 0x50800000u        /* behind the last device of the AHB */
#define TRAPS_HI 0xd0000000u        /* the SIO */
#define TRAPS_FROM 0x4fffe000u      /* the lowest address that f32p_trap() may know */
static uint8_t traps;               /* 0 new, 1 on, 2 refused, 3 trying */
static volatile bool try_hit, try_other;
static volatile uint32_t try_at;
extern const char mpu_try_load[], mpu_try_store[], mpu_try_end[], mpu_try_hit[];
/* Where to go on after an access at pc to an address that leads nowhere, or 0 */
__attribute__((weak)) uint32_t f32p_trap(uint32_t pc,uint32_t address) { (void)pc; (void)address; return 0; }

/* One access. The addresses of the instructions are known to try_trap(). */
__attribute__((naked,noinline,noclone)) static void try_access(uint32_t address,uint32_t store)
{
    __asm volatile(
        "cbnz r1, 1f\n"
        ".global mpu_try_load\n"
        "mpu_try_load: ldr.w r2, [r0]\n"
        "b 2f\n"
        ".global mpu_try_store\n"
        "1: movs r2, #0\n"
        "mpu_try_store: str.w r2, [r0]\n"
        "2: dsb sy\n"
        "isb sy\n"
        "nop\n"
        "nop\n"
        ".global mpu_try_end\n"
        "mpu_try_end: nop\n"
        ".global mpu_try_hit\n"
        "mpu_try_hit: bx lr\n");
}
static uint32_t try_trap(uint32_t pc,uint32_t why)
{
    const uint32_t load=(uint32_t)(uintptr_t)mpu_try_load&~1u, store=(uint32_t)(uintptr_t)mpu_try_store&~1u;
    if(pc<load || pc>((uint32_t)(uintptr_t)mpu_try_end&~1u)) return 0;
    if((pc==load || pc==store) && (why==MEM_FAULT?MMFAR:why==BUS_FAULT?BFAR:0u)==try_at) try_hit=true;
    else try_other=true;                /* too late: imprecise */
    return (uint32_t)(uintptr_t)mpu_try_hit&~1u;
}

/* Called by the naked vector wrappers. Zero means resume the faulting
 * instruction; anything else is the original exception handler address.
 * HardFault is needed for a precise MPU data fault under PRIMASK or from
 * a handler with priority that prevents MemManage preemption. Never
 * swallow other fault classes or an unknown address. */
enum { BY_MEMMANAGE, BY_HARDFAULT, BY_BUSFAULT };
__attribute__((used,noinline)) static uint32_t mpu_fault_dispatch(unsigned by,uint32_t *frame,uint32_t exc_return)
{
    const bool hard=by==BY_HARDFAULT;
    const uint32_t previous=hard?previous_hard:by==BY_BUSFAULT?previous_bus:previous_mem;
    if(CPUID!=0u || initialized!=1u || (hard && HFSR!=HF_FORCED)) return previous;
    const uint32_t why=CFSR;
    if((traps&1u) && !(exc_return&4u)) {    /* the frame is on this stack */
        uint32_t to=0;
        if(traps==3u) to=try_trap(frame[6],why);
        else if(why==MEM_FAULT || why==BUS_FAULT) {
            const uint32_t address=why==MEM_FAULT?MMFAR:BFAR;
            if(address>=TRAPS_FROM) to=f32p_trap(frame[6],address);
        }
        if(to) {
            frame[6]=to&~1u;
            frame[7]&=~0x0600fc00u;         /* it is in no IT block */
            CFSR=why;
            if(hard) HFSR=HF_FORCED;
            sync_mpu();
            return 0;
        }
    }
    if(why!=MEM_FAULT) return previous;
    const uint32_t address=MMFAR;
    for(unsigned i=0;i<holes;i++) {
        if(address<hole_lo[i] || address>=hole_hi[i]) continue;
        pm32_mpu_frame=frame;
        past_fault(address,i);
        CFSR=MEM_FAULT;
        if(hard) HFSR=HF_FORCED;
        sync_mpu();
        return 0;
    }
    for(unsigned i=0;i<available;i++) {
        pm32_mpu_slot_t *s=&pm32_mpu_slots[i];
        if(!s->token || address<s->lo || address>=s->hi) continue;
        /* A coalesced region also covers bytes between sources. Only the
         * written page decides: a store reaching the MPU on a page that
         * holds no checked source of the active chain (the native guard
         * refuses those pages first) leaves that chain valid. */
        if(!pm32_mpu_fault_safe(address,address+1u)) return previous;
        const uint32_t irq=lock();
        disable_slot(s);
        /* Remember the written granule: coalescing must not grow a region
         * over it again (pm32_mpu_plan). Plain stores, no allocation. */
        pm32_mpu_written[pm32_mpu_written_next++%PM32_MPU_WRITE_HISTORY]=
            address&~(PM32_MPU_WRITE_GRAIN-1u);
        ++pm32_mpu_fault_epoch;
        ++pm32_mpu_stats.faults;
        CFSR=MEM_FAULT;
        if(hard) HFSR=HF_FORCED;
        sync_mpu();
        unlock(irq);
        return 0;
    }
    return previous;
}

/* Preserve the original exception-return LR, stack frame and volatile
 * registers when delegating. Eight extra bytes keep AAPCS alignment. The
 * frame is above that if it is on this stack. */
#define FAULT_WRAPPER(name,by) \
__attribute__((naked,used)) static void name(void) \
{ \
    __asm volatile( \
        "sub sp, #8\n" \
        "stmdb sp!, {r0-r3,r12,lr}\n" \
        "movs r0, #" #by "\n" \
        "add r1, sp, #32\n" \
        "mov r2, lr\n" \
        "bl mpu_fault_dispatch\n" \
        "cmp r0, #0\n" \
        "beq 1f\n" \
        "str r0, [sp, #24]\n" \
        "ldmia sp!, {r0-r3,r12,lr}\n" \
        "ldr.w pc, [sp], #8\n" \
        "1: ldmia sp!, {r0-r3,r12,lr}\n" \
        "add sp, #8\n" \
        "bx lr\n"); \
}
FAULT_WRAPPER(mpu_memmanage,0)
FAULT_WRAPPER(mpu_hardfault,1)
FAULT_WRAPPER(mpu_busfault,2)

/* The most frequent of all, some 500 a second: a page at an end of a run that
 * is past the cache is wanted by its other address (past_fault(), which does
 * the same). From flash the way there and back was 6000 clocks. This one is
 * lent (lent_code.h), so it calls nobody. True: done. */
#define PAST_ALIAS 0x04000000u
uint32_t pm32_mpu_flips, pm32_mpu_flips_at[PM32_MPU_HOLES];
uint32_t pm32_mpu_pairs;            /* so many holes are of ranges with pieces */
static LENT_CODE uint32_t mpu_flip(void)
{
    if(CFSR!=MEM_FAULT) return 0;
    const uint32_t address=MMFAR, n=pm32_mpu_pairs<holes?pm32_mpu_pairs:holes;
    for(uint32_t i=1;i<n;i+=i%3u) {             /* 1, 2, 4, 5: the first of three is the inside of a run */
        const uint32_t lo=hole_lo[i], hi=hole_hi[i];
        if(address<lo || address>=hi) continue;
        const uint32_t to=lo&PAST_ALIAS?lo-PAST_ALIAS:lo+PAST_ALIAS;    /* is closed from here on */
        const uint32_t old=MPU_RNR;
        if(!(to&PAST_ALIAS))                    /* in the cache until now */
            for(uint32_t at=to;at!=to+(hi-lo);at+=8u) {
                REG8(at+0x08000003u)=0;         /* write back, */
                REG8(at+0x08000002u)=0;         /* and drop */
            }
        __asm volatile("dsb" ::: "memory");
        hole_lo[i]=to; hole_hi[i]=to+(hi-lo);
        MPU_RNR=pm32_mpu_slots[i+1u].hw;
        MPU_RLAR=0;
        MPU_RBAR=to|1u;
        MPU_RLAR=((to+(hi-lo)-1u)&~31u)|((uint32_t)attr<<1)|1u;
        MPU_RNR=old;
        ++pm32_mpu_flips;
        ++pm32_mpu_flips_at[i];
        CFSR=MEM_FAULT;
        __asm volatile("dsb sy\n isb sy" ::: "memory");
        return 1;
    }
    return 0;
}
#if LENDS_CODE
__attribute__((naked,used,section(".time_critical.mpu_first"))) static void mpu_first(void)
{
    __asm volatile(
        "push {r4, lr}\n"
        "ldr r0, =mpu_flip\n"
        "ldr r1, =lent_code\n"
        "ldr r1, [r1]\n"
        "add r0, r1\n"
        "orr r0, r0, #1\n"
        "blx r0\n"
        "pop {r4, lr}\n"
        "cbz r0, 1f\n"
        "bx lr\n"
        "1: ldr r0, =mpu_memmanage\n"
        "bx r0\n"
        ".ltorg\n");
}
#else
#define mpu_first mpu_memmanage
#endif

/* Do not replace pre-existing MPU regions, including a possible stack
 * guard. Armv8-M does not permit overlapping enabled regions. Preserve
 * the privileged background map, all active MAIR attributes and RNR. */
static bool init(void)
{
    if(initialized) return initialized==1u;
    const uint32_t irq=lock();
    initialized=2;
    const uint32_t ctrl=MPU_CTRL, vtor=VTOR, old_rnr=MPU_RNR;
    volatile uint32_t *vectors=(volatile uint32_t *)(uintptr_t)vtor;
    if(CPUID!=0u || ((MPU_TYPE>>8)&255u)!=PM32_MPU_SLOTS ||
       ((ctrl&1u)&&!(ctrl&4u)) || vtor<0x20000000u ||
       vtor>0x20082000u-5u*4u || (vtor&127u) ||
       !(vectors[3]&1u) || !(vectors[4]&1u)) goto refuse;
    unsigned used=0;
    for(unsigned i=0;i<PM32_MPU_SLOTS;i++) {
        MPU_RNR=i;
        const uint32_t limit=MPU_RLAR;
        if(limit&1u) {
            if(!(ctrl&1u)) goto refuse; /* don't enable dormant regions */
            used|=1u<<((limit>>1)&7u);
            reserved_lo[reserved_count]=MPU_RBAR&~31u;
            /* Saturate: end-exclusive 2^32 is outside all candidates. */
            reserved_hi[reserved_count++]=(limit&~31u)==0xffffffe0u?
                UINT32_MAX:(limit&~31u)+32u;
        } else pm32_mpu_slots[available++].hw=(uint8_t)i;
    }
    if(!available) goto refuse;
    unsigned a;
    for(a=0;a<8u;a++)
        if(((MPU_MAIR(a)>>((a&3u)*8u))&255u)==ATTR_CODE) break;
    if(a==8u) {
        for(a=0;a<8u;a++) if(!(used&(1u<<a))) break;
        if(a==8u) goto refuse;
        const unsigned shift=(a&3u)*8u;
        MPU_MAIR(a)=(MPU_MAIR(a)&~(255u<<shift))|(ATTR_CODE<<shift);
    }
    attr=(uint8_t)a;
    previous_hard=vectors[3]; previous_mem=vectors[4];
    vectors[3]=(uint32_t)(uintptr_t)mpu_hardfault;
    vectors[4]=(uint32_t)(uintptr_t)mpu_first;
    SHPR_MEM=0; /* highest configurable priority */
    SHCSR|=1u<<16; /* MEMFAULTENA */
    drain();
    MPU_CTRL=ctrl|5u; /* ENABLE + PRIVDEFENA */
    MPU_RNR=old_rnr;
    sync_mpu();
    initialized=1;
    unlock(irq);
    return true;
refuse:
    MPU_RNR=old_rnr;
    available=0;
    ++pm32_mpu_stats.unavailable;
    unlock(irq);
    return false;
}

/* Asked before traces of fast32p are made, once: is every access that leads
 * nowhere an exception which knows its instruction? One region goes away for
 * that; pm32_mpu_shut() still has as many as it can want. */
bool pm32_mpu_traps(void)
{
    if(traps) return traps==1u;
    if(CPUID!=0u || !init() || holes) return false;     /* (asked again) */
    traps=2;
    if(available<PM32_MPU_SLOTS) return false;          /* (two ranges past the cache need seven) */
    for(unsigned i=0;i<reserved_count;i++)
        if(reserved_lo[i]<TRAPS_HI && reserved_hi[i]>TRAPS_LO) return false;
    const uint32_t irq=lock();
    pm32_mpu_slot_t *const s=&pm32_mpu_slots[available-1u];
    if(s->token) disable_slot(s);
    available--;
    const uint32_t old=MPU_RNR;
    drain();
    region(s->hw,TRAPS_LO,TRAPS_HI,5u);     /* privileged read only; XN */
    MPU_RNR=old;
    volatile uint32_t *const vectors=(volatile uint32_t *)(uintptr_t)VTOR;
    /* (without the enable they came to the other one) */
    previous_bus=SHCSR&(1u<<17)?vectors[5]:previous_hard;
    vectors[5]=(uint32_t)(uintptr_t)mpu_busfault;
    SHPR_BUS=0;
    SHCSR|=1u<<17; /* BUSFAULTENA */
    sync_mpu();
    unlock(irq);

    static const uint32_t at[]={ TRAPS_LO, 0x5ffffffcu, 0x60000000u, 0x607ff000u, 0x70000000u, 0x707ff000u,
                                 0x80000000u, 0x90000000u, 0xa0000000u, 0xb0000000u, 0xc0000000u, 0xcfffeffcu };
    bool good=true;
    uint32_t basepri;
    __asm volatile("mrs %0, basepri\n msr basepri, %1\n isb sy" : "=&r"(basepri) : "r"(0x10u) : "memory");
    for(unsigned i=0;i<2u*sizeof(at)/sizeof(at[0]) && good;i++) {
        try_hit=try_other=false;
        try_at=at[i>>1];
        traps=3;
        __asm volatile("" ::: "memory");
        try_access(at[i>>1],i&1u);
        __asm volatile("" ::: "memory");
        good=try_hit && !try_other;
    }
    traps=good?1u:2u;
    __asm volatile("msr basepri, %0\n isb sy" :: "r"(basepri) : "memory");
    if(!good) {
        const uint32_t irq2=lock(), old2=MPU_RNR;
        drain();
        region(s->hw,0,0,0);
        MPU_RNR=old2;
        available++;
        sync_mpu();
        unlock(irq2);
    }
    return good;
}

bool pm32_mpu_shut(const uint32_t (*range)[2],unsigned n)
{
    if(CPUID!=0u || !init()) return false;
    pm32_mpu_open();
    if(!n || n>PM32_MPU_HOLES || n+1u>available) return false;
    for(unsigned i=0;i<reserved_count;i++)
        if(reserved_lo[i]<PSRAM_HI && reserved_hi[i]>PSRAM_LO) return false;
    const uint32_t irq=lock();
    for(unsigned i=0;i<available;i++)
        if(pm32_mpu_slots[i].token) disable_slot(&pm32_mpu_slots[i]);
    const uint32_t old=MPU_RNR;
    drain();
    holes_took=available;
    available=0;
    for(unsigned i=0;i<n;i++) {
        hole_lo[i]=range[i][0]; hole_hi[i]=range[i][1];
        region(pm32_mpu_slots[i+1u].hw,range[i][0],range[i][1],1u);
    }
    region(pm32_mpu_slots[0].hw,PSRAM_LO,PSRAM_HI,0);
    MPU_RNR=old;
    holes=(uint8_t)n;
    sync_mpu();
    unlock(irq);
    return true;
}

void pm32_mpu_clear(void)
{
    if(initialized!=1u || CPUID!=0u) return;
    const uint32_t irq=lock();
    for(unsigned i=0;i<available;i++)
        if(pm32_mpu_slots[i].token) disable_slot(&pm32_mpu_slots[i]);
    unlock(irq);
    /* Keep wrappers installed: they delegate all non-owned faults. Never
     * reuse a token, even when all slots have just been invalidated. */
}

unsigned pm32_mpu_share(uint32_t lo,uint32_t hi,uint32_t *token)
{
    *token=0;
    if(initialized!=1u || CPUID!=0u) return 0;
    for(unsigned i=0;i<available;i++) {
        const pm32_mpu_slot_t *s=&pm32_mpu_slots[i];
        const uint32_t t=s->token;
        if(t && lo>=s->lo && hi<=s->hi) {
            *token=t;
#if XLAT_LOG
            ++pm32_mpu_stats2.shares;
#endif
            return i+1u;
        }
    }
    return 0;
}

/* Program a whole region, or grow a live one. Growth writes the lower
 * base first, then the higher limit: every intermediate region is a
 * superset of the old one, so its sources are never unprotected and its
 * token stays valid. The plan already excluded overlaps. */
static void program(pm32_mpu_slot_t *s,uint32_t lo,uint32_t hi,bool grow)
{
    const uint32_t old=MPU_RNR;
    drain();
    MPU_RNR=s->hw;
    if(!grow || lo<s->lo)
        MPU_RBAR=lo|5u; /* AP=10, privileged read only; XN=1 */
    MPU_RLAR=((hi-1u)&~31u)|((uint32_t)attr<<1)|1u;
    MPU_RNR=old;
    sync_mpu();
    s->lo=lo; s->hi=hi;
}

unsigned pm32_mpu_prepare(uint32_t lo,uint32_t hi,uint32_t pass,
                           uint32_t weight,uint32_t *token)
{
    *token=0;
    if(lo<PM32_MPU_BASE || hi>PM32_MPU_END || hi<=lo ||
       ((lo|hi)&31u) || CPUID!=0u || !init()) return 0;
    const uint32_t irq=lock();
    const pm32_mpu_plan_t p=pm32_mpu_plan(pm32_mpu_slots,available,
        reserved_lo,reserved_hi,reserved_count,
        pm32_mpu_written,PM32_MPU_WRITE_HISTORY,lo,hi,pass,weight);
    pm32_mpu_slot_t *s=&pm32_mpu_slots[p.slot];
    switch(p.kind) {
    case PM32_MPU_SHARE:
        break;
    case PM32_MPU_EXTEND:
        if(p.hi>PM32_MPU_END) goto none;
#if XLAT_LOG
        ++pm32_mpu_stats2.extends;
        pm32_mpu_stats2.extend_bytes+=(p.hi-p.lo)-(s->hi-s->lo);
#endif
        program(s,p.lo,p.hi,true);
        if(weight>s->score) s->score=weight;
        s->last_pass=pass;
        break;
    case PM32_MPU_EVICT:
    case PM32_MPU_NEW:
        if(next_token==UINT32_MAX) goto none; /* no token ABA on wrap */
        if(p.kind==PM32_MPU_EVICT) {
            disable_slot(s);
            ++pm32_mpu_stats.evictions;
        }
        s->score=weight; s->last_pass=pass;
        program(s,lo,hi,false);
        s->token=++next_token;
        ++pm32_mpu_stats.installs;
        break;
    default:
        goto none;
    }
    *token=s->token;
    unlock(irq);
    return p.slot+1u;
none:
    unlock(irq);
    return 0;
}

#endif /* XLAT_MPU */
