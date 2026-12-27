/* See run.sh. What a trace does, and what others do meanwhile. */
#include <stdbool.h>
#include <stdint.h>
#include "pm32_mpu.h"

bool pm32_mpu_traps(void);
#define REG32(a) (*(volatile uint32_t *)(uintptr_t)(a))

static void print(const char *text)
{
    register uint32_t r0 __asm("r0") = 4;               /* SYS_WRITE0 */
    register const char *r1 __asm("r1") = text;
    __asm volatile("bkpt 0xab" : "+r"(r0) : "r"(r1) : "memory");
}
static void finish(void)
{
    register uint32_t r0 __asm("r0") = 0x18;
    register uint32_t r1 __asm("r1") = 0x20026;
    __asm volatile("bkpt 0xab" : "+r"(r0) : "r"(r1));
    for (;;) {}
}
static unsigned mistakes;
static void is(const char *name, uint32_t value, uint32_t wanted)
{
    if (value == wanted) return;
    char hex[11] = " ";
    for (unsigned i = 0; i < 8u; ++i) hex[1u + i] = "0123456789abcdef"[value >> (28u - 4u * i) & 15u];
    hex[9] = '\n';
    print(name);
    print(hex);
    mistakes++;
}

/* ---- the handlers that were there before: go on behind the instruction (of 32 bits) ---- */
static volatile uint32_t foreign, asked, past, last_address;
__attribute__((used)) void other_fault(uint32_t *frame)
{
    foreign++;
    frame[6] += 4u;
    frame[7] &= ~0x0600FC00u;
    REG32(0xE000ED28) = REG32(0xE000ED28);
    REG32(0xE000ED2C) = REG32(0xE000ED2C);
}
__attribute__((naked)) static void other(void) { __asm("mrs r0, msp\n b other_fault"); }

extern const char trace_load[], trace_store[], trace_load_it[], trace_leaves[];
#define EVEN(label) ((uint32_t)(uintptr_t)(label) & ~1u)
uint32_t f32p_trap(uint32_t pc, uint32_t address)
{
    asked++;
    last_address = address;
    return pc == EVEN(trace_load) || pc == EVEN(trace_store) || pc == EVEN(trace_load_it) ? EVEN(trace_leaves) | 1u : 0u;
}
void past_fault(uint32_t host, unsigned hole)
{
    (void)hole;
    past++;
    last_address = host;
    pm32_mpu_open();
}

/* An access as a trace does it: 0 a load, 1 a store, 2 a load in an IT block.
 * 0: it went on at trace_leaves, with all of its registers. */
__attribute__((naked, noinline, used)) static uint32_t trace(uint32_t kind, uint32_t address)
{
    __asm volatile(
        "push {r4-r11, lr}\n sub sp, #4\n vpush {s16-s31}\n vmov s0, r1\n vmov s20, r1\n"
        "movs r2, #2\n movs r3, #3\n movs r4, #4\n movs r5, #5\n movs r6, #6\n movs r7, #7\n mov r8, #8\n"
        "mov r9, #9\n mov r10, #10\n mov r11, #11\n mov r12, #12\n mov lr, #14\n"
        "cmp r0, #1\n beq 1f\n bhi 2f\n"
        "trace_load: ldr.w r2, [r1]\n b 9f\n"
        "1: nop\n trace_store: str.w r2, [r1]\n b 9f\n"
        "2: cmp r3, #3\n itt eq\n moveq r2, #2\n trace_load_it: ldrbeq.w r2, [r1]\n b 9f\n"
        "trace_leaves: movs r0, #0\n"
        "cmp r2, #2\n it ne\n orrne r0, #4\n cmp r3, #3\n it ne\n orrne r0, #8\n cmp r4, #4\n it ne\n orrne r0, #16\n"
        "cmp r5, #5\n it ne\n orrne r0, #32\n cmp r6, #6\n it ne\n orrne r0, #64\n cmp r7, #7\n it ne\n orrne r0, #128\n"
        "cmp r8, #8\n it ne\n orrne r0, #256\n cmp r9, #9\n it ne\n orrne r0, #512\n cmp r10, #10\n it ne\n orrne r0, #1024\n"
        "cmp r11, #11\n it ne\n orrne r0, #2048\n cmp r12, #12\n it ne\n orrne r0, #4096\n cmp lr, #14\n it ne\n orrne r0, #8192\n"
        "vmov r2, s0\n cmp r2, r1\n it ne\n orrne r0, #16384\n vmov r2, s20\n cmp r2, r1\n it ne\n orrne r0, #32768\n b 8f\n"
        "9: movs r0, #1\n"
        "8: vpop {s16-s31}\n add sp, #4\n pop {r4-r11, pc}\n");
}
static void load(uint32_t address) { __asm volatile("ldr.w r2, [%0]\n nop" :: "r"(address) : "r2", "memory"); }
__attribute__((used)) static void store(uint32_t address) { __asm volatile("str.w r2, [%0]\n nop" :: "r"(address) : "memory"); }

static uint32_t ram_vectors[64] __attribute__((aligned(256), section(".vectors_ram")));
extern uint32_t _sbss[], _ebss[];
__attribute__((used)) int main(void)
{
    for (uint32_t *p = _sbss; p < _ebss;) *p++ = 0;
    for (unsigned i = 0; i < 64u; ++i) ram_vectors[i] = (uint32_t)(uintptr_t)other | 1u;
    REG32(0xE000ED08) = (uint32_t)(uintptr_t)ram_vectors;
    REG32(0xE000ED88) |= 15u << 20;                     /* the FPU */
    __asm volatile("dsb\n isb");

    is("pm32_mpu_traps()", pm32_mpu_traps(), WANT);
    is("exceptions for others while it tries", foreign, 0);
    static const uint32_t at[] = { 0x50800000u, 0x60000004u, 0x71234568u, 0xCFFFE000u };
#if WANT
    for (unsigned masked = 0; masked < 2u; ++masked) {
        if (masked) __asm volatile("cpsid i");          /* it becomes a HardFault */
        for (unsigned kind = 0; kind < 3u; ++kind)
            for (unsigned a = 0; a < 4u; ++a) {
                foreign = asked = 0;
                is("trace", trace(kind, at[a]), 0);
                is("  asked", asked, 1);
                is("  others", foreign, 0);
                is("  address", last_address, at[a]);
            }
        if (masked) __asm volatile("cpsie i");
    }
    foreign = asked = 0;
    load(0x60000000u);
    store(0x60000000u);
    is("no trace: others", foreign, 2);
    is("no trace: asked", asked, 2);

    static const uint32_t holes[6][2] = { { 0x11001000u, 0x11002000u }, { 0x11004000u, 0x11005000u }, { 0x11006000u, 0x11007000u },
                                          { 0x11008000u, 0x11009000u }, { 0x1100A000u, 0x1100B000u }, { 0x1100C000u, 0x1100D000u } };
    is("pm32_mpu_shut()", pm32_mpu_shut(holes, 6), 1);
    foreign = 0;
    is("trace, with holes", trace(0, 0x60000000u), 0);
    is("  others", foreign, 0);
    load(0x11000000u);                                  /* (nothing is there on this board) */
    is("beside a hole", past, 0);
    is("  others", foreign, 1);
    load(0x1100C004u);
    is("in a hole", past, 1);
    is("  address", last_address, 0x1100C004u);
    is("pm32_mpu_traps() again", pm32_mpu_traps(), 1);
    is("trace, after them", trace(1, 0x70000000u), 0);
#else
    for (unsigned a = 0; a < 4u; ++a) load(at[a]);
    is("asked", asked, 0);                              /* all of it goes to who was there before */
    is("others", foreign, 4);
    static const uint32_t holes[7][2] = { { 0x11001000u, 0x11002000u }, { 0x11004000u, 0x11005000u }, { 0x11006000u, 0x11007000u },
        { 0x11008000u, 0x11009000u }, { 0x1100A000u, 0x1100B000u }, { 0x1100C000u, 0x1100D000u }, { 0x1100E000u, 0x1100F000u } };
    is("pm32_mpu_shut(), all regions", pm32_mpu_shut(holes, 7), 1);
#endif
    if (!mistakes) print("all is well\n");
    finish();
    return 0;
}
__attribute__((naked, used)) void start(void) { __asm("ldr r0, =0x38040000\n msr msp, r0\n b main"); }
__attribute__((section(".vectors"), used)) static const uint32_t vectors[] = { 0x38040000u, (uint32_t)(uintptr_t)start };
