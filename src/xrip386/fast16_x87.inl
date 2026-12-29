/*
 * fast16_jit.c: x87 instructions in the traces.
 *
 * Each calls its function of x87_fast.inl with the operand's address on the
 * host in r0, the FPU in r1 and its code in r2, or the one of x87_quick.inc,
 * which needs no code and leaves r1. A row of them has AX, CX and DX on the
 * stack from the first to the last (T.saved): no address of an operand has
 * these in it. FNSTSW AX and SAHF, which are what follows a comparison, are
 * here.
 *
 * The first one looks whether the x87 can be used at all (S_FPU): nothing
 * that a trace does changes that. And whether CW is one for x87_quick.inc: if
 * it was so when the trace was made.
 */
#define SAVED 0x0Fu                     /* PUSH, POP: 8 bytes at a time */
#if !X87_TRACES
static bool x87_ok(const x86_insn_t *in) { (void)in; return false; }
#else
#include "../fpu_state.h"
#define S_FPU 748
extern void (*const x87p_table[128])(void), (*const x87r_table[128])(void);
_Static_assert(FPU_SW == 10 && FPU_TOP == 6, "");

static void (*x87_function(const x86_insn_t *in))(void)
{
    return (prot ? x87p_table : x87r_table)[in->sub * 8u + in->sreg + (in->b.kind == OPD_MEM ? 0 : 64u)];
}
/* Can a trace have it? In real mode, what is not in x87_fast.inl is XRIP's,
 * and ends the trace. */
static bool x87_ok(const x86_insn_t *in)
{
    return cpu_state.t16.fpu && (prot || in->sub == FPU_WAIT || x87_function(in));
}

static void x87_save(void)
{
    if (!T.saved) arm_e16(E, 0xB400u | SAVED);          /* PUSH */
    T.saved = true;
}
static void x87_restore(void)
{
    if (!T.saved) return;
    arm_e16(E, 0xBC00u | SAVED);        /* POP */
    T.r0 = R0_NONE;
    T.saved = T.x87_r1 = false;
}
enum { QUICK_TO_I = 0x100, QUICK_POPS = 0x200 };       /* x87_quick.inc: into ST(i) */
#define QUICK(p) { \
    { p##_add32, p##_mul32, NULL, NULL, p##_sub32, p##_subr32 }, \
    { p##_fld32, NULL, p##_fst32, p##_fstp32 }, \
    { NULL }, { p##_fild32 }, \
    { p##_add64, p##_mul64, NULL, NULL, p##_sub64, p##_subr64 }, \
    { p##_fld64, NULL, p##_fst64, p##_fstp64 }, \
    { NULL }, { p##_fild16 }, \
    { p##_add, p##_mul, NULL, NULL, p##_sub, p##_subr } }
#define QUICK_DECLARED(p) extern void p##_add32(void), p##_mul32(void), p##_sub32(void), p##_subr32(void), p##_fld32(void), p##_fst32(void), \
    p##_fstp32(void), p##_fild32(void), p##_add64(void), p##_mul64(void), p##_sub64(void), p##_subr64(void), p##_fld64(void), p##_fst64(void), \
    p##_fstp64(void), p##_fild16(void), p##_add(void), p##_mul(void), p##_sub(void), p##_subr(void)
QUICK_DECLARED(x87p_quick);
QUICK_DECLARED(x87r_quick);
static void (*x87_quick(const x86_insn_t *in))(void)
{
    static void (*const quick[2][9][8])(void) = { QUICK(x87r_quick), QUICK(x87p_quick) };
    if (in->b.kind == OPD_MEM) return quick[prot][in->sub][in->sreg];
    if ((in->sub != 0 && in->sub != 4 && in->sub != 6) || (in->sub == 6 && !in->a.reg)) return NULL;
    return quick[prot][8][in->sreg];
}
/* CW with 53 or 64 bits that does not round down, now */
static bool x87_doubles(void)
{
    const uint8_t *const fpu = (const uint8_t *)(uintptr_t)cpu_state.t16.fpu;
    return fpu && fpu[FPU_WIDE + 1] && fpu[FPU_TOP + 1] != 1;
}
static void x87_look(const x86_insn_t *in, bool mode)
{
    mode &= !T.x87_mode;
    if (T.x87 && !mode) return;
    x87_restore();
    state(LS_LDR, A_R0, S_FPU);
    T.r0 = R0_NONE;
    if (!T.x87) {
        arm_dp_imm(E, DP_SUB, 1, A_PC, A_R0, 0);
        leave_if(C_EQ, X_AGAIN, in->ip);
        T.x87 = true;
    }
    if (!mode) return;
    arm_ls_imm(E, LS_LDR, A_R0, A_R0, FPU_WIDE);
    arm_dp_imm(E, DP_AND, 1, A_PC, A_R0, 0xFF00u);
    leave_if(C_EQ, X_AGAIN, in->ip);
    arm_lsr(E, A_R0, A_R0, 24);
    arm_dp_imm(E, DP_SUB, 1, A_PC, A_R0, 1);
    leave_if(C_EQ, X_AGAIN, in->ip);
    T.x87_mode = true;
}
static void x87_call(void (*to)(void))
{
    if (prot) { call_out(to, true); return; }
    arm_mov32(E, A_R3, (uint32_t)(uintptr_t)to);        /* it is in flash */
    arm_e16(E, 0x4780u | A_R3 << 3);                    /* BLX */
    T.lr = LR_NONE;
    T.r0 = R0_NONE;
}
static void x87(const x86_insn_t *in)
{
    if (!T.x87) T.doubles = x87_doubles();
    if (in->sub == FPU_WAIT) { x87_look(in, T.doubles); return; }
    const bool is_mem = in->b.kind == OPD_MEM;
    if (in->sub == 7 && in->sreg == 4 && !is_mem) {     /* FNSTSW AX */
        x87_look(in, false);
        x87_restore();
        state(LS_LDR, A_R0, S_FPU);
        T.r0 = R0_NONE;
        arm_ls_imm(E, LS_LDRH, reg_of[AX], A_R0, FPU_SW);
        arm_ls_imm(E, LS_LDRB, A_R12, A_R0, FPU_TOP);
        arm_bfi(E, reg_of[AX], A_R12, 11, 3);
        wrote(AX, false);
        return;
    }
    bool writes = false;
    if (is_mem) x86_fpu_mem_bytes(in->sub, in->sreg, &writes);
    void (*const to)(void) = x87_function(in), (*const quick)(void) = T.doubles ? x87_quick(in) : NULL;
    if (!to || !memory_ok(in, T.i) || (prot && writes && in->mem_seg == 1)) {
        x87_restore();
        step();
        T.x87_mode = false;
        return;
    }
    x87_look(in, quick != NULL);
    x87_save();
    stub_t *rare = NULL;
    if (is_mem) {
        const ea_t m = locate(in, writes ? S_CHANGE : S_READ, in->size, &rare);
        if (m.index >= 0) arm_dp_reg(E, DP_ADD, 0, A_R0, m.base, m.index, SH_LSL, 0);
        else if (m.disp < 0) arm_subw(E, A_R0, m.base, (uint32_t)-m.disp);
        else if (m.disp) arm_addw(E, A_R0, m.base, (uint32_t)m.disp);
        else mov(A_R0, m.base);
    }
    else if (quick) constant(A_R0, in->a.reg | (in->sub ? QUICK_TO_I : 0) | (in->sub == 6 ? QUICK_POPS : 0));
    else state(LS_LDR, A_R0, S_CPU);
    if (!T.x87_r1) state(LS_LDR, A_R1, S_FPU);
    if (!quick) constant(A_R2, in->sub * 8u + in->sreg + (is_mem ? 0 : 64u + in->a.reg * 256u));
    x87_call(quick ? quick : to);
    T.x87_r1 = quick != NULL;
    if ((in->sub == 1 && in->sreg == 5 && is_mem) || (in->sub == 3 && !is_mem)) T.x87_mode = false;     /* FLDCW, FNINIT */
    rejoin(rare);
}

/* As .Lflags_in, from AH; OF stays */
static void sahf(void)
{
    unsigned kinds, outs;
    const unsigned need = T.need[T.i], behind = chain(&kinds, &outs);
    if (!need) return;
    T.r0 = R0_NONE;
    if (need & F_O) {
        state(LS_LDR, A_R12, S_NZ);
        arm_dp_imm(E, DP_AND, 0, A_R12, A_R12, 0x10000000u);
    } else constant(A_R12, 0);
    arm_lsr(E, A_R0, A_R1, 14);
    arm_bfi(E, A_R12, A_R0, 30, 2);
    arm_lsr(E, A_R0, A_R1, 8);
    arm_bfi(E, A_R12, A_R0, 29, 1);
    if (need & (F_P | F_A)) {
        arm_dp_imm(E, DP_AND, 0, A_R0, A_R1, 0x400u);
        arm_dp_imm(E, DP_EOR, 0, A_R0, A_R0, 0x400u);
        arm_lsl(E, A_R0, A_R0, 6);
        arm_strd(E, A_R0, A_R12, ST, S_RES);
        if (need & F_A) {
            T.lr = LR_NONE;
            arm_dp_imm(E, DP_AND, 0, A_LR, A_R1, 0x1000u);
            arm_lsl(E, A_LR, A_LR, 8);
            arm_strd(E, A_LR, A_R0, ST, S_DST);
        }
    } else if (behind | outs) state(LS_STR, A_R12, S_NZ);
    if (kinds) {                        /* the JCCs behind it take them from the host */
        arm_dp_imm(E, DP_EOR, 0, A_R12, A_R12, 0x20000000u);
        msr(A_R12);
        T.host = HOST_SUB;
    }
}
#endif
