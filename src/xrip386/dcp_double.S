/*
 * Division and square root of doubles by the RP2350's coprocessor, for fpu.c:
 * the SDK has them in flash, and these go with what is lent (lent_code.h).
 * Thread code: an interrupt that uses the coprocessor leaves it as it was.
 */
#if defined(PICO_RP2350) && PICO_RP2350 && defined(__ARM_ARCH_8M_MAIN__) && !defined(__ARM_PCS_VFP)
#include "hardware/dcp_instr.inc.S"
#include "hardware/dcp_canned.inc.S"
    .syntax unified
    .cpu cortex-m33
    .thumb
    .section lent_text, "ax", %progbits
    .balign 4
    .global fpu_ddiv
    .thumb_func
    .type fpu_ddiv, %function
fpu_ddiv:
    dcp_ddiv_m r0, r1, r0, r1, r2, r3, r0, r1, r2, r3, r12
    bx      lr
    .size fpu_ddiv, . - fpu_ddiv
    .balign 4
    .global fpu_dsqrt
    .thumb_func
    .type fpu_dsqrt, %function
fpu_dsqrt:
    dcp_dsqrt_m r0, r1, r0, r1, r0, r1, r2, r3, r12
    bx      lr
    .size fpu_dsqrt, . - fpu_dsqrt
#if FAST16 && FAST16_JIT && FAST32 && defined(NO_PAGING)
/* and beside what x87_fast.inl has for 16-bit protected mode */
    .section .fast32s.text.x87, "ax", %progbits
    .balign 4
    .global x87p_ddiv
    .thumb_func
    .type x87p_ddiv, %function
x87p_ddiv:
    dcp_ddiv_m r0, r1, r0, r1, r2, r3, r0, r1, r2, r3, r12
    bx      lr
    .size x87p_ddiv, . - x87p_ddiv
#endif
#endif
