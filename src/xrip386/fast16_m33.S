/*
 * fast16: a threaded interpreter for 16-bit real-mode code, for the
 * Cortex-M33 (docs/FDOS-JIT-architecture.md, section 76; the C side and the
 * rare paths are in fast16.inl).
 *
 * run_instructions() decodes through cpu_state for every instruction, about
 * 130 ARM instructions each. Translated code is 12 times as large as the
 * x86 code: a program with a large working set runs it from PSRAM, as slow
 * as an interpreter. This loop stays in SRAM and fetches only the dense
 * x86 code. Direct threading and leaving the unusual to the full
 * interpreter follow frank-dos' fastloop16.inc (MIT); the rest is new.
 *
 * Registers:
 *   r4  the next x86 byte (host address)    r8  instructions left in the batch
 *   r5  CPU (gprx at 0)                     r9  default segment base, linear
 *   r6  cpu_state                           r10 the same for BP-based operands
 *   r7  the tables                          r11 guest memory (host address of 0)
 *   lr  ea_tab (a call reloads it)
 *   r0  linear address of the operand, r1 ModR/M, r2 opcode, r3 r12 scratch
 *
 * Decoding: op_tab[opcode]; a ModR/M opcode goes on by ea_tab[modrm], one of
 * 24 address forms, then mem_tab[opcode], or by reg_tab[opcode].
 *
 * Flags: NZCV of the host, C in the x86 sense, in f16_nz (bit 0: 8-bit
 * operands, bit 1: AF is 0); the result and the operands, their sign at bit
 * 31, for PF and AF. They become EFLAGS where C reads them. AF after shifts,
 * rotates by RCL/RCR and MUL is 0 (undefined on the 386; XRIP keeps it).
 *
 * Segment overrides change r9 and r10 for one instruction: r8 is 0 then, and
 * .Lbatch puts them back. The code window: IP is below f16_window when a
 * batch of up to 64 instructions starts and after every jump, 976 bytes
 * below the end of the segment and of conventional memory, so there is no
 * check per instruction. IRQs are looked at between batches.
 *
 * F16_PAGED (fast16p_m33.S) is the variant for guest memory in the page
 * cache of ega128_paging.c, the firmware with paging on a board without
 * PSRAM. r11 points to a table then: for every guest page the host's address
 * less the guest's, or 0. The code window is the page of CS:IP; it stays in
 * the cache, and a batch is as long as what is left there allows.
 */
    .syntax unified
    .thumb
#if defined(__ARM_ARCH_8M_MAIN__)
    .cpu cortex-m33
#endif

/* CPU */
#define C_FLAGS   40
#define C_INTR    48
#define C_SHADOW  1204          /* IRQs wait for one more instruction */
#define C_AX 0
#define C_CX 4
#define C_DX 8
#define C_BX 12
#define C_SP 16
#define C_BP 20
#define C_SI 24
#define C_DI 28
#if F16_PAGED
#define fast16_run    fast16p_run
#define fast16_tables fast16p_tables
#define fast16_state  fast16p_state
#endif
/* cpu_state_t (cpu.h checks these) */
#define S_IP      0
#define S_STACK32 54
#define S_FLAGSOP 55
#define S_ES      72
#define S_CS      76
#define S_SS      80
#define S_DS      84
#if defined(NO_PAGING)          /* f16_state_t, from RS on */
#define RS        r6
#define S_F16     96
#else                           /* before the tables: SRAM that is lent to it */
#define RS        r7
#define S_F16     -100
#endif
#define S_RES     (S_F16 + 0)
#define S_NZ      (S_F16 + 4)
#define S_DST     (S_F16 + 8)
#define S_SRC     (S_F16 + 12)
#define S_CBASE   (S_F16 + 16)
#define S_WINDOW  (S_F16 + 20)
#define S_LEFT    (S_F16 + 24)
#define S_KEPT    (S_F16 + 28)
#define S_OVR     (S_F16 + 32)
#define S_START   (S_F16 + 36)
#define S_MAP     (S_F16 + 40)
#define S_SEGREGS (S_F16 + 44)
#define S_ARMED   (S_F16 + 48)
#define S_ENTRIES (S_F16 + 52)
#define S_LIMIT   (S_F16 + 56)
#define S_CUT     (S_F16 + 60)
#define S_RET     (S_F16 + 64)
#define S_HEAT    (S_F16 + 68)
#define S_KILLED  (S_F16 + 72)
#define S_MAPH    (S_F16 + 76)
#define S_EXT     (S_F16 + 80)
#define S_STACK   (S_F16 + 84)
#define S_UPPER   (S_F16 + 88)
#define S_TABLE   (S_F16 + 92)
#define S_MASK    (S_F16 + 96)
#define S_SEG     196           /* the selectors */
#define S_ESH     208           /* for the traces: ES and SS as host addresses */
#define S_SSH     212
#define S_CPU     216
#define S_MODE    220
#define S_KNOWN   224           /* SS and DS that S_MODE is for */
#define S_SSCLEAN 232
#define S_EDGE    236
#define S_FPU     748           /* for x87_fast.inl, or 0: XRIP does it */

#include "fast16_jit.h"

#define EMS_FIRST  0xD0000      /* the page frame (ems.h), with EMULATE_LTEMS */
#define EMS_BEHIND 0xE0000
#define LIMIT8    0xA0000       /* conventional memory, read and written directly; */
#define LIMIT16   0x9F000       /* words: an immediate below it, the rest by calls */
#define MARGIN    976
#define T_REG     1024
#define T_MEM     2048
#define T_EA      3072
#if F16_PAGED                   /* ega128_fast_t (ega128_paging.h checks these) */
#define PAGE_BITS 10
#define PAGES     1088          /* the first megabyte and the HMA */
#define P_DIRTY   (4096 - T_EA) /* from lr on: behind the tables; */
#define P_SEAM    -24           /* these from r11 on */
#define P_CODE    -8
#define P_WINDOW  -4
#define S_END     S_MAP         /* where the code in the page or the segment ends */
#define BATCH     32
#define LONGEST   8             /* bytes of an instruction with its prefix */
#endif

/* The firmware with paging has two variants of it, one of which is copied
 * into SRAM (memmap.ld.in, fast16_load()). */
#if defined(NO_PAGING) || !defined(__ARM_ARCH_8M_MAIN__)
#define TEXT_SECTION .section .time_critical.fast16, "ax", %progbits
#elif F16_PAGED
#define TEXT_SECTION .section .fast16p.text, "ax", %progbits
#else
#define TEXT_SECTION .section .fast16d.text, "ax", %progbits
#endif

/* Rare instructions are in flash (COLD) where traces have the use of the SRAM:
 * those that Doom 386's DOS extender and Doom 286 hardly run (section 79.29). */
.set cold, 0
.macro HOT
    .set cold, 0
    TEXT_SECTION
.endm
#if defined(NO_PAGING) && FAST32 && FAST16_JIT
#define HAS_COLD 1
.macro COLD
    .set cold, 1
    .section .text.fast16_cold, "ax", %progbits
.endm
    COLD
    .balign 4
    .global fast16_cold
    .thumb_func
    .type fast16_cold, %function
fast16_cold:
#else
.macro COLD
.endm
#endif
.macro GO to, op=b              /* a branch or call to .L\to, from both */
    .if cold
    \op\().w .Lcold_\to
    .else
    \op\().w .L\to
    .endif
.endm
.macro COLD_IF bit
    .if \bit
    COLD
    .else
    HOT
    .endif
.endm
    HOT
    .balign 4
    .global fast16_run
    .thumb_func
    .type fast16_run, %function

.macro FETCH
    subs    r8, r8, #1
    bmi.w   .Lbatch
#ifdef F16_PROFILE              /* tools/fast16_test: runs by address, at 4 * r4 */
    push    {r0, r1}
    lsls    r0, r4, #2
    ldr     r1, [r0]
    adds    r1, r1, #1
    str     r1, [r0]
    pop     {r0, r1}
#endif
    ldrb    r2, [r4], #1
    ldr     pc, [r7, r2, lsl #2]
.endm
.macro NEXT
#ifdef F16_PROFILE              /* (short branches must reach) */
    b.w     .Lnext
#else
    .if cold
    GO      next
    .else
    FETCH
    .endif
#endif
.endm
.macro NEXT_                    /* the same, smaller, for rare instructions */
    GO      next
.endm

/* ---- memory: the address in r0; t is lost, too ---- */
#if F16_PAGED
.macro PAGE_OF t                /* Z: not in the cache */
    .ifc \t, r12
    lsr     r12, r0, #PAGE_BITS
    ldr     r12, [r11, r12, lsl #2]
    cmp     r12, #0
    .else
    lsrs    \t, r0, #PAGE_BITS
    ldr     \t, [r11, \t, lsl #2]
    cmp     \t, #0
    .endif
.endm
.macro IF_ODD t, to             /* only then a word may be in two pages */
    .ifc \t, r12
    tst     r0, #1
    bne.w   \to
    .else
    lsls    \t, r0, #31
    bmi.w   \to
    .endif
.endm
.macro IF_WHOLE t, to           /* it is in one */
    .ifc \t, r12
    mvn     r12, r0
    lsls    r12, r12, #(32 - PAGE_BITS)
    .else
    mvns    \t, r0
    lsls    \t, \t, #(32 - PAGE_BITS)
    .endif
    bne.w   \to
.endm
.macro RD8_ d, t
    PAGE_OF \t
    beq.w   91f
    ldrb    \d, [\t, r0]
92:
    .subsection 1
91: bl      .Lread8
    mov     \d, r12
    b.w     92b
    .previous
.endm
.macro RD16_ d, t
    IF_ODD  \t, 90f
93: PAGE_OF \t
    beq.w   91f
    ldrh    \d, [\t, r0]
92:
    .subsection 1
90: IF_WHOLE \t, 93b
91: bl      .Lread16
    mov     \d, r12
    b.w     92b
    .previous
.endm
.macro RD8 d, t
    .ifb \t
    RD8_    \d, \d
    .else
    RD8_    \d, \t
    .endif
.endm
.macro RD16 d, t
    .ifb \t
    RD16_   \d, \d
    .else
    RD16_   \d, \t
    .endif
.endm
/* the value in r2; r1 and r3 are lost. (r11 is no multiple of 256.) */
.macro WR8
    lsrs    r1, r0, #PAGE_BITS
    ldr     r3, [r11, r1, lsl #2]
    cmp     r3, #0
    beq.w   91f
    strb    r2, [r3, r0]
    add     r1, r1, lr
    strb    r11, [r1, #P_DIRTY]
92:
    .subsection 1
91: bl      .Lwrite8
    b.w     92b
    .previous
.endm
.macro WR16
    IF_ODD  r1, 90f
93: lsrs    r1, r0, #PAGE_BITS
    ldr     r3, [r11, r1, lsl #2]
    cmp     r3, #0
    beq.w   91f
    strh    r2, [r3, r0]
    add     r1, r1, lr
    strb    r11, [r1, #P_DIRTY]
92:
    .subsection 1
90: IF_WHOLE r1, 93b
91: bl      .Lwrite16
    b.w     92b
    .previous
.endm
#else
.macro RD8 d, t
    cmp     r0, #LIMIT8
    bhs.w   91f
    ldrb    \d, [r11, r0]
92:
    .subsection 1
91: GO      read8, bl
    mov     \d, r12
    b.w     92b
    .previous
.endm
.macro RD16 d, t
    cmp     r0, #LIMIT16
    bhs.w   91f
    ldrh    \d, [r11, r0]
92:
    .subsection 1
91: GO      read16, bl
    mov     \d, r12
    b.w     92b
    .previous
.endm
/* the value in r2; r1 and r3 are lost. A write to a block with translated
 * code is made again by the call, which notes it. */
.macro WR8
    cmp     r0, #LIMIT8
    bhs.w   91f
    strb    r2, [r11, r0]
#if defined(NO_PAGING)
    ldr     r1, [RS, #S_MAP]
    lsrs    r3, r0, #9
    ldrb    r3, [r1, r3]
    cmp     r3, #0
    bne.w   91f
#endif
92:
    .subsection 1
91: GO      write8, bl
    b.w     92b
    .previous
.endm
.macro WR16
    cmp     r0, #LIMIT16
    bhs.w   91f
    strh    r2, [r11, r0]
#if defined(NO_PAGING)
    ldr     r1, [RS, #S_MAP]
    lsrs    r3, r0, #9
    ldrb    r3, [r1, r3]
    cmp     r3, #0
    bne.w   91f
#endif
92:
    .subsection 1
91: GO      write16, bl
    b.w     92b
    .previous
.endm
#endif
/* push r2 (r0, r1, r3 lost), pop into d (r0, r1, r3 lost) */
.macro PUSH2
    ldrh    r0, [r5, #C_SP]
    ldr     r1, [RS, #S_STACK]
    subs    r0, r0, #2
    uxth    r0, r0
    strh    r0, [r5, #C_SP]
    add     r0, r0, r1
    WR16
.endm
.macro POPV d
    ldrh    r1, [r5, #C_SP]
    ldr     r3, [RS, #S_STACK]
    adds    r0, r1, r3
    adds    r1, r1, #2
    strh    r1, [r5, #C_SP]
    RD16    \d, r3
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

/* ---- ALU: r1 = r3 op r12, the sign at bit 31; r2 lost ---- */
.macro FLAGS_SET bits
    .if \bits == 8
    adds    r2, r2, #1
    .endif
    strd    r1, r2, [RS, #S_RES]
    strd    r3, r12, [RS, #S_DST]
.endm
.macro DO_ADD bits
    adds    r1, r3, r12
    mrs     r2, apsr
    FLAGS_SET \bits
.endm
.macro DO_SUB bits
    subs    r1, r3, r12
    mrs     r2, apsr
    eor     r2, r2, #0x20000000
    FLAGS_SET \bits
.endm
.macro LOGIC_SET bits           /* the result in r1 */
    adds    r1, r1, #0          /* C and V 0 */
    mrs     r2, apsr
    .if \bits == 8
    adds    r2, r2, #3
    .else
    adds    r2, r2, #2
    .endif
    strd    r1, r2, [RS, #S_RES]
.endm
.macro DO_AND bits
    and     r1, r3, r12
    LOGIC_SET \bits
.endm
.macro DO_OR bits
    orr     r1, r3, r12
    LOGIC_SET \bits
.endm
.macro DO_XOR bits
    eor     r1, r3, r12
    LOGIC_SET \bits
.endm
.macro ZERO_FIX bits            /* the bits below the operand took the carry */
    .if \bits == 8
    cmp     r1, #0x1000000
    .else
    cmp     r1, #0x10000
    .endif
    ite     lo
    orrlo   r2, r2, #0x40000000
    bichs   r2, r2, #0x40000000
.endm
.macro DO_ADC bits
    ldr     r1, [RS, #S_NZ]
    .if \bits == 8
    mvn     r2, #0xFF000000
    .else
    movw    r2, #0xFFFF
    .endif
    orrs    r3, r3, r2          /* the carry goes through */
    msr     apsr_nzcvq, r1
    adcs    r1, r3, r12
    mrs     r2, apsr
    ZERO_FIX \bits
    FLAGS_SET \bits
.endm
.macro DO_SBB bits
    ldr     r1, [RS, #S_NZ]
    eor     r1, r1, #0x20000000
    msr     apsr_nzcvq, r1
    sbcs    r1, r3, r12
    mrs     r2, apsr
    eor     r2, r2, #0x20000000
    ZERO_FIX \bits
    FLAGS_SET \bits
.endm
.macro JUST bits                /* the operands to bit 31 */
    lsls    r3, r3, #(32 - \bits)
    lsl     r12, r12, #(32 - \bits)
.endm

/* Eb,Gb  Ev,Gv  Gb,Eb  Gv,Ev  AL,Ib  AX,Iv */
.macro ALU n, do, w, rare       /* rare: which of the parts below are COLD, a bit each */
    COLD_IF (\rare >> 0 & 1)
.Lm_alu\n\()_0:
    RD8     r3
    G8      r12, r2
    ldrb    r12, [r5, r12]
    JUST    8
    \do     8
    .if \w
    lsrs    r2, r1, #24
    WR8
    .endif
    NEXT_
    COLD_IF (\rare >> 1 & 1)
.Lr_alu\n\()_0:
    E8      r0, r2
    ldrb    r3, [r5, r0]
    G8      r12, r2
    ldrb    r12, [r5, r12]
    JUST    8
    \do     8
    .if \w
    lsrs    r2, r1, #24
    strb    r2, [r5, r0]
    .endif
    NEXT_
    COLD_IF (\rare >> 2 & 1)
.Lm_alu\n\()_1:
    RD16    r3
    GREG    r12
    ldrh    r12, [r5, r12, lsl #2]
    JUST    16
    \do     16
    .if \w
    lsrs    r2, r1, #16
    WR16
    .endif
    NEXT
    COLD_IF (\rare >> 3 & 1)
.Lr_alu\n\()_1:
    EREG    r0
    ldrh    r3, [r5, r0, lsl #2]
    GREG    r12
    ldrh    r12, [r5, r12, lsl #2]
    JUST    16
    \do     16
    .if \w
    lsrs    r2, r1, #16
    strh    r2, [r5, r0, lsl #2]
    .endif
    NEXT
    COLD_IF (\rare >> 4 & 1)
.Lm_alu\n\()_2:
    RD8     r12, r3
    G8      r0, r2
    b       93f
.Lr_alu\n\()_2:
    E8      r12, r2
    ldrb    r12, [r5, r12]
    G8      r0, r2
93: ldrb    r3, [r5, r0]
    JUST    8
    \do     8
    .if \w
    lsrs    r2, r1, #24
    strb    r2, [r5, r0]
    .endif
    NEXT
    COLD_IF (\rare >> 5 & 1)
.Lm_alu\n\()_3:
    RD16    r12, r3
    b       93f
.Lr_alu\n\()_3:
    EREG    r12
    ldrh    r12, [r5, r12, lsl #2]
93: GREG    r0
    ldrh    r3, [r5, r0, lsl #2]
    JUST    16
    \do     16
    .if \w
    lsrs    r2, r1, #16
    strh    r2, [r5, r0, lsl #2]
    .endif
    NEXT
    COLD_IF (\rare >> 6 & 1)
.Lo_alu\n\()_4:
    ldrb    r12, [r4], #1
    ldrb    r3, [r5, #C_AX]
    JUST    8
    \do     8
    .if \w
    lsrs    r2, r1, #24
    strb    r2, [r5, #C_AX]
    .endif
    NEXT
    COLD_IF (\rare >> 7 & 1)
.Lo_alu\n\()_5:
    ldrh    r12, [r4], #2
    ldrh    r3, [r5, #C_AX]
    JUST    16
    \do     16
    .if \w
    lsrs    r2, r1, #16
    strh    r2, [r5, #C_AX]
    .endif
    NEXT
    HOT
.endm

/* ---- entry: r0 = instructions, r1 = CPU ---- */
fast16_run:
    push    {r4-r11, lr}
    sub     sp, sp, #4
    mov     r5, r1
    ldr     r6, =cpu_state
    ldr     r7, =fast16_tables
#if F16_PAGED
    ldr     r11, =fast16p_pages
#else
    mov     r11, #0x11000000
#endif
    str     r0, [RS, #S_LIMIT]
    str     r0, [RS, #S_LEFT]
    movs    r1, #0
    str     r1, [RS, #S_OVR]
    str     r1, [RS, #S_CUT]
    str     r1, [RS, #S_RET]
#if FAST16_JIT
    str     r5, [r6, #S_CPU]
#endif
    bl      .Lflags_in
    add     lr, r7, #T_EA
    mov     r8, #0
    ldr     r0, [r6, #S_IP]
#if FAST16_JIT && FAST32
    ldr     r3, [RS, #S_ARMED]
    lsls    r3, r3, #29
    bmi.w   .Lp_start
#endif

#if F16_PAGED
    cmp     r0, #0x10000
    bhs     .Lleave
    ldr     r9, [r6, #S_DS]
    ldr     r10, [r6, #S_SS]
.Lpage:                         /* to IP r0, in its page; as much of the batch as fits there */
    ldr     r1, [RS, #S_OVR]
    cbz     r1, 1f
    movs    r1, #0              /* (a jump with a prefix) */
    str     r1, [RS, #S_OVR]
    ldr     r8, [RS, #S_KEPT]
    ldr     r9, [r6, #S_DS]
    ldr     r10, [r6, #S_SS]
1:  ldr     r1, [r6, #S_CS]
    add     r1, r1, r0
    lsrs    r2, r1, #PAGE_BITS
    ldr     r3, [r11, r2, lsl #2]
    cbz     r3, 4f
2:  adds    r4, r1, r3
    subs    r1, r4, r0
    str     r1, [RS, #S_CBASE]
    add     r1, r1, #0x10000    /* the end of the segment */
    lsrs    r2, r4, #PAGE_BITS
    lsls    r2, r2, #PAGE_BITS
    add     r3, r2, #(1 << PAGE_BITS)
    cmp     r3, r1
    it      hi
    movhi   r3, r1
    str     r3, [RS, #S_END]
    subs    r1, r3, r2
    subs    r1, r1, #(BATCH * LONGEST)
    it      mi
    movmi   r1, #0
    strd    r2, r1, [r11, #P_CODE]
    subs    r3, r3, r4
    cmp     r3, r8, lsl #3      /* (LONGEST) */
    bhs     3f
    lsrs    r3, r3, #3
    ldr     r1, [RS, #S_LEFT]
    add     r1, r1, r8
    subs    r1, r1, r3
    str     r1, [RS, #S_LEFT]
    mov     r8, r3
3:  NEXT
4:  push    {r0, r1}            /* read it in, if it is memory */
    mov     r0, r1
    bl      f16_page
    mov     r3, r0
    pop     {r0, r1}
    add     lr, r7, #T_EA
    cmp     r3, #0
    bne     2b
    b       .Lleave

.Lbatch:
    ldr     r3, [RS, #S_OVR]
    cbnz    r3, 2f
    ldr     r1, [RS, #S_LEFT]
    mov     r8, #0
    cbz     r1, 3f
    ldrb    r3, [r5, #C_INTR]
    cbz     r3, 1f
    ldr     r3, [r5, #C_FLAGS]
    lsls    r3, r3, #22         /* IF */
    bmi     3f
1:  ldr     r2, [RS, #S_END]
    subs    r2, r2, r4
    ble     4f
    lsrs    r3, r2, #3          /* (LONGEST) */
    beq     .Lseam
    cmp     r3, #BATCH
    it      hi
    movhi   r3, #BATCH
    cmp     r3, r1
    it      hi
    movhi   r3, r1
    mov     r8, r3
    subs    r1, r1, r3
    str     r1, [RS, #S_LEFT]
    NEXT
2:  movs    r3, #0              /* the end of a prefixed instruction */
    str     r3, [RS, #S_OVR]
    ldr     r8, [RS, #S_KEPT]
    ldr     r9, [r6, #S_DS]
    ldr     r10, [r6, #S_SS]
    NEXT
3:  ldr     r1, [RS, #S_CBASE]
    subs    r0, r4, r1
    b       .Lleave
4:  ldr     r1, [RS, #S_CBASE]  /* on with the next page */
    subs    r0, r4, r1
    cmp     r0, #0x10000        /* (or the end of the segment) */
    blo     .Lpage
    b       .Lleave
.Lseam:                         /* the last r2 bytes of the page: they and the next page's */
    ldr     r3, [r11, #P_CODE]  /* first ones in one piece, for one instruction at a time */
    cbz     r3, 1f              /* there already */
    ldr     r1, [RS, #S_CBASE]
    subs    r0, r4, r1
    adds    r1, r0, r2
    lsrs    r1, r1, #16
    bne     .Lleave             /* the end of the segment */
    ldr     r1, [r6, #S_CS]
    add     r1, r1, r0
    lsrs    r1, r1, #PAGE_BITS
    adds    r1, r1, #1
    cmp     r1, #PAGES
    bhs     .Lleave
    ldr     r12, [r11, r1, lsl #2]
    cmp     r12, #0             /* not in the cache: maybe it needs none of it */
    beq     .Lleave
    add     r12, r12, r1, lsl #PAGE_BITS
    ldr     r3, [RS, #S_END]
    ldrd    r1, r3, [r3, #-8]
    strd    r1, r3, [r11, #P_SEAM]
    ldrd    r1, r3, [r12]
    strd    r1, r3, [r11, #P_SEAM + 8]
    add     r4, r11, #P_SEAM + 8
    str     r4, [RS, #S_END]
    subs    r4, r4, r2
    subs    r1, r4, r0
    str     r1, [RS, #S_CBASE]
    movs    r1, #0              /* a jump leaves it */
    movs    r3, #0
    strd    r1, r3, [r11, #P_CODE]
1:  ldr     r1, [RS, #S_LEFT]
    subs    r1, r1, #1
    str     r1, [RS, #S_LEFT]
    mov     r8, #1
    NEXT

#else
.Lrebase:                       /* a new CS, or outside the window: IP in r0 */
    ldr     r1, [RS, #S_OVR]
    cbz     r1, 1f
    movs    r1, #0
    str     r1, [RS, #S_OVR]
    ldr     r8, [RS, #S_KEPT]
#if FAST16_JIT && FAST32
    ldr     r1, [RS, #S_RET]
    cmp     r1, #0
    bne.w   .Lp_done
#endif
1:  ldr     r1, [r6, #S_CS]
    rsbs    r2, r1, #0xA0000
    bls     .Lrebase_high
.Lrebased:
    cmp     r2, #0x10000
    it      hi
    movhi   r2, #0x10000
    subs    r2, r2, #MARGIN
    bls     .Lleave
    add     r1, r1, r11
    strd    r1, r2, [RS, #S_CBASE]
    cmp     r0, r2
    bhs     .Lleave
    adds    r4, r1, r0
    ldr     r9, [r6, #S_DS]
    ldr     r10, [r6, #S_SS]
    NEXT
.Lrebase_high:                  /* code above conventional memory: drivers and */
    ldr     r3, [RS, #S_UPPER]  /* programs in upper memory, ROM */
    sub     r2, r1, #0xC0000
    cmp     r2, r3
    bhs     1f
    rsb     r2, r1, #0x100000
#if EMULATE_LTEMS
    cmp     r1, #EMS_BEHIND
    bhs     .Lrebased
    rsbs    r2, r1, #EMS_FIRST
    bls     .Lleave
#endif
    b       .Lrebased
1:
#if FAST32
    ldr     r2, [RS, #S_EXT]    /* in protected mode only: extended memory */
    cmp     r2, #0x10000
    bls     .Lleave
    subs    r2, r2, #0x10000
    sub     r3, r1, #0x100000
    cmp     r3, r2
    bhs     .Lleave
    mov     r2, #0x10000
    b       .Lrebased
#else
    b       .Lleave
#endif

.Lbatch:
    ldr     r3, [RS, #S_OVR]
    cbnz    r3, 2f
    ldrd    r1, r2, [RS, #S_CBASE]
    subs    r0, r4, r1
    ldr     r1, [RS, #S_LEFT]
#if FAST16_JIT                  /* (a trace may have run more: r8 below -1) */
    adds    r1, r1, #1
    adds    r1, r1, r8
    str     r1, [RS, #S_LEFT]
    mov     r8, #0
#if HAS_COLD
    strb    r8, [r5, #C_SHADOW]
#endif
    ble     .Lleave
#else
    mov     r8, #0
    cmp     r1, #0
    beq     .Lleave
#endif
    cmp     r0, r2
    bhs     .Lleave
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
    str     r1, [RS, #S_LEFT]
    NEXT
2:  movs    r3, #0              /* the end of a prefixed instruction */
    str     r3, [RS, #S_OVR]
    ldr     r8, [RS, #S_KEPT]
    ldr     r9, [r6, #S_DS]
    ldr     r10, [r6, #S_SS]
#if FAST16_JIT
    ldr     r0, [RS, #S_RET]
    cmp     r0, #0
    bne.w   .Lj_stepped
#endif
    NEXT
#endif

.Lfallback_m:                   /* the opcode, ModR/M and displacement are read */
    lsrs    r3, r1, #6
    cmp     r3, #1
    beq     1f
    cmp     r3, #2
    beq     2f
    and     r3, r1, #0xC7
    cmp     r3, #6
    bne     3f
2:  subs    r4, r4, #1
1:  subs    r4, r4, #1
3:  subs    r4, r4, #1
.Lfallback:                     /* the opcode is read */
    subs    r4, r4, #1
    ldr     r3, [RS, #S_OVR]
    cbz     r3, 1f
    movs    r3, #0
    str     r3, [RS, #S_OVR]
    ldr     r4, [RS, #S_START]
    ldr     r8, [RS, #S_KEPT]
#if FAST16_JIT
    ldr     r0, [RS, #S_RET]
    cbz     r0, 1f
    str     r3, [RS, #S_RET]
    bl      jit16_where
    add     r8, r8, r0, lsr #16
#endif
1:  ldr     r1, [RS, #S_CBASE]
    subs    r0, r4, r1
    add     r8, r8, #1          /* counted, not run */
.Lleave:                        /* IP in r0 */
    str     r0, [r6, #S_IP]
    bl      .Lflags_out
    ldr     r1, [RS, #S_OVR]
    cbz     r1, 1f
    ldr     r8, [RS, #S_KEPT]
#if FAST16_JIT
    ldr     r0, [RS, #S_RET]
    cbz     r0, 1f
    bl      jit16_where
    add     r8, r8, r0, lsr #16
#endif
1:
#if !FAST16_JIT
    cmp     r8, #0
    it      lt
    movlt   r8, #0
#endif
    ldr     r0, [RS, #S_LIMIT]
    ldr     r1, [RS, #S_LEFT]
    subs    r0, r0, r1
    sub     r0, r0, r8
    add     sp, sp, #4
    pop     {r4-r11, pc}
    .ltorg

/* ---- jumps ---- */
#if F16_PAGED
.Lgoto_seen:                    /* to IP r0 */
.Lgoto_call:
    ldr     r4, [RS, #S_CBASE]
.Ltaken:                        /* r4 += r0 */
    adds    r4, r4, r0
    ldrd    r1, r3, [r11, #P_CODE]
    subs    r1, r4, r1
    cmp     r1, r3
    bhs     .Lwrap
    NEXT
.Lnext:
    FETCH
.Lwrap:                         /* another page, or near the end of this one */
    ldr     r1, [RS, #S_CBASE]
    subs    r0, r4, r1
    uxth    r0, r0
    b       .Lpage
.Lnew_cs:                       /* CS = r2; the window is void */
    ldr     r3, [RS, #S_SEGREGS]
    strh    r2, [r3, #2]
    lsls    r2, r2, #4
    str     r2, [r6, #S_CS]
    movs    r3, #0
    str     r3, [r11, #P_WINDOW]
    bx      lr
#else
.Ltaken:                        /* r4 += r0 */
    adds    r4, r4, r0
    ldrd    r1, r3, [RS, #S_CBASE]
    subs    r0, r4, r1
    cmp     r0, r3
    bhs     .Lwrap
#if defined(NO_PAGING)
    ldr     r3, [RS, #S_ARMED]
    cbnz    r3, .Lseen
#endif
    NEXT
.Lnext:
    FETCH
.Lwrap:
    uxth    r0, r0
#if defined(NO_PAGING)
.Lgoto_seen:                    /* to IP r0; translated code may start there */
    ldr     r3, [RS, #S_ARMED]
    cbz     r3, .Lgoto
.Lseen:                         /* xlat_entry_map */
#if FAST16_JIT
    ldr     r1, [RS, #S_TABLE]
    cmp     r1, #0
    bne.w   .Lj_seen
#if FAST32
    lsls    r1, r3, #29         /* (S_ARMED) */
    bmi.w   .Lp_seen
#endif
#endif
    ldr     r1, [r6, #S_CS]
    ldr     r3, [RS, #S_ENTRIES]
    add     r1, r1, r0
    eor     r1, r1, r1, lsr #13
    ubfx    r2, r1, #3, #10
    ldrb    r2, [r3, r2]
    and     r1, r1, #7
    lsrs    r2, r2, r1
    lsls    r2, r2, #31
    beq     .Lgoto
.Lcut:
    movs    r2, #1
    str     r2, [RS, #S_CUT]
    b       .Lleave
.Lgoto_call:                    /* a CALL to IP r0 */
    ldr     r3, [RS, #S_ARMED]
    cbz     r3, .Lgoto
    lsls    r1, r3, #30
    bpl     .Lseen
    str     r0, [r6, #S_IP]
    bl      f16_call_seen       /* (keeps r4-r11) */
    add     lr, r7, #T_EA
    mov     r3, r0
    ldr     r0, [r6, #S_IP]
    cmp     r3, #0
    bne     .Lcut
#else
.Lgoto_seen:                    /* (no translated code) */
.Lgoto_call:
#endif
.Lgoto:
    ldrd    r1, r3, [RS, #S_CBASE]
    cmp     r0, r3
    bhs     .Lrebase
    adds    r4, r1, r0
    NEXT
.Lnew_cs:                       /* CS = r2; the window is void */
    ldr     r3, [RS, #S_SEGREGS]
    strh    r2, [r3, #2]
    lsls    r2, r2, #4
    str     r2, [r6, #S_CS]
    movs    r3, #0
    str     r3, [RS, #S_WINDOW]
    bx      lr
#endif

/* ---- prefixes ---- */
.Lp_es: ldr r9, [r6, #S_ES]
    b       .Lprefix
.Lp_cs: ldr r9, [r6, #S_CS]
    b       .Lprefix
.Lp_ss: ldr r9, [r6, #S_SS]
    b       .Lprefix
.Lp_ds: ldr r9, [r6, #S_DS]
.Lprefix:
    mov     r10, r9
    ldr     r3, [RS, #S_OVR]
#if F16_PAGED
    cmp     r3, #0              /* (LONGEST) */
    bne     .Lfallback
#else
    cbnz    r3, 1f
#endif
    subs    r3, r4, #1
    str     r3, [RS, #S_START]
    str     r8, [RS, #S_KEPT]
    mov     r8, #0
    movs    r3, #1
    str     r3, [RS, #S_OVR]
1:  ldrb    r2, [r4], #1
    ldr     pc, [r7, r2, lsl #2]

.Lp_rep:                        /* F2, F3: strings here, anything else XRIP's */
    ldr     r3, [RS, #S_OVR]
    cbnz    r3, 1f
    subs    r3, r4, #1
    str     r3, [RS, #S_START]
    str     r8, [RS, #S_KEPT]
    mov     r8, #0
    movs    r3, #1
    str     r3, [RS, #S_OVR]
1:  mov     r12, r2
    ldrb    r2, [r4], #1
    and     r3, r2, #0xE7
    cmp     r3, #0x26
    bne     2f
    ubfx    r3, r2, #3, #2      /* 26 2E 36 3E: ES CS SS DS */
    add     r3, r6, r3, lsl #2
    ldr     r9, [r3, #S_ES]
    ldrb    r2, [r4], #1
2:  sub     r3, r2, #0xA4
    cmp     r3, #0xAF - 0xA4
    bhi     .Lfallback
    bic     r3, r3, #1
    cmp     r3, #0xA8 - 0xA4
    beq     .Lfallback
    mov     r0, r2
    cmp     r12, #0xF3
    ite     eq
    moveq   r1, #1
    movne   r1, #2
    mov     r2, r9
    mov     r3, #256
    bl      f16_string
    cbnz    r0, 3f
    ldr     r4, [RS, #S_START]  /* the rest after a look at the IRQs */
    ldrd    r1, r2, [RS, #S_LEFT]
    adds    r1, r1, r2
    movs    r2, #0
    strd    r1, r2, [RS, #S_LEFT]
3:  b       .Lstring_done
.Lo_string:                     /* CMPS, SCAS */
    mov     r0, r2
    movs    r1, #0
    mov     r2, r9
    movs    r3, #1
    bl      f16_string
.Lstring_done:
    add     lr, r7, #T_EA
    NEXT

/* ---- ModR/M ---- */
.Lo_modrm:
    ldrb    r1, [r4], #1
    ldr     pc, [lr, r1, lsl #2]
.Lea_reg:
    add     r3, r7, #T_REG
    ldr     pc, [r3, r2, lsl #2]
.macro EA_END base
    uxtah   r0, \base, r0
    add     r3, r7, #T_MEM
    ldr     pc, [r3, r2, lsl #2]
.endm
.macro EA2 name, base, x, y     /* [x+y], +disp8, +disp16 */
.Lea_\name\()0:
    ldrh    r0, [r5, #\x]
    ldrh    r3, [r5, #\y]
    add     r0, r0, r3
    EA_END  \base
.Lea_\name\()1:
    ldrh    r0, [r5, #\x]
    ldrh    r3, [r5, #\y]
    ldrsb   r12, [r4], #1
    add     r0, r0, r3
    add     r0, r0, r12
    EA_END  \base
.Lea_\name\()2:
    ldrh    r0, [r5, #\x]
    ldrh    r3, [r5, #\y]
    ldrh    r12, [r4], #2
    add     r0, r0, r3
    add     r0, r0, r12
    EA_END  \base
.endm
.macro EA1 name, base, x
.Lea_\name\()0:
    ldrh    r0, [r5, #\x]
    add     r3, r7, #T_MEM
    add     r0, r0, \base
    ldr     pc, [r3, r2, lsl #2]
.Lea_\name\()1:
    ldrh    r0, [r5, #\x]
    ldrsb   r3, [r4], #1
    add     r0, r0, r3
    EA_END  \base
.Lea_\name\()2:
    ldrh    r0, [r5, #\x]
    ldrh    r3, [r4], #2
    add     r0, r0, r3
    EA_END  \base
.endm
    COLD
    EA2     bxsi, r9, C_BX, C_SI
    EA2     bxdi, r9, C_BX, C_DI
    EA2     bpsi, r10, C_BP, C_SI
    EA2     bpdi, r10, C_BP, C_DI
    HOT
    EA1     si, r9, C_SI
    EA1     di, r9, C_DI
    EA1     bx, r9, C_BX
    EA1     bp, r10, C_BP
.Lea_d16:
    ldrh    r0, [r4], #2
    add     r3, r7, #T_MEM
    add     r0, r0, r9
    ldr     pc, [r3, r2, lsl #2]

    ALU     0, DO_ADD, 1, 0x53
    ALU     1, DO_OR, 1, 0xD3
    ALU     2, DO_ADC, 1, 0x53
    ALU     3, DO_SBB, 1, 0xD7
    ALU     4, DO_AND, 1, 0xBF
    ALU     5, DO_SUB, 1, 0x43
    ALU     6, DO_XOR, 1, 0xC5
    ALU     7, DO_SUB, 0, 0x07

/* 80-83: r3 op r12, r0 the place */
.macro GROUP1 bits, store
    JUST    \bits
    ubfx    r1, r1, #3, #3
    tbb     [pc, r1]
94: .byte   (80f - 94b) / 2, (81f - 94b) / 2, (82f - 94b) / 2, (83f - 94b) / 2
    .byte   (84f - 94b) / 2, (85f - 94b) / 2, (86f - 94b) / 2, (87f - 94b) / 2
80: DO_ADD  \bits
    b       95f
81: DO_OR   \bits
    b       95f
#if HAS_COLD
82: ldr.w   pc, =72f + 1
83: ldr.w   pc, =73f + 1
#else
82: DO_ADC  \bits
    b       95f
83: DO_SBB  \bits
    b       95f
#endif
84: DO_AND  \bits
    b       95f
85: DO_SUB  \bits
    b       95f
86: DO_XOR  \bits
95: lsrs    r2, r1, #(32 - \bits)
    \store
    NEXT
87: DO_SUB  \bits
    NEXT
#if HAS_COLD
    COLD
72: DO_ADC  \bits
    ldr.w   pc, =95b + 1
73: DO_SBB  \bits
    ldr.w   pc, =95b + 1
    .ltorg
    HOT
#endif
.endm
.macro REG8
    strb    r2, [r5, r0]
.endm
.macro REG16
    strh    r2, [r5, r0, lsl #2]
.endm
.Lm_80:
    RD8     r3
    ldrb    r12, [r4], #1
    GROUP1  8, WR8
.Lr_80:
    E8      r0, r3
    ldrb    r3, [r5, r0]
    ldrb    r12, [r4], #1
    GROUP1  8, REG8
.Lm_81:
    RD16    r3
    ldrh    r12, [r4], #2
    b       1f
.Lm_83:
    RD16    r3
    ldrsb   r12, [r4], #1
1:  GROUP1  16, WR16
.Lr_81:
    ldrh    r12, [r4], #2
    b       1f
.Lr_83:
    ldrsb   r12, [r4], #1
1:  EREG    r0
    ldrh    r3, [r5, r0, lsl #2]
    GROUP1  16, REG16

    .ltorg

/* TEST */
.Lm_84:
    RD8     r3
    b       1f
.Lr_84:
    E8      r3, r2
    ldrb    r3, [r5, r3]
1:  G8      r12, r2
    ldrb    r12, [r5, r12]
2:  JUST    8
    DO_AND  8
    NEXT
.Lo_a8:
    ldrb    r12, [r4], #1
    ldrb    r3, [r5, #C_AX]
    b       2b
.Lm_85:
    RD16    r3
    b       1f
.Lr_85:
    EREG    r3
    ldrh    r3, [r5, r3, lsl #2]
1:  GREG    r12
    ldrh    r12, [r5, r12, lsl #2]
2:  JUST    16
    DO_AND  16
    NEXT
.Lo_a9:
    ldrh    r12, [r4], #2
    ldrh    r3, [r5, #C_AX]
    b       2b

/* XCHG */
    COLD
.Lm_86:
    RD8     r12, r3
    G8      r3, r2
    ldrb    r2, [r5, r3]
    strb    r12, [r5, r3]
    WR8
    NEXT_
.Lr_86:
    E8      r0, r2
    G8      r3, r2
    ldrb    r2, [r5, r3]
    ldrb    r12, [r5, r0]
    strb    r2, [r5, r0]
    strb    r12, [r5, r3]
    NEXT_
.Lm_87:
    RD16    r12, r3
    GREG    r3
    ldrh    r2, [r5, r3, lsl #2]
    strh    r12, [r5, r3, lsl #2]
    WR16
    NEXT_
.Lr_87:
    EREG    r0
    GREG    r3
    ldrh    r2, [r5, r3, lsl #2]
    ldrh    r12, [r5, r0, lsl #2]
    strh    r2, [r5, r0, lsl #2]
    strh    r12, [r5, r3, lsl #2]
    NEXT_
    HOT
.Lo_xchg_ax:
    and     r0, r2, #7
    ldrh    r3, [r5, #C_AX]
    ldrh    r1, [r5, r0, lsl #2]
    strh    r3, [r5, r0, lsl #2]
    strh    r1, [r5, #C_AX]
.Lo_nop:
    NEXT

/* MOV */
.Lm_88:
    G8      r3, r2
    ldrb    r2, [r5, r3]
    WR8
    NEXT
.Lr_88:
    G8      r3, r2
    ldrb    r12, [r5, r3]
    E8      r0, r2
    strb    r12, [r5, r0]
    NEXT
.Lm_89:
    GREG    r3
    ldrh    r2, [r5, r3, lsl #2]
    WR16
    NEXT
.Lr_89:
    GREG    r3
    ldrh    r3, [r5, r3, lsl #2]
    EREG    r0
    strh    r3, [r5, r0, lsl #2]
    NEXT
.Lm_8a:
    RD8     r12, r3
    G8      r3, r2
    strb    r12, [r5, r3]
    NEXT
.Lr_8a:
    E8      r3, r2
    ldrb    r12, [r5, r3]
    G8      r0, r2
    strb    r12, [r5, r0]
    NEXT
.Lm_8b:
    RD16    r3
    GREG    r1
    strh    r3, [r5, r1, lsl #2]
    NEXT
.Lr_8b:
    EREG    r3
    ldrh    r3, [r5, r3, lsl #2]
    GREG    r0
    strh    r3, [r5, r0, lsl #2]
    NEXT
.Lm_8c:
    GREG    r3
    cmp     r3, #5
    bhi.w   .Lfallback_m
    ldr     r2, [RS, #S_SEGREGS]
    ldrh    r2, [r2, r3, lsl #1]
    WR16
    NEXT_
.Lr_8c:
    GREG    r3
    cmp     r3, #5
    bhi.w   .Lfallback_m
    ldr     r2, [RS, #S_SEGREGS]
    ldrh    r2, [r2, r3, lsl #1]
    EREG    r0
    strh    r2, [r5, r0, lsl #2]
    NEXT_
.Lm_8d:                         /* LEA: the base of the form comes off again */
    and     r3, r1, #0xC7
    cmp     r3, #6
    beq     1f
    and     r3, r1, #7
    movs    r2, #0x4C           /* BP: 2, 3, 6 */
    lsrs    r2, r2, r3
    lsls    r2, r2, #31
    beq     1f
    sub     r0, r0, r10
    b       2f
1:  sub     r0, r0, r9
2:  GREG    r3
    strh    r0, [r5, r3, lsl #2]
    NEXT_
/* segment registers; CS is undefined, SS has an interrupt shadow */
.Lm_8e:
    GREG    r3
    movs    r2, #0x39           /* ES DS FS GS */
    lsrs    r2, r2, r3
    lsls    r2, r2, #31
    beq.w   .Lx_8e
    RD16    r12, r3
    GREG    r1
    b       .Lload_seg
.Lr_8e:
    GREG    r3
    movs    r2, #0x39
    lsrs    r2, r2, r3
    lsls    r2, r2, #31
    beq.w   .Lx_8e
    EREG    r2
    ldrh    r12, [r5, r2, lsl #2]
    mov     r1, r3
.Lload_seg:                     /* selector r12 into register r1 */
    ldr     r3, [RS, #S_SEGREGS]
    strh    r12, [r3, r1, lsl #1]
    add     r3, r6, r1, lsl #2
    lsl     r12, r12, #4
    str     r12, [r3, #S_ES]
    cmp     r1, #3
    bne     1f
    mov     r9, r12             /* (an override is put back from memory) */
1:  NEXT_
.Lm_c4:
.Lm_c5:                         /* LES, LDS */
    RD16    r3
    adds    r0, r0, #2
    RD16    r12
    GREG    r0
    strh    r3, [r5, r0, lsl #2]
    lsls    r2, r2, #31
    ite     eq
    moveq   r1, #0
    movne   r1, #3
    b       .Lload_seg
.Lo_push_es:
.Lo_push_cs:
.Lo_push_ss:
.Lo_push_ds:                    /* 06 0E 16 1E */
    ldr     r3, [RS, #S_SEGREGS]
    lsrs    r2, r2, #3
    ldrh    r2, [r3, r2, lsl #1]
    b       .Lpush2
.Lo_pop_es:
    POPV     r12
    movs    r1, #0
    b       .Lload_seg
.Lo_pop_ds:
    POPV     r12
    movs    r1, #3
    b       .Lload_seg
#if HAS_COLD
.Lx_8e:
    ldr.w   pc, 1f
    .balign 4
1:  .word   .Lcold_8e + 1
    COLD
.Lcold_8e:                      /* a load of SS (or nothing) */
    cmp     r3, #2
    it      eq
    cmpeq   r8, #1              /* (not the last of a batch, and no prefix) */
    GO      fallback_m, blo
    cmp     r3, #2
    GO      fallback_m, bne
    cmp     r1, #0xC0
    bhs     1f
    RD16    r12, r3
    b       .Lload_ss
1:  EREG    r2
    ldrh    r12, [r5, r2, lsl #2]
    b       .Lload_ss
.Lo_pop_ss:
    cmp     r8, #0
    GO      fallback, beq
    POPV    r12
.Lload_ss:                      /* (in real mode) */
    ldr     r3, [RS, #S_SEGREGS]
    strh    r12, [r3, #4]
    lsl     r10, r12, #4
    str     r10, [r6, #S_SS]
    str     r10, [RS, #S_STACK]
.Lshadow:                       /* one more instruction before a look at the IRQs */
    ldr     r1, [RS, #S_LEFT]
    add     r1, r1, r8
    subs    r1, r1, #1
    str     r1, [RS, #S_LEFT]
    mov     r8, #1
    strb    r8, [r5, #C_SHADOW]
    NEXT
    HOT
#else
.set .Lx_8e, .Lfallback_m
.set .Lo_pop_ss, .Lfallback
#endif

.Lm_c6:
    tst     r1, #0x38
    bne.w   .Lfallback_m
    ldrb    r2, [r4], #1
    WR8
    NEXT
    COLD
.Lr_c6:
    tst     r1, #0x38
    GO      fallback_m, bne
    ldrb    r12, [r4], #1
    E8      r0, r2
    strb    r12, [r5, r0]
    NEXT
    HOT
.Lm_c7:
    tst     r1, #0x38
    bne.w   .Lfallback_m
    ldrh    r2, [r4], #2
    WR16
    NEXT
    COLD
.Lr_c7:
    tst     r1, #0x38
    GO      fallback_m, bne
    ldrh    r2, [r4], #2
    EREG    r0
    strh    r2, [r5, r0, lsl #2]
    NEXT
    HOT
.Lo_mov_r8:
    and     r0, r2, #3
    ubfx    r3, r2, #2, #1
    ldrb    r1, [r4], #1
    add     r0, r3, r0, lsl #2
    strb    r1, [r5, r0]
    NEXT
.Lo_mov_r16:
    and     r0, r2, #7
    ldrh    r1, [r4], #2
    strh    r1, [r5, r0, lsl #2]
    NEXT
.Lo_a0:
    ldrh    r0, [r4], #2
    add     r0, r0, r9
    RD8     r3
    strb    r3, [r5, #C_AX]
    NEXT
.Lo_a1:
    ldrh    r0, [r4], #2
    add     r0, r0, r9
    RD16    r3
    strh    r3, [r5, #C_AX]
    NEXT
.Lo_a2:
    ldrh    r0, [r4], #2
    ldrb    r2, [r5, #C_AX]
    add     r0, r0, r9
    WR8
    NEXT
.Lo_a3:
    ldrh    r0, [r4], #2
    ldrh    r2, [r5, #C_AX]
    add     r0, r0, r9
    WR16
    NEXT
    COLD
.Lo_xlat:
    ldrh    r0, [r5, #C_BX]
    ldrb    r1, [r5, #C_AX]
    add     r0, r0, r1
    uxtah   r0, r9, r0
    RD8     r3
    strb    r3, [r5, #C_AX]
    NEXT_

    HOT
/* ---- the stack ---- */
.Lo_push:
    and     r2, r2, #7
    ldrh    r2, [r5, r2, lsl #2]
.Lpush2:
    PUSH2
    NEXT
.Lo_push_iv:
    ldrh    r2, [r4], #2
    b       .Lpush2
.Lo_push_ib:
    ldrsb   r2, [r4], #1
    uxth    r2, r2
    b       .Lpush2
.Lo_pop:
    POPV     r12
    and     r2, r2, #7
    strh    r12, [r5, r2, lsl #2]
    NEXT
.Lm_8f:
    tst     r1, #0x38
    bne.w   .Lfallback_m
    mov     r2, r0
    POPV    r12
    mov     r0, r2
    mov     r2, r12
    WR16
    NEXT_
.Lo_enter:                      /* without nested frames */
    ldrb    r3, [r4, #2]
    tst     r3, #0x1F
    bne.w   .Lfallback
    ldrh    r12, [r4], #3
    ldrh    r2, [r5, #C_BP]
    PUSH2
    ldrh    r0, [r5, #C_SP]
    strh    r0, [r5, #C_BP]
    sub     r0, r0, r12
    strh    r0, [r5, #C_SP]
    NEXT
.Lo_leave:
    ldrh    r1, [r5, #C_BP]
    strh    r1, [r5, #C_SP]
    POPV     r12
    strh    r12, [r5, #C_BP]
    NEXT
#if HAS_COLD
    COLD
.Lo_pusha:                      /* AX CX DX BX, SP as it was, BP SI DI */
    ldrh    r12, [r5, #C_SP]
    push    {r4, r12}
    movs    r4, #C_AX
1:  ldrh    r2, [r5, r4]
    cmp     r4, #C_SP
    it      eq
    ldreq   r2, [sp, #4]
    PUSH2
    adds    r4, r4, #4
    cmp     r4, #C_DI
    bls     1b
    pop     {r4, r12}
    NEXT
.Lo_popa:                       /* (not SP) */
    push    {r4, r12}
    movs    r4, #C_DI
1:  POPV    r12
    cmp     r4, #C_SP
    it      ne
    strhne  r12, [r5, r4]
    subs    r4, r4, #4
    bpl     1b
    pop     {r4, r12}
    NEXT
.Lo_pushf:
    GO      flags_out, bl       /* (EFLAGS stay in r0) */
    add     lr, r7, #T_EA
    movw    r2, #0x7FD5
    ands    r2, r2, r0
    orr     r2, r2, #2
    GO      push2
.Lo_lahf:
    GO      flags_out, bl
    and     r0, r0, #0xD5
    orr     r0, r0, #2
    strb    r0, [r5, #C_AX + 1]
    add     lr, r7, #T_EA
    NEXT
.Lo_sahf:
    GO      flags_out, bl
    ldrb    r1, [r5, #C_AX + 1]
    bic     r0, r0, #0xD5
    and     r1, r1, #0xD5
    orrs    r0, r0, r1
    str     r0, [r5, #C_FLAGS]
    GO      flags_in, bl
    add     lr, r7, #T_EA
    NEXT
#if HAS_COLD
/* x87 instructions and WAIT: x87_fast.inl has them. XRIP does the rest of
 * them, and all of them with TS or EM in CR0. */
.Lo_wait:
    ldr     r3, [r6, #S_FPU]
    cmp     r3, #0
    beq     1f
    NEXT
1:  GO      fallback
.macro X87_STORES to            /* the group in r9: go to \to if there is no store (r3 lost) */
    lsls    r3, r2, #31
    bpl     \to
    movs    r3, #0x8C           /* FST, FSTP; FNSTCW, FNSTSW, FISTP m64 */
    lsr     r3, r3, r9
    lsls    r3, r3, #31
    bpl     \to
.endm
.macro X87_CODE_AT to           /* is there code near the 8 bytes at r0? (r3, r12, lr lost) */
    ldr     r12, [r6, #S_MAP]
    ubfx    r3, r0, #9, #11
    ldrb    r3, [r12, r3]
    add     lr, r0, #4
    ubfx    lr, lr, #9, #11
    ldrb    lr, [r12, lr]
    orrs    r3, r3, lr
    bne     \to
.endm
.Lm_x87:                        /* the operand at r0 */
    cmp     r0, #LIMIT16
    bhs     8f
    ubfx    r9, r1, #3, #3
    X87_STORES 1f
    X87_CODE_AT 8f
1:  bfi     r9, r2, #3, #3
    movw    r12, #:lower16:x87r_table
    movt    r12, #:upper16:x87r_table
    ldr     r3, [r12, r9, lsl #2]
    ldr     r12, [r6, #S_FPU]
    cbz     r3, 8f
    cmp     r12, #0
    beq     8f
    add     r0, r0, r11
    mov     r1, r12
    mov     r2, r9
    blx     r3
    ldr     r9, [r6, #S_DS]
    add     lr, r7, #T_EA
    NEXT
8:  ldr     r9, [r6, #S_DS]
    GO      fallback_m
.Lr_x87:
    ldr     r12, [r6, #S_FPU]
    cmp     r12, #0
    beq     8b
    orr     r9, r1, r2, lsl #8
    ubfx    r0, r1, #3, #3
    bfi     r0, r2, #3, #3
    and     r1, r1, #7
    orr     r2, r0, #64
    orr     r2, r2, r1, lsl #8
    movw    r3, #:lower16:(x87r_table + 256)
    movt    r3, #:upper16:(x87r_table + 256)
    ldr     r3, [r3, r0, lsl #2]
    mov     r1, r12
    movs    r0, #0
    cbz     r3, 1f
    mov     r0, r5
    blx     r3
1:  lsr     r2, r9, #8
    uxtb    r1, r9
    ldr     r9, [r6, #S_DS]
    add     lr, r7, #T_EA
    cmp     r0, #0
    beq     8b
    NEXT
#endif
/* The flags r12. NE: XRIP must do it (TF, IOPL and NT; and what has a prefix,
 * which ends without a look at the IRQs) */
.Lnew_flags:
    ldr     r3, [RS, #S_OVR]
    ldr     r2, [r5, #C_FLAGS]
    cbnz    r3, 2f
    eor     r1, r2, r12
    tst     r1, #0x7100
    bne     2f
    movw    r3, #0x7FD5
    ands    r1, r1, r3
    eors    r2, r2, r1
    str     r2, [r5, #C_FLAGS]
    ands    r1, r1, r2
    lsls    r1, r1, #22         /* IF, and it was off: IRQs may wait */
    bpl     1f
    ldr     r1, [RS, #S_LEFT]
    add     r1, r1, r8
    str     r1, [RS, #S_LEFT]
    mov     r8, #0
1:  movs    r3, #0
    strb    r3, [r6, #S_FLAGSOP]
    push    {r3, lr}
    GO      flags_in, bl
    pop     {r3, lr}
    cmp     r3, r3
2:  bx      lr
.Lo_popf:
    ldrh    r0, [r5, #C_SP]
    ldr     r3, [RS, #S_STACK]
    add     r0, r0, r3
    RD16    r12, r3
    bl      .Lnew_flags
    GO      fallback, bne
    add     lr, r7, #T_EA
    ldrh    r0, [r5, #C_SP]
    adds    r0, r0, #2
    strh    r0, [r5, #C_SP]
    NEXT
.Lo_iret:                       /* (in real mode) */
    ldrh    r0, [r5, #C_SP]
    ldr     r3, [RS, #S_STACK]
    adds    r0, r0, #4
    uxth    r0, r0
    add     r0, r0, r3
    RD16    r12, r3
    bl      .Lnew_flags
    GO      fallback, bne
    add     lr, r7, #T_EA
    movs    r2, #2
    GO      retf_more
    HOT
#else
.irp n, pusha, popa, pushf, popf, lahf, sahf, iret
.set .Lo_\n, .Lfallback
.endr
#endif

/* ---- INC, DEC: CF stays ---- */
.macro INCDEC op, bits
    \op     r1, r3, r12
    mrs     r2, apsr
    strd    r3, r12, [RS, #S_DST]
    ldr     r12, [RS, #S_NZ]
    bic     r2, r2, #0x20000000
    and     r12, r12, #0x20000000
    .if \bits == 8
    adds    r2, r2, #1
    .endif
    orr     r2, r2, r12
    strd    r1, r2, [RS, #S_RES]
    lsrs    r2, r1, #(32 - \bits)
.endm
.Lo_inc:
    and     r0, r2, #7
    ldrh    r3, [r5, r0, lsl #2]
    mov     r12, #0x10000
    lsls    r3, r3, #16
    INCDEC  adds, 16
    strh    r2, [r5, r0, lsl #2]
    NEXT
.Lo_dec:
    and     r0, r2, #7
    ldrh    r3, [r5, r0, lsl #2]
    mov     r12, #0x10000
    lsls    r3, r3, #16
    INCDEC  subs, 16
    strh    r2, [r5, r0, lsl #2]
    NEXT
    COLD
.Lm_fe:
    RD8     r3
    mov     r12, #0x1000000
    lsls    r3, r3, #24
    tst     r1, #0x38
    bne     1f
    INCDEC  adds, 8
    b       2f
1:  INCDEC  subs, 8
2:  WR8
    NEXT_
    HOT
.Lr_fe:
    E8      r0, r2
    ldrb    r3, [r5, r0]
    mov     r12, #0x1000000
    lsls    r3, r3, #24
    tst     r1, #0x38
    bne     1f
    INCDEC  adds, 8
    strb    r2, [r5, r0]
    NEXT_
1:  INCDEC  subs, 8
    strb    r2, [r5, r0]
    NEXT_

/* FF: INC DEC CALL CALLF JMP JMPF PUSH */
.Lm_ff:
    ubfx    r3, r1, #3, #3
    cmp     r3, #7
    beq.w   .Lfallback_m
    RD16    r3
    ubfx    r1, r1, #3, #3
    tbb     [pc, r1]
9:  .byte   (10f - 9b) / 2, (11f - 9b) / 2, (12f - 9b) / 2, (13f - 9b) / 2
    .byte   (14f - 9b) / 2, (15f - 9b) / 2, (16f - 9b) / 2, 0
10: mov     r12, #0x10000
    lsls    r3, r3, #16
    INCDEC  adds, 16
    b       2f
11: mov     r12, #0x10000
    lsls    r3, r3, #16
    INCDEC  subs, 16
2:  WR16
    NEXT
12: mov     r12, r3
    b.w     .Lcall_near
14: mov     r0, r3
    b.w     .Lgoto_seen
16: mov     r2, r3
    b.w     .Lpush2
13:
15: mov     r2, r3
    adds    r0, r0, #2
    RD16    r12
    orr     r12, r2, r12, lsl #16
    cmp     r1, #3
    beq.w   .Lcall_far
    b.w     .Ljump_far
    COLD
.Lr_ff:
    EREG    r0
    ldrh    r3, [r5, r0, lsl #2]
    ubfx    r2, r1, #3, #3
    tbb     [pc, r2]
9:  .byte   (10f - 9b) / 2, (11f - 9b) / 2, (12f - 9b) / 2, (17f - 9b) / 2
    .byte   (14f - 9b) / 2, (17f - 9b) / 2, (16f - 9b) / 2, (17f - 9b) / 2
10: mov     r12, #0x10000
    lsls    r3, r3, #16
    INCDEC  adds, 16
    strh    r2, [r5, r0, lsl #2]
    NEXT
11: mov     r12, #0x10000
    lsls    r3, r3, #16
    INCDEC  subs, 16
    strh    r2, [r5, r0, lsl #2]
    NEXT
12: mov     r12, r3
    GO      call_near
14: mov     r0, r3
    GO      goto_seen
16: mov     r2, r3
    GO      push2
17: GO      fallback_m

    HOT
/* ---- transfers ---- */
.Lo_call:
    ldrh    r12, [r4], #2
    ldr     r1, [RS, #S_CBASE]
    subs    r2, r4, r1
    add     r12, r12, r2
    uxth    r12, r12
.Lcall_near:                    /* to r12 */
    ldr     r1, [RS, #S_CBASE]
    subs    r2, r4, r1
    PUSH2
    mov     r0, r12
    b.w     .Lgoto_call
.Lo_ret:
    POPV     r0
    b.w     .Lgoto_seen
.Lo_ret_iw:
    ldrh    r2, [r4]
    POPV     r0
    ldrh    r1, [r5, #C_SP]
    add     r1, r1, r2
    strh    r1, [r5, #C_SP]
    b.w     .Lgoto_seen
.Lo_jmp8:
    ldrsb   r0, [r4], #1
    b.w     .Ltaken
.Lo_jmp16:
    ldrsh   r0, [r4], #2
    b.w     .Ltaken
.Lo_callf:
    ldr     r12, [r4], #4
.Lcall_far:                     /* to r12, CS:IP */
    ldr     r3, [RS, #S_SEGREGS]
    ldrh    r2, [r3, #2]
    PUSH2
    ldr     r1, [RS, #S_CBASE]
    subs    r2, r4, r1
    PUSH2
    lsr     r2, r12, #16
    bl      .Lnew_cs
    add     lr, r7, #T_EA
    uxth    r0, r12
    b.w     .Lgoto_call
.Lo_jmpf:
    ldr     r12, [r4], #4
.Ljump_far:
    lsr     r2, r12, #16
    bl      .Lnew_cs
    add     lr, r7, #T_EA
    uxth    r0, r12
    b.w     .Lgoto_seen
.Lo_retf_iw:
    ldrh    r2, [r4]
    b       1f
.Lo_retf:
    movs    r2, #0
.Lretf_more:                    /* and r2 bytes */
1:  POPV     r12                 /* IP */
    ldrh    r1, [r5, #C_SP]
    ldr     r0, [RS, #S_STACK]
    add     r0, r0, r1
    add     r1, r1, r2
    adds    r1, r1, #2
    strh    r1, [r5, #C_SP]
    mov     r2, r12             /* (a slow read loses r12) */
    RD16    r3                  /* CS */
    mov     r12, r2
    mov     r2, r3
    bl      .Lnew_cs
    add     lr, r7, #T_EA
    mov     r0, r12
    b.w     .Lgoto_seen

.macro JCC name, cond, more=0, rare=0
    COLD_IF \rare
.Lo_\name:
    ldr     r3, [RS, #S_NZ]
    ldrsb   r0, [r4], #1
    msr     apsr_nzcvq, r3
    GO      taken, b\cond
    .if \more
    GO      taken, beq
    .endif
    NEXT
.endm
    JCC     jo, vs, 0, 1
    JCC     jno, vc, 0, 1
    JCC     jb, cs
    JCC     jnb, cc
    JCC     jz, eq
    JCC     jnz, ne
    JCC     jbe, cs, 1
    JCC     js, mi
    JCC     jns, pl, 0, 1
    JCC     jl, lt
    JCC     jge, ge
    JCC     jle, le
    JCC     jg, gt
.Lo_ja:
    ldr     r3, [RS, #S_NZ]
    ldrsb   r0, [r4], #1
    tst     r3, #0x60000000     /* C, Z */
    beq.w   .Ltaken
    NEXT
    COLD
.Lo_jp:                         /* and JNP */
    ldrsb   r0, [r4], #1
.Lparity_jump:                  /* condition bit 0 of r2, displacement r0 */
    ldrd    r3, r1, [RS, #S_RES]
    tst     r1, #1
    ite     ne
    lsrne   r3, r3, #24
    ubfxeq  r3, r3, #16, #8
    eor     r3, r3, r3, lsr #4
    and     r3, r3, #15
    movw    r1, #0x9669         /* even parity */
    lsrs    r1, r1, r3
    eors    r1, r1, r2
    lsls    r1, r1, #31
    GO      taken, bne
    NEXT
    HOT
.Lo_loop:
    ldrh    r1, [r5, #C_CX]
    ldrsb   r0, [r4], #1
    subs    r1, r1, #1
    strh    r1, [r5, #C_CX]
    lsls    r1, r1, #16
    bne.w   .Ltaken
    NEXT
    COLD
.Lo_loopz:                      /* E1, and E0 LOOPNZ */
    ldrh    r1, [r5, #C_CX]
    ldrsb   r0, [r4], #1
    subs    r1, r1, #1
    strh    r1, [r5, #C_CX]
    lsls    r1, r1, #16
    beq     1f
    ldr     r3, [RS, #S_NZ]
    eor     r3, r2, r3, lsr #30
    lsls    r3, r3, #31
    GO      taken, beq
1:  NEXT_
    HOT
.Lo_jcxz:
    ldrh    r1, [r5, #C_CX]
    ldrsb   r0, [r4], #1
    cmp     r1, #0
    beq.w   .Ltaken
    NEXT
.Lo_0f:                         /* Jcc Jv; the rest is XRIP's */
    ldrb    r2, [r4]
    and     r3, r2, #0xF0
    cmp     r3, #0x80
    bne.w   .Lfallback
    ldrsh   r0, [r4, #1]!
    adds    r4, r4, #2
    and     r3, r2, #15
    ldr     r1, [RS, #S_NZ]
    msr     apsr_nzcvq, r1
    tbb     [pc, r3]
9:  .byte   (20f - 9b) / 2, (21f - 9b) / 2, (22f - 9b) / 2, (23f - 9b) / 2
    .byte   (24f - 9b) / 2, (25f - 9b) / 2, (26f - 9b) / 2, (27f - 9b) / 2
    .byte   (28f - 9b) / 2, (29f - 9b) / 2, (30f - 9b) / 2, (30f - 9b) / 2
    .byte   (32f - 9b) / 2, (33f - 9b) / 2, (34f - 9b) / 2, (35f - 9b) / 2
20: bvs     40f
    NEXT_
21: bvc     40f
    NEXT_
26: beq     40f
22: bcs     40f
    NEXT_
27: beq     41f
23: bcc     40f
41: NEXT_
24: beq     40f
    NEXT_
25: bne     40f
    NEXT_
28: bmi     40f
    NEXT_
29: bpl     40f
    NEXT_
40: b.w     .Ltaken
#if HAS_COLD
30: ldr.w   pc, =.Lparity_jump + 1
#else
30: b.w     .Lparity_jump
#endif
32: blt     40b
    NEXT_
33: bge     40b
    NEXT_
34: ble     40b
    NEXT_
35: bgt     40b
    NEXT_

    .ltorg

/* ---- shifts and rotates: value r3, count r12 (0-31), r0 the place ---- */
.macro KEEP_CV                  /* C and V from bits 1 and 0 of r3, the rest stays */
    ldr     r1, [RS, #S_NZ]
    bfi     r1, r3, #28, #2
    str     r1, [RS, #S_NZ]
.endm
.macro SHIFT bits, store
    cmp     r12, #0
    beq     96f
    ubfx    r1, r1, #3, #3
    tbb     [pc, r1]
94: .byte   (80f - 94b) / 2, (81f - 94b) / 2, (82f - 94b) / 2, (83f - 94b) / 2
    .byte   (84f - 94b) / 2, (85f - 94b) / 2, (84f - 94b) / 2, (87f - 94b) / 2
80: rsb     r12, r12, #32       /* ROL */
    .if \bits == 8
    orr     r3, r3, r3, lsl #8
    .endif
    orr     r3, r3, r3, lsl #16
    ror     r2, r3, r12
    .if \bits == 8
    uxtb    r2, r2
    .else
    uxth    r2, r2
    .endif
    and     r1, r2, #1
    eor     r3, r1, r2, lsr #(\bits - 1)
    orr     r3, r3, r1, lsl #1
    b       88f
81: .if \bits == 8              /* ROR */
    orr     r3, r3, r3, lsl #8
    .endif
    orr     r3, r3, r3, lsl #16
    ror     r2, r3, r12
    .if \bits == 8
    uxtb    r2, r2
    .else
    uxth    r2, r2
    .endif
    lsrs    r1, r2, #(\bits - 1)
    b       89f
82: cmp     r12, #1             /* RCL */
    bne     97f
    ldr     r1, [RS, #S_NZ]
    ubfx    r1, r1, #29, #1
    orr     r2, r1, r3, lsl #1
    lsrs    r1, r3, #(\bits - 1)
    ubfx    r3, r2, #(\bits - 1), #1
    eors    r3, r3, r1
    orr     r3, r3, r1, lsl #1
    b       88f
83: cmp     r12, #1             /* RCR */
    bne     98f
    ldr     r1, [RS, #S_NZ]
    ubfx    r1, r1, #29, #1
    lsls    r1, r1, #(\bits - 1)
    orr     r2, r1, r3, lsr #1
    and     r1, r3, #1
89: ubfx    r3, r2, #(\bits - 1), #1    /* V: the two top bits differ; C in r1 */
    eor     r3, r3, r2, lsr #(\bits - 2)
    and     r3, r3, #1
    orr     r3, r3, r1, lsl #1
88: KEEP_CV
    b       95f
97: movs    r1, #2
    b       99f
98: movs    r1, #3
99: str     r0, [sp]            /* by more than one: XRIP's */
    push    {r1, r3, r12, lr}
    GO      flags_out, bl
    pop     {r0, r2, r12, lr}
    mov     r1, r12
    movs    r3, #(\bits >> 4)
    bl      f16_group2
    push    {r0, r1}
    GO      flags_in, bl
    pop     {r2, r3}
    ldr     r0, [sp]
    add     lr, r7, #T_EA
    b       95f
84: lsls    r3, r3, #(32 - \bits)       /* SHL: V = C ^ N */
    lsls    r1, r3, r12
    mrs     r2, apsr
    eor     r3, r2, r2, lsl #2
    lsrs    r3, r3, #31
    bfi     r2, r3, #28, #1
    .if \bits == 8
    adds    r2, r2, #3
    .else
    adds    r2, r2, #2
    .endif
    strd    r1, r2, [RS, #S_RES]
    lsrs    r2, r1, #(32 - \bits)
    b       95f
85: lsrs    r2, r3, r12         /* SHR: V = the sign, by one */
    mrs     r1, apsr
    cmp     r12, #1
    ite     eq
    lsreq   r3, r3, #(\bits - 1)
    movne   r3, #0
    b       86f
87: .if \bits == 8              /* SAR: V = 0 */
    sxtb    r3, r3
    .else
    sxth    r3, r3
    .endif
    asrs    r2, r3, r12
    mrs     r1, apsr
    movs    r3, #0
86: bfi     r1, r3, #28, #1
    .if \bits == 8
    adds    r1, r1, #3
    .else
    adds    r1, r1, #2
    .endif
    lsls    r3, r2, #(32 - \bits)
    strd    r3, r1, [RS, #S_RES]
    b       95f
96: mov     r2, r3
95: \store
    NEXT
.endm
    COLD
.Lm_c0:
    RD8     r3
    ldrb    r12, [r4], #1
    b       1f
.Lm_d0:
    RD8     r3
    mov     r12, #1
    b       2f
.Lm_d2:
    RD8     r3
    ldrb    r12, [r5, #C_CX]
1:  and     r12, r12, #31
2:  SHIFT   8, WR8
.Lr_c0:
    ldrb    r12, [r4], #1
    b       1f
.Lr_d0:
    mov     r12, #1
    b       1f
.Lr_d2:
    ldrb    r12, [r5, #C_CX]
1:  E8      r0, r3
    ldrb    r3, [r5, r0]
    and     r12, r12, #31
    SHIFT   8, REG8
    HOT
.Lm_c1:
    RD16    r3
    ldrb    r12, [r4], #1
    b       1f
.Lm_d1:
    RD16    r3
    mov     r12, #1
    b       2f
.Lm_d3:
    RD16    r3
    ldrb    r12, [r5, #C_CX]
1:  and     r12, r12, #31
2:  SHIFT   16, WR16
.Lr_c1:
    ldrb    r12, [r4], #1
    b       1f
.Lr_d1:
    mov     r12, #1
    b       1f
.Lr_d3:
    ldrb    r12, [r5, #C_CX]
1:  EREG    r0
    ldrh    r3, [r5, r0, lsl #2]
    and     r12, r12, #31
    SHIFT   16, REG16

/* ---- F6, F7: TEST NOT NEG MUL IMUL DIV IDIV; IMUL with an immediate ---- */
.macro MUL_CV                   /* C = V = not zero in r3 */
    cmp     r3, #0
    it      ne
    movne   r3, #3
    KEEP_CV
.endm
.macro GROUP3 bits, store
    ubfx    r2, r1, #3, #3
    tbb     [pc, r2]
94: .byte   (80f - 94b) / 2, (80f - 94b) / 2, (82f - 94b) / 2, (83f - 94b) / 2
    .byte   (84f - 94b) / 2, (85f - 94b) / 2, (86f - 94b) / 2, (87f - 94b) / 2
80: .if \bits == 8
    ldrb    r12, [r4], #1
    .else
    ldrh    r12, [r4], #2
    .endif
    JUST    \bits
    DO_AND  \bits
    NEXT_
82: mvns    r2, r3
    b       95f
83: lsl     r12, r3, #(32 - \bits)
    movs    r3, #0
    DO_SUB  \bits
    lsrs    r2, r1, #(32 - \bits)
95: \store
    NEXT_
84: .if \bits == 8              /* MUL: SZP of the low half */
    ldrb    r2, [r5, #C_AX]
    muls    r3, r2, r3
    strh    r3, [r5, #C_AX]
    .else
    ldrh    r2, [r5, #C_AX]
    muls    r3, r2, r3
    strh    r3, [r5, #C_AX]
    lsrs    r2, r3, #16
    strh    r2, [r5, #C_DX]
    .endif
    lsls    r1, r3, #(32 - \bits)
    adds    r1, r1, #0
    mrs     r2, apsr
    lsrs    r3, r3, #\bits
    it      ne
    orrne   r2, r2, #0x30000000
    .if \bits == 8
    adds    r2, r2, #3
    .else
    adds    r2, r2, #2
    .endif
    strd    r1, r2, [RS, #S_RES]
    NEXT_
85: .if \bits == 8              /* IMUL: only C and V */
    ldrsb   r2, [r5, #C_AX]
    sxtb    r3, r3
    muls    r3, r2, r3
    strh    r3, [r5, #C_AX]
    sxtb    r2, r3
    .else
    ldrsh   r2, [r5, #C_AX]
    sxth    r3, r3
    muls    r3, r2, r3
    strh    r3, [r5, #C_AX]
    lsrs    r2, r3, #16
    strh    r2, [r5, #C_DX]
    sxth    r2, r3
    .endif
    subs    r3, r3, r2
    MUL_CV
    NEXT_
    /* #DE is raised by XRIP */
86: .if \bits == 8
    ldrh    r2, [r5, #C_AX]
    cmp     r3, r2, lsr #8
    bls     97f
    udiv    r12, r2, r3
    mls     r2, r12, r3, r2
    orr     r2, r12, r2, lsl #8
    strh    r2, [r5, #C_AX]
    .else
    ldrh    r2, [r5, #C_DX]
    cmp     r3, r2
    bls     97f
    ldrh    r12, [r5, #C_AX]
    orr     r2, r12, r2, lsl #16
    udiv    r12, r2, r3
    mls     r2, r12, r3, r2
    strh    r12, [r5, #C_AX]
    strh    r2, [r5, #C_DX]
    .endif
    NEXT_
87: .if \bits == 8
    ldrsh   r2, [r5, #C_AX]
    sxtb    r3, r3
    cbz     r3, 97f
    sdiv    r12, r2, r3
    mls     r2, r12, r3, r2
    sxtb    r3, r12
    cmp     r3, r12
    bne     97f
    uxtb    r3, r12
    orr     r3, r3, r2, lsl #8
    strh    r3, [r5, #C_AX]
    .else
    ldrh    r2, [r5, #C_DX]
    ldrh    r12, [r5, #C_AX]
    sxth    r3, r3
    cbz     r3, 97f
    orr     r2, r12, r2, lsl #16
    sdiv    r12, r2, r3
    mls     r2, r12, r3, r2
    sxth    r3, r12
    cmp     r3, r12
    bne     97f
    strh    r12, [r5, #C_AX]
    strh    r2, [r5, #C_DX]
    .endif
    NEXT_
97: GO      fallback_m
.endm
.Lm_f6:
    RD8     r3
    GROUP3  8, WR8
    COLD
.Lr_f6:
    E8      r0, r3
    ldrb    r3, [r5, r0]
    GROUP3  8, REG8
.Lm_f7:
    RD16    r3
    GROUP3  16, WR16
    HOT
.Lr_f7:
    EREG    r0
    ldrh    r3, [r5, r0, lsl #2]
    GROUP3  16, REG16
.Lm_69:
    RD16    r3
    ldrsh   r12, [r4], #2
    b       1f
.Lm_6b:
    RD16    r3
    ldrsb   r12, [r4], #1
    b       1f
.Lr_69:
    ldrsh   r12, [r4], #2
    b       2f
.Lr_6b:
    ldrsb   r12, [r4], #1
2:  EREG    r3
    ldrh    r3, [r5, r3, lsl #2]
1:  sxth    r3, r3
    mul     r3, r3, r12
    GREG    r0
    strh    r3, [r5, r0, lsl #2]
    sxth    r2, r3
    subs    r3, r3, r2
    MUL_CV
    NEXT

/* ---- the rest ---- */
.Lo_cbw:
    ldrsb   r3, [r5, #C_AX]
    strh    r3, [r5, #C_AX]
    NEXT
.Lo_cwd:
    ldrsh   r3, [r5, #C_AX]
    asrs    r3, r3, #16
    strh    r3, [r5, #C_DX]
    NEXT
    COLD
.Lo_clc:
    ldr     r3, [RS, #S_NZ]
    bic     r3, r3, #0x20000000
    str     r3, [RS, #S_NZ]
    NEXT
.Lo_stc:
    ldr     r3, [RS, #S_NZ]
    orr     r3, r3, #0x20000000
    str     r3, [RS, #S_NZ]
    NEXT
.Lo_cmc:
    ldr     r3, [RS, #S_NZ]
    eor     r3, r3, #0x20000000
    str     r3, [RS, #S_NZ]
    NEXT
    HOT
.Lo_cli:
    ldr     r3, [r5, #C_FLAGS]
    bic     r3, r3, #0x200
    str     r3, [r5, #C_FLAGS]
    NEXT_
    COLD
.Lo_sti:                        /* setting IF has an interrupt shadow */
    ldr     r3, [r5, #C_FLAGS]
    tst     r3, #0x200
#if HAS_COLD
    bne     1f
    cmp     r8, #0
    GO      fallback, beq
    orr     r3, r3, #0x200
    str     r3, [r5, #C_FLAGS]
    b       .Lshadow
1:  NEXT_
#else
    beq.w   .Lfallback
    NEXT_
#endif
    HOT
.Lo_cld:
    ldr     r3, [r5, #C_FLAGS]
    bic     r3, r3, #0x400
    str     r3, [r5, #C_FLAGS]
    NEXT_
    COLD
.Lo_std:
    ldr     r3, [r5, #C_FLAGS]
    orr     r3, r3, #0x400
    str     r3, [r5, #C_FLAGS]
    NEXT_
    HOT

.macro STEP d, size             /* +size, or -size with DF */
    ldr     \d, [r5, #C_FLAGS]
    tst     \d, #0x400
    ite     eq
    moveq   \d, #\size
    movne   \d, #-\size
.endm
.macro ADVANCE field, by, t
    ldrh    \t, [r5, #\field]
    add     \t, \t, \by
    strh    \t, [r5, #\field]
.endm
.macro MOVS_ rd, wr, size
    ldrh    r0, [r5, #C_SI]
    add     r0, r0, r9
    \rd     r2
    ldrh    r0, [r5, #C_DI]
    ldr     r1, [r6, #S_ES]
    add     r0, r0, r1
    \wr
    STEP    r3, \size
    ADVANCE C_SI, r3, r1
    ADVANCE C_DI, r3, r1
    NEXT_
.endm
    COLD
.Lo_movsb: MOVS_ RD8, WR8, 1
    HOT
.Lo_movsw: MOVS_ RD16, WR16, 2
.macro STOS_ ld, wr, size
    ldrh    r0, [r5, #C_DI]
    ldr     r1, [r6, #S_ES]
    \ld     r2, [r5, #C_AX]
    add     r0, r0, r1
    \wr
    STEP    r3, \size
    ADVANCE C_DI, r3, r1
    NEXT_
.endm
    COLD
.Lo_stosb: STOS_ ldrb, WR8, 1
    HOT
.Lo_stosw: STOS_ ldrh, WR16, 2
.macro LODS_ rd, st, size
    ldrh    r0, [r5, #C_SI]
    add     r0, r0, r9
    \rd     r2
    \st     r2, [r5, #C_AX]
    STEP    r3, \size
    ADVANCE C_SI, r3, r1
    NEXT_
.endm
    COLD
.Lo_lodsb: LODS_ RD8, strb, 1
.Lo_lodsw: LODS_ RD16, strh, 2
    HOT

/* ports: (port, value or size, IP) */
.Lo_in_ib:
    ldrb    r0, [r4], #1
    b       1f
.Lo_in_dx:
    ldrh    r0, [r5, #C_DX]
1:  and     r1, r2, #1
    ldr     r3, [RS, #S_CBASE]
    subs    r2, r4, r3
    bl      f16_in
    add     lr, r7, #T_EA
    cbnz    r0, 2f
#if F16_PAGED                   /* guest code of its own changed the page */
    ldr     r0, [r6, #S_IP]
    b.w     .Lpage
#else
    NEXT_
#endif
2:  ldr     r0, [r6, #S_IP]     /* a reset: the CPU is elsewhere */
    b.w     .Lleave
.Lo_out_ib:
    ldrb    r0, [r4], #1
    b       1f
.Lo_out_dx:
    ldrh    r0, [r5, #C_DX]
1:  and     r1, r2, #1
    ldr     r3, [RS, #S_CBASE]
    subs    r2, r4, r3
    bl      f16_out
    add     lr, r7, #T_EA
    cmp     r0, #0
    bne     2b
#if F16_PAGED
    ldr     r0, [r6, #S_IP]
    b.w     .Lpage
#else
    NEXT_
#endif

/* ---- calls of the C side ---- */
.macro HIGH ls, v               /* upper memory; 16-bit protected mode: extended memory */
#if !F16_PAGED
    cmp     r0, #0xC0000        /* (video memory is a device) */
    blo     3f
    push    {r1, lr}
#if FAST32
    ldr     r1, [RS, #S_EXT]
    sub     lr, r0, #0x100000
    cmp     lr, r1
    blo     2f
#endif
    ldr     r1, [RS, #S_UPPER]
    sub     lr, r0, #0xC0000
    cmp     lr, r1
    bhs     1f
#if EMULATE_LTEMS
    sub     lr, r0, #EMS_FIRST - 0x1000     /* (and a word that ends there) */
    cmp     lr, #EMS_BEHIND - EMS_FIRST + 0x1000
    blo     1f
#endif
#if defined(NO_PAGING)
    .ifc \v, r2                 /* as WR8 */
    ldr     r1, [RS, #S_MAP]
    lsr     lr, r0, #9
    ldrb    r1, [r1, lr]
    cmp     r1, #0
    bne     1f
    .endif
#endif
2:
#if FAST32 && FAST16_JIT
    .ifc \v, r2                 /* not into the code of a trace of fast32 */
    ldr     lr, =jit32_range
    ldrd    lr, r1, [lr]
    sub     lr, r0, lr
    cmp     lr, r1
    bhs     4f
    ldr     r1, [RS, #S_MAP]    /* (the marks of 1 MB, more than once) */
    ubfx    lr, r0, #9, #11
    ldrb    r1, [r1, lr]
    cmp     r1, #0
    bne     1f
4:
    .endif
#endif
    \ls     \v, [r11, r0]
    add     lr, r7, #T_EA
    pop     {r1, pc}
1:  pop     {r1, lr}
3:
#endif
.endm
.Lread8:                        /* r12 = [r0], the others stay */
    HIGH    ldrb, r12
    push    {r0-r3, r12, lr}
    bl      f16_read8
    str     r0, [sp, #16]
    b       .Lpop_call
.Lread16:
    HIGH    ldrh, r12
    push    {r0-r3, r12, lr}
    bl      f16_read16
    str     r0, [sp, #16]
    b       .Lpop_call
.Lwrite8:
    HIGH    strb, r2
    push    {r0-r3, r12, lr}
    uxtb    r1, r2
    bl      f16_write8
.Lpop_call:                     /* (lr is ea_tab again) */
    add     lr, r7, #T_EA
    pop     {r0-r3, r12, pc}
.Lwrite16:
    HIGH    strh, r2
    push    {r0-r3, r12, lr}
    uxth    r1, r2
    bl      f16_write16
    b       .Lpop_call

#if FAST16_JIT
/* Is there room on the stack at r10 for what a trace may push until the next
 * look, and no translated code? a, b are lost. */
.macro STACK_OK st, a, b, bad
#ifdef JIT16_EXACT              /* tools/fast16_test: any SP */
    ldr     \a, [\st, #S_SSH]
    sub     \a, r10, \a
    sub     \a, \a, #0x500
    cmp     \a, #0xF600
    bhs     \bad
    ldr     \a, [\st, #S_SSCLEAN]
    cbnz    \a, .Lstack_ok\@
    ldr     \b, [\st, #S_MAPH]
    add     \b, \b, r10, lsr #9
    ldr     \a, [\b, #-2]
    ldrh    \b, [\b, #2]
    orrs    \a, \a, \b
    bne     \bad
.Lstack_ok\@:
#else
    sub     \a, r10, #0x11000000
    cmp     \a, #0x4000
    blo     \bad
    ldr     \a, [\st, #S_SSCLEAN]
    cbnz    \a, .Lstack_ok\@      /* (none in its 64 KB) */
    ldr     \b, [\st, #S_MAPH]
    sub     \a, r10, #1         /* its block and those of 1536 bytes or more below it */
    add     \b, \b, \a, lsr #9
    ubfx    \a, \a, #6, #3
    rsb     \a, \a, #7
    ldr     \b, [\b, #-3]
    lsls    \b, \b, \a
    bne     \bad
.Lstack_ok\@:
#endif
.endm
#endif
#if FAST32
/* ---- 16-bit protected mode ----
 * Whatever loads a segment register goes to f16_protected() then; what that
 * does not take is XRIP's. This lies with fast32, in the SRAM of the traces,
 * and is there only after fast32_load(): real mode must not come here. */
#if defined(NO_PAGING) && defined(__ARM_ARCH_8M_MAIN__)
    .section .fast32.both.fast16, "ax", %progbits
#else
    .section fast32_both, "ax", %progbits
#endif
.macro LENT_PROTECTED           /* calls f16_protected (lent_code.h); r12 is lost */
    ldr     r12, =lent_code
    ldr     lr, =f16_protected
    ldr     r12, [r12]
    add     lr, lr, r12
    blx     lr
.endm
    .balign 4
    .thumb_func
    .global f16_protected_ff
f16_protected_ff:               /* CALL and JMP far, or anything else of FF */
    ubfx    r3, r1, #3, #3
    cmp     r3, #3
    it      ne
    cmpne   r3, #5
    bne.w   .Lm_ff
    .thumb_func
    .global f16_protected_op
f16_protected_op:               /* the operand's address in r0, IP after it */
    push    {r1, r2}
    ldr     r3, [RS, #S_CBASE]
    subs    r3, r4, r3
    LENT_PROTECTED
    pop     {r1, r2}
    add     lr, r7, #T_EA
    cbz     r0, 1f
    cmp     r0, #2
    ldr     r0, [r6, #S_IP]
    beq.w   .Lleave
    b.w     .Lrebase
1:  cmp     r2, #0x8E           /* with ModR/M: 8E C4 C5 FF */
    it      ne
    cmpne   r2, #0xFF
    beq.w   .Lfallback_m
    bic     r3, r2, #1
    cmp     r3, #0xC4
    beq.w   .Lfallback_m
    b.w     .Lfallback
/* RET Iw, ENTER, LEAVE where they need all of ESP (see f16_stack()) */
    .thumb_func
    .global f16_protected_sp
f16_protected_sp:
    ldrb    r3, [r6, #S_STACK32]
    cbz     r3, 1f
    ldrh    r3, [r4]
    cmp     r2, #0xC2
    it      eq
    cmpeq   r3, #64
    bge.w   .Lfallback
1:  cmp     r2, #0xC8
    beq.w   .Lo_enter
    bhi.w   .Lo_leave
    b.w     .Lo_ret_iw

/* 66h: 32-bit operands with 16-bit addresses, and MOVZX, MOVSX, BT, LAR,
 * POP FS and GS: what DOS extenders have on the way of an interrupt. The
 * flags are those of 16-bit operands: only PF and AF are made of the words
 * at S_RES to S_SRC. lr holds the opcode (0F: and 100h) at ea_tab. */
    .thumb_func
    .global f16_wide
f16_wide:
    ldr     r3, [RS, #S_OVR]
    cbnz    r3, 1f
    subs    r3, r4, #1
    str     r3, [RS, #S_START]
1:  ldrb    r2, [r4], #1
    sub     r3, r2, #0x50
    cmp     r3, #0x10
    blo     .Lw_stack
    cmp     r2, #0x40
    bhs     1f
    and     r3, r2, #5          /* op E,G and op G,E */
    cmp     r3, #1
    beq     .Lw_modrm
    cmp     r2, #0x0F
    bne     .Lw_fallback
    ldrb    r2, [r4], #1
    cmp     r2, #0x02           /* LAR */
    it      ne
    cmpne   r2, #0xBA
    beq     2f
    and     r3, r2, #0xF6       /* B6 B7 BE BF */
    cmp     r3, #0xB6
    bne     .Lw_fallback
2:  orr     r2, r2, #0x100
    b       .Lw_modrm
1:  sub     r3, r2, #0x80
    cmp     r3, #0x10
    bhs     2f
    movw    r12, #0xBA2A        /* 81 83 85 89 8B 8C 8D 8F */
    lsr     r12, r12, r3
    lsls    r12, r12, #31
    bne     .Lw_modrm
2:  cmp     r2, #0xC7
    it      ne
    cmpne   r2, #0xFF
    beq     .Lw_modrm
    sub     r3, r2, #0xB8
    cmp     r3, #8
    blo     .Lw_mov
    cmp     r2, #0xA3
    beq     .Lw_a3
    cmp     r2, #0x61
    beq     .Lw_popad
.Lw_fallback:                   /* nothing is done yet */
    ldr     r3, [RS, #S_OVR]
    cbnz    r3, 1f
    ldr     r4, [RS, #S_START]
    adds    r4, r4, #1
1:  add     lr, r7, #T_EA
    b.w     .Lfallback
.Lw_modrm:
    ldrb    r1, [r4], #1
    mov     lr, r2
    movs    r2, #0x66           /* (f16_tables(): f16_wide_m and f16_wide_r) */
    add     r3, r7, #T_EA
    ldr     pc, [r3, r1, lsl #2]
.Lw_a3:
    ldrh    r0, [r4], #2
    ldr     r2, [r5, #C_AX]
    add     r0, r0, r9
    bl      .Lw_write
    b       .Lw_next
.Lw_mov:
    orr     r1, r3, #0xC0
.Lw_imm:
    ldr     r2, [r4], #4
    b       .Lw_put
.Lw_stack:
    and     r1, r2, #7
    lsls    r2, r2, #28
    bmi     1f
    ldr     r2, [r5, r1, lsl #2]
    bl      .Lw_push
    b       .Lw_next
1:  bl      .Lw_pop
    mov     r2, r12
    orr     r1, r1, #0xC0
    b       .Lw_put
.Lw_popad:
    ldrb    r3, [r6, #S_STACK32]
    cmp     r3, #0
    beq     .Lw_fallback
    movs    r1, #7
1:  bl      .Lw_pop
    cmp     r1, #4
    it      ne
    strne   r12, [r5, r1, lsl #2]
    subs    r1, r1, #1
    bpl     1b
    b       .Lw_next

    .thumb_func
    .global f16_wide_m
f16_wide_m:                     /* the operand at r0 */
    mov     r2, lr
    cmp     r2, #0x89
    beq     .Lw_89
    cmp     r2, #0x8D
    beq     .Lw_lea
    cmp     r2, #0x8F
    beq     .Lw_8f
    cmp     r2, #0xC7
    beq     .Lw_c7
    cmp     r2, #0x8C
    beq     .Lw_fallback
    sub     r3, r0, #0x100000   /* not from a device */
    ldr     r12, [RS, #S_EXT]
    cmp     r3, r12
    blo     1f
    cmp     r0, #LIMIT16
    bhs     .Lw_fallback
1:  ldr     r12, [r11, r0]
    b       .Lw_have
    .thumb_func
    .global f16_wide_r
f16_wide_r:
    mov     r2, lr
    and     r0, r1, #7
    ldr     r12, [r5, r0, lsl #2]
    cmp     r2, #0x89
    beq     .Lw_89
    cmp     r2, #0xC7
    beq     .Lw_c7
    cmp     r2, #0x8C
    beq     .Lw_8c
    cmp     r2, #0x8D
    it      ne
    cmpne   r2, #0x8F
    beq     .Lw_fallback
    cmp     r2, #0x1B6          /* AH CH DH BH */
    it      ne
    cmpne   r2, #0x1BE
    bne     .Lw_have
    and     r3, r1, #3
    ubfx    r12, r1, #2, #1
    add     r3, r12, r3, lsl #2
    ldrb    r12, [r5, r3]
.Lw_have:                       /* the operand in r12 */
    cmp     r2, #0x40
    blo     .Lw_alu
    ubfx    r3, r1, #3, #3
    cmp     r2, #0x8B
    beq     .Lw_g
    cmp     r2, #0x100
    bhs     .Lw_0f
    cmp     r2, #0x85
    beq     .Lw_test
    cmp     r2, #0xFF
    beq     .Lw_ff
    cmp     r2, #0x83           /* 81, 83 */
    mov     r2, r3
    mov     r3, r12
    ite     eq
    ldrsbeq r12, [r4], #1
    ldrne   r12, [r4], #4
    b       .Lw_do
.Lw_test:
    ldr     r3, [r5, r3, lsl #2]
    mvn     r1, #0              /* no place for the result */
    b       .Lw_and
.Lw_alu:
    lsls    r3, r2, #30
    ubfx    r2, r2, #3, #3
    ubfx    r3, r1, #3, #3
    bmi     1f
    mov     lr, r12             /* op E,G */
    ldr     r12, [r5, r3, lsl #2]
    mov     r3, lr
    b       .Lw_do
1:  orr     r1, r3, #0xC0       /* op G,E */
    ldr     r3, [r5, r3, lsl #2]
.Lw_do:                         /* lr = r3 op r12, by r2 */
    tbb     [pc, r2]
9:  .byte   (10f - 9b) / 2, (11f - 9b) / 2, (12f - 9b) / 2, (13f - 9b) / 2
    .byte   (14f - 9b) / 2, (15f - 9b) / 2, (16f - 9b) / 2, (17f - 9b) / 2
10: adds    lr, r3, r12
    mrs     r2, apsr
    b       .Lw_flags
11: orr     lr, r3, r12
    b       .Lw_logic
12: ldr     r2, [RS, #S_NZ]
    msr     apsr_nzcvq, r2
    adcs    lr, r3, r12
    mrs     r2, apsr
    b       .Lw_flags
13: ldr     r2, [RS, #S_NZ]
    eor     r2, r2, #0x20000000
    msr     apsr_nzcvq, r2
    sbcs    lr, r3, r12
    b       2f
16: eor     lr, r3, r12
    b       .Lw_logic
.Lw_and:
14: and     lr, r3, r12
.Lw_logic:
    adds    lr, lr, #0
    mrs     r2, apsr
    adds    r2, r2, #2
    b       .Lw_flags
17: mvn     r1, #0
15: subs    lr, r3, r12
2:  mrs     r2, apsr
    eor     r2, r2, #0x20000000
.Lw_flags:
    lsls    r3, r3, #16
    str     r3, [RS, #S_DST]
    lsl     r12, r12, #16
    lsl     r3, lr, #16
    str     r12, [RS, #S_SRC]
    strd    r3, r2, [RS, #S_RES]
    mov     r2, lr
.Lw_put:                        /* r2 into the operand of r1, r0 */
    cmp     r1, #0xC0
    bge     1f
    cmp     r1, #0
    blt     .Lw_next
    bl      .Lw_write
.Lw_next:
    add     lr, r7, #T_EA
    NEXT
1:  and     r1, r1, #7
    str     r2, [r5, r1, lsl #2]
    cmp     r1, #4
    bne     .Lw_next
    ldrb    r3, [r6, #S_STACK32]
    cmp     r3, #0
    beq     .Lw_next
    str     r1, [RS, #S_CUT]    /* another ESP: S_STACK is wrong */
    ldr     r1, [RS, #S_CBASE]
    subs    r0, r4, r1
    b.w     .Lleave
.Lw_89:
    ubfx    r2, r1, #3, #3
    ldr     r2, [r5, r2, lsl #2]
    b       .Lw_put
.Lw_8f:
    tst     r1, #0x38
    bne     .Lw_fallback
    mov     r2, r0
    bl      .Lw_pop
    mov     r0, r2
    mov     r2, r12
    b       .Lw_put
.Lw_c7:
    tst     r1, #0x38
    beq     .Lw_imm
    b       .Lw_fallback
.Lw_ff:                         /* PUSH */
    cmp     r3, #6
    bne     .Lw_fallback
    mov     r2, r12
    bl      .Lw_push
    b       .Lw_next
.Lw_8c:
    ubfx    r3, r1, #3, #3
    cmp     r3, #5
    bhi     .Lw_fallback
    ldr     r2, [RS, #S_SEGREGS]
    ldrh    r2, [r2, r3, lsl #1]
    b       .Lw_put
.Lw_lea:                        /* as .Lm_8d */
    and     r3, r1, #0xC7
    cmp     r3, #6
    beq     1f
    and     r3, r1, #7
    movs    r2, #0x4C
    lsrs    r2, r2, r3
    lsls    r2, r2, #31
    beq     1f
    sub     r0, r0, r10
    b       2f
1:  sub     r0, r0, r9
2:  ubfx    r3, r1, #3, #3
    uxth    r12, r0
.Lw_g:                          /* r12 into G, r3 */
    mov     r2, r12
    orr     r1, r3, #0xC0
    b       .Lw_put
.Lw_0f:
    cmp     r2, #0x1B6
    blo     2f
    cmp     r2, #0x1BA
    beq     3f
    lsls    r0, r2, #31         /* B6 B7 BE BF */
    ite     mi
    sxthmi  r12, r12
    sxtbpl  r12, r12
    lsls    r0, r2, #28
    bmi     .Lw_g
    lsls    r0, r2, #31
    ite     mi
    uxthmi  r12, r12
    uxtbpl  r12, r12
    b       .Lw_g
3:  cmp     r1, #0xE0           /* BT r32, Ib */
    blo     .Lw_fallback
    cmp     r1, #0xE8
    bhs     .Lw_fallback
    ldrb    r3, [r4], #1
    and     r3, r3, #31
    lsr     r12, r12, r3
    b       4f
2:  uxth    r0, r12             /* LAR */
    mov     r1, r3
    bl      f16_lar
    ldr     r3, [RS, #S_NZ]
    bfi     r3, r0, #30, #1
    b       6f
4:  ldr     r3, [RS, #S_NZ]
    bfi     r3, r12, #29, #1
6:  str     r3, [RS, #S_NZ]
    b       .Lw_next

.Lw_pop:                        /* r12; r1 and r2 stay */
    ldrh    r3, [r5, #C_SP]
    ldr     r0, [RS, #S_STACK]
    add     r0, r0, r3
    adds    r3, r3, #4
    strh    r3, [r5, #C_SP]
    ldr     r3, [RS, #S_EXT]
    sub     r12, r0, #0x100000
    cmp     r12, r3
    bhs     1f
    ldr     r12, [r11, r0]
    bx      lr
1:  push    {r1, r2, r3, lr}
    bl      f32_read32
    mov     r12, r0
    pop     {r1, r2, r3, pc}
.Lw_push:                       /* r2 */
    ldrh    r0, [r5, #C_SP]
    ldr     r3, [RS, #S_STACK]
    subs    r0, r0, #4
    uxth    r0, r0
    strh    r0, [r5, #C_SP]
    add     r0, r0, r3
.Lw_write:                      /* r2 to r0 */
    ldr     r3, [RS, #S_EXT]
    sub     r12, r0, #0x100000
    cmp     r12, r3
    bhs     1f
#if FAST16_JIT
    ldr     r3, =jit32_range
    ldrd    r12, r3, [r3]
    subs    r12, r12, #3
    sub     r12, r0, r12
    adds    r3, r3, #3
    cmp     r12, r3
    bhs     2f
    ldr     r3, [RS, #S_MAP]
    ubfx    r12, r0, #9, #11
    ldrb    r3, [r3, r12]
    cbnz    r3, 1f
2:
#endif
    str     r2, [r11, r0]
    bx      lr
1:  mov     r1, r2
    b.w     f16_write32
    .ltorg

/* 67h: REP MOVS and STOS with ESI, EDI, ECX; a NOP */
    .thumb_func
    .global f16_address32
f16_address32:
    ldrb    r0, [r4]
    cmp     r0, #0x90
    beq     4f
    cmp     r0, #0xF3
    bne     3f
    ldr     r3, [RS, #S_OVR]
    cbnz    r3, 3f
    ldr     r3, [RS, #S_EXT]    /* 0: with paging, f32_step() does it */
    cbz     r3, 3f
    adds    r3, r4, #1
    ldrb    r0, [r3], #1
    movs    r2, #2
    cmp     r0, #0x66
    itt     eq
    ldrbeq  r0, [r3], #1
    moveq   r2, #4
    and     r1, r0, #0xFE       /* A4 A5 AA AB */
    cmp     r1, #0xA4
    it      ne
    cmpne   r1, #0xAA
    bne     3f
    push    {r3, r4}
    movs    r1, #1
    mov     r3, #512
    bl      f32_string
    pop     {r3, r4}
    add     lr, r7, #T_EA
    cbz     r0, 1f
    mov     r4, r3
    NEXT
1:  subs    r4, r4, #1          /* the rest after a look at the IRQs */
    ldr     r1, [RS, #S_LEFT]
    add     r1, r1, r8
    str     r1, [RS, #S_LEFT]
    mov     r8, #0
    NEXT
4:  adds    r4, r4, #1
    NEXT
3:  b.w     .Lfallback

/* 0F: MOVZX r16 and POP FS, GS; else as in real mode */
    .thumb_func
    .global f16_protected_0f
f16_protected_0f:
    ldrb    r2, [r4]
    cmp     r2, #0xB6
    beq     1f
    and     r3, r2, #0xF7       /* A1, A9 */
    cmp     r3, #0xA1
    bne.w   .Lo_0f
    ldr     r3, [RS, #S_CBASE]
    adds    r4, r4, #1
    subs    r3, r4, r3
    LENT_PROTECTED
    add     lr, r7, #T_EA
    subs    r4, r4, #1
    cmp     r0, #0
    beq.w   .Lfallback
    ldr     r0, [r6, #S_IP]
    b.w     .Lrebase
1:  adds    r4, r4, #1
    movs    r2, #0xF1           /* (f16_tables(): f16_movzx_m and f16_movzx_r) */
    b.w     .Lo_modrm
    .thumb_func
    .global f16_movzx_r
f16_movzx_r:
    E8      r3, r0
    ldrb    r12, [r5, r3]
    b       1f
    .thumb_func
    .global f16_movzx_m
f16_movzx_m:
    bl      .Lread8
1:  GREG    r3
    strh    r12, [r5, r3, lsl #2]
    NEXT
    .ltorg

#if defined(NO_PAGING) && defined(__ARM_ARCH_8M_MAIN__)
    .section .fast32s.text.fast16, "ax", %progbits
#else
    .section fast32s_text, "ax", %progbits
#endif
/* What nearly all of them are, without a call: a selector whose descriptor is
 * there, was used before and allows it at once. The rest goes on at
 * f16_protected_op, with r0-r2 and r4 as they came; r9 and r10 are free (.Lrebase
 * and .Lbatch read them again). S_EXT is 0 with paging: all to f16_protected_op.
 * The other variants of fast32 have no room for this and go there at once. */
#define P_LDT 8                 /* xrip_protection (cpu.c); the GDT: at 0 */
#define P_CPL 16
.macro PDIRECT                  /* a doubleword at r0 is in plain memory; r3, lr lost */
    cmp     r0, #LIMIT16
    blo     81f
    ldr     lr, [r6, #S_EXT]
    sub     r3, r0, #0x100000
    cmp     r3, lr
    bhs     f16_protected_op
81:
.endm
.macro PDESCRIPTOR              /* of the selector r12, not null: in r3 and lr; r9 lost */
    ldr     r3, =xrip_protection
    and     lr, r12, #4
    add     r3, r3, lr, lsl #1
    ldrd    r3, lr, [r3]
    orr     r9, r12, #7
    cmp     r9, lr
    bhi     f16_protected_op
    eor     r9, r9, #7
    add     r3, r3, r9
    ldr     lr, [r6, #S_EXT]
    sub     r9, r3, #0x100000
    cmp     r9, lr
    it      hs
    blhs    .Lp_low
    add     r9, r3, r11
    ldr     r3, [r9]
    ldr     lr, [r9, #4]
.endm
.macro PBASE                    /* its base in r9; lr lost */
    lsrs    r3, r3, #16
    bfi     r3, lr, #16, #8
    and     lr, lr, #0xFF000000
    orr     r9, r3, lr
.endm
.macro PDATA                    /* may ES, DS, FS and GS have it? The base in r9 */
    and     r9, lr, #0x9100     /* present, a segment, used before */
    cmp     r9, #0x9100
    bne     f16_protected_op
    and     r9, lr, #0x0A00     /* code that cannot be read */
    cmp     r9, #0x0800
    beq     f16_protected_op
    ubfx    r9, lr, #13, #2     /* the DPL not below RPL and CPL */
    cmp     r9, #3
    beq     83f
    push    {r0}
    and     r0, r12, #3
    cmp     r9, r0
    ldr     r0, =xrip_protection
    ldrb    r0, [r0, #P_CPL]
    it      hs
    cmphs   r9, r0
    pop     {r0}
    blo     f16_protected_op
83: PBASE
.endm
.macro PCODE other=f16_protected_op     /* the same level, 16 bits; the base in r9 */
    and     r9, lr, #0x9D00     /* present, code, not conforming, used before */
    cmp     r9, #0x9900
    bne     \other
    tst     lr, #0x400000
    bne     f16_protected_op
    push    {r0}
    ldr     r0, =xrip_protection
    ldrb    r0, [r0, #P_CPL]
    ubfx    r9, lr, #13, #2
    cmp     r9, r0
    and     r9, r12, #3
    it      eq
    cmpeq   r9, r0
    pop     {r0}
    bne     f16_protected_op
    PBASE
.endm
/* PDESCRIPTOR: a table below 1 MB, where a program has it that takes its
 * memory of DOS: with DOS=UMB in upper memory first. r3: there; r9 lost */
.Lp_low:
    ldr     r9, [r6, #S_EXT]
    cmp     r9, #0
    beq     f16_protected_op
    cmp     r3, #LIMIT16
    it      lo
    bxlo    lr
    ldr     r9, [r6, #S_UPPER]
    sub     r3, r3, #0xC0000
    cmp     r3, r9
    add     r3, r3, #0xC0000
    bhs     f16_protected_op
#if EMULATE_LTEMS
    sub     r9, r3, #EMS_FIRST - 0x1000     /* (and one that ends there) */
    cmp     r9, #EMS_BEHIND - EMS_FIRST + 0x1000
    blo     f16_protected_op
#endif
    bx      lr
    .balign 4
    .thumb_func
    .global f16_fast_lfp
f16_fast_lfp:              /* LES, LDS */
    PDIRECT
    ldr     r10, [r11, r0]
    lsr     r12, r10, #16
    bics    r9, r12, #3
    beq     1f                  /* (none: the base is 0) */
    PDESCRIPTOR
    PDATA
1:  ubfx    r3, r1, #3, #3
    strh    r10, [r5, r3, lsl #2]
    lsls    r2, r2, #31
    beq     2f
    strh    r12, [r6, #S_SEG + 6]
    str     r9, [r6, #S_DS]
    b       3f
2:  strh    r12, [r6, #S_SEG]
    str     r9, [r6, #S_ES]
    ldr     r9, [r6, #S_DS]
3:  ldr     r10, [r6, #S_SS]
    add     lr, r7, #T_EA
    b.w     .Lnext
    .thumb_func
    .global f16_fast_pop
f16_fast_pop:              /* POP ES, POP DS */
    ldrh    r1, [r5, #C_SP]
    ldr     r3, [r6, #S_STACK]
    adds    r0, r1, r3
    PDIRECT
    ldrh    r12, [r11, r0]
    bics    r9, r12, #3
    beq     1f
    PDESCRIPTOR
    PDATA
1:  adds    r1, r1, #2
    strh    r1, [r5, #C_SP]
    lsrs    r1, r2, #3          /* the register */
    b       .Lp_loaded
    .thumb_func
    .global f16_fast_mov_m, f16_fast_mov_r
f16_fast_mov_m:            /* MOV Sreg,Ew */
    PDIRECT
    ldrh    r12, [r11, r0]
    b       1f
    .thumb_func
f16_fast_mov_r:
    and     r3, r1, #7
    ldrh    r12, [r5, r3, lsl #2]
1:  ubfx    r3, r1, #3, #3      /* not CS, SS and none */
    cmp     r3, #5
    bhi     f16_protected_op
    subs    r3, r3, #1
    cmp     r3, #2
    blo     f16_protected_op
    bics    r9, r12, #3
    beq     2f
    PDESCRIPTOR
    PDATA
2:  ubfx    r1, r1, #3, #3
.Lp_loaded:                     /* selector r12, base r9 into register r1 */
    add     r3, r6, r1, lsl #1
    strh    r12, [r3, #S_SEG]
    add     r3, r6, r1, lsl #2
    str     r9, [r3, #S_ES]
    ldr     r9, [r6, #S_DS]
    add     lr, r7, #T_EA
    b.w     .Lnext
    .thumb_func
    .global f16_fast_ret
f16_fast_ret:              /* RETF, RETF Iw */
    movs    r0, #0              /* (f16_protected() reads the stack itself) */
    ldrb    r3, [r6, #S_STACK32]
    cmp     r3, #0
    bne     f16_protected_op
    ldrh    r1, [r5, #C_SP]
    movw    r3, #0xFFFC
    cmp     r1, r3
    bhi     f16_protected_op
    ldr     r3, [r6, #S_STACK]
    adds    r0, r1, r3
    PDIRECT
    ldr     r10, [r11, r0]
    lsr     r12, r10, #16
    bics    r9, r12, #3
    beq     f16_protected_op
    PDESCRIPTOR
    PCODE
    adds    r1, r1, #4
    lsls    r2, r2, #31
    itt     eq
    ldrheq  r3, [r4]
    addeq   r1, r1, r3
    strh    r1, [r5, #C_SP]
.Lp_code:                       /* CS: r12 with the base r9; to IP r10 */
    strh    r12, [r6, #S_SEG + 2]
    str     r9, [r6, #S_CS]
    uxth    r0, r10
    add     lr, r7, #T_EA
#if FAST16_JIT
    ldr     r3, [RS, #S_ARMED]
    cmp     r3, #0
    bne     .Lp_start
#endif
    b.w     .Lrebase
    .thumb_func
    .global f16_fast_ff
f16_fast_ff:                    /* CALL and JMP far, or anything else of FF */
    ubfx    r3, r1, #3, #3
    cmp     r3, #3
    it      ne
    cmpne   r3, #5
    bne.w   .Lm_ff
    PDIRECT
    ldr     r10, [r11, r0]
    b       1f
    .thumb_func
    .global f16_fast_far
f16_fast_far:              /* the same with the address in the code: 9A EA */
    ldr     r10, [r4]
    movs    r1, #0
1:  lsr     r12, r10, #16
    bics    r9, r12, #3
    beq     f16_protected_op
    PDESCRIPTOR
#if FAST16_JIT
    PCODE   .Lp_gate
#else
    PCODE
#endif
    cmp     r2, #0xEA
    beq     .Lp_code
    ldr     r3, [r6, #S_CBASE]
    subs    r3, r4, r3          /* the IP to return to */
    cmp     r2, #0x9A
    ite     eq
    addeq   r3, r3, #4
    ubfxne  r1, r1, #3, #3
    cmp     r1, #5
    beq     .Lp_code
    ldrh    r2, [r6, #S_SEG + 2]
    pkhbt   r2, r3, r2, lsl #16
    ldrh    r1, [r5, #C_SP]
    ldr     r3, [r6, #S_STACK]
    subs    r1, r1, #4
    blo     2f
    adds    r0, r1, r3          /* a stack in extended memory: both words at once */
    ldr     lr, [r6, #S_EXT]
    sub     r3, r0, #0x100000
    cmp     r3, lr
    bhs     2f
#if FAST16_JIT                  /* (as HIGH) */
    ldr     lr, =jit32_range
    ldrd    r3, lr, [lr]
    subs    r3, r0, r3
    adds    r3, r3, #3
    add     lr, lr, #3
    cmp     r3, lr
    bhs     3f
    ldr     r3, [RS, #S_MAP]
    ubfx    lr, r0, #9, #11
    ldrb    r3, [r3, lr]
    cmp     r3, #0
    bne     2f
3:
#endif
    strh    r1, [r5, #C_SP]
    str     r2, [r11, r0]
    b       .Lp_code
2:  push    {r2}
    lsrs    r2, r2, #16
    PUSH2
    pop     {r2}
    uxth    r2, r2
    PUSH2
    b       .Lp_code
#if FAST16_JIT
.Lp_gate:                       /* a call gate of the 286: a call of WINN */
    and     r9, lr, #0x9F00
    cmp     r9, #0x8400
    it      eq
    cmpeq   r2, #0x9A
    bne     f16_protected_op
    push    {r1, r2}
    ldr     r1, [r6, #S_CBASE]
    subs    r1, r4, r1
    adds    r1, r1, #4
    mov     r0, r12
    bl      f16s_gate
    pop     {r1, r2}
    cmp     r0, #1
    blo     f16_protected_op    /* (nothing is done) */
    ldr     r0, [r6, #S_IP]
    add     lr, r7, #T_EA
    beq.w   .Lrebase
    b.w     .Lleave
#endif
/* x87 instructions, WAIT, LAHF and SAHF: XRIP would have them one by one */
    .thumb_func
    .global f16_fast_x87_r, f16_fast_x87_m
f16_fast_x87_r:
#if HAS_COLD
    ldr     r12, [r6, #S_FPU]
    cmp     r12, #0
    beq     1f
    orr     r9, r1, r2, lsl #8
    ubfx    r0, r1, #3, #3
    bfi     r0, r2, #3, #3
    and     r1, r1, #7
    orr     r2, r0, #64
    orr     r2, r2, r1, lsl #8
    ldr     r3, =x87p_table + 256
    ldr     r3, [r3, r0, lsl #2]
    mov     r1, r12
    movs    r0, #0
    cbz     r3, 2f
    mov     r0, r5
    blx     r3
2:  cmp     r0, #0
    lsr     r2, r9, #8
    uxtb    r1, r9
    ldr     r9, [r6, #S_DS]
    add     lr, r7, #T_EA
    beq.w   .Lfallback_m
    b.w     .Lnext
1:
#endif
    movs    r0, #0
    b       .Lx_slow
    .thumb_func
f16_fast_x87_m:                      /* the operand at r0 */
#if HAS_COLD
    ldr     r12, [r6, #S_FPU]
    ldr     lr, [r6, #S_EXT]
    cmp     r12, #0
    beq     .Lx_slow
    sub     r3, r0, #0x100000   /* plain memory? */
    subs    lr, lr, #4
    ubfx    r9, r1, #3, #3
    cmp     r3, lr
    bhs     2f
    X87_STORES 1f
    ldr     r3, =jit32_range    /* (as .Lw_write, for 8 bytes) */
    ldrd    r12, r3, [r3]
    subs    r12, r12, #7
    sub     r12, r0, r12
    adds    r3, r3, #7
    cmp     r12, r3
    blo     3f
1:  bfi     r9, r2, #3, #3
    ldr     r3, =x87p_table
    ldr     r3, [r3, r9, lsl #2]
    cbz     r3, .Lx_slow
    add     r0, r0, r11
    ldr     r1, [r6, #S_FPU]
    mov     r2, r9
    blx     r3
    ldr     r9, [r6, #S_DS]
    add     lr, r7, #T_EA
    b.w     .Lnext
2:  cmp     r0, #LIMIT16
    bhs     .Lx_slow
    X87_STORES 1b
3:  X87_CODE_AT .Lx_slow
    b       1b
#endif
.Lx_slow:
    ldr     r9, [r6, #S_DS]
    push    {r1, r2}
    bl      f16_x87
    pop     {r1, r2}
    add     lr, r7, #T_EA
    cmp     r0, #0
    beq.w   .Lfallback_m
    b.w     .Lnext
    .thumb_func
    .global f16_fast_wait
f16_fast_wait:
#if HAS_COLD
    ldr     r12, [r6, #S_FPU]
    cmp     r12, #0
    bne.w   .Lnext
#endif
    bl      f16_x87
    add     lr, r7, #T_EA
    cmp     r0, #0
    beq.w   .Lfallback
    b.w     .Lnext
    .thumb_func
    .global f16_fast_ahf
f16_fast_ahf:                        /* SAHF 9E, LAHF 9F */
    push    {r2, r3}
    bl      .Lflags_out         /* (EFLAGS stay in r0) */
    pop     {r2, r3}
    lsls    r2, r2, #31
    ldrb    r2, [r5, #C_AX + 1]
    and     r1, r0, #0xD5
    ite     mi
    orrmi   r1, r1, #2
    eorpl   r1, r1, r2
    itt     mi
    strbmi  r1, [r5, #C_AX + 1]
    bmi     1f
    and     r1, r1, #0xD5
    eors    r0, r0, r1
    str     r0, [r5, #C_FLAGS]
    bl      .Lflags_in
1:  add     lr, r7, #T_EA
    b.w     .Lnext
    .ltorg

#if FAST16_JIT
/* ---- traces of protected mode (S_ARMED is 4) ----
 * As those of real mode (see below), but a code segment is a number
 * (fast16_jit.c, code_id()): it is in the high half of S_MODE, and in the
 * tags of the slots, which S_ENTRIES leads to. S_ES is always right, and so
 * is S_ESH for it; S_KNOWN is what P_PLAIN is for. */
#define P_STACK_DATA S_EDGE
#define P_PLAIN      (S_EDGE + 4)
#define P_ES         (S_EDGE + 8)
#define P_ES_BASE    (S_EDGE + 12)
#define P_CODE       (S_EDGE + 16)
.macro F16P name
    .balign 4
    .thumb_func
    .global \name
\name:
.endm
.Lp_start:                      /* fast16_run() at IP r0 */
    movs    r3, #0
    str     r3, [RS, #S_WINDOW]
    ldrd    r10, r9, [r6, #S_SS]
.Lp_seen:                       /* a jump of the interpreter to IP r0 */
    ldrh    r1, [r6, #S_SEG + 2]
    ldr     r3, =f16p_codes     /* (all of P_LEVEL) */
    and     r2, r1, #(JIT16P_CODES - 1) << 3
    add     r2, r2, r2, lsl #1
    add     r3, r3, r2
    ldrd    r2, r4, [r3]        /* selector and base */
    cmp     r2, r1
    ldr     r1, [r6, #S_CS]
    it      eq
    cmpeq   r4, r1
    bne     8f
    ldr     r1, [r3, #8]
7:  cmp     r1, #0              /* the number */
    beq     9f
    orr     r12, r0, r1
    add     r3, r12, r12, lsr #11
    ldr     r1, [RS, #S_ENTRIES]
    ldr     r4, [RS, #S_MASK]
    ands    r2, r3, r4
    add     r2, r1, r2, lsl #3
    ldrd    r4, lr, [r2]
    cmp     r4, r12
    beq     1f
    adds    r4, r4, #1          /* (EMPTY: none behind it) */
    beq     2f
    .rept JIT16_PROBES - 1
    ldrd    r4, lr, [r2, #8]!
    cmp     r4, r12
    beq     1f
    .endr
2:  ubfx    r3, r3, #0, #JIT16_COUNT_BITS
    sub     r1, r1, #1 << JIT16_COUNT_BITS
    ldrb    r2, [r1, r3]
    adds    r2, r2, #1
    strb    r2, [r1, r3]
    lsls    r2, r2, #24
    bne     9f
    add     r4, r1, r3
    bl      .Lp_may
    beq.w   .Lcut
    movs    r2, #255            /* (the next time) */
    strb    r2, [r4]
    b.w     .Lj_no
1:  mov     r12, lr
    bl      .Lp_may
    bne     9f
    bfc     r4, #0, #16
    str     r4, [r6, #S_MODE]
    bl      .Lp_ready
    cmp     r1, #0
    beq.w   .Lj_in
9:  b.w     .Lj_no
8:  push    {r0, r1}
    bl      f16p_here
    mov     r1, r0
    pop     {r0, r2}
    b       7b
.Lp_may:                        /* EQ: not one instruction for a trace, and DF is clear */
    ldrb    r2, [r5, #C_FLAGS + 1]
    ldr     r3, [RS, #S_OVR]
    and     r2, r2, #4
    orrs    r2, r2, r3
    bx      lr
/* As .Lj_ready: can a trace run now? Then r1 = 0. r0, r4, r12 stay. */
.Lp_ready:
    ldrd    r1, r2, [r6, #S_SS]
    ldr     r3, [r6, #S_KNOWN]
    cmp     r1, r3
    ldr     r3, [r6, #S_KNOWN + 4]
    it      eq
    cmpeq   r2, r3
    bne     7f
    ldr     r1, [r6, #S_SEG + 4]
    ldrd    r2, r3, [r6, #P_STACK_DATA]
    cmp     r1, r2
    bne     7f
    ldrh    r1, [r6, #S_SEG]
    ldr     r2, [r6, #P_ES]
    cmp     r1, r2
    bne     7f
    ldr     r1, [r6, #S_ES]
    ldr     r2, [r6, #P_ES_BASE]
    cmp     r1, r2
    bne     7f
5:  cbz     r3, 9f
    add     r1, r10, r11        /* (r10: SS) */
    str     r1, [r6, #S_SSH]
    ldrh    r2, [r5, #C_SP]
    cbz     r2, 9f
    add     r10, r1, r2
    STACK_OK r6, r1, r2, 8f
    movs    r1, #0
    bx      lr
7:  push    {r0, r3, r12, lr}
    bl      f16p_known
    uxtb    r3, r0
    pop     {r0, r1, r12, lr}
    b       5b
8:  ldr     r10, [r6, #S_SS]
9:  movs    r1, #1
    bx      lr
/* The end of .Lj_out: S_ES, S_SS are right, r11 is DS on the host */
.Lp_out:
    ldrh    r1, [r6, #S_MODE + 2]
    ldr     r2, [r6, #P_CODE]
    add     r2, r2, r1, lsl #4
    ldrd    r1, r9, [r2]
    ldrh    r10, [r2, #12]
    strh    r10, [r6, #S_SEG + 2]
    lsrs    r1, r1, #16
    bfi     r1, r9, #16, #8
    and     r9, r9, #0xFF000000
    orr     r1, r1, r9          /* the base */
    str     r1, [r6, #S_CS]
    movw    r2, #0x10000 - MARGIN       /* the window as in .Lrebase */
    cmp     r1, #0x90000
    blo     1f
    cmp     r1, #0x100000
    bhs     1f
    rsb     r2, r1, #0xA0000
    subs    r2, r2, #MARGIN
    it      mi
    movmi   r2, #0
1:  sub     r9, r11, #0x11000000
    mov     r11, #0x11000000
    add     r1, r1, r11
    strd    r1, r2, [RS, #S_CBASE]
    str     r9, [r6, #S_DS]
    ldr     r10, [r6, #S_SS]
    ldr     r7, =fast16_tables
    bx      lr
/* .Lj_stepped goes on: into the trace at r0 */
.Lp_done:                       /* (C has done it; IP in r0, .Lj_stepped's r0 in r1) */
    ldr     r4, [RS, #S_CBASE]
    add     r4, r4, r0
    ldr     r9, [r6, #S_DS]
    ldr     r10, [r6, #S_SS]
    movs    r3, #0
    mov     r0, r1
    b.w     .Lj_stepped
.Lp_stepped:
    mov     r12, r0
    bl      .Lp_ready
    mov     r0, r12
    cmp     r1, #0
    beq.w   .Lj_in
    b.w     .Lj_ends
/* As f16j_goto (the IP may have the number above it), f16j_link */
    F16P    f16p_goto
    ldr     r12, [r9, #S_MODE]
    orr     r0, r0, r12
    add     lr, r0, r0, lsr #11
    ldr     r12, [r9, #S_MASK]
    and     lr, lr, r12
    ldr     r12, [r9, #S_ENTRIES]
    add     lr, r12, lr, lsl #3
    ldr     r12, [lr]
    cmp     r12, r0
    it      eq
    ldreq   pc, [lr, #4]
    .rept JIT16_PROBES - 1
    ldr     r12, [lr, #8]!
    cmp     r12, r0
    it      eq
    ldreq   pc, [lr, #4]
    .endr
.Lp_count:                      /* no trace for the tag r0 */
    add     r12, r0, r0, lsr #11
    uxth    r0, r0
    ubfx    r12, r12, #0, #JIT16_COUNT_BITS
    ldr     lr, [r9, #S_ENTRIES]
    sub     lr, lr, #1 << JIT16_COUNT_BITS
    add     lr, lr, r12
    ldrb    r12, [lr]
    add     r12, r12, #1
    strb    r12, [lr]
    lsls    r12, r12, #24
    bne.w   f16j_interp
    bl      .Lj_out
    add     lr, r7, #T_EA
    b.w     .Lcut
    F16P    f16p_link
    push    {r1-r5, lr}
    ldr     r1, [r9, #S_MODE]
    orrs    r0, r0, r1
    add     r2, r0, r0, lsr #11
    ldr     r4, [r9, #S_ENTRIES]
    ldr     r1, [r9, #S_MASK]
    ands    r1, r1, r2
    add     r1, r4, r1, lsl #3
    .rept JIT16_PROBES
    ldrd    r4, r5, [r1], #8
    cmp     r4, r0
    beq     1f
    .endr
    pop     {r1-r5, lr}
    b       .Lp_count
1:  ldr     r1, [sp, #20]
    mov     r2, r5
    bl      jit16_linked
    mov     r12, r5
    pop     {r1-r5, lr}
    bx      r12
    .ltorg
/* ES = the selector in r12, or (f16p_les) in its high half, which stays:
 * r0 = S_ESH. Where that is not simple, the trace is left. */
.macro PSELECTOR data           /* r0 = it, r1 = its line, or on at 7 */
    push    {r1-r3, lr}
    lsr     r0, r12, #16
    ldr     r1, =f16p_datas
    ubfx    r2, r0, #3, #6
    add     r2, r2, r2, lsl #1
    add     r1, r1, r2, lsl #3
    ldrd    r2, r3, [r1]
    cmp     r2, r0
    bne     7f
    ldr     r2, [r3]
    ldr     r3, [r3, #4]
    ldr     lr, [r1, #8]
    cmp     r2, lr
    ldr     lr, [r1, #12]
    it      eq
    cmpeq   r3, lr
    bne     7f
.endm
.macro PMISS                    /* the line of the selector, by C */
7:  push    {r0, r12}
    bl      f16p_data
    mov     r1, r0
    pop     {r0, r12}
    cmp     r1, #0
    beq     .Lp_leave
    b       5b
.endm
.if JIT16P_DATAS != 64
    .error "PSELECTOR"
.endif
    F16P    f16p_setes
    lsl     r12, r12, #16
    F16P    f16p_les
    PSELECTOR
5:  ldrd    r2, r3, [r1, #16]   /* on the host, and the base */
    strh    r0, [r9, #S_SEG]
    strd    r0, r3, [r9, #P_ES]
    str     r3, [r9, #S_ES]
    str     r2, [r9, #S_ESH]
    mov     r0, r2
    pop     {r1-r3, pc}
    PMISS
    F16P    f16p_setds
    lsl     r12, r12, #16
    F16P    f16p_lds
    PSELECTOR
5:  ldrd    r2, r3, [r1, #16]
    cmp     r2, #0
    beq     .Lp_leave           /* (no traces with it) */
    strh    r0, [r9, #S_SEG + 6]
    strh    r0, [r9, #P_STACK_DATA + 2]
    str     r3, [r9, #S_KNOWN + 4]
    mov     r11, r2
    pop     {r1-r3, pc}
    PMISS
.Lp_leave:                      /* nothing is done yet */
    pop     {r1-r3, lr}
    push    {r0-r3, r12, lr}
    b.w     .Lj_quit
/* To CS:IP in r12, at this level: S_MODE, and r0 = the number | IP */
    F16P    f16p_codeseg
    push    {r1-r3, lr}
    push    {r4, r12}
    lsr     r0, r12, #16
    ldr     r1, =f16p_codes
    and     r2, r0, #(JIT16P_CODES - 1) << 3
    add     r2, r2, r2, lsl #1
    add     r1, r1, r2
    ldr     r2, [r1]
    cmp     r2, r0
    bne     7f
    ldrd    r2, r3, [r1, #8]    /* the number, and where the descriptor is */
    ldr     r4, [r3]
    ldr     r3, [r3, #4]
    ldrd    lr, r1, [r1, #16]
    cmp     r4, lr
    it      eq
    cmpeq   r3, r1
    bne     7f
5:  str     r2, [r9, #S_MODE]
    uxth    r0, r12
    orrs    r0, r0, r2
    pop     {r4, r12}
    pop     {r1-r3, pc}
7:  bl      f16p_code
    movs    r2, r0
    ldr     r12, [sp, #4]
    bne     5b
    pop     {r4, r12}
    b       .Lp_leave
/* Memory by S_ES, at offset r0, when S_ESH is 0 */
.macro PES bits
    F16P    f16p_eread\bits
    ldr     r12, [r9, #S_ES]
    uxth    r0, r0
    add     r0, r0, r12
    b.w     .Lj_eread\bits
.endm
    PES     8
    PES     16
    PES     32
    F16P    f16p_ewrite8
    push    {r1, lr}
    ldr     r1, [r9, #S_ES]
    uxth    r0, r0
    add     r0, r0, r1
    b.w     .Lj_ewrite8
    F16P    f16p_ewrite16
    push    {r1, lr}
    ldr     r1, [r9, #S_ES]
    uxth    r0, r0
    add     r0, r0, r1
    b.w     .Lj_ewrite16
    .ltorg
#if defined(NO_PAGING) && defined(__ARM_ARCH_8M_MAIN__)
    .section .fast32s.data.fast16, "aw", %progbits
#else
    .section fast32s_data, "aw", %progbits
#endif
    .balign 8
    .global f16p_codes, f16p_datas
    .type f16p_codes, %object
f16p_codes:                     /* fast16_prot.inl: code_line_t, data_line_t */
    .space  JIT16P_CODES * 24
    .size f16p_codes, . - f16p_codes
    .type f16p_datas, %object
f16p_datas:
    .space  JIT16P_DATAS * 24
    .size f16p_datas, . - f16p_datas
#endif
    .section .time_critical.fast16, "ax", %progbits
#endif

#if FAST16_JIT
#if defined(NO_PAGING) && defined(__ARM_ARCH_8M_MAIN__)
    .section .ram_4_ext_code.fast16_traces, "ax", %progbits     /* (main RAM is full) */
    .balign 4
#endif
/* ---- traces: translated code (fast16_jit.c) ----
 * Their registers:
 *   r1-r4 AX CX DX BX, r5-r7 BP SI DI: zero-extended where a trace begins
 *   r10  SP as a host address (SP = 0: behind the segment)
 *   r11  DS as a host address           r8  instructions left, less the whole
 *   r9   cpu_state                          trace: maybe below 0
 *   r0, r12, lr: anything
 * The guest's registers are in memory again when the interpreter goes on
 * (.Lj_out). DS and SS are at most LOWSEG, so that no offset needs a check;
 * S_ESH is ES as a host address, or 0: C or the helpers here do its accesses.
 * DF = 0. S_CS is that of the trace's start, and so where it ends; the
 * segment registers' bases are 16 times their selectors.
 *
 * A trace is of one of two kinds. With DS and SS clean, that is without
 * translated code within their 64 KB (S_EDGE), its stores into them are
 * stores. Otherwise (_b) each looks at the marks first. The kind is a part of
 * the hash: the same CS:IP can have a trace of each. */
#define LOWSEG    0x8F000
#define KIND_B    256
.macro FN name
    .thumb_func
    .global \name
\name:
.endm

/* The interpreter's registers and memory from a trace's. r0 stays. */
.Lj_out:
    ldr     r12, [r9, #S_CPU]
    strh    r1, [r12, #C_AX]
    strh    r2, [r12, #C_CX]
    strh    r3, [r12, #C_DX]
    strh    r4, [r12, #C_BX]
    strh    r5, [r12, #C_BP]
    strh    r6, [r12, #C_SI]
    strh    r7, [r12, #C_DI]
    mov     r6, r9
    mov     r5, r12
    ldr     r1, [r6, #S_SSH]
    sub     r1, r10, r1
    strh    r1, [r5, #C_SP]
#if FAST32
    ldr     r1, [RS, #S_ARMED]
    lsls    r1, r1, #29
    bmi.w   .Lp_out
#endif
    ldrh    r1, [r6, #S_SEG]
    lsls    r1, r1, #4
    str     r1, [r6, #S_ES]
    ldr     r10, [r6, #S_SS]
    ldr     r1, [r6, #S_CS]
    lsrs    r2, r1, #4
    strh    r2, [r6, #S_SEG + 2]
    rsb     r2, r1, #0xA0000    /* the window as in .Lrebase; 0 for others */
    cmp     r2, #0x10000
    it      gt
    movgt   r2, #0x10000
    subs    r2, r2, #MARGIN
    it      mi
    movmi   r2, #0
    sub     r9, r11, #0x11000000
    mov     r11, #0x11000000
    add     r1, r1, r11
    strd    r1, r2, [RS, #S_CBASE]
    str     r9, [r6, #S_DS]
    ldr     r7, =fast16_tables
    bx      lr

/* Can a trace run now? Then r1 = 0, r10 and what is for the segments is set.
 * r0, r12 stay, r2, r3 do not. */
.Lj_ready:
    ldrd    r1, r2, [r6, #S_SEG]        /* ES CS SS DS */
    ldr     r3, [r6, #S_CS]
    lsrs    r2, r1, #16
    cmp     r3, r2, lsl #4
    bne     9f
    uxth    r1, r1
    ldr     r3, [r6, #S_ES]
    cmp     r3, r1, lsl #4
    bne     9f
    lsrs    r2, r1, #8
    add     r2, r6, r2, lsl #1
    ldrh    r2, [r2, #S_EDGE]
    add     r3, r3, r11
    cmp     r2, r1
    it      hs
    movhs   r3, #0
    str     r3, [r6, #S_ESH]
    add     r1, r10, r11        /* (r10: SS) */
    str     r1, [r6, #S_SSH]
    ldrh    r2, [r5, #C_SP]
    cbz     r2, 8f              /* (a POP there would read behind the 64 KB) */
    add     r10, r1, r2
    STACK_OK r6, r1, r2, 8f
    movs    r1, #0
    bx      lr
8:  ldr     r10, [r6, #S_SS]
9:  movs    r1, #1
    bx      lr

/* The kind for the segments now, into S_MODE: 0 (no traces), 1 or KIND_B + 1.
 * r0, r1, r4 stay. */
.Lj_known:
    push    {r4, lr}
    ldrd    r2, r3, [r6, #S_SS]
    strd    r2, r3, [r6, #S_KNOWN]
    movs    r4, #0
    str     r4, [r6, #S_MODE]
    cmp     r2, #LOWSEG
    it      ls
    cmpls   r3, #LOWSEG
    bhi     9f
    ldrh    r4, [r6, #S_SEG + 4]
    cmp     r2, r4, lsl #4
    bne     9f
    ldrh    r12, [r6, #S_SEG + 6]
    cmp     r3, r12, lsl #4
    bne     9f
    lsrs    r2, r2, #12
    add     r2, r6, r2, lsl #1
    ldrh    r2, [r2, #S_EDGE]
    subs    r2, r2, r4          /* carry clear: clean */
    sbc     r2, r2, r2
    str     r2, [r6, #S_SSCLEAN]
    lsrs    r3, r3, #12
    add     r3, r6, r3, lsl #1
    ldrh    r3, [r3, #S_EDGE]
    subs    r3, r3, r12
    sbc     r3, r3, r3
    ands    r2, r2, r3
    ite     ne
    movne   r2, #1
    moveq   r2, #KIND_B + 1
    str     r2, [r6, #S_MODE]
9:  pop     {r4, pc}

.Lj_seen:                       /* a jump of the interpreter to IP r0 */
    ldr     r2, [RS, #S_OVR]
    cbnz    r2, .Lj_no
    ldr     r1, [r6, #S_CS]     /* (no traces of code in upper memory) */
    cmp     r1, #0xA0000
    bhs     .Lj_no
    ldrd    r2, r3, [r6, #S_SS]
    ldrd    r4, r12, [r6, #S_KNOWN]
    cmp     r2, r4
    it      eq
    cmpeq   r3, r12
    it      ne
    blne    .Lj_known
    ldr     r2, [r6, #S_MODE]
    cbz     r2, .Lj_no
    ldrb    r3, [r5, #C_FLAGS + 1]
    lsls    r3, r3, #29         /* DF */
    bmi     .Lj_no
    adds    r3, r0, r1
    add     r12, r0, r1, lsl #12
    subs    r2, r2, #1
    adds    r2, r2, r3
    ldrd    r1, r4, [RS, #S_TABLE]
    ands    r2, r2, r4
    add     r2, r1, r2, lsl #3
    .rept JIT16_PROBES
    ldrd    r4, lr, [r2], #8
    cmp     r4, r12
    beq     1f
    .endr
    ubfx    r3, r3, #0, #JIT16_COUNT_BITS
    sub     r1, r1, #1 << JIT16_COUNT_BITS
    ldrb    r2, [r1, r3]
    adds    r2, r2, #1
    strb    r2, [r1, r3]
    lsls    r2, r2, #24
    bne     .Lj_no
    b.w     .Lcut
1:  mov     r12, lr
    bl      .Lj_ready
    cbz     r1, .Lj_in
.Lj_no:
    add     lr, r7, #T_EA
    b.w     .Lgoto
.Lj_in:                         /* into a trace at r12 */
    add     r11, r9, r11
    mov     r9, r6
    ldrh    r1, [r5, #C_AX]
    ldrh    r2, [r5, #C_CX]
    ldrh    r3, [r5, #C_DX]
    ldrh    r4, [r5, #C_BX]
    ldrh    r6, [r5, #C_SI]
    ldrh    r7, [r5, #C_DI]
    ldrh    r5, [r5, #C_BP]
    bx      r12

/* The interpreter runs the instruction at IP r0 for a trace */
    FN      f16j_step
    str     lr, [r9, #S_RET]
    str     r8, [r9, #S_KEPT]
    bl      .Lj_out
    ldr     r1, [RS, #S_CBASE]
    adds    r4, r1, r0
    str     r4, [RS, #S_START]
    movs    r3, #1
    str     r3, [RS, #S_OVR]
    mov     r8, #0
    add     lr, r7, #T_EA
    ldrb    r2, [r4], #1
    ldr     pc, [r7, r2, lsl #2]
/* It is done; r3 = 0, r0 = the trace's return address */
.Lj_stepped:
    str     r3, [RS, #S_RET]
    ldr     r1, [RS, #S_START]
    cmp     r1, r4
    beq     1f
    ldr     r1, [RS, #S_KILLED]
    cbnz    r1, 2f
#if FAST32
    ldr     r1, [RS, #S_ARMED]
    lsls    r1, r1, #29
    bmi.w   .Lp_stepped
#endif
    ldrd    r1, r2, [r6, #S_SS]
    ldrd    r3, r12, [r6, #S_KNOWN]
    cmp     r1, r3
    it      eq
    cmpeq   r2, r12
    beq     5f
    ldr     r1, [r6, #S_MODE]
    bl      .Lj_known
    ldr     r2, [r6, #S_MODE]
    cmp     r1, r2
    bne     2f
5:  mov     r12, r0
    bl      .Lj_ready
    cmp     r1, #0
    beq     .Lj_in
    mov     r0, r12
    b       2f
1:  ldr     r1, [RS, #S_KILLED]
    cmp     r1, #0
    bne     2f
    ldrb    r2, [r5, #C_INTR]   /* a REP string: the rest after a look at the IRQs */
    ldr     r1, [RS, #S_LEFT]
    cbz     r2, 1f
    ldr     r2, [r5, #C_FLAGS]
    lsls    r2, r2, #22         /* IF */
    bmi     4f
1:  subs    r1, r1, #1
    ble     4f
    str     r1, [RS, #S_LEFT]
    str     r0, [RS, #S_RET]
    str     r8, [RS, #S_KEPT]
    movs    r3, #1
    str     r3, [RS, #S_OVR]
    mov     r8, #0
    add     lr, r7, #T_EA
    ldrb    r2, [r4], #1
    ldr     pc, [r7, r2, lsl #2]
4:  bl      jit16_where
    ldr     r1, [RS, #S_LEFT]
    add     r1, r1, r0, lsr #16
    str     r1, [RS, #S_LEFT]
    b       3f
.Lj_ends:
2:  movs    r3, #0
    str     r3, [RS, #S_KILLED]
    bl      jit16_where
    add     r8, r8, r0, lsr #16
3:  add     lr, r7, #T_EA
    NEXT

/* To IP r0: a trace, or the interpreter. r0 = CS:IP for _far. */
.macro JGOTO b, kind
    FN      f16j_far\b
    lsr     r12, r0, #16
    lsl     r12, r12, #4
    str     r12, [r9, #S_CS]
    uxth    r0, r0
    FN      f16j_goto\b
    ldr     r12, [r9, #S_CS]
    add     lr, r12, r0
    add     r0, r0, r12, lsl #12
    .if \kind
    add     lr, lr, #\kind
    .endif
    ldr     r12, [r9, #S_MASK]
    and     lr, lr, r12
    ldr     r12, [r9, #S_TABLE]
    add     lr, r12, lr, lsl #3
    ldr     r12, [lr]
    cmp     r12, r0
    it      eq
    ldreq   pc, [lr, #4]
    .rept JIT16_PROBES - 1
    ldr     r12, [lr, #8]!
    cmp     r12, r0
    it      eq
    ldreq   pc, [lr, #4]
    .endr
    b       .Lj_count
.endm
    JGOTO   , 0
    JGOTO   _b, KIND_B
.Lj_count:                      /* no trace for the tag r0 */
    uxth    r0, r0
    ldr     r12, [r9, #S_CS]
    add     r12, r12, r0
    ubfx    r12, r12, #0, #JIT16_COUNT_BITS
    ldr     lr, [r9, #S_TABLE]
    sub     lr, lr, #1 << JIT16_COUNT_BITS
    add     lr, lr, r12
    ldrb    r12, [lr]
    add     r12, r12, #1
    strb    r12, [lr]
    lsls    r12, r12, #24
    bne     f16j_interp
    bl      .Lj_out
    add     lr, r7, #T_EA
    b.w     .Lcut
    FN      f16j_interp
    bl      .Lj_out
    add     lr, r7, #T_EA
    b.w     .Lgoto

/* A trace exit to IP r0: MOVW r0, BL here. It becomes a branch when there is
 * a trace; a frequent one gets its own. */
.macro JLINK b, kind
    FN      f16j_link\b
    push    {r1-r5, lr}
    ldr     r1, [r9, #S_CS]
    adds    r2, r0, r1
    add     r3, r0, r1, lsl #12
    .if \kind
    add     r2, r2, #\kind
    .endif
    b       .Lj_link
.endm
    JLINK   _b, KIND_B
    JLINK   , 0
.Lj_link:
    ldrd    r4, r1, [r9, #S_TABLE]
    ands    r1, r1, r2
    add     r1, r4, r1, lsl #3
    .rept JIT16_PROBES
    ldrd    r4, r5, [r1], #8
    cmp     r4, r3
    beq     1f
    .endr
    mov     r0, r3
    pop     {r1-r5, lr}
    b       .Lj_count
1:  mov     r0, r3
    ldr     r1, [sp, #20]
    mov     r2, r5
    bl      jit16_linked
    mov     r12, r5
    pop     {r1-r5, lr}
    bx      r12

/* The batch is over: SUBS r8, #n; IT MI; BLMI here. The next one may end
 * within the trace: r8 is below 0 then. */
    FN      f16j_refill
    push    {r1-r4}
    ldrh    r2, [lr, #-15]      /* its number */
    ldr     r1, [r9, #S_HEAT]
    ldrh    r3, [r1, r2, lsl #1]
    adds    r3, r3, #JIT16_SLICE / 128
    strh    r3, [r1, r2, lsl #1]
    ldrb    r3, [lr, #-9]
    add     r8, r8, r3
    ldr     r1, [r9, #S_LEFT]
    adds    r1, r1, r8
    ble     3f
    ldr     r4, [r9, #S_CPU]
    ldrb    r2, [r4, #C_INTR]
    cbnz    r2, 2f
1:  STACK_OK r9, r2, r4, 4f
    cmp     r1, #JIT16_SLICE
    ite     hi
    movhi   r8, #JIT16_SLICE
    movls   r8, r1
    subs    r1, r1, r8
    str     r1, [r9, #S_LEFT]
    sub     r8, r8, r3
    pop     {r1-r4}
    bx      lr
2:  ldr     r2, [r4, #C_FLAGS]
    lsls    r2, r2, #22         /* IF */
    bpl     1b
3:  str     r1, [r9, #S_LEFT]
    mov     r8, #0
    ldrh    r0, [lr, #-13]      /* its IP */
    pop     {r1-r4}
    bl      .Lj_out
    b.w     .Lleave
4:  str     r1, [r9, #S_LEFT]
    mov     r8, #0
    ldrh    r0, [lr, #-13]
    pop     {r1-r4}
    b       f16j_interp

/* OUT DX, AL and OUT DX, AX: a port of the display goes there at once, any
 * other is a step of XRIP. r3 = EDX, the IP is in S_IP. */
    FN      f16j_out8
    mov     r12, #1
    b       1f
    FN      f16j_out16
    mov     r12, #2
1:  push    {r0-r3, r12, lr}
    uxth    r0, r3
    mov     r2, r12
    bl      jit16_out
    cmp     r0, #0
    pop     {r0-r3, r12, lr}
    beq     f16j_step
    bx      lr
/* IN AL, DX the same way */
    FN      f16j_in8
    push    {r0-r3, r12, lr}
    uxth    r0, r3
    bl      jit16_in
    cmp     r0, #256
    it      lo
    strblo  r0, [sp, #4]        /* AL */
    pop     {r0-r3, r12, lr}
    bhs     f16j_step
    bx      lr
/* REP MOVS, REP STOS, CMPS, SCAS: r12 = the opcode | (1 REP, 2 REPNE) << 8 |
 * IP << 16, r0 = the source segment */
    FN      f16j_string
    push    {r1-r3, r12, lr}
    ldr     lr, [r9, #S_CPU]
    strh    r1, [lr, #C_AX]
    strh    r2, [lr, #C_CX]
    strh    r6, [lr, #C_SI]
    strh    r7, [lr, #C_DI]
#if FAST32
    ldr     r3, [r9, #S_ARMED]  /* (protected mode: it is right) */
    lsls    r3, r3, #29
    bmi     3f
#endif
    ldrh    r3, [r9, #S_SEG]
    lsls    r3, r3, #4
    str     r3, [r9, #S_ES]
3:  mov     r2, r0
    uxtb    r0, r12
    ubfx    r1, r12, #8, #2
    mov     r3, #256
    bl      f16_string
    ldr     lr, [r9, #S_CPU]
    ldrh    r2, [lr, #C_CX]
    str     r2, [sp, #4]
    ldrh    r6, [lr, #C_SI]
    ldrh    r7, [lr, #C_DI]
    cbz     r0, 1f
    ldr     r0, [r9, #S_KILLED]
    cbnz    r0, 2f
    pop     {r1-r3, r12, pc}
1:  pop     {r1-r3, r12, lr}    /* the interpreter does the rest */
    lsr     r0, r12, #16
    b       f16j_step
2:  pop     {r1-r3, r12, lr}
/* This trace must not go on */
    FN      f16j_quit
    push    {r0-r3, r12, lr}
    b       .Lj_quit
/* SP = r12 */
    FN      f16j_setsp
    uxth    r12, r12
    ldr     r10, [r9, #S_SSH]
    add     r10, r10, r12
    cmp     r12, #0
    beq     f16j_quit
/* SP changed by much */
    FN      f16j_spcheck
    push    {r0-r3, r12, lr}
    STACK_OK r9, r0, r1, .Lj_quit
    pop     {r0-r3, r12, pc}
/* DS = r12. _b: and this trace, or what comes next, is of that kind; _ba: it
 * was, and what comes next is not. */
.macro JSETDS name
    FN      \name
    strh    r12, [r9, #S_SEG + 6]
    lsl     r11, r12, #4
    str     r11, [r9, #S_KNOWN + 4]
    add     r11, r11, #0x11000000
    lsr     r0, r12, #8
    add     r0, r9, r0, lsl #1
    ldrh    r0, [r0, #S_EDGE]
    cmp     r0, r12
.endm
    JSETDS  f16j_setds_ba
    bhs     .Lj_other
    ldr     r0, [r9, #S_SSCLEAN]
    cmp     r0, #0
    beq     .Lj_other
    movs    r0, #1
    str     r0, [r9, #S_MODE]
    bx      lr
    JSETDS  f16j_setds
    it      lo
    bxlo    lr
    b       .Lj_other
    JSETDS  f16j_setds_b
    blo     1f
    cmp     r12, #LOWSEG >> 4
    bhi     .Lj_other
2:  movw    r0, #KIND_B + 1
    str     r0, [r9, #S_MODE]
    bx      lr
1:  ldr     r0, [r9, #S_SSCLEAN]
    cmp     r0, #0
    beq     2b                  /* (both clean: not this kind) */
/* DS changed so that this trace cannot go on: the interpreter does, and
 * finds the kind */
.Lj_other:
    mov     r0, #-1
    str     r0, [r9, #S_KNOWN + 4]
    push    {r0-r3, r12, lr}
    b       .Lj_quit
    .ltorg

#if FAST32
#define VIDEO_LINEAR 8          /* vga_direct_t */
#define VIDEO_PLANAR 12
/* The byte or word v to the display memory at r0, if this is A0000 to AFFFF
 * and it goes there as it is (vga_direct); then on at to. r1, lr are lost. */
.macro VIDEO_WRITE bits, v, to
    sub     r1, r0, #0xA0000
    .if \bits == 8
    cmp     r1, #0x10000
    .else
    cmp     r1, #0xFF00         /* (a word may cross the end) */
    .endif
    bhs     9f
    ldr     lr, =vga_direct + VIDEO_LINEAR
    ldr     lr, [lr]
    cmp     lr, #0
    beq     8f
    .if \bits == 8
    strb    \v, [lr, r0]
    .else
    strh    \v, [lr, r0]
    .endif
    b.w     \to
8:
    .if \bits == 8              /* planes: below VGA_LENT_FROM */
    cmp     r1, #0xC400
    .else
    cmp     r1, #0xC300
    .endif
    bhs     9f
    ldr     lr, =vga_direct + VIDEO_PLANAR
    ldr     lr, [lr]
    cmp     lr, #0
    beq     9f
    .if \bits == 8
    strb    \v, [lr, r0, lsl #2]
    .else
    add     lr, lr, r0, lsl #2
    strb    \v, [lr]
    lsr     r1, \v, #8
    strb    r1, [lr, #4]
    .endif
    b.w     \to
9:
.endm
/* r12 = the byte or word there, and back; chain 4 only: planes have latches */
.macro VIDEO_READ bits
    sub     r12, r0, #0xA0000
    .if \bits == 8
    cmp     r12, #0x10000
    .else
    cmp     r12, #0xFF00
    .endif
    bhs     9f
    ldr     r12, =vga_direct + VIDEO_LINEAR
    ldr     r12, [r12]
    cmp     r12, #0
    beq     9f
    .if \bits == 8
    ldrb    r12, [r12, r0]
    .elseif \bits == 16
    ldrh    r12, [r12, r0]
    .else
    ldr     r12, [r12, r0]
    .endif
    bx      lr
9:
.endm
#endif
/* Memory by ES, at offset r0, when S_ESH is 0: r12 is read or written; r0 is
 * lost. */
.macro JREAD bits, ld, limit
    FN      f16j_eread\bits
    ldrh    r12, [r9, #S_SEG]
    uxth    r0, r0
    add     r0, r0, r12, lsl #4
.Lj_eread\bits:
    cmp     r0, #\limit
    add     r12, r0, #0x11000000
    itt     lo
    \ld\()lo r12, [r12]
    bxlo    lr
#if FAST32
    VIDEO_READ \bits
#endif
    push    {r1-r3, lr}
    .if \bits == 32
    push    {r0, r1}
    bl      f16_read16
    str     r0, [sp, #4]
    ldr     r0, [sp]
    adds    r0, r0, #2
    bl      f16_read16
    pop     {r1, r2}
    orr     r0, r2, r0, lsl #16
    .else
    bl      f16_read\bits
    .endif
    mov     r12, r0
    pop     {r1-r3, pc}
.endm
.macro JWRITE bits, st, limit
    FN      f16j_ewrite\bits
    push    {r1, lr}
    ldrh    r1, [r9, #S_SEG]
    uxth    r0, r0
    add     r0, r0, r1, lsl #4
.Lj_ewrite\bits:
    cmp     r0, #\limit
    bhs     1f
    ldr     r1, [r9, #S_MAP]
    add     r1, r1, r0, lsr #9
    ldrb    r1, [r1]
    cbnz    r1, 1f
    add     r0, r0, #0x11000000
    \st     r12, [r0]
    pop     {r1, pc}
1:
#if FAST32
    VIDEO_WRITE \bits, r12, .Lj_video
#endif
    pop     {r1, lr}
    push    {r0-r3, r12, lr}
    b       .Lj_write\bits
/* There are marks near the host address r0 */
    FN      f16j_dwrite\bits
    push    {r0-r3, r12, lr}
    sub     r0, r0, #0x11000000
.Lj_write\bits:
    ubfx    r1, r12, #0, #\bits
    bl      f16_write\bits
    b       .Lj_written
.endm
#if FAST32
.Lj_video:
    pop     {r1, pc}
#endif
    JREAD   8, ldrb, LIMIT8
    JREAD   16, ldrh, LIMIT16
    JREAD   32, ldr, LIMIT16
    JWRITE  8, strb, LIMIT8
    JWRITE  16, strh, LIMIT16
.Lj_written:
    ldr     r0, [r9, #S_KILLED]
    cbnz    r0, .Lj_quit
    pop     {r0-r3, r12, pc}
/* This trace must not go on. sp: r0-r3, r12, and where it would */
.Lj_quit:
    movs    r0, #0
    str     r0, [r9, #S_KILLED]
    ldr     r0, [sp, #20]
    bl      jit16_leave
    add     r8, r8, r0, lsr #16
    uxth    r0, r0
    ldrd    r1, r2, [sp, #4]
    ldr     r3, [sp, #12]
    add     sp, sp, #24
    b       f16j_interp

/* ADC, SBB: r0 = r0 op r12, both at bit 31 then, all flags in memory. The
 * host's C is as ARM has it. */
.macro JFLAGS name, bits
    FN      f16j_\name\()\bits
    lsl     r0, r0, #(32 - \bits)
    lsl     r12, r12, #(32 - \bits)
    .ifc \name, adc
    mvn     r0, r0              /* the carry goes through the bits below */
    lsr     r0, r0, #(32 - \bits)
    lsl     r0, r0, #(32 - \bits)
    mvn     r0, r0
    .endif
    strd    r0, r12, [r9, #S_DST]
    .ifc \name, adc
    adcs    r0, r0, r12
    mrs     r12, apsr
    .endif
    .ifc \name, sbb
    sbcs    r0, r0, r12
    mrs     r12, apsr
    eor     r12, r12, #0x20000000
    .endif
    .if (\bits == 8)
    orr     r12, r12, #1
    .endif
    ZFIX    \bits
    strd    r0, r12, [r9, #S_RES]
    bx      lr
.endm
.macro ZFIX bits
    cmp     r0, #(1 << (32 - \bits))
    ite     lo
    orrlo   r12, r12, #0x40000000
    bichs   r12, r12, #0x40000000
.endm
/* r0 << r12, >> r12 (below 32). r0 = the result then (above it is anything),
 * all flags in memory. */
.macro JSHIFT bits
    FN      f16j_shl\bits
    cmp     r12, #0
    it      eq
    bxeq    lr
    lsl     r0, r0, #(32 - \bits)
    lsls    r0, r0, r12
    mrs     r12, apsr
    str     r0, [r9, #S_RES]
    eor     r0, r12, r12, lsl #2        /* V = C ^ N */
    lsrs    r0, r0, #31
    bfi     r12, r0, #28, #1
    add     r12, r12, #(4 - \bits / 8)
    str     r12, [r9, #S_NZ]
    ldr     r0, [r9, #S_RES]
    lsrs    r0, r0, #(32 - \bits)
    bx      lr
    FN      f16j_shr\bits
    cmp     r12, #0
    it      eq
    bxeq    lr
    push    {r1, r2}
    ubfx    r1, r0, #(\bits - 1), #1    /* V = the sign, by one */
    cmp     r12, #1
    it      ne
    movne   r1, #0
    .if \bits == 8
    uxtb    r0, r0
    .else
    uxth    r0, r0
    .endif
    lsrs    r0, r0, r12
    b       1f
    FN      f16j_sar\bits
    cmp     r12, #0
    it      eq
    bxeq    lr
    push    {r1, r2}
    movs    r1, #0
    .if \bits == 8
    sxtb    r0, r0
    .else
    sxth    r0, r0
    .endif
    asrs    r0, r0, r12
1:  mrs     r12, apsr
    bfi     r12, r1, #28, #1
    add     r12, r12, #(4 - \bits / 8)
    lsl     r1, r0, #(32 - \bits)
    strd    r1, r12, [r9, #S_RES]
    pop     {r1, r2}
    bx      lr
.endm
    JFLAGS  adc, 8
    JFLAGS  adc, 16
    JFLAGS  sbb, 8
    JFLAGS  sbb, 16
    JSHIFT  8
    JSHIFT  16
#endif

.Lflags_out:                    /* into EFLAGS */
    ldrd    r1, r3, [RS, #S_RES]
    ldr     r0, [r5, #C_FLAGS]
    movw    r2, #0x8D5
    bics    r0, r0, r2
    ubfx    r2, r3, #29, #1
    orrs    r0, r0, r2          /* CF */
    lsrs    r2, r3, #24
    and     r2, r2, #0xC0
    orrs    r0, r0, r2          /* SF, ZF */
    ubfx    r2, r3, #28, #1
    orr     r0, r0, r2, lsl #11 /* OF */
    tst     r3, #1
    ite     ne
    lsrne   r2, r1, #24
    ubfxeq  r2, r1, #16, #8
    eor     r2, r2, r2, lsr #4
    and     r2, r2, #15
    movw    r12, #0x9669
    lsr     r12, r12, r2
    and     r12, r12, #1
    orr     r0, r0, r12, lsl #2 /* PF */
    tst     r3, #2
    bne     1f
    ldrd    r2, r12, [RS, #S_DST]
    eors    r1, r1, r2
    eor     r1, r1, r12
    tst     r3, #1
    ite     ne
    lsrne   r1, r1, #24
    lsreq   r1, r1, #16
    and     r1, r1, #0x10
    orrs    r0, r0, r1          /* AF */
1:  str     r0, [r5, #C_FLAGS]
    movs    r1, #0
    strb    r1, [r6, #S_FLAGSOP]
    bx      lr

.Lflags_in:                     /* from EFLAGS, or XRIP's lazy flags */
    ldrb    r0, [r6, #S_FLAGSOP]
    cbz     r0, 1f
    push    {r3, lr}
    bl      resolve_flags
    pop     {r3, lr}
1:  ldr     r0, [r5, #C_FLAGS]
    and     r1, r0, #0xC0
    lsls    r1, r1, #24
    tst     r0, #1
    it      ne
    orrne   r1, r1, #0x20000000
    tst     r0, #0x800
    it      ne
    orrne   r1, r1, #0x10000000
    tst     r0, #4
    ite     ne
    movne   r2, #0
    moveq   r2, #0x10000
    and     r3, r0, #0x10
    lsls    r3, r3, #16
    strd    r2, r1, [RS, #S_RES]
    strd    r3, r2, [RS, #S_DST]
    bx      lr

#if FAST16_JIT && defined(NO_PAGING) && defined(__ARM_ARCH_8M_MAIN__)
    .ltorg
    .section .time_critical.fast16, "ax", %progbits
#endif
    .ltorg
    .subsection 2
    .size fast16_run, . - fast16_run
#if HAS_COLD
    COLD
    .irp    to, next, read8, read16, write8, write16, taken, fallback, fallback_m, call_near, goto_seen, push2, retf_more, new_cs, flags_out, flags_in
    .balign 4
.Lcold_\to:
    ldr.w   pc, 1f
1:  .word   .L\to + 1
    .endr
    .subsection 2
    .size fast16_cold, . - fast16_cold
    HOT
#endif

/* ---- tables ---- */
#if !defined(__ARM_ARCH_8M_MAIN__)
    .data
#elif defined(NO_PAGING)
    .section .time_critical.fast16_tables, "a", %progbits
#elif F16_PAGED
    .section .fast16p.data, "aw", %progbits
#else
    .section .fast16d.data, "aw", %progbits
#endif
#if defined(NO_PAGING)
    .balign 4
#else
    .balign 256                 /* (fast16p_pages: at no multiple of it) */
    .global fast16_state
fast16_state:
    .space  -S_F16
#endif
    .global fast16_tables       /* f16_tables() changes some of it */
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
#define M o_modrm
#if HAS_COLD
.set .Lo_x87, .Lo_modrm
#else
.set .Lo_x87, .Lfallback
.set .Lo_wait, .Lfallback
.set .Lr_x87, .Lfallback_m
.set .Lm_x87, .Lfallback_m
#endif
fast16_tables:
.irp n, 0, 1, 2, 3, 4, 5, 6, 7
    TN      4, M
    T       o_alu\n\()_4, o_alu\n\()_5
    .if \n == 0
    T       o_push_es, o_pop_es
    .elseif \n == 1
    T       o_push_cs, o_0f
    .elseif \n == 2
    T       o_push_ss, o_pop_ss
    .elseif \n == 3
    T       o_push_ds, o_pop_ds
    .elseif \n == 4
    T       p_es, F
    .elseif \n == 5
    T       p_cs, F
    .elseif \n == 6
    T       p_ss, F
    .else
    T       p_ds, F
    .endif
.endr
/* 40 */ TN 8, o_inc
         TN 8, o_dec
/* 50 */ TN 8, o_push
         TN 8, o_pop
/* 60 */ T  o_pusha, o_popa
         TN 6, F
         T  o_push_iv, M, o_push_ib, M, F, F, F, F
/* 70 */ T  o_jo, o_jno, o_jb, o_jnb, o_jz, o_jnz, o_jbe, o_ja
         T  o_js, o_jns, o_jp, o_jp, o_jl, o_jge, o_jle, o_jg
/* 80 */ TN 16, M
/* 90 */ T  o_nop
         TN 7, o_xchg_ax
         T  o_cbw, o_cwd, o_callf, o_wait, o_pushf, o_popf, o_sahf, o_lahf
/* A0 */ T  o_a0, o_a1, o_a2, o_a3, o_movsb, o_movsw, o_string, o_string
         T  o_a8, o_a9, o_stosb, o_stosw, o_lodsb, o_lodsw, o_string, o_string
/* B0 */ TN 8, o_mov_r8
         TN 8, o_mov_r16
/* C0 */ T  M, M, o_ret_iw, o_ret, M, M, M, M
         T  o_enter, o_leave, o_retf_iw, o_retf, F, F, F, o_iret
/* D0 */ T  M, M, M, M, F, F, F, o_xlat
         TN 8, o_x87
/* E0 */ T  o_loopz, o_loopz, o_loop, o_jcxz, o_in_ib, o_in_ib, o_out_ib, o_out_ib
         T  o_call, o_jmp16, o_jmpf, o_jmp8, o_in_dx, o_in_dx, o_out_dx, o_out_dx
/* F0 */ T  F, F, p_rep, p_rep, F, o_cmc, M, M
         T  o_clc, o_stc, o_cli, o_sti, o_cld, o_std, M, M
.macro SECOND_ALU p, n
    T       \p\()_alu\n\()_0, \p\()_alu\n\()_1, \p\()_alu\n\()_2, \p\()_alu\n\()_3
    TN      4, F
.endm
.macro SECOND p
    SECOND_ALU \p, 0
    SECOND_ALU \p, 1
    SECOND_ALU \p, 2
    SECOND_ALU \p, 3
    SECOND_ALU \p, 4
    SECOND_ALU \p, 5
    SECOND_ALU \p, 6
    SECOND_ALU \p, 7
    TN      0x29, F             /* 40-68 */
    T       \p\()_69, F, \p\()_6b
    TN      0x14, F             /* 6C-7F */
    T       \p\()_80, \p\()_81, \p\()_80, \p\()_83, \p\()_84, \p\()_85, \p\()_86, \p\()_87
    T       \p\()_88, \p\()_89, \p\()_8a, \p\()_8b, \p\()_8c, \p\()_8d, \p\()_8e, \p\()_8f
    TN      0x30, F             /* 90-BF */
    T       \p\()_c0, \p\()_c1, F, F, \p\()_c4, \p\()_c5, \p\()_c6, \p\()_c7
    TN      8, F
    T       \p\()_d0, \p\()_d1, \p\()_d2, \p\()_d3
    TN      4, F                /* D4-D7 */
    TN      8, \p\()_x87
    TN      0x16, F             /* E0-F5 */
    T       \p\()_f6, \p\()_f7
    TN      6, F
    T       \p\()_fe, \p\()_ff
.endm
    .if . - fast16_tables - T_REG
    .error "op_tab"
    .endif
    SECOND  r
    .if . - fast16_tables - T_MEM
    .error "reg_tab"
    .endif
    SECOND  m
    .if . - fast16_tables - T_EA
    .error "mem_tab"
    .endif
.rept 8
    T       ea_bxsi0, ea_bxdi0, ea_bpsi0, ea_bpdi0, ea_si0, ea_di0, ea_d16, ea_bx0
.endr
.irp d, 1, 2
    .rept 8
    T       ea_bxsi\d, ea_bxdi\d, ea_bpsi\d, ea_bpdi\d, ea_si\d, ea_di\d, ea_bp\d, ea_bx\d
    .endr
.endr
    TN      64, ea_reg
    .if . - fast16_tables - 4096
    .error "ea_tab"
    .endif
#if F16_PAGED                   /* ega128_fast_t */
    .global fast16p_map, fast16p_pages
fast16p_map:
    .space  PAGES + 24
fast16p_pages:
    .space  4 * PAGES
#endif
#if FAST32
/* What f16_tables() changes for protected mode: { real, protected }. The bits
 * 22 to 31, which all these addresses have in common, have the entry, and how
 * many more there are like it. From fast16_io on: without the I/O privilege
 * there. PC: the one of real mode is in the cold part, in flash; bit 21 says
 * so. */
#if HAS_COLD && defined(__ARM_ARCH_8M_MAIN__)
#define IN_FLASH  0x10200000
#else
#define IN_FLASH  0
#endif
.macro P at, real, protected, more=0, where=0
    .word   .L\real + 1 + ((\at) << 22) + \where, \protected + (\more << 22)
.endm
.macro PC at, real, protected
    P       \at, \real, \protected, 0, IN_FLASH
.endm
    .section .rodata.fast16_protected, "a", %progbits
    .balign 4
    .global fast16_protected, fast16_io, fast16_protected_end
    .type fast16_protected, %object
fast16_protected:
    P       0x07, o_pop_es, f16_protected_op
    PC      0x17, o_pop_ss, f16_protected_op
    PC      0xCF, o_iret, .Lfallback + 1
    P       0x1F, o_pop_ds, f16_protected_op
    P       0x9A, o_callf, f16_protected_op
    P       0xCA, o_retf_iw, f16_protected_op
    P       0xCB, o_retf, f16_protected_op
    P       0xEA, o_jmpf, f16_protected_op
    P       T_REG / 4 + 0x8E, r_8e, f16_protected_op
    P       T_MEM / 4 + 0x8E, m_8e, f16_protected_op
    P       T_MEM / 4 + 0xC4, m_c4, f16_protected_op
    P       T_MEM / 4 + 0xC5, m_c5, f16_protected_op
    P       T_MEM / 4 + 0xFF, m_ff, f16_protected_ff
    P       0x0F, o_0f, f16_protected_0f
    P       0xC2, o_ret_iw, f16_protected_sp        /* all of ESP */
    P       0xC8, o_enter, f16_protected_sp
    P       0xC9, o_leave, f16_protected_sp
    P       0x66, F, f16_wide
    P       T_REG / 4 + 0x66, F, f16_wide_r         /* (what f16_wide puts there) */
    P       T_MEM / 4 + 0x66, F, f16_wide_m
    P       T_REG / 4 + 0xF1, F, f16_movzx_r
    P       T_MEM / 4 + 0xF1, F, f16_movzx_m
    P       0x67, F, f16_address32
fast16_io:
.irp n, 0xE4, 0xE5
    P       \n, o_in_ib, .Lfallback + 1
    P       \n + 2, o_out_ib, .Lfallback + 1
    P       \n + 8, o_in_dx, .Lfallback + 1
    P       \n + 10, o_out_dx, .Lfallback + 1
.endr
    PC      0x9D, o_popf, .Lfallback + 1
    P       0xFA, o_cli, .Lfallback + 1
    PC      0xFB, o_sti, .Lfallback + 1
fast16_protected_end:
    .size fast16_protected, . - fast16_protected
/* and with the variant of fast32 for this (fast32_16) on top of the first part */
    .global fast16_own, fast16_own_end
    .type fast16_own, %object
fast16_own:
    P       0x07, o_pop_es, f16_fast_pop
    P       0x1F, o_pop_ds, f16_fast_pop
    P       0x9A, o_callf, f16_fast_far
    P       0xCA, o_retf_iw, f16_fast_ret
    P       0xCB, o_retf, f16_fast_ret
    P       0xEA, o_jmpf, f16_fast_far
    P       T_REG / 4 + 0x8E, r_8e, f16_fast_mov_r
    P       T_MEM / 4 + 0x8E, m_8e, f16_fast_mov_m
    P       T_MEM / 4 + 0xC4, m_c4, f16_fast_lfp
    P       T_MEM / 4 + 0xC5, m_c5, f16_fast_lfp
    P       T_MEM / 4 + 0xFF, m_ff, f16_fast_ff
    PC      0x9B, o_wait, f16_fast_wait
    PC      0x9E, o_sahf, f16_fast_ahf
    PC      0x9F, o_lahf, f16_fast_ahf
    P       0xD8, o_x87, .Lo_modrm + 1, 7
    P       T_REG / 4 + 0xD8, r_x87, f16_fast_x87_r, 7, IN_FLASH
    P       T_MEM / 4 + 0xD8, m_x87, f16_fast_x87_m, 7, IN_FLASH
fast16_own_end:
    .size fast16_own, . - fast16_own
#endif
/* without a register form */
    TEXT_SECTION
.set .Lr_8d, .Lfallback_m
.set .Lr_8f, .Lfallback_m
.set .Lr_c4, .Lfallback_m
.set .Lr_c5, .Lfallback_m
#if HAS_COLD
#include "x87_quick.inc"
#endif
