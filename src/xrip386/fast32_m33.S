/*
 * fast32: a threaded interpreter for 32-bit protected-mode code (DOS/4GW,
 * PMODE/W, DOS/32A and what else runs flat, without paging), for the
 * Cortex-M33 (docs/FDOS-JIT-architecture.md, section 77; the C side is
 * fast32.inl). fast16_m33.S is its model.
 *
 * It runs only while CS, DS and ES have base 0 (f32_ready()), so an
 * offset is a linear address and a segment override of these does nothing.
 * With another stack segment (sound libraries have a stack of their own in
 * their interrupt handlers) f32_stack() puts other handlers into the tables:
 * fast32_own_stack. The firmware keeps the code, the tables and the state in flash
 * and copies them over the SRAM of the translators (memmap.ld.in, .fast32)
 * when a program first gets there.
 *
 * Registers:
 *   r4  the next x86 byte (host address)    r8  instructions left in the batch
 *   r5  CPU (gprx at 0)                     r9  flags: NZCV, C in the x86 sense
 *   r6  size of extended memory, less a     r10 their result (PF, AF)
 *       margin                              r11 guest memory (host address of 0)
 *   r7  the tables, the state below them    lr  ea_tab (a call reloads it)
 *   r0  address of the operand, r1 ModR/M, r2 opcode or handler, r3 r12 scratch
 *
 * Decoding: op_tab[opcode]; a ModR/M opcode goes on itself with registers,
 * else by ea_tab[modrm], one of 24 address forms, which returns to r2, the
 * handler with a memory operand.
 *
 * Flags: bits 0 and 2 of r9: 8-bit and 16-bit operands (at the top of the
 * word), bit 1: AF is 0; the operands are in X_DST and X_SRC, for AF.
 *
 * With FAST16_JIT hot code becomes traces (fast32_jit.c); what they call is
 * at the end of this file.
 *
 * fast32p_m33.S makes the same once more, with F32_PAGED, for programs that
 * run with paging or whose segments have a base (DPMI). There an offset
 * leads to memory by a table, F32P_PAGES words for 4 KB each:
 *   the host address of offset 0, as that page is mapped, when it may be read
 *   and written, and the next page follows it in the host's memory, too, so
 *   that an operand may cross into that; or 0 or 1: C looks (f32p_read8()...).
 * The first and the last word are always 1: USAT brings all offsets that are
 * not in the table there. Code runs in a piece of memory that is in one
 * piece on the host, too: X_CLO, X_CSIZE, X_CODE (f32p_code()).
 *   r6   the first byte of this instruction (host address): a page fault
 *        comes back to it. No handler changes a guest register before the
 *        last access that can fault.
 *   r11  the table
 */
#include "fast16_jit.h"
#include "../fpu_state.h"
#ifdef F32_PAGED
#define F32_RUN JIT32P_RUN
#define fast32_run fast32p_run
#define fast32_cold fast32p_cold
#define fast32_tables fast32p_tables
#define fast32_x87 fast32p_x87
#define f32_string_near f32p_string
#define f32_divide f32p_divide
#define f32_fpu f32p_fpu
#define f32_in f32p_in
#define f32_out f32p_out
#define f32j_refill f32pj_refill
#define f32j_link f32pj_link
#define f32j_goto f32pj_goto
#define f32j_again f32pj_again
#define f32j_step f32pj_step
#define f32j_in8 f32pj_in8
#define f32j_out8 f32pj_out8
#define f32j_out16 f32pj_out16
#define f32j_div f32pj_div
#define f32j_idiv f32pj_idiv
#define f32j_slow f32pj_slow
#define f32j_miss f32pj_miss
#define f32j_compared f32pj_compared
#define f32j_fld64 f32pj_fld64
#define f32j_x87 f32pj_x87
#define f32j_fld80 f32pj_fld80
#define f32j_fst64 f32pj_fst64
#define f32j_fst80 f32pj_fst80
#else
#define F32_RUN JIT32_RUN
#endif
#define F32_TRACES FAST16_JIT
    .syntax unified
    .thumb
#if defined(__ARM_ARCH_8M_MAIN__)
    .cpu cortex-m33
    .fpu fpv5-sp-d16
#endif

/* CPU */
#define C_FLAGS   40
#define C_INTR    48
#define C_AX 0
#define C_CX 4
#define C_DX 8
#define C_SP 16
#define C_BP 20
/* cpu_state_t */
#define S_IP      0
#define S_FLAGSOP 55
/* the state, below the tables */
#define X_DST     -8
#define X_SRC     -4
#define X_START   -12           /* 0F and 66h: the byte after the first */
#define X_LEFT    -16
#define X_LIMIT   -20
#define X_KIND    -24
#define X_PORTS   -28           /* I/O without a look at the permission map */
#define X_STATE   -32           /* &cpu_state */
#define X_FLAT    -40           /* the byte after the last segment override of this batch, and r8 there */

#define X_WLO     -48           /* where a store needs no look at translated code: from here, */
#define X_WSIZE   -44           /* so many bytes */
#define X_TABLE   -52           /* the traces (jit32_place.slot), or 0 */
#define X_CUT     -56           /* a trace should start at EIP */
#define X_SS      -64           /* the base of the stack segment */
#define X_SM      -68           /* the part of ESP that is the stack pointer */
#define X_SR      -72           /* for the handlers of such a stack: r2, */
#define X_SK      -76           /* and X_SS while LEA has it at 0 */
#define X_FPU     -80           /* struct FPU (fpu_state.h) */
/* F32_PAGED */
#define X_CODE    -84           /* the host address of offset 0, for the code */
#define X_CLO     -92           /* host address: from here, */
#define X_CSIZE   -88           /* so many bytes the code may be */
#define X_AT      -100          /* for a page fault: r6, r8, */
#define X_NZ      -108          /* r9, r10 */
#define X_FRAME   -112          /* sp, for K_RET */
#define X_MEMORY  -120          /* where address 0 is */
#define X_EDGES   -184          /* f32p_edges */
#define X_LENT    -188          /* lent_code */
/* both */
#define X_FPT     -116          /* struct FPU for traces, or something with another word at FPU_WIDE */
/* the frame: what a trace has there */
#define K_NZ      0             /* r9 and r10; bit 3: the operands for AF are in the frame */
#define K_DST     8
#define K_CPU     16
#define K_RET     20            /* the interpreter runs one instruction for a trace: its return address */
#define K_KEPT    24            /* r8 meanwhile */
#define K_FPU     28            /* X_FPT */
#define FRAME     36

#define LOW_DATA  0x9F000       /* conventional memory, read and written directly */
#define LOW_CODE  0x9C000
#define EXT       0x100000
#define T_0F      1024          /* from 80h to BFh */
#define T_EA      1280

/* Rare instructions are in flash (COLD): the room is worth more to traces.
 * Those that programs with paging often have between the traces are in SRAM
 * there, too (WARM): from flash they mostly come through a miss of the cache. */
.set cold, 0
#if defined(NO_PAGING) && defined(__ARM_ARCH_8M_MAIN__)
#ifdef F32_PAGED
#define HOT_TEXT .fast32p.text
#define HOT_DATA .fast32p.data
#else
#define HOT_TEXT .fast32.text
#define HOT_DATA .fast32.data
#endif
#elif defined(F32_PAGED)
#define HOT_TEXT fast32p_text
#define HOT_DATA fast32p_data
#else
#define HOT_TEXT fast32_text
#define HOT_DATA fast32_data
#endif
.macro HOT
    .set cold, 0
    .section HOT_TEXT, "ax", %progbits
.endm
.macro COLD
    .set cold, 1
    .section .text.fast32_cold, "ax", %progbits
.endm
.macro WARM
#ifdef F32_PAGED
    HOT
#endif
.endm
.macro WARM_ENDS
#ifdef F32_PAGED
    .ltorg
    COLD
#endif
.endm
.macro LENT to                  /* a call of C (lent_code.h); r12 is lost */
#ifdef F32_PAGED
    movw    r12, #:lower16:\to
    movt    r12, #:upper16:\to
    ldr     lr, [r7, #X_LENT]
    add     lr, lr, r12
    blx     lr
#else
    bl      \to
#endif
.endm
.macro GO to, op=b              /* a branch or call to .L\to, from both */
    .if cold
    \op\().w .Lcold_\to
    .else
    \op\().w .L\to
    .endif
.endm
    COLD
    .balign 4
    .global fast32_cold
    .thumb_func
    .type fast32_cold, %function
fast32_cold:
    HOT
    .balign 4
    .global fast32_run
    .thumb_func
    .type fast32_run, %function

.macro NEXT
    subs    r8, r8, #1
    GO      batch, bmi
#ifdef F32_PAGED
    mov     r6, r4
#endif
    ldrb    r2, [r4], #1
    ldr     pc, [r7, r2, lsl #2]
.endm
.macro NEXT_                    /* the same, smaller, for rare instructions */
    GO      next
.endm

/* ---- memory: the address in r0 ---- */
#ifdef F32_PAGED
.macro PLACE d, slow            /* \d + r0 is where the operand is */
    usat    \d, #11, r0, asr #12
    ldr     \d, [r11, \d, lsl #2]
#ifdef __ARM_ARCH_8M_MAIN__      /* (shorter: the table is in SRAM, above all of the memory it leads to) */
    cmp     \d, r11
#else
    cmp     \d, #F32P_BAD
#endif
    bhs.w   \slow
.endm
.macro RD ld, name, d
    PLACE   \d, 91f
    \ld     \d, [\d, r0]
#else
.macro RD ld, name, d
    sub     \d, r0, #EXT
    cmp     \d, r6
    bhs.w   91f
    \ld     \d, [r11, r0]
#endif
92:
    .subsection 1
91: GO      read\name, bl
    .ifnc \d, r12
    mov     \d, r12
    .endif
    b.w     92b
    .previous
.endm
.macro RD8 d
    RD      ldrb, 8, \d
.endm
.macro RD16 d
    RD      ldrh, 16, \d
.endm
.macro RD32 d
    RD      ldr, 32, \d
.endm
.macro WR st, name, v           /* r3 and r12 are lost (F32_PAGED: r3), r2 with another v */
#ifdef F32_PAGED
    PLACE   r3, 91f
    \st     \v, [r3, r0]
#else
    ldrd    r3, r12, [r7, #X_WLO]
    subs    r3, r0, r3
    cmp     r3, r12
    bhs.w   91f
    \st     \v, [r11, r0]
#endif
92:
    .subsection 1
91:
    .ifnc \v, r2
    mov     r2, \v
    .endif
    GO      write\name, bl
    b.w     92b
    .previous
.endm
.macro WR8 v=r2
    WR      strb, 8, \v
.endm
.macro WR16 v=r2
    WR      strh, 16, \v
.endm
.macro WR32 v=r2
    WR      str, 32, \v
.endm
.macro PUSHV v                  /* r0 and r3 are lost */
    ldr     r0, [r5, #C_SP]
    subs    r0, r0, #4
    WR32    \v
    str     r0, [r5, #C_SP]
.endm
.macro EIP d, at=r4             /* of host address \at */
#ifdef F32_PAGED
    ldr     \d, [r7, #X_CODE]
    sub     \d, \at, \d
#else
    sub     \d, \at, r11
#endif
.endm
.macro START                    /* r4 is behind the opcode: for .Lfallback_start */
#ifndef F32_PAGED
    str     r4, [r7, #X_START]
#endif
.endm
.macro CAN_FAULT                /* the state for f32p_fault(), before a call of C that accesses memory */
#ifdef F32_PAGED
    strd    r6, r8, [r7, #X_AT]
    strd    r9, r10, [r7, #X_NZ]
#endif
.endm
.macro POPV d                   /* r0 is lost */
    ldr     r0, [r5, #C_SP]
    RD32    \d
    adds    r0, r0, #4
    str     r0, [r5, #C_SP]
.endm

/* ---- registers named by the ModR/M byte in r1 ---- */
.macro GREG d
    ubfx    \d, r1, #3, #3
.endm
.macro EREG d
    and     \d, r1, #7
.endm
.macro G8 d, t                  /* the byte's offset in gprx */
    ubfx    \d, r1, #3, #2
    ubfx    \t, r1, #5, #1
    add     \d, \t, \d, lsl #2
.endm
.macro E8 d, t
    and     \d, r1, #3
    ubfx    \t, r1, #2, #1
    add     \d, \t, \d, lsl #2
.endm
/* Reads the ModR/M byte; goes on here with a register operand, at m with
 * the address of a memory operand. */
.macro MODRM m, far             /* far: m is in the other section */
    ldrb    r1, [r4], #1
    .ifb \far
    adr.w   r2, \m + 1
    .else
    ldr     r2, =\m + 1
    .endif
    cmp     r1, #0xC0
    it      lo
    ldrlo.w pc, [lr, r1, lsl #2]
.endm

/* ---- ALU: r10 = r3 op r12, both with the sign at bit 31 ---- */
.macro KIND bits, more=0
    .if \bits == 8
    add     r9, r9, #(1 + \more)
    .elseif \bits == 16
    add     r9, r9, #(4 + \more)
    .elseif \more
    add     r9, r9, #\more
    .endif
.endm
.macro DO_ADD bits
    adds    r10, r3, r12
    mrs     r9, apsr
    strd    r3, r12, [r7, #X_DST]
    KIND    \bits
.endm
.macro DO_SUB bits
    subs    r10, r3, r12
    mrs     r9, apsr
    strd    r3, r12, [r7, #X_DST]
    eor     r9, r9, #0x20000000
    KIND    \bits
.endm
.macro LOGIC_SET bits           /* C and V 0 */
    mrs     r9, apsr
    and     r9, r9, #0xC0000000
    KIND    \bits, 2
.endm
.macro DO_AND bits
    ands    r10, r3, r12
    LOGIC_SET \bits
.endm
.macro DO_OR bits
    orrs    r10, r3, r12
    LOGIC_SET \bits
.endm
.macro DO_XOR bits
    eors    r10, r3, r12
    LOGIC_SET \bits
.endm
.macro ZERO_FIX bits            /* the bits below the operand took the carry */
    .if \bits != 32
    lsrs    r2, r10, #(32 - \bits)
    ite     eq
    orreq   r9, r9, #0x40000000
    bicne   r9, r9, #0x40000000
    .endif
.endm
.macro DO_ADC bits
    .if \bits == 8
    mvn     r2, #0xFF000000
    orrs    r3, r3, r2          /* the carry goes through */
    .elseif \bits == 16
    movw    r2, #0xFFFF
    orrs    r3, r3, r2
    .endif
    msr     apsr_nzcvq, r9
    adcs    r10, r3, r12
    mrs     r9, apsr
    ZERO_FIX \bits
    strd    r3, r12, [r7, #X_DST]
    KIND    \bits
.endm
.macro DO_SBB bits
    eor     r9, r9, #0x20000000
    msr     apsr_nzcvq, r9
    sbcs    r10, r3, r12
    mrs     r9, apsr
    eor     r9, r9, #0x20000000
    ZERO_FIX \bits
    strd    r3, r12, [r7, #X_DST]
    KIND    \bits
.endm
.macro JUST bits                /* the operands to bit 31 */
    .if \bits != 32
    lsls    r3, r3, #(32 - \bits)
    lsl     r12, r12, #(32 - \bits)
    .endif
.endm
/* the result into the register r0 (its number; its offset for a byte), or
 * to memory; r2 is lost */
.macro REG32
    str     r10, [r5, r0, lsl #2]
.endm
.macro REG16
    lsr     r2, r10, #16
    strh    r2, [r5, r0, lsl #2]
.endm
.macro REG8
    lsr     r2, r10, #24
    strb    r2, [r5, r0]
.endm
.macro MEM32
    WR32    r10
.endm
.macro MEM16
    lsr     r2, r10, #16
    WR16
.endm
.macro MEM8
    lsr     r2, r10, #24
    WR8
.endm

/* Eb,Gb  Gb,Eb  AL,Ib */
.macro ALU8 n, do, w
.Lo_alu\n\()_0:
    MODRM   .Lm_alu\n\()_0
    E8      r0, r2
    G8      r12, r2
    ldrb    r3, [r5, r0]
    ldrb    r12, [r5, r12]
    JUST    8
    \do     8
    .if \w
    REG8
    .endif
    NEXT_
.Lm_alu\n\()_0:
    RD8     r3
    G8      r12, r2
    ldrb    r12, [r5, r12]
    JUST    8
    \do     8
    .if \w
    MEM8
    .endif
    NEXT_
.Lo_alu\n\()_2:
    MODRM   .Lm_alu\n\()_2
    E8      r12, r2
    ldrb    r12, [r5, r12]
93: G8      r0, r2
    ldrb    r3, [r5, r0]
    JUST    8
    \do     8
    .if \w
    REG8
    .endif
    NEXT
.Lm_alu\n\()_2:
    RD8     r12
    b       93b
.Lo_alu\n\()_4:
    ldrb    r12, [r4], #1
    ldrb    r3, [r5, #C_AX]
    movs    r0, #0
    JUST    8
    \do     8
    .if \w
    REG8
    .endif
    NEXT
.endm
/* Ev,Gv  Gv,Ev  eAX,Iv */
.macro ALU n, do, w, bits, ld, op, mem
.L\op\()_alu\n\()_1:
    MODRM   .L\mem\()_alu\n\()_1
    EREG    r0
    GREG    r12
    \ld     r3, [r5, r0, lsl #2]
    \ld     r12, [r5, r12, lsl #2]
    JUST    \bits
    \do     \bits
    .if \w
    REG\bits
    .endif
    NEXT
.L\mem\()_alu\n\()_1:
    RD\bits r3
    GREG    r12
    \ld     r12, [r5, r12, lsl #2]
    JUST    \bits
    \do     \bits
    .if \w
    MEM\bits
    .endif
    NEXT
.L\op\()_alu\n\()_3:
    MODRM   .L\mem\()_alu\n\()_3
    EREG    r12
    \ld     r12, [r5, r12, lsl #2]
93: GREG    r0
    \ld     r3, [r5, r0, lsl #2]
    JUST    \bits
    \do     \bits
    .if \w
    REG\bits
    .endif
    NEXT
.L\mem\()_alu\n\()_3:
    RD\bits r12
    b       93b
.L\op\()_alu\n\()_5:
    .if \bits == 32
    ldr     r12, [r4], #4
    .else
    ldrh    r12, [r4], #2
    .endif
    \ld     r3, [r5, #C_AX]
    movs    r0, #0
    JUST    \bits
    \do     \bits
    .if \w
    REG\bits
    .endif
    NEXT
.endm

.macro ENTER                    /* (traces have x87 registers and more in s16 to s31) */
    push    {r4-r11, lr}
#if F32_TRACES
    vpush   {s16-s31}
#endif
    sub     sp, sp, #FRAME
.endm
.macro RETURN
    add     sp, sp, #FRAME
#if F32_TRACES
    vpop    {s16-s31}
#endif
    pop     {r4-r11, pc}
.endm
.macro NO_TRACE                 /* r2 and r3 are lost */
    movs    r3, #0
    str     r3, [r7, #X_CUT]
    str     r3, [sp, #K_RET]
    ldr     r3, [r7, #X_FPT]
    str     r3, [sp, #K_FPU]
.endm
.macro LOOK                     /* is there a trace for EIP r0, at host address r4? */
.Llook:
    ldr     r1, [r7, #X_TABLE]
    cmp     r1, #0
    beq.w   .Lnext
    ldr     r2, =jit32_place
    ldr     r2, [r2, #8]
    eor     r3, r0, r0, lsr #JIT16_COUNT_BITS
    ands    r2, r2, r3
    add     r1, r1, r2, lsl #3
    .rept JIT16_PROBES
    ldrd    r2, r12, [r1], #8
    cmp     r2, r0
    beq.w   .Lj_enter
    adds    r2, r2, #1          /* EMPTY */
    beq     2f
    .endr
2:
    ldr     r1, [r7, #X_TABLE]  /* no: how often is there a jump to it? */
    ubfx    r2, r3, #0, #JIT16_COUNT_BITS
    subs    r2, r2, #(1 << JIT16_COUNT_BITS)
    ldrb    r3, [r1, r2]
    adds    r3, r3, #1
    strb    r3, [r1, r2]
    lsls    r3, r3, #24
    beq.w   .Lj_cut
.endm
.macro TRACE_LEFT               /* the interpreter ran an instruction for a trace, and stops: r8 */
#if F32_TRACES
    ldr     r0, [sp, #K_RET]
    cbz     r0, 1f
    adds    r0, r0, #4
    bl      jit32_rest          /* the trace had so many instructions left */
    ldr     r1, [sp, #K_KEPT]
    add     r0, r0, r1
    add     r8, r8, r0
1:
#endif
.endm

#ifdef F32_PAGED
/* ---- entry: r0 = instructions, r1 = CPU, r2 = the table, r3 = ports ---- */
fast32_run:
    ENTER
    mov     r5, r1
    mov     r11, r2
    ldr     r7, =fast32_tables
    str     r0, [r7, #X_LIMIT]
    str     r0, [r7, #X_LEFT]
    str     r3, [r7, #X_PORTS]
    str     sp, [r7, #X_FRAME]
    NO_TRACE
    bl      .Lflags_in
    add     lr, r7, #T_EA
    mov     r8, #0
    ldr     r3, [r7, #X_STATE]
    ldr     r0, [r3, #S_IP]
.Lgoto:                         /* to EIP r0 */
    ldr     r3, [r7, #X_CODE]
    ldrd    r2, r12, [r7, #X_CLO]
    add     r4, r3, r0
    subs    r2, r4, r2
    cmp     r2, r12
    bhs     .Lgo_far
#if F32_TRACES
    LOOK
#endif
.Lnext:
    NEXT
.Lgo_out:
    EIP     r0
.Lgo_far:                       /* EIP r0 is not in this piece of code */
    push    {r0, lr}
    LENT    f32p_code
    mov     r4, r0
    pop     {r0, lr}
    cbz     r4, .Lleave
#if F32_TRACES
    b       .Llook
#else
    NEXT
#endif

.Lbatch:
    ldr     r1, [r7, #X_LEFT]
    mov     r8, #0
    EIP     r0
#if F32_TRACES
    ldr     r3, [sp, #K_RET]
    cmp     r3, #0
    bne.w   .Lj_stepped
#endif
    cbz     r1, .Lleave
    ldrd    r2, r12, [r7, #X_CLO]
    subs    r2, r4, r2
    cmp     r2, r12
    bhs     .Lgo_far
    ldrb    r3, [r5, #C_INTR]
    cbz     r3, 1f
    ldr     r3, [r5, #C_FLAGS]
    lsls    r3, r3, #22         /* IF */
    bmi     .Lleave
1:  cmp     r1, #64
    ite     hi
    movhi   r8, #64
    movls   r8, r1
    sub     r1, r1, r8
    str     r1, [r7, #X_LEFT]
    NEXT

.Lfallback_start:
.Lfallback:
    add     r8, r8, #1          /* counted, not run */
    EIP     r0, r6
.Lleave:                        /* EIP in r0 */
    ldr     r3, [r7, #X_STATE]
    str     r0, [r3, #S_IP]
    TRACE_LEFT
    bl      .Lflags_out
    ldr     r0, [r7, #X_LIMIT]
    ldr     r1, [r7, #X_LEFT]
    subs    r0, r0, r1
    sub     r0, r0, r8
    RETURN
#else
/* ---- entry: r0 = instructions, r1 = CPU, r2 = extended memory, r3 = ports ---- */
fast32_run:
    ENTER
    mov     r5, r1
    sub     r6, r2, #0x4000
    ldr     r7, =fast32_tables
    mov     r11, #0x11000000
    str     r0, [r7, #X_LIMIT]
    str     r0, [r7, #X_LEFT]
    str     r3, [r7, #X_PORTS]
    NO_TRACE
    bl      .Lflags_in
    add     lr, r7, #T_EA
    mov     r8, #0
    ldr     r3, [r7, #X_STATE]
    ldr     r0, [r3, #S_IP]
.Lgoto:                         /* to EIP r0 */
    sub     r3, r0, #EXT
    cmp     r3, r6
    bhs     1f
    add     r4, r11, r0
#if F32_TRACES
    LOOK
#endif
.Lnext:
    NEXT
1:  cmp     r0, #LOW_CODE
    bhs     .Lleave
    add     r4, r11, r0
    NEXT

.Lbatch:
    ldr     r1, [r7, #X_LEFT]
    sub     r0, r4, r11
    mov     r8, #0
#if F32_TRACES
    ldr     r3, [sp, #K_RET]
    cmp     r3, #0
    bne.w   .Lj_stepped
#endif
    cbz     r1, .Lleave
    str     r8, [r7, #X_FLAT]
    sub     r3, r0, #EXT
    cmp     r3, r6
    blo     2f
    cmp     r0, #LOW_CODE
    bhs     .Lleave
2:  ldrb    r3, [r5, #C_INTR]
    cbz     r3, 1f
    ldr     r3, [r5, #C_FLAGS]
    lsls    r3, r3, #22         /* IF */
    bmi     .Lleave
1:  cmp     r1, #64
    ite     hi
    movhi   r8, #64
    movls   r8, r1
    sub     r1, r1, r8
    str     r1, [r7, #X_LEFT]
    NEXT

.Lfallback_start:               /* after 0F or 66h */
    ldr     r4, [r7, #X_START]
.Lfallback:                     /* the opcode is read */
    ldrd    r3, r12, [r7, #X_FLAT]
    subs    r4, r4, #1
    cmp     r3, r4
    it      eq
    cmpeq   r12, r8             /* (not of an earlier instruction) */
    it      eq
    subeq   r4, r4, #1          /* with its override: a fault pushes this EIP */
    add     r8, r8, #1          /* counted, not run */
    sub     r0, r4, r11
.Lleave:                        /* EIP in r0 */
    ldr     r3, [r7, #X_STATE]
    str     r0, [r3, #S_IP]
    TRACE_LEFT
    bl      .Lflags_out
    ldr     r0, [r7, #X_LIMIT]
    ldr     r1, [r7, #X_LEFT]
    subs    r0, r0, r1
    sub     r0, r0, r8
    RETURN
#endif
    .ltorg

#ifdef F32_PAGED
    .global fast32p_sync        /* (CPU): EFLAGS as CAN_FAULT had the flags */
    .thumb_func
    .type fast32p_sync, %function
fast32p_sync:
    push    {r4-r11, lr}
    mov     r5, r0
    ldr     r7, =fast32_tables
    ldrd    r9, r10, [r7, #X_NZ]
    bl      .Lflags_out
    pop     {r4-r11, pc}
#endif

.Lflags_out:                    /* into EFLAGS */
    ldr     r0, [r5, #C_FLAGS]
    movw    r2, #0x8D5
    bics    r0, r0, r2
    ubfx    r2, r9, #29, #1
    orrs    r0, r0, r2          /* CF */
    lsr     r2, r9, #24
    and     r2, r2, #0xC0
    orrs    r0, r0, r2          /* SF, ZF */
    ubfx    r2, r9, #28, #1
    orr     r0, r0, r2, lsl #11 /* OF */
    and     r12, r9, #4         /* where the operand is */
    lsls    r2, r9, #31
    ite     ne
    movne   r12, #24
    lsleq   r12, r12, #2
    lsr     r2, r10, r12
    uxtb    r2, r2
    eor     r2, r2, r2, lsr #4
    and     r2, r2, #15
    movw    r1, #0x9669         /* even parity */
    lsrs    r1, r1, r2
    and     r1, r1, #1
    orr     r0, r0, r1, lsl #2  /* PF */
    lsls    r2, r9, #30
    bmi     1f
    ldrd    r2, r3, [r7, #X_DST]
    eor     r2, r2, r10
    eors    r2, r2, r3
    lsr     r2, r2, r12
    and     r2, r2, #0x10
    orrs    r0, r0, r2          /* AF */
1:  str     r0, [r5, #C_FLAGS]
    ldr     r3, [r7, #X_STATE]
    movs    r1, #0
    strb    r1, [r3, #S_FLAGSOP]
    bx      lr

.Lflags_in:                     /* from EFLAGS, or XRIP's lazy flags */
    ldr     r3, [r7, #X_STATE]
    ldrb    r0, [r3, #S_FLAGSOP]
    cbz     r0, 1f
    push    {r3, lr}
    bl      resolve_flags
    pop     {r3, lr}
1:  ldr     r0, [r5, #C_FLAGS]
    and     r9, r0, #0xC0
    lsl     r9, r9, #24
    bfi     r9, r0, #29, #1     /* CF */
    lsrs    r1, r0, #11
    bfi     r9, r1, #28, #1     /* OF */
    tst     r0, #4
    ite     ne
    movne   r10, #0
    moveq   r10, #1
    and     r2, r0, #0x10
    movs    r3, #0
    strd    r2, r3, [r7, #X_DST]
    bx      lr

/* ---- prefixes ---- */
.Lp_flat:                       /* ES CS SS DS: base 0 */
#ifndef F32_PAGED
    strd    r4, r8, [r7, #X_FLAT]
#endif
    ldrb    r2, [r4], #1
    ldr     pc, [r7, r2, lsl #2]
.Lp_66:
    START
    ldr     r3, =fast32_table_66
    ldrb    r2, [r4], #1
    ldr     pc, [r3, r2, lsl #2]
.Lp_0f:
    START
    ldrb    r2, [r4], #1
    sub     r3, r2, #0x80
    cmp     r3, #0x40
    bhs     .Lfallback_start
    add     r3, r7, r3, lsl #2
    ldr     pc, [r3, #T_0F]
    .ltorg

/* ---- addresses ---- */
.macro EA_REG n, at
.Lea\n\()_0:
    ldr     r0, [r5, #\at]
    bx      r2
.Lea\n\()_1:
    ldr     r3, [r5, #\at]
    ldrsb   r0, [r4], #1
    add     r0, r0, r3
    bx      r2
.Lea\n\()_2:
    ldr     r3, [r5, #\at]
    ldr     r0, [r4], #4
    add     r0, r0, r3
    bx      r2
.endm
    EA_REG  0, 0
    EA_REG  1, 4
    EA_REG  2, 8
    EA_REG  3, 12
    EA_REG  5, 20
    EA_REG  6, 24
    EA_REG  7, 28
.Lea_disp:
    ldr     r0, [r4], #4
    bx      r2
.macro EA_SIB m
    .balign 4
.Lea4_\m:
    ldrb    r3, [r4], #1
    ubfx    r12, r3, #3, #3
    and     r0, r3, #7
    cmp     r12, #4
    beq     2f
    lsr     r3, r3, #6
    ldr     r12, [r5, r12, lsl #2]
    .if \m == 0
    cmp     r0, #5
    beq     3f
    .endif
    ldr     r0, [r5, r0, lsl #2]
    lsl     r12, r12, r3
    add     r0, r0, r12
1:  .if \m == 1
    ldrsb   r12, [r4], #1
    add     r0, r0, r12
    .elseif \m == 2
    ldr     r12, [r4], #4
    add     r0, r0, r12
    .endif
    bx      r2
2:  .if \m == 0                 /* no index */
    cmp     r0, #5
    beq     .Lea_disp
    .endif
    ldr     r0, [r5, r0, lsl #2]
    lsrs    r3, r3, #6
    lsls    r0, r0, r3          /* (as XRIP has it: the base is scaled) */
    b       1b
3:  .if \m == 0                 /* no base */
    ldr     r0, [r4], #4
    lsl     r12, r12, r3
    add     r0, r0, r12
    bx      r2
    .endif
.endm
    EA_SIB  0
    EA_SIB  1
    EA_SIB  2

/* ---- ALU ---- */
    ALU     0, DO_ADD, 1, 32, ldr, o, m
    ALU     5, DO_SUB, 1, 32, ldr, o, m
    ALU     7, DO_SUB, 0, 32, ldr, o, m
    ALU     4, DO_AND, 1, 32, ldr, o, m
    ALU     1, DO_OR,  1, 32, ldr, o, m
    ALU     6, DO_XOR, 1, 32, ldr, o, m
/* 80, 81, 83: the immediate in r12 */
.macro GROUP1 bits, store
    ubfx    r2, r1, #3, #3
    JUST    \bits
    tbb     [pc, r2]
94: .byte   (80f - 94b) / 2, (81f - 94b) / 2, (82f - 94b) / 2, (83f - 94b) / 2
    .byte   (84f - 94b) / 2, (85f - 94b) / 2, (86f - 94b) / 2, (87f - 94b) / 2
80: DO_ADD  \bits
    b       95f
81: DO_OR   \bits
    b       95f
82: DO_ADC  \bits
    b       95f
83: DO_SBB  \bits
    b       95f
84: DO_AND  \bits
    b       95f
85: DO_SUB  \bits
    b       95f
86: DO_XOR  \bits
95: \store
    NEXT
87: DO_SUB  \bits
    NEXT
.endm
.Lo_83:
    MODRM   .Lm_83
    EREG    r0
    ldrsb   r12, [r4], #1
2:  ldr     r3, [r5, r0, lsl #2]
    GROUP1  32, REG32
.Lo_81:
    MODRM   .Lm_81
    EREG    r0
    ldr     r12, [r4], #4
    b       2b
.Lm_83:
    RD32    r3
    ldrsb   r12, [r4], #1
2:  GROUP1  32, MEM32
.Lm_81:
    RD32    r3
    ldr     r12, [r4], #4
    b       2b
/* ---- TEST, XCHG, MOV, LEA ---- */
.Lo_85:
    MODRM   .Lm_85
    EREG    r3
    ldr     r3, [r5, r3, lsl #2]
2:  GREG    r12
    ldr     r12, [r5, r12, lsl #2]
    DO_AND  32
    NEXT
.Lm_85:
    RD32    r3
    b       2b
.Lo_89:
    MODRM   .Lm_89
    GREG    r3
    EREG    r0
    ldr     r3, [r5, r3, lsl #2]
    str     r3, [r5, r0, lsl #2]
.Lo_nop:
    NEXT
.Lm_89:
    GREG    r2
    ldr     r2, [r5, r2, lsl #2]
    WR32
    NEXT
.Lo_8b:
    MODRM   .Lm_8b
    EREG    r3
    GREG    r0
    ldr     r3, [r5, r3, lsl #2]
    str     r3, [r5, r0, lsl #2]
    NEXT
.Lm_8b:
    RD32    r3
    GREG    r1
    str     r3, [r5, r1, lsl #2]
    NEXT
.Lo_88:
    MODRM   .Lm_88
    G8      r3, r2
    E8      r0, r2
    ldrb    r3, [r5, r3]
    strb    r3, [r5, r0]
    NEXT
.Lm_88:
    G8      r2, r3
    ldrb    r2, [r5, r2]
    WR8
    NEXT
.Lo_8a:
    MODRM   .Lm_8a
    E8      r3, r2
    G8      r0, r2
    ldrb    r3, [r5, r3]
    strb    r3, [r5, r0]
    NEXT
.Lm_8a:
    RD8     r3
    G8      r0, r2
    strb    r3, [r5, r0]
    NEXT
.Lw_89:
    MODRM   .Lv_89
    GREG    r3
    EREG    r0
    ldrh    r3, [r5, r3, lsl #2]
    strh    r3, [r5, r0, lsl #2]
    NEXT_
.Lv_89:
    GREG    r2
    ldrh    r2, [r5, r2, lsl #2]
    WR16
    NEXT
.Lw_8b:
    MODRM   .Lv_8b
    EREG    r3
    ldrh    r3, [r5, r3, lsl #2]
2:  GREG    r0
    strh    r3, [r5, r0, lsl #2]
    NEXT
.Lv_8b:
    RD16    r3
    b       2b
.Lo_8d:
    MODRM   .Lm_8d
    b.w     .Lundo_modrm        /* #UD */
.Lm_8d:
    GREG    r1
    str     r0, [r5, r1, lsl #2]
    NEXT
.Lundo_modrm:                   /* opcode and ModR/M are read, no more */
    subs    r4, r4, #1
    b.w     .Lfallback
.Lo_c7:
    MODRM   .Lm_c7
    EREG    r0
    ldr     r3, [r4], #4
    str     r3, [r5, r0, lsl #2]
    NEXT_
.Lm_c7:
    ldr     r2, [r4], #4
    WR32
    NEXT
.Lo_c6:
    MODRM   .Lm_c6
    E8      r0, r2
    ldrb    r3, [r4], #1
    strb    r3, [r5, r0]
    NEXT_
.Lm_c6:
    ldrb    r2, [r4], #1
    WR8
    NEXT
.Lo_mov32:
    and     r2, r2, #7
    ldr     r3, [r4], #4
    str     r3, [r5, r2, lsl #2]
    NEXT
.Lo_mov8:
    ubfx    r0, r2, #2, #1
    and     r2, r2, #3
    add     r0, r0, r2, lsl #2
    ldrb    r3, [r4], #1
    strb    r3, [r5, r0]
    NEXT
.Lo_a0:
    ldr     r0, [r4], #4
    RD8     r3
    strb    r3, [r5, #C_AX]
    NEXT
.Lo_a1:
    ldr     r0, [r4], #4
    RD32    r3
    str     r3, [r5, #C_AX]
    NEXT
.Lo_a2:
    ldr     r0, [r4], #4
    ldrb    r2, [r5, #C_AX]
    WR8
    NEXT
.Lo_a3:
    ldr     r0, [r4], #4
    ldr     r2, [r5, #C_AX]
    WR32
    NEXT
/* MOVZX, MOVSX */
.macro EXTEND name, ld, size, sx
.Lt_\name:
    MODRM   .Lu_\name
    .if \size == 8
    E8      r3, r2
    \ld     r3, [r5, r3]
    .else
    EREG    r3
    \ld     r3, [r5, r3, lsl #2]
    .endif
    GREG    r0
    str     r3, [r5, r0, lsl #2]
    NEXT
.Lu_\name:
#ifdef F32_PAGED
    PLACE   r3, 91f
    \ld     r3, [r3, r0]
#else
    sub     r3, r0, #EXT
    cmp     r3, r6
    bhs.w   91f
    \ld     r3, [r11, r0]
#endif
92: GREG    r0
    str     r3, [r5, r0, lsl #2]
    NEXT
    .subsection 1
91: bl      .Lread\size
    \sx     r3, r12
    b.w     92b
    .previous
.endm
    EXTEND  b6, ldrb, 8, uxtb
    EXTEND  b7, ldrh, 16, uxth
    EXTEND  be, ldrsb, 8, sxtb
    EXTEND  bf, ldrsh, 16, sxth
/* ---- the stack ---- */
.irp n, 0, 1, 2, 3, 4, 5, 6, 7
.Lo_push\n:
    ldr     r2, [r5, #4 * \n]
    .if \n == 0
.Lpush2:
    .endif
    PUSHV   r2
    NEXT
.Lo_pop\n:
    POPV    r2
    str     r2, [r5, #4 * \n]
    NEXT
.endr
.Lo_push_iv:
    ldr     r2, [r4], #4
    PUSHV   r2
    NEXT
.Lo_push_ib:
    ldrsb   r2, [r4], #1
    PUSHV   r2
    NEXT
.Lo_leave:
    ldr     r0, [r5, #C_BP]
    RD32    r2
    adds    r0, r0, #4
    str     r2, [r5, #C_BP]
    str     r0, [r5, #C_SP]
    NEXT
/* ---- INC, DEC: CF stays ---- */
.macro INCDEC op, bits
    .if \bits == 8
    mov     r12, #0x1000000
    lsls    r3, r3, #24
    .elseif \bits == 16
    mov     r12, #0x10000
    lsls    r3, r3, #16
    .else
    mov     r12, #1
    .endif
    \op     r10, r3, r12
    mrs     r2, apsr
    strd    r3, r12, [r7, #X_DST]
    and     r9, r9, #0x20000000
    bic     r2, r2, #0x20000000
    orr     r9, r9, r2
    KIND    \bits
.endm
.Lo_inc:
    and     r0, r2, #7
    ldr     r3, [r5, r0, lsl #2]
    INCDEC  adds, 32
    REG32
    NEXT
.Lo_dec:
    and     r0, r2, #7
    ldr     r3, [r5, r0, lsl #2]
    INCDEC  subs, 32
    REG32
    NEXT
/* ---- transfers ---- */
.Lo_call:
    ldr     r12, [r4], #4
    EIP     r2
    add     r4, r4, r12
    PUSHV   r2
.Lcheck:                        /* r4 was moved: is it in memory? */
#ifdef F32_PAGED
    ldrd    r2, r12, [r7, #X_CLO]
    subs    r2, r4, r2
    cmp     r2, r12
    bhs.w   .Lgo_out
#if F32_TRACES
    EIP     r0
    b.w     .Llook
#else
    NEXT
#endif
#else
    sub     r0, r4, r11
    b.w     .Lgoto
#endif
.Lo_ret:
    POPV    r1
    mov     r0, r1
    b.w     .Lgoto
.Lo_ret_iw:
    ldrh    r2, [r4]
    POPV    r1
    ldr     r3, [r5, #C_SP]
    add     r3, r3, r2
    str     r3, [r5, #C_SP]
    mov     r0, r1
    b.w     .Lgoto
.Lo_jmp8:
    ldrsb   r0, [r4], #1
    b       .Ltaken
.Lo_jmp32:
    ldr     r0, [r4], #4
.Ltaken:
    add     r4, r4, r0
    b       .Lcheck

/* Jcc: short and near */
.macro JCC n, cond
.Lo_j\n:
    msr     apsr_nzcvq, r9
    ldrsb   r0, [r4], #1
    b\cond\().w .Ltaken
    NEXT
.Lt_j\n:
    msr     apsr_nzcvq, r9
    ldr     r0, [r4], #4
    b\cond\().w .Ltaken
    NEXT
.endm
.macro JCZ n, cond              /* C or Z */
.Lo_j\n:
    tst     r9, #0x60000000
    ldrsb   r0, [r4], #1
    b\cond\().w .Ltaken
    NEXT
.Lt_j\n:
    tst     r9, #0x60000000
    ldr     r0, [r4], #4
    b\cond\().w .Ltaken
    NEXT
.endm
    JCC     0, vs
    JCC     1, vc
    JCC     2, cs
    JCC     3, cc
    JCC     4, eq
    JCC     5, ne
    JCZ     6, ne
    JCZ     7, eq
    JCC     8, mi
    JCC     9, pl
    JCC     c, lt
    JCC     d, ge
    JCC     e, le
    JCC     f, gt
.Lo_loop:
    ldr     r1, [r5, #C_CX]
    ldrsb   r0, [r4], #1
    subs    r1, r1, #1
    str     r1, [r5, #C_CX]
    bne.w   .Ltaken
    NEXT
/* ---- shifts and rotates: value r3, count r12, r0 the place ---- */
.macro SHIFT bits, store        /* the result in r2 */
    ands    r12, r12, #31
    beq     96f
    ubfx    r1, r1, #3, #3
    tbb     [pc, r1]
94: .byte   (80f - 94b) / 2, (81f - 94b) / 2, (82f - 94b) / 2, (83f - 94b) / 2
    .byte   (84f - 94b) / 2, (85f - 94b) / 2, (84f - 94b) / 2, (87f - 94b) / 2
84:                             /* SHL: V = C ^ N */
    .if \bits != 32
    lsls    r3, r3, #(32 - \bits)
    .endif
    lsls    r10, r3, r12
    mrs     r9, apsr
    eor     r2, r9, r9, lsl #2
    lsrs    r2, r2, #31
    bfi     r9, r2, #28, #1
    KIND    \bits, 2
    .if \bits == 32
    mov     r2, r10
    .else
    lsr     r2, r10, #(32 - \bits)
    .endif
    \store
    NEXT
85: lsrs    r2, r3, r12         /* SHR: V = the sign, by one */
    mrs     r9, apsr
    cmp     r12, #1
    ite     eq
    lsreq   r3, r3, #(\bits - 1)
    movne   r3, #0
    b       86f
87: .if \bits == 8              /* SAR: V = 0 */
    sxtb    r3, r3
    .elseif \bits == 16
    sxth    r3, r3
    .endif
    asrs    r2, r3, r12
    mrs     r9, apsr
    movs    r3, #0
86: bfi     r9, r3, #28, #1
    KIND    \bits, 2
    .if \bits == 32
    mov     r10, r2
    .else
    lsl     r10, r2, #(32 - \bits)
    .endif
95: \store
    NEXT
80: rsb     r12, r12, #32       /* ROL */
    .if \bits == 8
    orr     r3, r3, r3, lsl #8
    .endif
    .if \bits != 32
    orr     r3, r3, r3, lsl #16
    .endif
    ror     r2, r3, r12
    .if \bits == 8
    uxtb    r2, r2
    .elseif \bits == 16
    uxth    r2, r2
    .endif
    and     r1, r2, #1
    eor     r3, r1, r2, lsr #(\bits - 1)
    b       88f
81: .if \bits == 8              /* ROR */
    orr     r3, r3, r3, lsl #8
    .endif
    .if \bits != 32
    orr     r3, r3, r3, lsl #16
    .endif
    ror     r2, r3, r12
    .if \bits == 8
    uxtb    r2, r2
    .elseif \bits == 16
    uxth    r2, r2
    .endif
    lsrs    r1, r2, #(\bits - 1)
    b       89f
82: cmp     r12, #1             /* RCL */
    bne     97f
    ubfx    r1, r9, #29, #1
    orr     r2, r1, r3, lsl #1
    lsrs    r1, r3, #(\bits - 1)
    ubfx    r3, r2, #(\bits - 1), #1
    eors    r3, r3, r1
    b       88f
83: cmp     r12, #1             /* RCR */
    bne     98f
    ubfx    r1, r9, #29, #1
    lsls    r1, r1, #(\bits - 1)
    orr     r2, r1, r3, lsr #1
    and     r1, r3, #1
89: ubfx    r3, r2, #(\bits - 1), #1    /* V: the two top bits differ; C in r1 */
    eor     r3, r3, r2, lsr #(\bits - 2)
    and     r3, r3, #1
88: orr     r3, r3, r1, lsl #1
    bfi     r9, r3, #28, #2     /* C and V, the rest stays */
    b       95b
97: movs    r1, #2
    b       99f
98: movs    r1, #3
99: movs    r2, #\bits          /* by more than one: XRIP's */
    .if cold
    bl      .Lrotate
    .else
    bl      .Lhot_rotate
    .endif
    b       95b
96: mov     r2, r3
    b       95b
.endm
.macro PUT32
    str     r2, [r5, r0, lsl #2]
.endm
.macro PUT16
    strh    r2, [r5, r0, lsl #2]
.endm
.macro PUT8
    strb    r2, [r5, r0]
.endm
.Lo_c1:
    MODRM   .Lm_c1
    EREG    r0
    ldrb    r12, [r4], #1
2:  ldr     r3, [r5, r0, lsl #2]
    SHIFT   32, PUT32
.Lo_d1:
    MODRM   .Lm_d1
    EREG    r0
    mov     r12, #1
    b       2b
.Lo_d3:
    MODRM   .Lm_d3
    EREG    r0
    ldrb    r12, [r5, #C_CX]
    b       2b
/* ---- F6, F7: TEST NOT NEG MUL IMUL DIV IDIV; IMUL ---- */
.macro MUL_CV                   /* C = V = NE */
    ite     ne
    movne   r3, #3
    moveq   r3, #0
    bfi     r9, r3, #28, #2
.endm
.macro IMUL_END                 /* r3 * r12 into Gv */
    GREG    r0
    smull   r2, r3, r3, r12
    str     r2, [r5, r0, lsl #2]
    cmp     r3, r2, asr #31
    MUL_CV
    NEXT
.endm
.Lt_af:
    MODRM   .Lu_af
    EREG    r3
    ldr     r3, [r5, r3, lsl #2]
2:  GREG    r12
    ldr     r12, [r5, r12, lsl #2]
3:  IMUL_END
.Lu_af:
    RD32    r3
    b       2b
.Lo_69:
    MODRM   .Lm_69
    EREG    r3
    ldr     r3, [r5, r3, lsl #2]
2:  ldr     r12, [r4], #4
    b       3b
.Lm_69:
    RD32    r3
    b       2b
.Lo_6b:
    MODRM   .Lm_6b
    EREG    r3
    ldr     r3, [r5, r3, lsl #2]
2:  ldrsb   r12, [r4], #1
    b       3b
.Lm_6b:
    RD32    r3
    b       2b

/* ---- the rest ---- */
.Lo_cwde:
    ldrsh   r3, [r5, #C_AX]
    str     r3, [r5, #C_AX]
    NEXT
.Lo_cdq:
    ldr     r3, [r5, #C_AX]
    asrs    r3, r3, #31
    str     r3, [r5, #C_DX]
    NEXT
/* ---- calls of the C side ---- */
#ifdef F32_PAGED
/* f32p_edge() for four bytes at r0; r3 = 2 to read, 0 to write. EQ: they are
 * at r12 + r0. r1 and r3 are lost. */
.macro EDGE
    lsrs    r1, r0, #12
    eor     r12, r1, r1, lsr #4
    and     r12, r12, #15
    add     r12, r7, r12, lsl #2
    ldr     r12, [r12, #X_EDGES]
    eor     r1, r12, r1, lsl #2
    orrs    r1, r1, r3
    uxth    r1, r1
    ubfx    r3, r0, #0, #12
    adds    r3, r3, #3
    subs    r1, r1, #3
    orrs    r1, r1, r3, lsr #12
    lsr     r12, r12, #16
    ldr     r3, [r7, #X_MEMORY]
    sub     r12, r12, r0, lsr #12
    add     r12, r3, r12, lsl #12
    bx      lr
.endm
.macro READER where, name, ld
.L\where\()read\name:          /* r12 = [r0], the others stay */
    .if \name == 32
    push    {r1, r3, lr}
    movs    r3, #2
    bl      .Ledge
    bne     1f
    ldr     r12, [r12, r0]
    add     lr, r7, #T_EA
    pop     {r1, r3, pc}
1:  pop     {r1, r3, lr}
    .endif
    push    {r0-r3, r12, lr}
    CAN_FAULT
    LENT    f32p_read\name
    str     r0, [sp, #16]
    b       .L\where\()pop_call
.endm
.macro WRITER where, name, st, ext
.L\where\()write\name:         /* [r0] = r2; r12 stays, too (XCHG) */
    .if \name == 32
    push    {r1, r3, r12, lr}
    movs    r3, #0
    bl      .Ledge
    bne     1f
    str     r2, [r12, r0]
    add     lr, r7, #T_EA
    pop     {r1, r3, r12, pc}
1:  pop     {r1, r3, r12, lr}
    .endif
    push    {r0-r3, r12, lr}
    CAN_FAULT
    \ext    r1, r2
    LENT    f32p_write\name
    b       .L\where\()pop_call
.endm
#else
.macro READER where, name, ld
.L\where\()read\name:          /* r12 = [r0], the others stay */
    cmp     r0, #LOW_DATA
    bhs     1f
    push    {lr}
    \ld     r12, [r11, r0]
    add     lr, r7, #T_EA
    pop     {pc}
1:  push    {r0-r3, r12, lr}
    bl      f32_read\name
    str     r0, [sp, #16]
    b       .L\where\()pop_call
.endm
#if XLAT
/* To \dirty unless \size bytes at address \a are in extended memory and not
 * in a 64-byte block with translated code (xlat_code_map). \t and \u are lost. */
.macro CLEAN a, size, t, u, dirty
    sub     \t, \a, #EXT
    cmp     \t, r6
    bhs     \dirty
    .if \size > 1
    and     \t, \a, #63
    cmp     \t, #(64 - \size)
    bhi     \dirty
    .endif
    ldr     \u, =xlat_code_map
    ubfx    \t, \a, #9, #11
    ldrb    \u, [\u, \t]
    ubfx    \t, \a, #6, #3
    lsr     \u, \u, \t
    tst     \u, #1
    bne     \dirty
.endm
#endif
.macro WRITER where, name, st, ext
.L\where\()write\name:         /* [r0] = r2 */
    cmp     r0, #LOW_DATA
    bhs     1f
3:  push    {lr}
    \st     r2, [r11, r0]
    add     lr, r7, #T_EA
    pop     {pc}
1:
#if XLAT
    CLEAN   r0, (\name / 8), r3, r12, 4f
    b       3b
4:
#endif
    .if \name == 8              /* r3 and r12 are lost: one store to the VGA's planes */
    ldr     r12, =vga_direct
    sub     r3, r0, #0xA0000
    push    {r1, lr}
    ldrd    r1, r12, [r12]
    cmp     r3, #0x10000
    it      lo
    cmplo   r1, #1
    blo     2f                  /* (no base) */
    cmp     r3, #0x10000
    bhs     2f
    lsls    r3, r3, r12
    cmp     r3, #0x31000        /* VGA_LENT_FROM */
    bhs     2f
    strb    r2, [r1, r3]
    add     lr, r7, #T_EA
    pop     {r1, pc}
2:  pop     {r1, lr}
    .endif
    push    {r0-r3, r12, lr}
    \ext    r1, r2
    bl      f32_write\name
    b       .L\where\()pop_call
.endm
#endif
.macro CALLS where              /* (lr is ea_tab again) */
    READER  \where, 8, ldrb
    READER  \where, 16, ldrh
    WRITER  \where, 8, strb, uxtb
    WRITER  \where, 16, strh, uxth
#ifdef F32_PAGED
    .ifb    \where
#endif
    READER  \where, 32, ldr
    WRITER  \where, 32, str, mov
#ifdef F32_PAGED
    .endif
#endif
.L\where\()pop_call:
    add     lr, r7, #T_EA
    pop     {r0-r3, r12, pc}
.endm
    CALLS
#ifdef F32_PAGED
.Ledge:
    EDGE
#endif
.Lhot_rotate:
    ldr     pc, =.Lrotate + 1
.irp n, c1, d1, d3
.Lm_\n:
    ldr     pc, =.Lcold_m_\n + 1
.endr
    .ltorg

#if F32_TRACES
/* ---- traces (fast32_jit.c). Guest registers in r1-r5, r7, r9, r10 ---- */
#define GUEST {r1-r5, r7, r9, r10}
.macro FN name
    .thumb_func
    .global \name
\name:
.endm

.Lj_enter:                      /* the trace r12 */
    strd    r9, r10, [sp, #K_NZ]
    str     r5, [sp, #K_CPU]
    ldm     r5, GUEST
    bx      r12
.Lj_cut:                        /* EIP r0 is hot */
    movs    r3, #1
    str     r3, [r7, #X_CUT]
    b.w     .Lleave

.macro TO_INTERPRETER           /* r0 and r8 stay */
    ldr     r12, [sp, #K_CPU]
    stm     r12, GUEST
    mov     r5, r12
    mov     r12, #0             /* (traces have the rounding of the x87) */
    vmsr    fpscr, r12
    ldr     r7, =fast32_tables
#ifdef F32_PAGED                /* (it does not look where the code is for so long) */
    subs    r1, r8, #JIT32P_WALK
    itttt   gt                  /* (r8 may be below 0) */
    ldrgt   r2, [r7, #X_LEFT]
    addgt   r1, r1, r2
    strgt   r1, [r7, #X_LEFT]
    movgt   r8, #JIT32P_WALK
#endif
    ldrd    r9, r10, [sp, #K_NZ]
    tst     r9, #8
    ittt    ne
    bicne   r9, r9, #8
    ldrdne  r1, r2, [sp, #K_DST]
    strdne  r1, r2, [r7, #X_DST]
    cmp     r8, #1
    ite     eq
    moveq   r2, #3
    movne   r2, #1
    add     lr, r7, #T_EA
.endm

/* The interpreter runs on, first the instruction at the EIP behind the call. */
    FN      f32j_again
    ldr     r0, [lr, #-1]
.Lj_interpreter:
    TO_INTERPRETER
#ifdef F32_PAGED
    ldr     r4, [r7, #X_CODE]
    add     r4, r4, r0
#else
    add     r4, r11, r0
#endif
    NEXT

/* To EIP r0 */
    FN      f32j_goto
    push    {r1, r2}
    ldr     r1, =jit32_place
    ldrd    r1, r2, [r1, #4]
    eor     r12, r0, r0, lsr #JIT16_COUNT_BITS
    ands    r2, r2, r12
    add     r1, r1, r2, lsl #3
    .rept JIT16_PROBES
    ldrd    r2, r12, [r1], #8
    cmp     r2, r0
    beq     1f
    .endr
    pop     {r1, r2}
.Lj_none:
    TO_INTERPRETER
    b.w     .Lgoto              /* (looks again, and counts) */
1:  pop     {r1, r2}
    bx      r12

/* An exit, to the EIP behind the call. It becomes a branch when there is a
 * trace. */
    FN      f32j_link
    ldr     r0, [lr, #-1]
    push    {r1, r2}
    ldr     r1, =jit32_place
    ldrd    r1, r2, [r1, #4]
    eor     r12, r0, r0, lsr #JIT16_COUNT_BITS
    ands    r2, r2, r12
    add     r1, r1, r2, lsl #3
    .rept JIT16_PROBES
    ldrd    r2, r12, [r1], #8
    cmp     r2, r0
    beq     1f
    .endr
    pop     {r1, r2}
    b       .Lj_none
1:  push    {r3, r12}
    mov     r0, lr
    mov     r1, r12
    bl      jit32_linked
    pop     {r3, r12}
    pop     {r1, r2}
    bx      r12

/* The batch is over: SUBS r8, #n; IT MI; BLMI here. The next one may end
 * within the trace: r8 is below 0 then. */
    FN      f32j_refill
    push    {r1-r3, lr}
    ldr     r12, =fast32_tables
    ldrh    r2, [lr, #-19]      /* its number */
    ldr     r1, =jit32_place
    ldr     r1, [r1]
    ldrh    r3, [r1, r2, lsl #1]
    cmp     r3, #0xF000         /* (it never becomes FREE) */
    it      lo
    addlo   r3, r3, #(F32_RUN / 64)
    strh    r3, [r1, r2, lsl #1]
    ldrb    r3, [lr, #-9]
    add     r8, r8, r3
    ldr     r1, [r12, #X_LEFT]
    adds    r1, r1, r8
    ble     3f
    ldr     r2, [sp, #16 + K_CPU]
    ldrb    r0, [r2, #C_INTR]
    cbnz    r0, 2f
1:  cmp     r1, #F32_RUN
    ite     hi
    movhi   r8, #F32_RUN
    movls   r8, r1
    sub     r1, r1, r8
    str     r1, [r12, #X_LEFT]
    sub     r8, r8, r3
    pop     {r1-r3, pc}
2:  ldr     r0, [r2, #C_FLAGS]
    lsls    r0, r0, #22         /* IF */
    bpl     1b
3:  str     r1, [r12, #X_LEFT]
    mov     r8, #0
    ldr     r0, [lr, #-15]      /* its EIP */
    pop     {r1-r3, lr}
    TO_INTERPRETER
    b.w     .Lleave

/* A check before a loop failed */
    FN      f32j_miss
    push    {r1-r3, lr}
    mov     r0, lr
    bl      jit32_missed
    pop     {r1-r3, lr}
    b       f32j_again

/* C0, C2, C3 after VCMP; r12 is lost */
    FN      f32j_compared
    push    {r0, r1}
    vmrs    apsr_nzcv, fpscr
    mov     r0, #0
    it      eq
    moveq   r0, #0x4000
    it      mi
    movmi   r0, #0x100
    it      vs
    movvs   r0, #0x4500
    ldr     r12, [sp, #8 + K_FPU]
    ldrh    r1, [r12, #FPU_SW]
    bic     r1, r1, #0x4500
    orr     r1, r1, r0
    strh    r1, [r12, #FPU_SW]
    pop     {r0, r1}
    bx      lr

/* One that C has to do (x87_trace.inl): d0 = its operand, r12 = which one, its
 * EIP behind the call. struct FPU is up to date, nothing faults. */
    FN      f32j_x87
    push    {r1-r3, lr}
    ldr     r0, [sp, #16 + K_FPU]
    ldr     r2, [r0, #FPU_WIDE]
    adds    r2, r2, #1          /* no FPU for it: #NM */
    beq     1f
    mov     r1, r12
    movs    r3, #0
    vmsr    fpscr, r3
    ldr     r12, =jit32_x87
#ifdef F32_PAGED
    ldr     lr, =fast32_tables
    ldr     lr, [lr, #X_LENT]
    add     r12, r12, lr
#endif
    vmov    r2, r3, d0
    blx     r12
    pop     {r1-r3, lr}
    add     lr, lr, #4
    bx      lr
1:  pop     {r1-r3, lr}
    b       f32j_step

/* r12 = the float that the operand at the host's address r0 is; NE: it is
 * none. lr is lost. */
    FN      f32j_fld64
    push    {r1, lr}
    ldr     r12, [r0]
    ldr     r1, [r0, #4]
    lsls    lr, r12, #3
    bne     9f
    bic     lr, r1, #0x80000000
    sub     lr, lr, #(896 << 20)
    sub     lr, lr, #(1 << 20)
    cmp     lr, #(254 << 20)
    bhs     2f
    add     lr, lr, #(1 << 20)
    lsr     r12, r12, #29
    orr     r12, r12, lr, lsl #3
    and     r1, r1, #0x80000000
    orrs    r12, r12, r1
1:  cmp     r1, r1
9:  pop     {r1, pc}
2:  orrs    lr, r12, r1, lsl #1 /* 0 */
    bne     9b
    mov     r12, r1
    b       9b
    FN      f32j_fld80
    push    {r1, r2, lr}
    ldr     r12, [r0]
    ldr     r1, [r0, #4]
    ldrh    r2, [r0, #8]
    orrs    r12, r12, r1, lsl #24
    bne     9f
    ubfx    lr, r2, #0, #15
    lsrs    r2, r2, #15
    lsls    r12, r2, #31
    cmp     r1, #0
    bpl     2f
    sub     lr, lr, #(16383 - 127)
    subs    r2, lr, #1
    cmp     r2, #254
    bhs     3f
    orr     r12, r12, lr, lsl #23
    ubfx    r1, r1, #8, #23
    orr     r12, r12, r1
    cmp     r1, r1
9:  pop     {r1, r2, pc}
2:  orrs    lr, lr, r1          /* 0 */
    b       9b
3:  movs    r1, #1
    b       9b
/* The float r12 there; NE: C must do it. r12 and lr are lost. */
    FN      f32j_fst64
    push    {r1, lr}
    lsls    lr, r12, #1
    beq     3f
    sub     r1, lr, #0x01000000
    cmp     r1, #0xFE000000
    bhs     2f                  /* a denormal, infinite, NaN */
    and     r1, r12, #0x80000000
    orr     r1, r1, lr, lsr #4
    add     r1, r1, #(896 << 20)
    lsls    r12, r12, #29
1:  str     r12, [r0]
    str     r1, [r0, #4]
    cmp     r1, r1
9:  pop     {r1, pc}
2:  movs    r1, #1
    b       9b
3:  mov     r1, r12
    mov     r12, #0
    b       1b
    FN      f32j_fst80
    push    {r1, r2, lr}
    lsls    lr, r12, #1
    lsr     r2, r12, #31
    lsl     r2, r2, #15
    mov     r1, lr
    beq     1f
    sub     r1, lr, #0x01000000
    cmp     r1, #0xFE000000
    bhs     2f
    add     r2, r2, lr, lsr #24
    add     r2, r2, #(16383 - 127)
    lsls    r1, r12, #8
    orr     r1, r1, #0x80000000
1:  mov     r12, #0
    str     r12, [r0]
    str     r1, [r0, #4]
    strh    r2, [r0, #8]
    cmp     r1, r1
9:  pop     {r1, r2, pc}
2:  movs    r1, #1
    b       9b

/* IN AL,DX; OUT DX,AL; OUT DX,AX: r0 = the port. The display's and the
 * AdLib's do not look at the CPU, so its registers stay where they are; for
 * any other as f32j_step. The EIP behind the call is for that. */
.macro ONLY_PORTS
    bic     r12, r0, #0x1F
    cmp     r12, #0x3C0
    itt     ne
    bicne   r12, r0, #3
    cmpne   r12, #0x388
    bne     f32j_step
    ldr     r12, =fast32_tables
    ldr     r12, [r12, #X_PORTS]
    cmp     r12, #0
    beq     f32j_step
    push    {r1-r3, lr}
.endm
    FN      f32j_in8
    ONLY_PORTS
    bl      jit32_in8
    pop     {r1-r3, lr}
    bfi     r1, r0, #0, #8
    add     lr, lr, #4
    bx      lr
    FN      f32j_out16
    ONLY_PORTS
    movs    r2, #2
    b       1f
    FN      f32j_out8
    ONLY_PORTS
    movs    r2, #1
1:  bl      jit32_out
    pop     {r1-r3, lr}
    add     lr, lr, #4
    bx      lr

/* DIV and IDIV by r0; the interpreter raises #DE */
    FN      f32j_div
    cbnz    r3, 2f
    cmp     r0, #0
    beq     f32j_step
    udiv    r12, r1, r0
1:  mls     r3, r12, r0, r1
    mov     r1, r12
    add     lr, lr, #4
    bx      lr
2:  push    {r1-r3, lr}         /* EAX, ECX, EDX: as in the CPU */
    movs    r1, #0
    b       3f
    FN      f32j_idiv
    cmp     r3, r1, asr #31
    bne     2f
    add     r12, r0, #1         /* by 0 or by -1: maybe too large */
    cmp     r12, #1
    itt     hi
    sdivhi  r12, r1, r0
    bhi     1b
2:  push    {r1-r3, lr}
    movs    r1, #1
3:  mov     r2, sp
    bl      f32_divide
    pop     {r1-r3, lr}
    cmp     r0, #0
    beq     f32j_step
    add     lr, lr, #4
    bx      lr

#ifdef F32_PAGED
/* REP MOVS or STOS (4) of elements of 1 << r0 (0, 2) bytes, when f32p_moves()
 * can: that does not fault, and there is no code where it writes */
    FN      f32pj_moves
    cbz     r2, 1f
    push    {r1-r3, lr}
    push    {r10, r12}          /* EDI: the fifth argument; EAX and ECX are in r1 and r2 */
    mov     r3, r9
    bl      f32p_moves
    add     sp, sp, #8
    pop     {r1-r3, lr}
    cmp     r0, #0              /* the bytes; bit 31: MOVS */
    beq     f32j_step           /* (nothing has happened) */
    ubfx    r12, r0, #0, #13
    it      mi
    addmi   r9, r9, r12
    add     r10, r10, r12
    movs    r2, #0
1:  add     lr, lr, #4
    bx      lr
#endif

/* The interpreter runs the instruction at the EIP behind the call. */
    FN      f32j_step
    ldr     r0, [lr, #-1]
    str     lr, [sp, #K_RET]
    str     r8, [sp, #K_KEPT]
    mov     r8, #1
    b       .Lj_interpreter
.Lj_stepped:                    /* r0 = the next one, r3 = the return address */
    ldr     r2, =jit32_killed
    ldr     r2, [r2]
    ldr     r1, [r3, #-1]
    cbnz    r2, 1f
    cmp     r1, r0              /* a string instruction goes on */
    beq     1f
    add     r12, r3, #4
    str     r2, [sp, #K_RET]
    ldr     r8, [sp, #K_KEPT]
    b       .Lj_enter
1:  adds    r0, r3, #4          /* out of the trace */
    bl      jit32_rest
    ldr     r8, [sp, #K_KEPT]
    add     r8, r8, r0
    ldr     r2, =jit32_killed
    movs    r1, #0
    str     r1, [r2]
    str     r1, [sp, #K_RET]
    add     lr, r7, #T_EA
    NEXT

#ifdef F32_PAGED
/* These are rare, in flash. The registers of the trace are where jit32_access()
 * has them. */
    FN      f32pj_look          /* the word r0 of the table is F32P_BAD or more: the page of the register that USAT had */
    ldr     pc, =.Ltrace_look + 1
    FN      f32j_slow           /* the access before the call: C does it, or: */
    push    {lr}
    push    {r0-r5, r7, r9, r10, r12, lr}
    bic     r4, lr, #1
    ldrh    r1, [r4, #-6]
    movw    r2, #0x46F4         /* MOV r12, lr: for a store of lr */
    cmp     r1, r2
    itttt   eq
    subeq   r4, r4, #2
    ldrheq  r1, [r4, #-6]
    ldreq   r2, [sp, #36]
    streq   r2, [sp, #40]
    ldrh    r3, [r4, #-8]       /* the access: bit 4 is set for a load, */
    and     r1, r1, #15         /* and its last register has the offset */
    adr     r0, .Lsaved_at
    ldrb    r1, [r0, r1]
    ldr     r7, =fast32_tables
    ldr     r0, [sp, r1, lsl #2]
    and     r3, r3, #16
    lsrs    r3, r3, #3
    bl      .Ledge
    bne     1f
    str     r12, [sp, #36]
    subs    r4, r4, #9          /* the IT before the access once more, */
    str     r4, [sp, #44]
    cmn     r4, #0              /* with LO, and r12 as the table would have it */
    pop     {r0-r5, r7, r9, r10, r12, lr}
    pop     {pc}
1:  ldr     pc, =.Ltrace_slow + 1
    .balign 4
.Lsaved_at:                     /* as the C side has it */
    .byte   0, 1, 2, 3, 4, 5, 0, 6, 0, 7, 8, 0, 9, 0, 10, 0
    FN      f32pj_trapped       /* an access of a trace that has no such check (f32p_trap()) */
    ldr     pc, =.Ltrace_trapped + 1
    FN      f32pj_leave         /* the interpreter runs on with this instruction (site_t) */
    ldr     pc, =.Ltrace_leave + 1
    .ltorg
    COLD
.Ltrace_look:
    push    {lr}
    push    {r0-r5, r7, r9, r10, r12, lr}
    vpush   {s8-s15}
    vmrs    r4, fpscr
    add     r0, sp, #32
    mov     r1, lr
    bl      jit32_look
    vpop    {s8-s15}
    cmp     r0, #1
    bls     .Ltrace_leaves
    vmsr    fpscr, r4
    ldr     r1, [sp]            /* (lr, if the trace needs it) */
    str     r1, [sp, #40]
    str     r0, [sp]
    pop     {r0-r5, r7, r9, r10, r12, lr}
    pop     {pc}
.Ltrace_trapped:
    push    {lr}
    push    {r0-r5, r7, r9, r10, r12, lr}
    mrs     r4, apsr            /* (maybe only the host has the flags) */
    vmrs    r5, fpscr
    ldr     r2, =jit32_trap
    ldrd    r0, r1, [r2]
    str     r0, [sp, #44]       /* (its site is right there) */
    vpush   {s8-s15}
    add     r2, sp, #32
    bl      jit32_trapped
    vpop    {s8-s15}
    cmp     r0, #0
    beq     .Ltrace_leaves
    str     r0, [sp, #44]       /* C has done it: behind it */
    vmsr    fpscr, r5
    msr     apsr_nzcvq, r4
    pop     {r0-r5, r7, r9, r10, r12, lr}
    pop     {pc}
.Ltrace_slow:                   /* (lr is on the stack already) */
    vpush   {s8-s15}
    vmrs    r4, fpscr
    add     r0, sp, #32
    ldr     r1, [r0, #44]
    bl      jit32_access
    vpop    {s8-s15}
    cbnz    r0, .Ltrace_leaves
    vmsr    fpscr, r4
    pop     {r0-r5, r7, r9, r10, r12, lr}
    pop     {pc}
.Ltrace_leave:
    push    {lr}
    push    {r0-r5, r7, r9, r10, r12, lr}
.Ltrace_leaves:
    ldr     r1, [sp, #44]
    ldr     r2, [sp, #48 + K_FPU]
    vpush   {s8-s23}
    mov     r0, sp
    mov     r3, r4
    bl      jit32_leave
    add     sp, sp, #64
    add     r8, r8, r0
    str     r1, [sp]
    pop     {r0-r5, r7, r9, r10, r12, lr}
    add     sp, sp, #4
    ldr     pc, =.Lj_interpreter + 1
    .ltorg
    HOT
#else
/* C: may a store to r0 not go there directly? r12 is lost. */
    FN      f32j_clean
    push    {r1, r2}
    CLEAN   r0, 4, r1, r2, 1f
    pop     {r1, r2}
    cmn     r0, #0
    bx      lr
1:  pop     {r1, r2}
    cmp     r0, r0
    bx      lr

/* The access before the call is not to extended memory (a store: maybe to
 * translated code). */
    FN      f32j_slow
    push    {r0-r12}
    ldr     r2, [lr, #-9]
    lsrs    r3, r2, #16
    movw    r12, #0x46F4        /* MOV r12, lr */
    cmp     r3, r12
    it      eq
    ldreq   r2, [lr, #-11]
    lsls    r3, r2, #27         /* a load */
    bmi     2f
    ubfx    r3, r2, #16, #4
    ldr     r0, [sp, r3, lsl #2]
    CLEAN   r0, 4, r3, r1, 2f   /* (4: at most) */
    lsrs    r3, r2, #28
    cmp     r3, #14
    it      eq
    moveq   r3, #12
    ldr     r3, [sp, r3, lsl #2]
    lsls    r2, r2, #26         /* the size: C and N */
    bcs     3f
    ite     mi
    strhmi  r3, [r11, r0]
    strbpl  r3, [r11, r0]
    pop     {r0-r12}
    bx      lr
3:  str     r3, [r11, r0]
    pop     {r0-r12}
    bx      lr
2:  pop     {r0-r12}
    push    {lr}
    push    {r0-r5, r7, r9, r10, r12, lr}
    vmrs    r4, fpscr
    mov     r0, sp
    mov     r1, lr
    bl      jit32_access
    cbnz    r0, 1f
    vmsr    fpscr, r4
    pop     {r0-r5, r7, r9, r10, r12, lr}
    pop     {pc}
1:  add     r8, r8, r0          /* the trace is gone */
    sub     r8, r8, #1
    ldr     r1, [sp, #40]
    ldr     r2, [sp, #48 + K_FPU]
    vpush   {s8-s23}
    mov     r0, sp
    bl      jit32_leave
    add     sp, sp, #64
    pop     {r0-r5, r7, r9, r10, r12, lr}
    add     sp, sp, #4
    b       .Lj_none

/* r12 = what is at r0, which was in A0000-AFFFF when the trace was made; r0 is
 * lost. (vga_direct_t; planes: below VGA_LENT_FROM, and by bytes) */
#define VIDEO_LINEAR 8
#define VIDEO_READS 16
#define VIDEO_LATCH 20
#define VIDEO_READ_SHIFT 30
.macro VREAD bits, ld
    FN      f32j_vread\bits
    sub     r12, r0, #0xA0000
    .if \bits == 8
    cmp     r12, #0x10000
    .else
    cmp     r12, #0xFF00        /* (it may cross the end) */
    .endif
    bhs     2f
    ldr     r12, =vga_direct
    ldr     r12, [r12, #VIDEO_LINEAR]
    cmp     r12, #0
    beq     1f
    \ld     r12, [r12, r0]
    bx      lr
1:
    .if \bits == 8
    push    {r1, lr}
    sub     lr, r0, #0xA0000
    ldr     r1, =vga_direct
    cmp     lr, #0xC400
    ldr     r12, [r1, #VIDEO_READS]
    bhs     1f
    cmp     r12, #0
    beq     1f
    ldr     r12, [r12, r0, lsl #2]
    ldr     lr, [r1, #VIDEO_LATCH]
    str     r12, [lr]
    ldrb    lr, [r1, #VIDEO_READ_SHIFT]
    lsr     r12, r12, lr
    uxtb    r12, r12
    pop     {r1, pc}
1:  pop     {r1, lr}
    .endif
2:  cmp     r0, #LOW_DATA       /* now it is somewhere else */
    itt     lo
    \ld\()lo r12, [r11, r0]
    bxlo    lr
    sub     r12, r0, #EXT
    cmp     r12, r6
    itt     lo
    \ld\()lo r12, [r11, r0]
    bxlo    lr
    push    {r0-r3, r12, lr}
    movs    r1, #(\bits / 8)
    .if \bits != 32
    b       .Lvread
    .endif
.endm
    VREAD   8, ldrb
    VREAD   16, ldrh
    VREAD   32, ldr
.Lvread:
    vmrs    r12, fpscr
    str     r12, [sp, #16]
    bl      jit32_read
    str     r0, [sp]
    pop     {r0-r3, r12, lr}
    vmsr    fpscr, r12
    mov     r12, r0
    bx      lr

/* r12 to the address r0, not by one store as the trace has it */
.irp bits, 8, 16, 32
    FN      f32j_vga\bits
    push    {r1-r3, lr}
    movs    r2, #(\bits / 8)
    b       1f
.endr
1:  mov     r1, r12
    mov     r3, lr
    vmrs    r12, fpscr
    push    {r12, lr}
    bl      jit32_store
    pop     {r12, lr}
    cbnz    r0, 1f
    vmsr    fpscr, r12
    pop     {r1-r3, pc}
1:  add     r8, r8, r0          /* the trace is gone */
    sub     r8, r8, #1
    push    {r0, r1}
    ldr     r1, [sp, #20]
    ldr     r2, [sp, #24 + K_FPU]
    vpush   {s8-s23}
    mov     r0, sp
    bl      jit32_leave
    add     sp, sp, #64
    pop     {r0, r1}
    mov     r0, r1
    pop     {r1-r3, r12}
    b       .Lj_none
#endif
    .ltorg
#endif
    .subsection 2
    .size fast32_run, . - fast32_run

/* ---- rare instructions, in flash ---- */
    COLD
/* ---- strings: (opcode, REP 1 REPNE 2, word size, at most this many) ---- */
.Lp_rep:
    START
    movs    r0, #4
.Lrep_sized:
    cmp     r2, #0xF3
    ite     eq
    moveq   r12, #1
    movne   r12, #2
    ldrb    r2, [r4], #1
    cmp     r2, #0x66
    bne     1f
    movs    r0, #2
    ldrb    r2, [r4], #1
1:  sub     r3, r2, #0xA4
    cmp     r3, #0xAF - 0xA4
    GO      fallback_start, bhi
    bic     r3, r3, #1
    cmp     r3, #0xA8 - 0xA4
    GO      fallback_start, beq
    mov     r1, r12
    mov     r3, r2
    mov     r2, r0
    mov     r0, r3
    mov     r3, #512
    CAN_FAULT
    LENT    f32_string_near
    cbnz    r0, .Lstring_flags
#ifdef F32_PAGED                /* the rest after a look at the IRQs */
    mov     r4, r6
#else
    ldr     r4, [r7, #X_START]
    subs    r4, r4, #1
#endif
    ldr     r1, [r7, #X_LEFT]
    add     r1, r1, r8
    str     r1, [r7, #X_LEFT]
    mov     r8, #0
    b       .Lstring_flags
.Lw_rep:
    movs    r0, #2
    b       .Lrep_sized
.Lw_string:
    movs    r3, #2
    b       1f
.Lo_string:
    movs    r3, #4
1:  mov     r0, r2
    movs    r1, #0
    mov     r2, r3
    movs    r3, #1
    CAN_FAULT
    LENT    f32_string_near
.Lstring_flags:                 /* CMPS and SCAS left lazy flags */
    ldr     r3, [r7, #X_STATE]
    ldrb    r0, [r3, #S_FLAGSOP]
    cbz     r0, 1f
    GO      flags_in, bl
1:  add     lr, r7, #T_EA
    NEXT

/* ---- BT, BTS, BTR, BTC: only C changes ---- */
.macro BIT op                   /* number r12 of r3; the new value in r2 */
    and     r12, r12, #31
    lsr     r2, r3, r12
    bfi     r9, r2, #29, #1
    .ifnc \op, no
    movs    r2, #1
    lsl     r12, r2, r12
    \op     r2, r3, r12
    .endif
.endm
.macro BITS n, op
.Lt_bit\n:
    MODRM   .Lu_bit\n
    GREG    r12
    EREG    r0
    ldr     r12, [r5, r12, lsl #2]
    ldr     r3, [r5, r0, lsl #2]
    BIT     \op
    .ifnc \op, no
    str     r2, [r5, r0, lsl #2]
    .endif
    NEXT
.Lu_bit\n:
    GREG    r12
    ldr     r12, [r5, r12, lsl #2]
    asr     r12, r12, #5
    add     r0, r0, r12, lsl #2
    RD32    r3
    GREG    r12
    ldr     r12, [r5, r12, lsl #2]
    BIT     \op
    .ifnc \op, no
    WR32
    .endif
    NEXT
.endm
    BITS    0, no
    BITS    1, orr
    BITS    2, bic
    BITS    3, eor
.macro BIT_IMM                  /* by the ModR/M byte */
    ldrb    r12, [r4], #1
    BIT     no
    movs    r2, #1
    lsl     r12, r2, r12
    ubfx    r2, r1, #3, #2
    cmp     r2, #2
    ite     lo
    orrlo   r2, r3, r12
    eorhs   r2, r3, r12
    it      eq
    biceq   r2, r3, r12
.endm
.Lt_ba:
    ldrb    r1, [r4]
    lsls    r1, r1, #26         /* bit 5 */
    GO      fallback_start, bpl
    MODRM   .Lu_ba
    EREG    r0
    ldr     r3, [r5, r0, lsl #2]
    BIT_IMM
    tst     r1, #0x18
    it      ne
    strne   r2, [r5, r0, lsl #2]
    NEXT
.Lu_ba:
    RD32    r3
    BIT_IMM
    tst     r1, #0x18
    beq     1f
    WR32
1:  NEXT

    WARM
.Lo_sahf:
    GO      flags_out, bl
    ldrb    r0, [r5, #C_AX + 1]
    ldr     r1, [r5, #C_FLAGS]
    and     r0, r0, #0xD5
    bic     r1, r1, #0xD5
    orrs    r1, r1, r0
    str     r1, [r5, #C_FLAGS]
    GO      flags_in, bl
    add     lr, r7, #T_EA
    NEXT
    WARM_ENDS
.Lo_lahf:
    GO      flags_out, bl
    ldr     r1, [r5, #C_FLAGS]
    and     r1, r1, #0xD5
    orr     r1, r1, #2
    strb    r1, [r5, #C_AX + 1]
    add     lr, r7, #T_EA
    NEXT
.Lo_wait:                       /* nothing waits while there are x87 handlers */
    ldr     r3, [r7, #X_FPU]
    cmp     r3, #0
    GO      fallback, beq
    NEXT
.Lw_d9:                         /* FLDCW, FNSTCW: compilers put 66h there */
    ldr     r3, [r7, #X_FPU]
    ldrb    r1, [r4]
    cmp     r3, #0
    GO      fallback_start, beq
    and     r3, r1, #0x28
    cmp     r3, #0x28
    GO      fallback_start, bne
    cmp     r1, #0xC0
    GO      fallback_start, bhs
    ldr     pc, [r7, r2, lsl #2]

.Lw_0f:                         /* 66 0F: MOVZX, MOVSX */
    ldrb    r2, [r4], #1
    cmp     r2, #0xB6
    beq.w   .Lk_b6
    cmp     r2, #0xBE
    beq.w   .Lk_be
    GO      fallback_start

/* ---- ALU ---- */
    ALU     2, DO_ADC, 1, 32, ldr, o, m
    ALU     3, DO_SBB, 1, 32, ldr, o, m
    ALU8    0, DO_ADD, 1
    ALU8    1, DO_OR,  1
    ALU8    2, DO_ADC, 1
    ALU8    3, DO_SBB, 1
    ALU8    4, DO_AND, 1
    ALU8    5, DO_SUB, 1
    ALU8    6, DO_XOR, 1
    ALU8    7, DO_SUB, 0
    ALU     0, DO_ADD, 1, 16, ldrh, w, v
    ALU     1, DO_OR,  1, 16, ldrh, w, v
    ALU     2, DO_ADC, 1, 16, ldrh, w, v
    ALU     3, DO_SBB, 1, 16, ldrh, w, v
    ALU     4, DO_AND, 1, 16, ldrh, w, v
    ALU     5, DO_SUB, 1, 16, ldrh, w, v
    ALU     6, DO_XOR, 1, 16, ldrh, w, v
    WARM
    ALU     7, DO_SUB, 0, 16, ldrh, w, v

.Lo_80:
#ifdef F32_PAGED
    MODRM   .Lm_80, far
#else
    MODRM   .Lm_80
#endif
    E8      r0, r2
    ldrb    r12, [r4], #1
    ldrb    r3, [r5, r0]
    GROUP1  8, REG8
    WARM_ENDS
.Lm_80:
    RD8     r3
    ldrb    r12, [r4], #1
    GROUP1  8, MEM8
.Lw_83:
    MODRM   .Lv_83
    EREG    r0
    ldrsb   r12, [r4], #1
2:  ldrh    r3, [r5, r0, lsl #2]
    GROUP1  16, REG16
.Lw_81:
    MODRM   .Lv_81
    EREG    r0
    ldrh    r12, [r4], #2
    b       2b
.Lv_83:
    RD16    r3
    ldrsb   r12, [r4], #1
2:  GROUP1  16, MEM16
.Lv_81:
    RD16    r3
    ldrh    r12, [r4], #2
    b       2b

.Lw_85:
    MODRM   .Lv_85
    EREG    r3
    ldrh    r3, [r5, r3, lsl #2]
2:  GREG    r12
    ldrh    r12, [r5, r12, lsl #2]
    JUST    16
    DO_AND  16
    NEXT_
.Lv_85:
    RD16    r3
    b       2b
.Lo_84:
    MODRM   .Lm_84
    E8      r3, r2
    ldrb    r3, [r5, r3]
2:  G8      r12, r2
    ldrb    r12, [r5, r12]
    JUST    8
    DO_AND  8
    NEXT_
.Lm_84:
    RD8     r3
    b       2b
.Lo_a8:
    ldrb    r12, [r4], #1
    ldrb    r3, [r5, #C_AX]
    JUST    8
    DO_AND  8
    NEXT_
.Lo_a9:
    ldr     r12, [r4], #4
    ldr     r3, [r5, #C_AX]
    DO_AND  32
    NEXT_
.Lw_a9:
    ldrh    r12, [r4], #2
    ldrh    r3, [r5, #C_AX]
    JUST    16
    DO_AND  16
    NEXT_

.Lo_87:
    MODRM   .Lm_87
    EREG    r0
    GREG    r12
    ldr     r2, [r5, r0, lsl #2]
    ldr     r3, [r5, r12, lsl #2]
    str     r2, [r5, r12, lsl #2]
    str     r3, [r5, r0, lsl #2]
    NEXT_
#ifdef F32_PAGED
#define BEFORE(...)
#define BEHIND(...) __VA_ARGS__
#else
#define BEFORE(...) __VA_ARGS__  /* (WR takes r12) */
#define BEHIND(...)
#endif
.Lm_87:
    RD32    r12
    GREG    r1
    ldr     r2, [r5, r1, lsl #2]
    BEFORE(str r12, [r5, r1, lsl #2])
    WR32
    BEHIND(str r12, [r5, r1, lsl #2])
    NEXT_
.Lw_87:
    MODRM   .Lv_87
    EREG    r0
    GREG    r12
    ldrh    r2, [r5, r0, lsl #2]
    ldrh    r3, [r5, r12, lsl #2]
    strh    r2, [r5, r12, lsl #2]
    strh    r3, [r5, r0, lsl #2]
    NEXT_
.Lv_87:
    RD16    r12
    GREG    r1
    ldrh    r2, [r5, r1, lsl #2]
    BEFORE(strh r12, [r5, r1, lsl #2])
    WR16
    BEHIND(strh r12, [r5, r1, lsl #2])
    NEXT_
.Lo_86:
    MODRM   .Lm_86
    E8      r0, r2
    G8      r12, r2
    ldrb    r2, [r5, r0]
    ldrb    r3, [r5, r12]
    strb    r2, [r5, r12]
    strb    r3, [r5, r0]
    NEXT_
.Lm_86:
    RD8     r12
    G8      r3, r2
    ldrb    r2, [r5, r3]
    BEFORE(strb r12, [r5, r3])
    BEHIND(mov r1, r3)
    WR8
    BEHIND(strb r12, [r5, r1])
    NEXT_
.Lo_xchg:
    and     r2, r2, #7
    ldr     r3, [r5, #C_AX]
    ldr     r12, [r5, r2, lsl #2]
    str     r3, [r5, r2, lsl #2]
    str     r12, [r5, #C_AX]
    NEXT_
.Lw_xchg:
    and     r2, r2, #7
    ldrh    r3, [r5, #C_AX]
    ldrh    r12, [r5, r2, lsl #2]
    strh    r3, [r5, r2, lsl #2]
    strh    r12, [r5, #C_AX]
    NEXT_

/* LEA wants the offset */
.macro NO_BASE
    ldr     r3, [r7, #X_SS]
    str     r3, [r7, #X_SK]
    movs    r3, #0
    str     r3, [r7, #X_SS]
.endm
.macro BASE_AGAIN
    ldr     r3, [r7, #X_SK]
    str     r3, [r7, #X_SS]
.endm
.Lw_8d:
    NO_BASE
    MODRM   .Lv_8d
    BASE_AGAIN
    GO      fallback_start
.Lv_8d:
    BASE_AGAIN
    GREG    r1
    strh    r0, [r5, r1, lsl #2]
    NEXT_
.Lw_c7:
    MODRM   .Lv_c7
    EREG    r0
    ldrh    r3, [r4], #2
    strh    r3, [r5, r0, lsl #2]
    NEXT_
.Lv_c7:
    ldrh    r2, [r4], #2
    WR16
    NEXT_
.Lw_mov16:
    and     r2, r2, #7
    ldrh    r3, [r4], #2
    strh    r3, [r5, r2, lsl #2]
    NEXT_
.Lw_a1:
    ldr     r0, [r4], #4
    RD16    r3
    strh    r3, [r5, #C_AX]
    NEXT_
.Lw_a3:
    ldr     r0, [r4], #4
    ldrh    r2, [r5, #C_AX]
    WR16
    NEXT_
.Lo_xlat:
    ldr     r0, [r5, #12]
    ldrb    r3, [r5, #C_AX]
    add     r0, r0, r3
    RD8     r3
    strb    r3, [r5, #C_AX]
    NEXT_

.macro EXTEND16 name, sx        /* 66 0F B6, BE */
.Lk_\name:
    MODRM   .Lj_\name
    E8      r3, r2
    ldrb    r3, [r5, r3]
2:  GREG    r0
    \sx     r3, r3
    strh    r3, [r5, r0, lsl #2]
    NEXT_
.Lj_\name:
    RD8     r3
    b       2b
.endm
    EXTEND16 b6, uxtb
    EXTEND16 be, sxtb

.Lo_enter:                      /* level 0 */
    ldrb    r3, [r4, #2]
    lsls    r3, r3, #27
    GO      fallback, bne
    ldr     r2, [r5, #C_BP]
    PUSHV   r2
    ldrh    r12, [r4], #3
    ldr     r0, [r5, #C_SP]
    str     r0, [r5, #C_BP]
    sub     r0, r0, r12
    str     r0, [r5, #C_SP]
    NEXT_

.Lw_inc:
    and     r0, r2, #7
    ldrh    r3, [r5, r0, lsl #2]
    INCDEC  adds, 16
    REG16
    NEXT_
.Lw_dec:
    and     r0, r2, #7
    ldrh    r3, [r5, r0, lsl #2]
    INCDEC  subs, 16
    REG16
    NEXT_
.Lo_fe:
    MODRM   .Lm_fe
    E8      r0, r2
    ldrb    r3, [r5, r0]
    tst     r1, #0x38
    bne     1f
    INCDEC  adds, 8
    b       2f
1:  INCDEC  subs, 8
2:  REG8
    NEXT_
.Lm_fe:
    RD8     r3
    tst     r1, #0x38
    bne     1f
    INCDEC  adds, 8
    b       2f
1:  INCDEC  subs, 8
2:  MEM8
    NEXT_

/* FF: INC DEC CALL CALLF JMP JMPF PUSH */
    WARM
.Lo_ff:
    START
    MODRM   .Lm_ff
    EREG    r0
    ldr     r3, [r5, r0, lsl #2]
    ubfx    r2, r1, #3, #3
    tbb     [pc, r2]
9:  .byte   (10f - 9b) / 2, (11f - 9b) / 2, (12f - 9b) / 2, (17f - 9b) / 2
    .byte   (14f - 9b) / 2, (17f - 9b) / 2, (16f - 9b) / 2, (17f - 9b) / 2
10: INCDEC  adds, 32
    REG32
    NEXT_
11: INCDEC  subs, 32
    REG32
    NEXT_
12: b.w     .Lcall_to
14: mov     r0, r3
    GO      goto
16: mov     r2, r3
    GO      push2
17: GO      fallback_start
.Lm_ff:
    ubfx    r2, r1, #3, #3
    tbb     [pc, r2]
9:  .byte   (10f - 9b) / 2, (10f - 9b) / 2, (12f - 9b) / 2, (17f - 9b) / 2
    .byte   (14f - 9b) / 2, (17f - 9b) / 2, (16f - 9b) / 2, (17f - 9b) / 2
10: RD32    r3
    lsls    r1, r1, #28         /* bit 3 */
    bmi     1f
    INCDEC  adds, 32
    b       2f
1:  INCDEC  subs, 32
2:  MEM32
    NEXT
12: RD32    r3
.Lcall_to:                      /* to r3 */
    EIP     r2
    mov     r1, r3
    PUSHV   r2
    mov     r0, r1
    GO      goto
14: RD32    r3
    mov     r0, r3
    GO      goto
16: RD32    r2
    GO      push2
17: GO      fallback_start
    WARM_ENDS
.Lw_ff:                         /* INC and DEC only */
    MODRM   .Lv_ff
    tst     r1, #0x30
    GO      fallback_start, bne
    EREG    r0
    ldrh    r3, [r5, r0, lsl #2]
    lsls    r1, r1, #28
    bmi     1f
    INCDEC  adds, 16
    b       2f
1:  INCDEC  subs, 16
2:  REG16
    NEXT_
.Lv_ff:
    tst     r1, #0x30
    GO      fallback_start, bne
    RD16    r3
    lsls    r1, r1, #28
    bmi     1f
    INCDEC  adds, 16
    b       2f
1:  INCDEC  subs, 16
2:  MEM16
    NEXT_

    WARM
.Lparity:                       /* r3 = PF */
    and     r12, r9, #4
    lsls    r3, r9, #31
    ite     ne
    movne   r12, #24
    lsleq   r12, r12, #2
    lsr     r3, r10, r12
    uxtb    r3, r3
    eor     r3, r3, r3, lsr #4
    and     r3, r3, #15
    movw    r12, #0x9669        /* even parity */
    lsr     r3, r12, r3
    and     r3, r3, #1
    bx      lr
.Lo_jp:                         /* and JNP */
    ldrsb   r0, [r4], #1
    b       1f
.Lt_jp:
    ldr     r0, [r4], #4
1:  bl      .Lparity
    add     lr, r7, #T_EA
    eors    r3, r3, r2
    lsls    r3, r3, #31
    GO      taken, bne
    NEXT_
    WARM_ENDS
.Lo_loopz:                      /* E1, and E0 LOOPNZ */
    ldr     r1, [r5, #C_CX]
    ldrsb   r0, [r4], #1
    subs    r1, r1, #1
    str     r1, [r5, #C_CX]
    beq     1f
    eor     r3, r2, r9, lsr #30
    lsls    r3, r3, #31
    GO      taken, beq
1:  NEXT_
.Lo_jecxz:
    ldr     r1, [r5, #C_CX]
    ldrsb   r0, [r4], #1
    cmp     r1, #0
    GO      taken, beq
    NEXT_
.Lcondition:                    /* r3 = the condition of opcode r2 */
    and     r3, r2, #14
    movs    r0, #0
    cmp     r3, #6
    beq     6f
    cmp     r3, #10
    beq     5f
    msr     apsr_nzcvq, r9
    tbb     [pc, r3]
9:  .byte   (10f - 9b) / 2, 0, (12f - 9b) / 2, 0, (14f - 9b) / 2, 0, 0, 0
    .byte   (18f - 9b) / 2, 0, 0, 0, (22f - 9b) / 2, 0, (24f - 9b) / 2, 0
10: it      vs
    movvs   r0, #1
    b       7f
12: it      cs
    movcs   r0, #1
    b       7f
14: it      eq
    moveq   r0, #1
    b       7f
18: it      mi
    movmi   r0, #1
    b       7f
22: it      lt
    movlt   r0, #1
    b       7f
24: it      le
    movle   r0, #1
    b       7f
6:  tst     r9, #0x60000000
    it      ne
    movne   r0, #1
    b       7f
5:  push    {lr}
#ifdef F32_PAGED
    GO      parity, bl
#else
    bl      .Lparity
#endif
    mov     r0, r3
    pop     {lr}
7:  and     r3, r2, #1
    eors    r3, r3, r0
    bx      lr
.Lt_set:
    bl      .Lcondition
    add     lr, r7, #T_EA
    str     r3, [r7, #X_KIND]
    MODRM   .Lu_set
    E8      r0, r2
    ldr     r2, [r7, #X_KIND]
    strb    r2, [r5, r0]
    NEXT_
.Lu_set:
    ldr     r2, [r7, #X_KIND]
    WR8
    NEXT_

/* ---- shifts and rotates ---- */
.Lrotate:                       /* r2 = r3 by r12, kind r1, r2 bits */
    push    {r0-r3, r12, lr}
    GO      flags_out, bl
    pop     {r0-r3, r12}
    push    {r0, r1}            /* (8 for lr and r0's place: 12 + 4) */
    sub     sp, sp, #4
    mov     r0, r1
    mov     r1, r12
    mov     r12, r2
    mov     r2, r3
    mov     r3, r12
    bl      f32_rotate
    str     r0, [sp]
    GO      flags_in, bl
    ldr     r2, [sp]
    add     sp, sp, #4
    pop     {r0, r1}
    add     lr, r7, #T_EA
    pop     {pc}
.Lcold_m_c1:
    RD32    r3
    ldrb    r12, [r4], #1
2:  SHIFT   32, WR32
.Lcold_m_d1:
    RD32    r3
    mov     r12, #1
    b       2b
.Lcold_m_d3:
    RD32    r3
    ldrb    r12, [r5, #C_CX]
    b       2b
.Lo_c0:
    MODRM   .Lm_c0
    ldrb    r12, [r4], #1
2:  E8      r0, r3
    ldrb    r3, [r5, r0]
    SHIFT   8, PUT8
.Lo_d0:
    MODRM   .Lm_d0
    mov     r12, #1
    b       2b
.Lo_d2:
    MODRM   .Lm_d2
    ldrb    r12, [r5, #C_CX]
    b       2b
.Lm_c0:
    RD8     r3
    ldrb    r12, [r4], #1
2:  SHIFT   8, WR8
.Lm_d0:
    RD8     r3
    mov     r12, #1
    b       2b
.Lm_d2:
    RD8     r3
    ldrb    r12, [r5, #C_CX]
    b       2b
.Lw_c1:
    MODRM   .Lv_c1
    EREG    r0
    ldrb    r12, [r4], #1
2:  ldrh    r3, [r5, r0, lsl #2]
    SHIFT   16, PUT16
.Lw_d1:
    MODRM   .Lv_d1
    EREG    r0
    mov     r12, #1
    b       2b
.Lw_d3:
    MODRM   .Lv_d3
    EREG    r0
    ldrb    r12, [r5, #C_CX]
    b       2b
.Lv_c1:
    RD16    r3
    ldrb    r12, [r4], #1
2:  SHIFT   16, WR16
.Lv_d1:
    RD16    r3
    mov     r12, #1
    b       2b
.Lv_d3:
    RD16    r3
    ldrb    r12, [r5, #C_CX]
    b       2b

/* SHLD, SHRD: value r3, r12 the count, r1 ModR/M; V = the sign changed */
.macro DOUBLE left, store
    ands    r12, r12, #31
    GO      next, beq
    GREG    r1
    ldr     r1, [r5, r1, lsl #2]
    .if \left
    lsls    r2, r3, r12         /* C */
    rsb     r12, r12, #32
    lsr     r1, r1, r12
    .else
    lsrs    r2, r3, r12
    rsb     r12, r12, #32
    lsl     r1, r1, r12
    .endif
    orrs    r2, r2, r1          /* N, Z; C stays */
    mrs     r9, apsr
    mov     r10, r2
    eors    r3, r3, r2
    lsrs    r3, r3, #31
    bfi     r9, r3, #28, #1
    KIND    32, 2
    \store
    NEXT
.endm
.macro DOUBLES a, b, left
.Lt_\a:
    MODRM   .Lu_\a
    ldrb    r12, [r4], #1
2:  EREG    r0
    ldr     r3, [r5, r0, lsl #2]
    DOUBLE  \left, PUT32
.Lt_\b:
    MODRM   .Lu_\b
    ldrb    r12, [r5, #C_CX]
    b       2b
.Lu_\a:
    RD32    r3
    ldrb    r12, [r4], #1
2:  DOUBLE  \left, WR32
.Lu_\b:
    RD32    r3
    ldrb    r12, [r5, #C_CX]
    b       2b
.endm
    DOUBLES a4, a5, 1
    DOUBLES ac, ad, 0

/* ---- F6, F7 ---- */
    WARM
.Lo_f7:
    START
    MODRM   .Lm_f7
    EREG    r0
    ldr     r3, [r5, r0, lsl #2]
    ubfx    r2, r1, #3, #3
    cmp     r2, #2
    beq     3f
    cmp     r2, #3
    bne     .Lf7_rest
    movs    r12, #0             /* NEG */
    mov     r2, r3
    mov     r3, r12
    mov     r12, r2
    DO_SUB  32
    REG32
    NEXT_
3:  mvns    r3, r3
    str     r3, [r5, r0, lsl #2]
    NEXT_
.Lm_f7:
    RD32    r3
    ubfx    r2, r1, #3, #3
    cmp     r2, #2
    beq     3f
    cmp     r2, #3
    bne     .Lf7_rest
    mov     r12, r3
    movs    r3, #0
    DO_SUB  32
    MEM32
    NEXT_
3:  mvns    r2, r3
    WR32
    NEXT_
.Lf7_rest:                      /* the value in r3 */
    tbb     [pc, r2]
9:  .byte   (10f - 9b) / 2, (10f - 9b) / 2, 0, 0
    .byte   (14f - 9b) / 2, (15f - 9b) / 2, (16f - 9b) / 2, (17f - 9b) / 2
10: ldr     r12, [r4], #4
    DO_AND  32
    NEXT_
14: ldr     r2, [r5, #C_AX]
    umull   r2, r3, r2, r3
    str     r2, [r5, #C_AX]
    str     r3, [r5, #C_DX]
    cmp     r3, #0
    MUL_CV
    NEXT
15: ldr     r2, [r5, #C_AX]
    smull   r2, r3, r2, r3
    str     r2, [r5, #C_AX]
    str     r3, [r5, #C_DX]
    cmp     r3, r2, asr #31
    MUL_CV
    NEXT
16: ldr     r12, [r5, #C_DX]
    ldr     r2, [r5, #C_AX]
    cmp     r12, #0
    bne     18f
    cbz     r3, 19f
    udiv    r12, r2, r3
    b       20f
17: ldr     r12, [r5, #C_DX]
    ldr     r2, [r5, #C_AX]
    cbz     r3, 19f
    cmp     r12, r2, asr #31
    bne     18f
    adds    r12, r3, #1
    beq     18f                 /* by -1: maybe too large */
    sdiv    r12, r2, r3
20: mls     r2, r12, r3, r2
    str     r12, [r5, #C_AX]
    str     r2, [r5, #C_DX]
    NEXT
18: ubfx    r1, r1, #3, #1      /* 64 bits */
    mov     r0, r3
    mov     r2, r5
    bl      f32_divide
    add     lr, r7, #T_EA
    cbz     r0, 19f
    NEXT_
19: GO      fallback_start    /* #DE is raised by XRIP */

.Lo_f6:
    START
    MODRM   .Lm_f6
    E8      r0, r3
    ldrb    r3, [r5, r0]
    ubfx    r2, r1, #3, #3
    cmp     r2, #2
    beq     3f
    cmp     r2, #3
    bne     .Lf6_rest
    lsl     r12, r3, #24
    movs    r3, #0
    DO_SUB  8
    REG8
    NEXT_
3:  mvns    r3, r3
    strb    r3, [r5, r0]
    NEXT_
.Lm_f6:
    RD8     r3
    ubfx    r2, r1, #3, #3
    cmp     r2, #2
    beq     3f
    cmp     r2, #3
    bne     .Lf6_rest
    lsl     r12, r3, #24
    movs    r3, #0
    DO_SUB  8
    MEM8
    NEXT_
3:  mvns    r2, r3
    uxtb    r2, r2
    WR8
    NEXT_
.Lf6_rest:
    cmp     r2, #4
    bhs     4f
    ldrb    r12, [r4], #1
    JUST    8
    DO_AND  8
    NEXT
4:  bhi     5f
    ldrb    r2, [r5, #C_AX]     /* MUL: SZP of the low half */
    muls    r3, r2, r3
    strh    r3, [r5, #C_AX]
    lsls    r10, r3, #24
    mrs     r9, apsr
    and     r9, r9, #0xC0000000
    lsrs    r3, r3, #8
    it      ne
    orrne   r9, r9, #0x30000000
    KIND    8, 2
    NEXT_
5:  cmp     r2, #5
    GO      fallback_start, bne    /* DIV, IDIV of a byte */
    ldrsb   r2, [r5, #C_AX]
    sxtb    r3, r3
    muls    r3, r2, r3
    strh    r3, [r5, #C_AX]
    sxtb    r2, r3
    cmp     r2, r3
    MUL_CV
    NEXT_

    WARM_ENDS

/* ---- PUSHAD, POPAD: at the head and the end of every hand-written loop of
 * Doom, Quake and Duke Nukem 3D ---- */
.Lo_pushad:
    ldr     r0, [r5, #C_SP]
    subs    r0, r0, #32
#ifdef F32_PAGED
    PLACE   r3, 1f
    tst     r0, #3
    bne     1f
    add     r3, r3, r0
#else
    ldrd    r3, r12, [r7, #X_WLO]
    subs    r3, r0, r3
    cmp     r3, r12
    bhs     1f
    adds    r3, r3, #31
    cmp     r3, r12
    bhs     1f
    tst     r0, #3              /* (STRD takes no other address) */
    bne     1f
    add     r3, r11, r0
#endif
    .irp n, 0, 8, 16, 24
    ldrd    r2, r12, [r5, #24 - \n]
    strd    r12, r2, [r3, #\n]
    .endr
    str     r0, [r5, #C_SP]
    NEXT_
1:  adds    r0, r0, #32         /* one by one, EAX first */
    movs    r1, #0
2:  ldr     r2, [r5, r1]
    subs    r0, r0, #4
    GO      write32, bl
    adds    r1, r1, #4
    cmp     r1, #32
    bne     2b
    str     r0, [r5, #C_SP]
    NEXT_
.Lo_popad:                      /* (ESP is not taken from there) */
    ldr     r0, [r5, #C_SP]
#ifdef F32_PAGED
    PLACE   r3, 1f
    tst     r0, #3
    bne     1f
    add     r3, r3, r0
#else
    sub     r3, r0, #EXT
    cmp     r3, r6
    bhs     1f
    tst     r0, #3
    bne     1f
    add     r3, r11, r0
#endif
    ldrd    r12, r2, [r3]
    strd    r2, r12, [r5, #24]
    ldr     r2, [r3, #8]
    str     r2, [r5, #C_BP]
    ldrd    r12, r2, [r3, #16]
    strd    r2, r12, [r5, #C_DX]
    ldrd    r12, r2, [r3, #24]
    strd    r2, r12, [r5]
    adds    r0, r0, #32
    str     r0, [r5, #C_SP]
    NEXT_
1:  movs    r1, #28
2:  GO      read32, bl
    cmp     r1, #C_SP
    it      ne
    strne   r12, [r5, r1]
    adds    r0, r0, #4
    subs    r1, r1, #4
    bpl     2b
    str     r0, [r5, #C_SP]
    NEXT_

/* ---- the rest ---- */
.Lw_cbw:
    ldrsb   r3, [r5, #C_AX]
    strh    r3, [r5, #C_AX]
    NEXT_
.Lw_cwd:
    ldrsh   r3, [r5, #C_AX]
    asrs    r3, r3, #16
    strh    r3, [r5, #C_DX]
    NEXT_
.Lo_clc:
    bic     r9, r9, #0x20000000
    NEXT_
.Lo_stc:
    orr     r9, r9, #0x20000000
    NEXT_
.Lo_cmc:
    eor     r9, r9, #0x20000000
    NEXT_
.Lo_cld:
    ldr     r3, [r5, #C_FLAGS]
    bic     r3, r3, #0x400
    str     r3, [r5, #C_FLAGS]
    NEXT_
.Lo_std:
    ldr     r3, [r5, #C_FLAGS]
    orr     r3, r3, #0x400
    str     r3, [r5, #C_FLAGS]
    NEXT_

.Lo_8f:                         /* POP; ESP in the address is the new one */
    ldrb    r1, [r4]
    tst     r1, #0x38
    GO      fallback, bne
#ifdef F32_PAGED                /* (ESP has moved when the write faults) */
    cmp     r1, #0xC0
    GO      fallback, blo
#endif
    ldr     r0, [r5, #C_SP]
    GO      read32, bl
    ldr     r0, [r5, #C_SP]
    adds    r0, r0, #4
    str     r0, [r5, #C_SP]
    str     r12, [r7, #X_SR]
    MODRM   .Lm_8f
    EREG    r0
    str     r12, [r5, r0, lsl #2]
    NEXT_
.Lm_8f:
    ldr     r2, [r7, #X_SR]
    GO      write32, bl
    NEXT_

#ifndef F32_PAGED
/* ---- a stack segment that is not flat: base X_SS, SP or ESP by X_SM ---- */
.macro OWN_PUSH                 /* r2; r0, r3 and r12 are lost */
    ldr     r0, [r5, #C_SP]
    ldr     r12, [r7, #X_SM]
    subs    r3, r0, #4
    and     r3, r3, r12
    bic     r0, r0, r12
    orrs    r0, r0, r3
    str     r0, [r5, #C_SP]
    ldr     r12, [r7, #X_SS]
    add     r0, r3, r12
    GO      write32, bl
.endm
.macro OWN_POP                  /* to r12, r1 more bytes go; r0 and r3 are lost */
    ldr     r0, [r5, #C_SP]
    ldr     r3, [r7, #X_SM]
    ands    r0, r0, r3
    ldr     r3, [r7, #X_SS]
    add     r0, r0, r3
    GO      read32, bl
    ldr     r0, [r5, #C_SP]
    ldr     r3, [r7, #X_SM]
    adds    r1, r1, r0
    adds    r1, r1, #4
    ands    r1, r1, r3
    bics    r0, r0, r3
    orrs    r0, r0, r1
    str     r0, [r5, #C_SP]
.endm
.Ls_push_reg:
    and     r2, r2, #7
    ldr     r2, [r5, r2, lsl #2]
.Ls_push2:
    OWN_PUSH
    NEXT_
.Ls_push_iv:
    ldr     r2, [r4], #4
    b       .Ls_push2
.Ls_push_ib:
    ldrsb   r2, [r4], #1
    b       .Ls_push2
.Ls_pop_reg:
    movs    r1, #0
    and     r2, r2, #7
    OWN_POP
    str     r12, [r5, r2, lsl #2]
    NEXT_
.Ls_leave:
    ldr     r0, [r5, #C_SP]
    ldr     r2, [r5, #C_BP]
    ldr     r3, [r7, #X_SM]
    bics    r0, r0, r3
    ands    r2, r2, r3
    orrs    r0, r0, r2
    str     r0, [r5, #C_SP]
    movs    r2, #5
    b       .Ls_pop_reg
.Ls_call:
    ldr     r1, [r4], #4
    sub     r2, r4, r11
    add     r1, r1, r2
.Ls_call_to:                    /* to r1, r2 is pushed */
    OWN_PUSH
    mov     r0, r1
    GO      goto
.Ls_ret_iw:
    ldrh    r1, [r4]
    b       1f
.Ls_ret:
    movs    r1, #0
1:  OWN_POP
    mov     r0, r12
    GO      goto
.Ls_ff:                         /* CALL and PUSH; the others as ever */
    ldrb    r1, [r4]
    ubfx    r1, r1, #3, #3
    cmp     r1, #2
    beq     1f
    cmp     r1, #6
    bne.w   .Lo_ff
1:  MODRM   .Lms_ff
    EREG    r0
    ldr     r3, [r5, r0, lsl #2]
2:  lsls    r2, r1, #26         /* bit 5: PUSH */
    mov     r2, r3
    bmi     .Ls_push2
    mov     r1, r3
    sub     r2, r4, r11
    b       .Ls_call_to
.Lms_ff:
    RD32    r3
    b       2b
.Ls_pushad:
    ldr     r1, [r5, #C_SP]
    str     r1, [r7, #X_SR]
    movs    r1, #0
1:  cmp     r1, #C_SP
    ite     eq
    ldreq   r2, [r7, #X_SR]
    ldrne   r2, [r5, r1]
    OWN_PUSH
    adds    r1, r1, #4
    cmp     r1, #32
    bne     1b
    NEXT_
.Ls_popad:                      /* with SP the high half of ESP comes from there */
    movs    r2, #28
1:  movs    r1, #0
    OWN_POP
    cmp     r2, #C_SP
    ite     ne
    strne   r12, [r5, r2]
    streq   r12, [r7, #X_SR]
    subs    r2, r2, #4
    bpl     1b
    ldr     r0, [r5, #C_SP]
    ldr     r1, [r7, #X_SR]
    ldr     r3, [r7, #X_SM]
    ands    r0, r0, r3
    bics    r1, r1, r3
    orrs    r0, r0, r1
    str     r0, [r5, #C_SP]
    NEXT_
.Ls_8d:
    NO_BASE
    MODRM   .Lms_8d
    BASE_AGAIN
    GO      undo_modrm          /* #UD */
.Lms_8d:
    BASE_AGAIN
    GREG    r1
    str     r0, [r5, r1, lsl #2]
    NEXT_
.Ls_ea5_1:
    ldr     r3, [r5, #C_BP]
    ldrsb   r0, [r4], #1
    b       1f
.Ls_ea5_2:
    ldr     r3, [r5, #C_BP]
    ldr     r0, [r4], #4
1:  add     r0, r0, r3
    ldr     r3, [r7, #X_SS]
    add     r0, r0, r3
    bx      r2
.macro EA_OWN m                 /* SIB: base ESP, EBP */
.Ls_ea4_\m:
    ldrb    r3, [r4]
    and     r3, r3, #7
    cmp     r3, #4
    .if \m
    it      ne
    cmpne   r3, #5
    .endif
    GO      ea4_\m, bne
    str     r2, [r7, #X_SR]
    adr.w   r2, .Ls_add + 1
    GO      ea4_\m
.endm
    EA_OWN  0
    EA_OWN  1
    EA_OWN  2
    .balign 4
.Ls_add:
    ldr     r2, [r7, #X_SR]
    ldr     r3, [r7, #X_SS]
    add     r0, r0, r3
    bx      r2
#endif

/* ---- x87: single precision and registers that are floats (fpu.c) as the
 * host has it, the rest in C ---- */
#ifdef F32_PAGED
    HOT
#endif
.macro FPU_C op                 /* C does it: address r0 (with a memory operand), ModR/M r1 */
    movs    r2, #\op
    b.w     .Lf_c
.endm
.macro TOS slow                 /* r3 = the FPU, r2 = the number of ST0, r12 = its place */
    ldr     r3, [r7, #X_FPU]
    ldrb     r2, [r3, #FPU_WIDE]
    cmp     r2, #0
    bne.w   \slow
    ldrb     r2, [r3, #FPU_TOP]
    add     r12, r3, r2, lsl #2
.endm
.macro STI                      /* r0 = the place of ST(i), after TOS */
    add     r0, r2, r1
    and     r0, r0, #7
    add     r0, r3, r0, lsl #2
.endm
.macro POP_ST                   /* r2 as TOS has it */
    adds    r2, r2, #1
    and     r2, r2, #7
    strb     r2, [r3, #FPU_TOP]
.endm
/* The place r0 = s0 op s1, by the ModR/M byte in r1; pops: so many times */
.macro ARITH pops
    ldr     r12, [r3, #FPU_MODE]
    ubfx    r2, r1, #3, #3
    vmsr    fpscr, r12
    tbb     [pc, r2]
9:  .byte   (10f - 9b) / 2, (11f - 9b) / 2, (12f - 9b) / 2, (12f - 9b) / 2
    .byte   (14f - 9b) / 2, (15f - 9b) / 2, (16f - 9b) / 2, (17f - 9b) / 2
10: vadd.f32 s2, s0, s1
    b       18f
11: vmul.f32 s2, s0, s1
    b       18f
14: vsub.f32 s2, s0, s1
    b       18f
15: vsub.f32 s2, s1, s0
    b       18f
16: vdiv.f32 s2, s0, s1
    b       18f
17: vdiv.f32 s2, s1, s0
18: vmrs    r2, fpscr
    eors    r2, r2, r12
    mov     r12, #0
    vmsr    fpscr, r12
    tst     r2, #(15 + FPU_INEXACT)     /* invalid, x/0, overflow, underflow */
    bne     19f
    vstr    s2, [r0, #FPU_F]
20: .if \pops
    ldrb     r2, [r3, #FPU_TOP]
    POP_ST
    .endif
    NEXT
19: bl      .Lf_odd
    add     lr, r7, #T_EA
    .if \pops                   /* what goes is a float (fppop()) */
    ldrb     r2, [r3, #FPU_TOP]
    ldrb    r12, [r3, #FPU_WIDE]
    movs    r0, #1
    lsls    r0, r0, r2
    bic     r12, r12, r0
    strb    r12, [r3, #FPU_WIDE]
    .endif
    b       20b
12: bl      .Lf_compare
    add     lr, r7, #T_EA
    ldrb     r2, [r3, #FPU_TOP]
    .if \pops
    adds    r2, r2, #1
    .endif
    ubfx    r12, r1, #3, #1     /* FCOMP, FCOMPP */
    add     r2, r2, r12
    and     r2, r2, #7
    strb     r2, [r3, #FPU_TOP]
    NEXT
.endm
.Lf_compare:                    /* C0, C2, C3 of s0 with s1; r0, r2 and r12 are lost */
    vcmp.f32 s0, s1
    movs    r2, #0
    vmrs    apsr_nzcv, fpscr
    it      eq
    moveq   r2, #0x4000
    it      mi
    movmi   r2, #0x100
    it      vs
    movvs   r2, #0x4500
    ldrh    r12, [r3, #FPU_SW]
    movw    r0, #0x4500
    bic     r12, r12, r0
    orr     r12, r12, r2
    strh    r12, [r3, #FPU_SW]
    movs    r2, #0
    vmsr    fpscr, r2
    bx      lr
.Lf_odd:                        /* (fpu, group, register, a, b) */
    push    {r0-r3, r12, lr}
    sub     sp, sp, #8
    subs    r2, r0, r3
    lsrs    r2, r2, #2
    ubfx    r1, r1, #3, #3
    mov     r0, r3
    vmov    r3, s0
    vstr    s1, [sp]
    LENT    fpu_arith_odd
    add     sp, sp, #8
    pop     {r0-r3, r12, pc}
/* (opcode - D8, ModR/M, address) */
.Lf_c:
    push    {r0, r1}
    CAN_FAULT
    mov     r3, r0
    mov     r0, r2
    mov     r2, r3
    bl      f32_fpu
    add     sp, sp, #8
    add     lr, r7, #T_EA
    cmp     r0, #0
    GO      fallback_start, beq
    NEXT

.Lo_d8:                         /* ST0 with ST(i), or a float */
    START
    MODRM   .Lm_d8
    TOS     .Lc_d8
    STI
    vldr    s1, [r0, #FPU_F]
2:  vldr    s0, [r12, #FPU_F]
    mov     r0, r12
    ARITH   0
.Lm_d8:
    RD32    r2
    vmov    s1, r2
    TOS     .Lc_d8
    b       2b
.Lc_d8:
    FPU_C   0
.Lm_da:                         /* integers */
    RD32    r2
    add     r3, r2, #0x1000000
    cmp     r3, #0x2000000      /* a float has it */
    bhs.w   .Lc_da
    vmov    s1, r2
    TOS     .Lc_da
1:  vcvt.f32.s32 s1, s1
    b       2b
.Lm_de:
    RD16    r2
    sxth    r2, r2
    vmov    s1, r2
    TOS     .Lc_de
    b       1b
.macro FLOAT64 c, wide           /* r0 = the bits of the float that the double at r0 is; to \wide: r3 and r2 have it */
    RD32    r3
    adds    r0, r0, #4
    RD32    r2
    subs    r0, r0, #4
    lsls    r12, r3, #3
    bne.w   \wide
    bic     r12, r2, #0x80000000
    sub     r12, r12, #(896 << 20)
    sub     r12, r12, #(1 << 20)
    cmp     r12, #(254 << 20)
    bhs     95f
    add     r12, r12, #(1 << 20)
    and     r0, r2, #0x80000000
    orr     r0, r0, r12, lsl #3
    orr     r0, r0, r3, lsr #29
94:
    .subsection 1
95: orrs    r12, r3, r2, lsl #1 /* 0 */
    bne.w   \c
    mov     r0, r2
    b.w     94b
    .previous
.endm
.Lm_dc:
    ldr     r3, [r7, #X_FPU]
    ldrb    r2, [r3, #FPU_WIDE]
    cmp     r2, #0
    bne     .Lc_dc
    FLOAT64 .Lc_dc, .Lc_dc
    vmov    s1, r0
    TOS     .Lc_dc
    b       2b
.Lo_dc:
    START
    MODRM   .Lm_dc
    TOS     .Lc_dc
    STI
    vldr    s0, [r12, #FPU_F]
    vldr    s1, [r0, #FPU_F]
    ARITH   0
.Lc_dc:
    FPU_C   4
.Lo_de:
    START
    MODRM   .Lm_de
    TOS     .Lc_de
    STI
    vldr    s0, [r12, #FPU_F]
    vldr    s1, [r0, #FPU_F]
    ARITH   1
.Lc_de:
    FPU_C   6

.Lo_d9:
    START
    MODRM   .Lm_d9
    ubfx    r2, r1, #3, #3
    cmp     r2, #1
    bhi     3f
    TOS     .Lc_d9
    STI
    tst     r1, #8
    bne     1f
    ldr     r0, [r0, #FPU_F]    /* FLD ST(i) */
    b       .Lf_push
1:  ldr     r2, [r0, #FPU_F]    /* FXCH */
    ldr     r1, [r12, #FPU_F]
    str     r2, [r12, #FPU_F]
    str     r1, [r0, #FPU_F]
    NEXT
3:  TOS     .Lc_d9
    mov     r0, #0x3F800000
    cmp     r1, #0xE8           /* FLD1 */
    beq     .Lf_push
    movs    r0, #0
    cmp     r1, #0xEE           /* FLDZ */
    beq     .Lf_push
    ldr     r0, [r12, #FPU_F]
    cmp     r1, #0xE0
    blo     .Lc_d9
    cmp     r1, #0xE1
    bhi     .Lc_d9
    ite     eq
    biceq   r0, r0, #0x80000000 /* FABS */
    eorne   r0, r0, #0x80000000 /* FCHS */
    str     r0, [r12, #FPU_F]
    NEXT
.Lc_d9:
    FPU_C   1
.Lm_d9:
    ubfx    r2, r1, #3, #3
    tbb     [pc, r2]
9:  .byte   (10f - 9b) / 2, (11f - 9b) / 2, (12f - 9b) / 2, (12f - 9b) / 2
    .byte   (11f - 9b) / 2, (15f - 9b) / 2, (11f - 9b) / 2, (17f - 9b) / 2
11: b       .Lc_d9
10: RD32    r2                  /* FLD */
    mov     r0, r2
    ldr     r3, [r7, #X_FPU]
.Lf_push:                       /* r0, the bits of a float; r3 = the FPU */
    ldrb     r2, [r3, #FPU_TOP]
    ldrb    r12, [r3, #FPU_WIDE]
    subs    r2, r2, #1
    and     r2, r2, #7
    strb     r2, [r3, #FPU_TOP]
    cmp     r12, #0
    bne     2f
1:  add     r12, r3, r2, lsl #2
    str     r0, [r12, #FPU_F]
    NEXT
2:  movs    r1, #1              /* this one is a float now */
    lsls    r1, r1, r2
    bic     r12, r12, r1
    strb    r12, [r3, #FPU_WIDE]
    b       1b
12: TOS     .Lc_d9              /* FST, FSTP */
    ldr     r2, [r12, #FPU_F]
3:  WR32
    lsls    r1, r1, #28         /* bit 3: pop */
    bpl     4f
    ldr     r3, [r7, #X_FPU]
    ldrb     r2, [r3, #FPU_TOP]
    POP_ST
4:  NEXT
17: ldr     r3, [r7, #X_FPU]    /* FNSTCW */
    ldrh    r2, [r3, #FPU_CW]
    WR16
    NEXT
15: RD16    r2                  /* FLDCW: as setcw() */
    ldr     r3, [r7, #X_FPU]
    strh    r2, [r3, #FPU_CW]
    rbit    r12, r2
    lsl     r12, r12, #2
    and     r12, r12, #0xC00000
    tst     r2, #0x300
    it      eq
    orreq   r12, r12, #FPU_INEXACT
    str     r12, [r3, #FPU_MODE]
    ubfx    r12, r2, #8, #2
    strb    r12, [r3, #FPU_WIDE + 1]
    ubfx    r2, r2, #10, #2
    strb    r2, [r3, #FPU_TOP + 1]
    NEXT

.Lo_db:
    START
    MODRM   .Lm_db
.Lc_db:
    FPU_C   3
.Lm_db:
    ubfx    r2, r1, #3, #3
    cmp     r2, #1
    beq     .Lc_db
    cmp     r2, #3
    bhi     .Lm_real80
    cmp     r2, #0
    bne     2f
    RD32    r2                  /* FILD */
    add     r3, r2, #0x1000000
    cmp     r3, #0x2000000      /* a float has it */
    bhs     .Lc_db
.Lf_int:
    vmov    s0, r2
    ldr     r3, [r7, #X_FPU]
    vcvt.f32.s32 s0, s0
    vmov    r0, s0
    b       .Lf_push
2:  TOS     .Lc_db              /* FIST, FISTP */
    ldr     r2, [r3, #FPU_MODE]
    vldr    s0, [r12, #FPU_F]
    vmsr    fpscr, r2
    vcvtr.s32.f32 s0, s0
    vmrs    r3, fpscr
    movs    r2, #0
    vmsr    fpscr, r2
    lsls    r3, r3, #31         /* it does not fit */
    bne     .Lc_db
    vmov    r2, s0
    b       3b
.Lm_real80:
    cmp     r2, #7
    beq     .Lfstp80
    cmp     r2, #5
    bne     .Lc_db
    RD32    r3                  /* FLD, 80 bits: as setraw() */
    cmp     r3, #0
    bne     .Lc_db
    adds    r0, r0, #4
    RD32    r2
    adds    r0, r0, #4
    RD16    r3
    subs    r0, r0, #8
    lsls    r12, r2, #24
    bne     .Lc_db
    ubfx    r12, r3, #0, #15
    cmp     r2, #0
    bpl     1f
    sub     r12, r12, #(16383 - 127)
    subs    r12, r12, #1
    cmp     r12, #254
    bhs     .Lc_db
    add     r12, r12, #1
    lsrs    r0, r3, #15
    lsls    r0, r0, #31
    orr     r0, r0, r12, lsl #23
    ubfx    r2, r2, #8, #23
    orrs    r0, r0, r2
2:  ldr     r3, [r7, #X_FPU]
    b       .Lf_push
1:  orrs    r12, r12, r2        /* 0 */
    bne     .Lc_db
    lsrs    r0, r3, #15
    lsls    r0, r0, #31
    b       2b

/* ST0 is a wide one, or another is (r2 = FPU_WIDE); \d = its number, and
 * back with its place at 1b, if it is not the one. */
.macro WIDE_ST0 d
    ldrb    \d, [r3, #FPU_TOP]
    lsrs    r2, r2, \d
    lsls    r2, r2, #31
    itt     pl
    addpl   \d, r3, \d, lsl #2
    bpl     1b
.endm
.Lfstp80:
    TOS     5f
1:  ldr     r2, [r12, #FPU_F]
    lsls    r12, r2, #1
    beq     3f
    sub     r3, r12, #0x01000000
    cmp     r3, #0xFE000000
    bhs     .Lc_db              /* a denormal, infinite, NaN */
    lsrs    r12, r12, #24
    add     r12, r12, #(16383 - 127)
    lsrs    r3, r2, #31
    orr     r12, r12, r3, lsl #15
    lsls    r3, r2, #8
    orr     r3, r3, #0x80000000
    movs    r2, #0
2:  push    {r3, r12}           /* r2, r3, r12: the 80 bits */
    WR32
    ldr     r2, [sp]
    adds    r0, r0, #4
    WR32
    pop     {r2, r3}
    mov     r2, r3
    adds    r0, r0, #4
    WR16
    b       .Lf_stored
3:  lsrs    r12, r2, #31
    lsls    r12, r12, #15
    movs    r3, #0
    movs    r2, #0
    b       2b
5:  WIDE_ST0 r12
    ldrb    r2, [r3, #FPU_TAGW]
    lsrs    r2, r2, r12
    lsls    r2, r2, #31
    bmi     4f
    add     r12, r12, r12, lsl #1
    add     r12, r3, r12, lsl #2
    ldr     r2, [r12, #FPU_RAW]
    ldr     r3, [r12, #FPU_RAW + 4]
    ldrh    r12, [r12, #FPU_RAW + 8]
    b       2b
4:  add     r12, r3, r12, lsl #3
    ldr     r2, [r12, #FPU_ST]
    ldr     r3, [r12, #FPU_ST + 4]
    ubfx    r12, r3, #20, #11
    add     r12, r12, #1
    lsrs    r12, r12, #1
    lsls    r12, r12, #22       /* 0, a denormal, infinite, NaN */
    beq     .Lc_db
    ubfx    r12, r3, #20, #11
    add     r12, r12, #(16383 - 1023)
    cmp     r3, #0
    it      mi
    orrmi   r12, r12, #0x8000
    lsls    r3, r3, #11
    orr     r3, r3, #0x80000000
    orr     r3, r3, r2, lsr #21
    lsls    r2, r2, #11
    b       2b

.Lm_dd:
    ubfx    r2, r1, #3, #3
    cmp     r2, #0
    beq     .Lfld64
    subs    r2, r2, #2
    cmp     r2, #1
    bhi     .Lc_dd
    TOS     5f                  /* FST, FSTP, a double */
1:  ldr     r2, [r12, #FPU_F]
    lsls    r12, r2, #1
    beq     3f
    sub     r3, r12, #0x01000000
    cmp     r3, #0xFE000000
    bhs     .Lc_dd              /* a denormal, infinite, NaN */
    and     r3, r2, #0x80000000
    orr     r3, r3, r12, lsr #4
    add     r3, r3, #(896 << 20)
    lsls    r2, r2, #29
2:  push    {r3, r12}           /* r2, r3: the 64 bits */
    WR32
    pop     {r2, r3}
    adds    r0, r0, #4
    WR32
.Lf_stored:                     /* FSTP: it goes, maybe a wide one */
    lsls    r1, r1, #28
    bpl     4f
    ldr     r3, [r7, #X_FPU]
    ldrb    r2, [r3, #FPU_TOP]
    ldrb    r0, [r3, #FPU_WIDE]
    movs    r1, #1
    lsls    r1, r1, r2
    bics    r0, r0, r1
    strb    r0, [r3, #FPU_WIDE]
    POP_ST
4:  NEXT
3:  mov     r3, r2
    movs    r2, #0
    b       2b
5:  WIDE_ST0 r12
    ldrh    r2, [r3, #FPU_TAGR]
    orr     r2, r2, r2, lsr #8
    lsrs    r2, r2, r12
    lsls    r2, r2, #31
    bpl     .Lc_dd              /* (only with 80 bits) */
    add     r12, r3, r12, lsl #3
    ldr     r2, [r12, #FPU_ST]
    ldr     r3, [r12, #FPU_ST + 4]
    b       2b
.Lfld64:
    FLOAT64 .Lc_dd, 6f
    ldr     r3, [r7, #X_FPU]
    b       .Lf_push
6:  ldr     r0, [r7, #X_FPU]    /* as fpset() */
    ldrb    r12, [r0, #FPU_TOP]
    sub     r12, r12, #1
    and     r12, r12, #7
    strb    r12, [r0, #FPU_TOP]
    add     r1, r0, r12, lsl #3
    str     r3, [r1, #FPU_ST]
    str     r2, [r1, #FPU_ST + 4]
    movs    r1, #1
    lsl     r1, r1, r12
    ldrb    r2, [r0, #FPU_WIDE]
    ldrb    r3, [r0, #FPU_TAGW]
    orrs    r2, r2, r1
    orrs    r3, r3, r1
    strb    r2, [r0, #FPU_WIDE]
    strb    r3, [r0, #FPU_TAGW]
    NEXT
.Lo_dd:
    START
    MODRM   .Lm_dd
    ubfx    r2, r1, #3, #3
    subs    r2, r2, #2
    cmp     r2, #1
    bhi     .Lc_dd
    TOS     .Lc_dd              /* FST, FSTP ST(i) */
    STI
    ldr     r12, [r12, #FPU_F]
    str     r12, [r0, #FPU_F]
    lsls    r1, r1, #28
    bpl     1f
    POP_ST
1:  NEXT
.Lc_dd:
    FPU_C   5
.Lo_da:
    START
    MODRM   .Lm_da
    cmp     r1, #0xE9           /* FUCOMPP */
    bne     .Lc_da
    TOS     .Lc_da
    STI
    vldr    s0, [r12, #FPU_F]
    vldr    s1, [r0, #FPU_F]
    bl      .Lf_compare
    add     lr, r7, #T_EA
    ldrb    r2, [r3, #FPU_TOP]
    adds    r2, r2, #2
    and     r2, r2, #7
    strb    r2, [r3, #FPU_TOP]
    NEXT
.Lc_da:
    FPU_C   2
.Lm_df:
    ubfx    r2, r1, #3, #3
    cmp     r2, #5
    beq     1f
    cmp     r2, #7
    beq     2f
    cmp     r2, #0
    bne     .Lc_df
    RD16    r2                  /* FILD */
    sxth    r2, r2
    b       .Lf_int
1:  RD32    r2                  /* FILD, 64 bits */
    adds    r0, r0, #4
    RD32    r3
    subs    r0, r0, #4
    cmp     r3, r2, asr #31
    bne     .Lc_df
    add     r3, r2, #0x1000000
    cmp     r3, #0x2000000
    bhs     .Lc_df
    b       .Lf_int
2:  TOS     .Lc_df              /* FISTP, 64 bits */
    ldr     r2, [r3, #FPU_MODE]
    vldr    s0, [r12, #FPU_F]
    vmsr    fpscr, r2
    vcvtr.s32.f32 s0, s0
    vmrs    r3, fpscr
    movs    r2, #0
    vmsr    fpscr, r2
    lsls    r3, r3, #31
    bne     .Lc_df
    vmov    r2, s0
    WR32
    asrs    r2, r2, #31
    adds    r0, r0, #4
    WR32
    b       .Lf_stored
.Lo_df:
    START
    MODRM   .Lm_df
    cmp     r1, #0xE0
    bne     .Lc_df
    ldr     r3, [r7, #X_FPU]    /* FNSTSW AX */
    ldrh    r2, [r3, #FPU_SW]
    ldrb     r12, [r3, #FPU_TOP]
    bfi     r2, r12, #11, #3
    strh    r2, [r5, #C_AX]
    NEXT
.Lc_df:
    FPU_C   7
    .ltorg

/* ports: (port, size, EIP). A VGA program in planes has one for each column. */
    HOT
.Lw_in:
.Lw_out:
    movs    r1, #2
    b       1f
.Lo_in:
.Lo_out:
    tst     r2, #1
    ite     ne
    movne   r1, #4
    moveq   r1, #1
1:  ldr     r3, [r7, #X_PORTS]
    cbz     r3, 3f
    tst     r2, #8
    ite     ne
    ldrhne  r0, [r5, #C_DX]
    ldrbeq  r0, [r4], #1
    lsls    r3, r2, #30         /* bit 1: OUT */
    EIP     r2
    bmi     2f
    bl      f32_in
    b       4f
2:  bl      f32_out
4:  add     lr, r7, #T_EA
    cbnz    r0, 5f
    NEXT
5:  ldr     r3, [r7, #X_STATE]      /* the CPU is elsewhere */
    ldr     r0, [r3, #S_IP]
    GO      leave
3:  cmp     r1, #2
    GO      fallback_start, beq
    GO      fallback
    COLD

    CALLS   cold_
/* to the code in SRAM */
.macro TO l:vararg
    .irp x, \l
.Lcold_\x:
    ldr     pc, =.L\x + 1
    .endr
.endm
    TO      batch, fallback, fallback_start, leave, goto, flags_in, flags_out, push2, taken, undo_modrm
    TO      ea4_0, ea4_1, ea4_2
#ifdef F32_PAGED
    TO      read32, write32, parity
#endif
.Lcold_next:
    NEXT
    .ltorg
    .subsection 2
    .size fast32_cold, . - fast32_cold

/* ---- tables ---- */
    .section HOT_DATA, "aw", %progbits
    .balign 8
#ifdef F32_PAGED
    .space  8                   /* X_LENT */
    .global fast32p_edges
    .type fast32p_edges, %object
    .size fast32p_edges, 64
fast32p_edges:
    .space  64                  /* X_EDGES */
#endif
    .space  44                  /* the state, from X_MEMORY on */
    .space  8                   /* the state */
    .word   0xFFFFFFFF, 0       /* X_SM, X_SS: flat */
    .space  28
    .word   cpu_state
    .space  28
.macro T l:vararg
    .irp x, \l
    .word   .L\x + 1
    .endr
.endm
.macro TN n, x
    .rept \n
    .word   .L\x + 1
    .endr
.endm
#define F fallback
#define S fallback_start
    .global fast32_tables
fast32_tables:
/* 00 */ T o_alu0_0, o_alu0_1, o_alu0_2, o_alu0_3, o_alu0_4, o_alu0_5, F, F
         T o_alu1_0, o_alu1_1, o_alu1_2, o_alu1_3, o_alu1_4, o_alu1_5, F, p_0f
         T o_alu2_0, o_alu2_1, o_alu2_2, o_alu2_3, o_alu2_4, o_alu2_5, F, F
         T o_alu3_0, o_alu3_1, o_alu3_2, o_alu3_3, o_alu3_4, o_alu3_5, F, F
         T o_alu4_0, o_alu4_1, o_alu4_2, o_alu4_3, o_alu4_4, o_alu4_5, p_flat, F
         T o_alu5_0, o_alu5_1, o_alu5_2, o_alu5_3, o_alu5_4, o_alu5_5, p_flat, F
         T o_alu6_0, o_alu6_1, o_alu6_2, o_alu6_3, o_alu6_4, o_alu6_5, p_flat, F
         T o_alu7_0, o_alu7_1, o_alu7_2, o_alu7_3, o_alu7_4, o_alu7_5, p_flat, F
/* 40 */ TN 8, o_inc
         TN 8, o_dec
/* 50 */ T o_push0, o_push1, o_push2, o_push3, o_push4, o_push5, o_push6, o_push7
         T o_pop0, o_pop1, o_pop2, o_pop3, o_pop4, o_pop5, o_pop6, o_pop7
/* 60 */ T o_pushad, o_popad, F, F, F, F, p_66, F
         T o_push_iv, o_69, o_push_ib, o_6b, F, F, F, F
/* 70 */ T o_j0, o_j1, o_j2, o_j3, o_j4, o_j5, o_j6, o_j7
         T o_j8, o_j9, o_jp, o_jp, o_jc, o_jd, o_je, o_jf
/* 80 */ T o_80, o_81, o_80, o_83, o_84, o_85, o_86, o_87
         T o_88, o_89, o_8a, o_8b, F, o_8d, F, o_8f
/* 90 */ T o_nop
         TN 7, o_xchg
         T o_cwde, o_cdq, F, o_wait, F, F, o_sahf, o_lahf
/* A0 */ T o_a0, o_a1, o_a2, o_a3, o_string, o_string, o_string, o_string
         T o_a8, o_a9, o_string, o_string, o_string, o_string, o_string, o_string
/* B0 */ TN 8, o_mov8
         TN 8, o_mov32
/* C0 */ T o_c0, o_c1, o_ret_iw, o_ret, F, F, o_c6, o_c7
         T o_enter, o_leave, F, F, F, F, F, F
/* D0 */ T o_d0, o_d1, o_d2, o_d3, F, F, F, o_xlat
         TN 8, F                /* f32_x87() */
/* E0 */ T o_loopz, o_loopz, o_loop, o_jecxz, o_in, o_in, o_out, o_out
         T o_call, o_jmp32, F, o_jmp8, o_in, o_in, o_out, o_out
/* F0 */ T F, F, p_rep, p_rep, F, o_cmc, o_f6, o_f7
         T o_clc, o_stc, F, F, o_cld, o_std, o_fe, o_ff
/* 0F 80 to BF */
/* 80 */ T t_j0, t_j1, t_j2, t_j3, t_j4, t_j5, t_j6, t_j7
         T t_j8, t_j9, t_jp, t_jp, t_jc, t_jd, t_je, t_jf
/* 90 */ TN 16, t_set
/* A0 */ T S, S, S, t_bit0, t_a4, t_a5, S, S
         T S, S, S, t_bit1, t_ac, t_ad, S, t_af
/* B0 */ T S, S, S, t_bit2, S, S, t_b6, t_b7
         T S, S, t_ba, t_bit3, S, S, t_be, t_bf
/* addresses, by ModR/M */
.irp m, 0, 1, 2
    .rept 8
    .if \m == 0
    T       ea0_0, ea1_0, ea2_0, ea3_0, ea4_0, ea_disp, ea6_0, ea7_0
    .else
    T       ea0_\m, ea1_\m, ea2_\m, ea3_\m, ea4_\m, ea5_\m, ea6_\m, ea7_\m
    .endif
    .endr
.endr
/* What f32_x87() puts there: D8 to DF */
    .section .rodata.fast32_x87, "a", %progbits
    .balign 4
    .global fast32_x87
    .type fast32_x87, %object
fast32_x87:
         T o_d8, o_d9, o_da, o_db, o_dc, o_dd, o_de, o_df
    .size fast32_x87, . - fast32_x87
#ifndef F32_PAGED
/* What f32_stack() changes for another stack segment: { entry, flat, own },
 * the entry + 65536 * n for every eighth from there on */
.macro OWN at, n, flat, own
    .word   (\at) + (\n << 16), .L\flat + 1, .L\own + 1
.endm
    .section .rodata.fast32_own_stack, "a", %progbits
    .balign 4
    .global fast32_own_stack, fast32_own_stack_end
    .type fast32_own_stack, %object
fast32_own_stack:
.irp n, 0, 1, 2, 3, 4, 5, 6, 7
    OWN     0x50 + \n, 1, o_push\n, s_push_reg
    OWN     0x58 + \n, 1, o_pop\n, s_pop_reg
.endr
    OWN     0x26, 4, p_flat, fallback
    OWN     0x60, 1, o_pushad, s_pushad
    OWN     0x61, 1, o_popad, s_popad
    OWN     0x68, 1, o_push_iv, s_push_iv
    OWN     0x6A, 1, o_push_ib, s_push_ib
    OWN     0x8D, 1, o_8d, s_8d
    OWN     0x8F, 1, o_8f, fallback
    OWN     0xC2, 1, o_ret_iw, s_ret_iw
    OWN     0xC3, 1, o_ret, s_ret
    OWN     0xC8, 1, o_enter, fallback
    OWN     0xC9, 1, o_leave, s_leave
    OWN     0xE8, 1, o_call, s_call
    OWN     0xFF, 1, o_ff, s_ff
    OWN     T_EA / 4 + 0x04, 8, ea4_0, s_ea4_0
    OWN     T_EA / 4 + 0x44, 8, ea4_1, s_ea4_1
    OWN     T_EA / 4 + 0x84, 8, ea4_2, s_ea4_2
    OWN     T_EA / 4 + 0x45, 8, ea5_1, s_ea5_1
    OWN     T_EA / 4 + 0x85, 8, ea5_2, s_ea5_2
fast32_own_stack_end:
    .size fast32_own_stack, . - fast32_own_stack
#endif
/* after 66h, in flash */
    .section .rodata.fast32_table_66, "a", %progbits
    .balign 4
    .type fast32_table_66, %object
    .size fast32_table_66, 1024
fast32_table_66:
/* 00 */ T S, w_alu0_1, S, w_alu0_3, S, w_alu0_5, S, S
         T S, w_alu1_1, S, w_alu1_3, S, w_alu1_5, S, w_0f
         T S, w_alu2_1, S, w_alu2_3, S, w_alu2_5, S, S
         T S, w_alu3_1, S, w_alu3_3, S, w_alu3_5, S, S
         T S, w_alu4_1, S, w_alu4_3, S, w_alu4_5, S, S
         T S, w_alu5_1, S, w_alu5_3, S, w_alu5_5, S, S
         T S, w_alu6_1, S, w_alu6_3, S, w_alu6_5, S, S
         T S, w_alu7_1, S, w_alu7_3, S, w_alu7_5, S, S
/* 40 */ TN 8, w_inc
         TN 8, w_dec
/* 50 */ TN 16, S
/* 60 */ TN 16, S
/* 70 */ TN 16, S
/* 80 */ T S, w_81, S, w_83, S, w_85, S, w_87
         T S, w_89, S, w_8b, S, w_8d, S, S
/* 90 */ T o_nop
         TN 7, w_xchg
         T w_cbw, w_cwd, S, S, S, S, S, S
/* A0 */ T S, w_a1, S, w_a3, S, w_string, S, w_string
         T S, w_a9, S, w_string, S, w_string, S, w_string
/* B0 */ TN 8, S
         TN 8, w_mov16
/* C0 */ T S, w_c1, S, S, S, S, S, w_c7
         TN 8, S
/* D0 */ T S, w_d1, S, w_d3, S, S, S, S
         T S, w_d9, S, S, S, S, S, S
/* E0 */ T S, S, S, S, S, w_in, S, w_out
         T S, S, S, S, S, w_in, S, w_out
/* F0 */ T S, S, w_rep, w_rep, S, S, S, S
         T S, S, S, S, S, S, S, w_ff
/* Not in the firmware: its linker then asks for it in every library, too. */
#ifdef __linux__
    .section .note.GNU-stack, "", %progbits
#endif
