/* The x87 as fpu.c and fast32_m33.S have it: offsets in struct FPU. */
#ifndef FPU_STATE_H
#define FPU_STATE_H
#define FPU_MODE  0             /* FPSCR with the rounding of CW, and FPU_INEXACT if its results have 24 bits */
#define FPU_INEXACT 16          /* (in FPSCR: with more bits, a float that is not exact is none of them) */
#define FPU_WIDE  4             /* registers that are not in FPU_F; the next byte: more than 24 bits */
#define FPU_TOP   6             /* and FPU_TOP + 1: the rounding of CW */
#define FPU_CW    8
#define FPU_SW    10
#define FPU_F     12            /* the registers as floats */
#define FPU_ST    48            /* as doubles, */
#define FPU_RAW   112           /* with 80 bits (12 bytes each); */
#define FPU_TAGR  208           /* FPU_ST has it, from FPU_RAW; */
#define FPU_TAGW  209           /* FPU_ST has it, and FPU_RAW not */
/* An empty register's value is any: tools/fast16_test wants the same one of all ways to pop */
#ifdef FPU_TEST_POPS
#define FPU_POPPED 0x40800000
#endif
#endif
