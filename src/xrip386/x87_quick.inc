/*
 * fast16_m33.S: what x87_fast.inl does, for the traces, and for what is there
 * most of the time: CW with 53 or 64 bits that does not round down (a trace
 * looks at that once), and registers that are doubles or floats. All else
 * goes on to the function of x87_fast.inl. A double that a float could be
 * stays one here: the values are the same, and it need not be converted for
 * what comes next.
 *
 * r0: the operand on the host (or the number of a register and QUICK_*), r1:
 * the FPU, and that stays; r0, r2, r3, r12, lr are lost. There are two of
 * each, as in x87_fast.inl: x87p_quick_*, in SRAM, and x87r_quick_*, in flash.
 */
#include "../fpu_state.h"
#define ST0(k) [k, #FPU_ST]             /* k: the FPU + 8 times the register's number */
#define EXPONENT_FLOAT 897              /* of doubles: from there on 254 are those of normal floats */

#if defined(__ARM_ARCH_8M_MAIN__)       /* the coprocessor: as in fpu.c */
    .fpu    fpv5-sp-d16
.macro D_X lo, hi
    mcrr    p4, #1, \lo, \hi, c0
.endm
.macro D_Y lo, hi
    mcrr    p4, #1, \lo, \hi, c1
.endm
.macro D_ADD lo, hi                     /* X + Y */
    cdp     p4, #0, c0, c0, c1, #0
    cdp     p4, #1, c0, c0, c1, #0
    cdp     p4, #8, c0, c0, c0, #1
    mrrc    p4, #1, \lo, \hi, c0
.endm
.macro D_SUB lo, hi
    cdp     p4, #0, c0, c0, c1, #0
    cdp     p4, #1, c0, c0, c1, #1
    cdp     p4, #8, c0, c0, c0, #1
    mrrc    p4, #3, \lo, \hi, c0
.endm
.macro D_MUL                            /* r2, r3 = X * Y; r0, r4-r6, lr are lost */
    mrrc    p4, #0, r2, r3, c4
    mrrc    p4, #0, r4, r5, c5
    umull   r0, r6, r2, r4
    movs    lr, #0
    umlal   r6, lr, r2, r5
    umlal   r6, lr, r3, r4
    mcrr    p4, #2, r0, r6, c0
    movs    r0, #0
    umlal   lr, r0, r3, r5
    mcrr    p4, #3, lr, r0, c0
    cdp     p4, #8, c0, c0, c0, #1
    mrrc    p4, #5, r2, r3, c0
.endm
.macro D_FROM_FLOAT lo, hi, bits        /* X and Y are lost */
    mcrr    p4, #1, \bits, \bits, c2
    cdp     p4, #8, c0, c0, c0, #1
    mrrc    p4, #11, \lo, \hi, c0
.endm
.macro D_TO_FLOAT bits                  /* X, to the nearest */
    cdp     p4, #8, c0, c0, c2, #1
    mrc     p4, #0, \bits, c0, c2, #5
.endm
#else                                   /* tools/fast16_test */
.macro D_X lo, hi
    vmov    d0, \lo, \hi
.endm
.macro D_Y lo, hi
    vmov    d1, \lo, \hi
.endm
.macro D_ADD lo, hi
    vadd.f64 d0, d0, d1
    vmov    \lo, \hi, d0
.endm
.macro D_SUB lo, hi
    vsub.f64 d0, d0, d1
    vmov    \lo, \hi, d0
.endm
.macro D_MUL
    vmul.f64 d0, d0, d1
    vmov    r2, r3, d0
    mov     r0, #0x55
    mov     r4, r0
    mov     r5, r0
    mov     r6, r0
    mov     lr, r0
.endm
.macro D_FROM_FLOAT lo, hi, bits
    vmov    s0, \bits
    vcvt.f64.f32 d1, s0
    vmov    \lo, \hi, d1
.endm
.macro D_TO_FLOAT bits
    vcvt.f32.f64 s0, d0
    vmov    \bits, s0
.endm
#endif

.macro Q_POP                            /* k in r12; r2, r3 lost */
#ifdef FPU_POPPED
    add     r3, r1, r12, lsl #2
    mov     r2, #FPU_POPPED
    str     r2, [r3, #FPU_F]
#endif
    movs    r2, #1
    lsl     r2, r2, r12
    ldrb    r3, [r1, #FPU_WIDE]
    add     r12, r12, #1
    bics    r3, r3, r2
    and     r12, r12, #7
    strb    r3, [r1, #FPU_WIDE]
    strb    r12, [r1, #FPU_TOP]
.endm
/* r12 = the FPU + 8 k, for ST0. On at \not if that is no double. r2, r3 lost */
.macro Q_TOP not
    ldr     r2, [r1, #FPU_WIDE]         /* and FPU_TOP */
    ldrb    r3, [r1, #FPU_TAGW]
    ubfx    r12, r2, #16, #3
    ands    r3, r3, r2
    lsrs    r3, r3, r12
    add     r12, r1, r12, lsl #3
    lsls    r3, r3, #31
    bpl     \not
.endm
/* ST0 is a double; the operand is in Y, or (reversed) in X */
.macro Q_ST0 reversed
    ldrd    r2, r3, ST0(r12)
.if \reversed
    D_Y     r2, r3
.else
    D_X     r2, r3
.endif
.endm
.macro Q_OPERAND reversed, lo, hi
.if \reversed
    D_X     \lo, \hi
.else
    D_Y     \lo, \hi
.endif
.endm

.macro QUICK p, name
    .balign 4
    .thumb_func
    .global x87\p\()_quick_\name
x87\p\()_quick_\name:
.endm
/* ST0 op a double, a float in memory; the code of x87_fast.inl */
.macro Q_ARITH p, name, op, reversed, group
    QUICK   \p, \name\()64
    Q_TOP   2f
1:  ldr     r2, [r0]
    ldr     r3, [r0, #4]
    Q_OPERAND \reversed, r2, r3
    Q_ST0   \reversed
    Q_DO    \p, \op
2:  Q_MAKE  \p
    bne     1b
    movs    r2, #32 + \group
    b.w     .Lq\p\()_slow

    QUICK   \p, \name\()32
    ldr     r3, [r0]
    lsls    r2, r3, #1                  /* a denormal float? */
    lsrs    r2, r2, #24
    beq     3f
4:  Q_TOP   2f
1:  ldr     r3, [r0]
    D_FROM_FLOAT r2, r3, r3
    Q_OPERAND \reversed, r2, r3
    Q_ST0   \reversed
    Q_DO    \p, \op
2:  Q_MAKE  \p
    bne     1b
    b       5f
3:  lsls    r2, r3, #1
    beq     4b
5:  movs    r2, #\group
    b.w     .Lq\p\()_slow

/* ST0 op ST(i): r0 = i, QUICK_TO_I: into that, QUICK_POPS */
    QUICK   \p, \name
    push    {r4-r6, lr}
    ldr     r2, [r1, #FPU_WIDE]
    ldrb    r3, [r1, #FPU_TAGW]
    ubfx    r12, r2, #16, #3
    ands    r3, r3, r2
    add     r4, r12, r0
    and     r4, r4, #7
    lsr     r5, r3, r12
    lsr     r6, r3, r4
    and     r5, r5, r6
    lsls    r5, r5, #31
    bpl     2f
1:  add     r5, r1, r12, lsl #3
    ldrd    r2, r3, ST0(r5)
    add     r4, r1, r4, lsl #3
.if \reversed
    D_Y     r2, r3
.else
    D_X     r2, r3
.endif
    ldrd    r2, r3, ST0(r4)
    Q_OPERAND \reversed, r2, r3
    lsls    r3, r0, #31 - 8             /* QUICK_TO_I */
    it      mi
    movmi   r5, r4
    lsls    r3, r0, #31 - 9             /* QUICK_POPS */
    bpl     3f
    Q_POP
3:  mov     r12, r5
    Q_\op
    strd    r2, r3, ST0(r12)
    pop     {r4-r6, pc}
2:  mov     r5, r0
    mov     r6, r12
    add     r12, r1, r4, lsl #3
    bl      .Lq\p\()_make
    beq     5f
    add     r12, r1, r6, lsl #3
    bl      .Lq\p\()_make
    mov     r0, r5
    mov     r12, r6
    bne     1b
5:  movs    r3, #64 + \group
    b.w     .Lq\p\()_registers
.endm
.macro Q_MAKE p                         /* ST0 (r12) into a double; EQ: it cannot */
    push    {r0, lr}
    bl      .Lq\p\()_make
    pop     {r0, lr}
.endm
.macro Q_DO p, op                       /* and the result into ST0 */
.ifc \op, MUL
    push    {r4-r6, lr}
    Q_MUL
    strd    r2, r3, ST0(r12)
    pop     {r4-r6, pc}
.else
    Q_\op
    strd    r2, r3, ST0(r12)
    bx      lr
.endif
.endm
.macro Q_ADD
    D_ADD   r2, r3
.endm
.macro Q_SUB
    D_SUB   r2, r3
.endm
.macro Q_MUL
    D_MUL
.endm

/* wide |= 1 << k, and TAGW; k in r0. r2 lost */
.macro Q_IS_DOUBLE k
    movs    r2, #1
    lsl     r2, r2, \k
    ldrb    \k, [r1, #FPU_WIDE]
    orrs    \k, \k, r2
    strb    \k, [r1, #FPU_WIDE]
    ldrb    \k, [r1, #FPU_TAGW]
    orrs    \k, \k, r2
    strb    \k, [r1, #FPU_TAGW]
.endm
.macro Q_STORE p, name, pops, group
    QUICK   \p, \name\()64
    ldr     r2, [r1, #FPU_WIDE]
    ldrb    r3, [r1, #FPU_TAGW]
    ubfx    r12, r2, #16, #3
    ands    r3, r3, r2
    lsrs    r3, r3, r12
    lsls    r3, r3, #31
    bpl     2f
    add     r3, r1, r12, lsl #3
    ldrd    r2, r3, ST0(r3)
1:  str     r2, [r0]
    str     r3, [r0, #4]
.if \pops
    Q_POP
.endif
    bx      lr
2:  lsrs    r2, r2, r12
    lsls    r2, r2, #31
    bmi     3f
    add     r2, r1, r12, lsl #2
    ldr     r3, [r2, #FPU_F]
    lsls    r2, r3, #1
    beq     4f                          /* 0: the double is that, too */
    lsrs    r2, r2, #24
    beq     3f
    D_FROM_FLOAT r2, r3, r3
4:  b       1b
3:  movs    r2, #40 + \group
    b.w     .Lq\p\()_slow

    QUICK   \p, \name\()32
    ldr     r2, [r1, #FPU_WIDE]
    ubfx    r12, r2, #16, #3
    lsr     r3, r2, r12
    lsls    r3, r3, #31
    bmi     2f
    add     r3, r1, r12, lsl #2
    ldr     r3, [r3, #FPU_F]
1:  str     r3, [r0]
.if \pops
    Q_POP
.endif
    bx      lr
2:  lsrs    r2, r2, #24                 /* it rounds to the nearest, */
    bne     3f
    ldrb    r3, [r1, #FPU_TAGW]
    lsrs    r3, r3, r12
    lsls    r3, r3, #31
    bpl     3f
    add     r3, r1, r12, lsl #3
    ldr     r2, [r3, #FPU_ST + 4]
    ubfx    r2, r2, #20, #11            /* and a float has such an exponent */
    subw    r2, r2, #EXPONENT_FLOAT
    cmp     r2, #253
    bhs     3f
    ldrd    r2, r3, ST0(r3)
    D_X     r2, r3
    D_TO_FLOAT r3
    b       1b
3:  movs    r2, #8 + \group
    b.w     .Lq\p\()_slow
.endm

.macro QUICKS p
    Q_ARITH \p, add, ADD, 0, 0
    Q_ARITH \p, mul, MUL, 0, 1
    Q_ARITH \p, sub, SUB, 0, 4
    Q_ARITH \p, subr, SUB, 1, 5
    Q_STORE \p, fst, 0, 2
    Q_STORE \p, fstp, 1, 3

    QUICK   \p, fld64
    ldr     r2, [r0]
    ldr     r3, [r0, #4]
    ldrb    r0, [r1, #FPU_TOP]
    subs    r0, r0, #1
    and     r0, r0, #7
    strb    r0, [r1, #FPU_TOP]
    add     r12, r1, r0, lsl #3
    strd    r2, r3, ST0(r12)
    Q_IS_DOUBLE r0
    bx      lr

    QUICK   \p, fild32
    ldr     r3, [r0]
    add     r2, r3, #0x1000000          /* has a float so many bits? */
    cmp     r2, #0x2000000
    bls     1f
    movs    r2, #24
    b       .Lq\p\()_slow
    QUICK   \p, fild16
    ldrsh   r3, [r0]
1:  vmov    s0, r3
    vcvt.f32.s32 s0, s0
    vmov    r3, s0
    b       2f
    QUICK   \p, fld32
    ldr     r3, [r0]
2:  ldrb    r12, [r1, #FPU_TOP]
    sub     r12, r12, #1
    and     r12, r12, #7
    strb    r12, [r1, #FPU_TOP]
    add     r0, r1, r12, lsl #2
    movs    r2, #1
    str     r3, [r0, #FPU_F]
    lsl     r2, r2, r12
    ldrb    r3, [r1, #FPU_WIDE]
    bics    r3, r3, r2
    strb    r3, [r1, #FPU_WIDE]
    bx      lr

/* The register at r12 into a double. EQ: it has 80 bits, or is a denormal
 * float, infinite or a NaN. r0, r2, r3 lost */
.Lq\p\()_make:
    sub     r0, r12, r1
    ldrb    r3, [r1, #FPU_WIDE]
    lsrs    r0, r0, #3
    lsrs    r3, r3, r0
    lsls    r3, r3, #31
    bmi     3f
    add     r2, r1, r0, lsl #2
    ldr     r3, [r2, #FPU_F]
    lsls    r2, r3, #1
    beq     1f                          /* (0: the double is r2, r3) */
    lsrs    r2, r2, #24
    sub     r2, r2, #1
    cmp     r2, #254
    bhs     4f
    D_FROM_FLOAT r2, r3, r3
1:  strd    r2, r3, ST0(r12)
    Q_IS_DOUBLE r0                      /* (NE) */
    bx      lr
4:  cmp     r3, r3
    bx      lr
3:  ldrb    r3, [r1, #FPU_TAGW]
    lsrs    r3, r3, r0
    ands    r3, r3, #1
    bx      lr
/* ST0 op ST(i): r5 = i and QUICK_*, r3 = 64 + the group; r4 to r6, lr on the stack */
.Lq\p\()_registers:
    lsls    r2, r5, #31 - 8
    it      mi
    orrmi   r3, r3, #32
    lsls    r2, r5, #31 - 9
    it      mi
    orrmi   r3, r3, #16
    uxtb    r2, r5
    orr     r2, r3, r2, lsl #8
    pop     {r4-r6, lr}
    ldr     r0, [r9, #S_CPU]
/* The function of x87_fast.inl for the code r2 */
.Lq\p\()_slow:
    push    {r1, lr}
    ldr     r3, =x87\p\()_table
    ubfx    r12, r2, #0, #7
    ldr     r3, [r3, r12, lsl #2]
    blx     r3
    pop     {r1, pc}
    .ltorg
.endm

    .section .fast32s.text.x87q, "ax", %progbits
    QUICKS  p
    .section .hfa.x87_text, "ax", %progbits
    QUICKS  r
    TEXT_SECTION
