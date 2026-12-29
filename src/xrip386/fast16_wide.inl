/*
 * fast16_jit.c: instructions with 32-bit operands (66h) in the traces.
 *
 * The host's registers have the low halves of the guest's (anything above),
 * as for all others; the upper halves are where the interpreters have them,
 * in the CPU's registers. So an operand is loaded from there, with the low
 * half put in, and a result goes to both. lr has the address of the CPU's
 * registers while such instructions follow each other (T.lr).
 *
 * Flags are as f16_wide in fast16_m33.S leaves them: NZCV of all 32 bits, and
 * the low halves for P and A. What reads them at an exit has them in memory.
 */
#define S_CPU 216
#define S_SRC 108
enum { V_WIDE = V_SELECTOR + 1, V_WIDE_IMM };   /* value_t: register reg; stub_t.wide */

static void cpu_registers(void)
{
    if (T.lr != LR_CPU) state(LS_LDR, A_LR, S_CPU);
    T.lr = LR_CPU;
}
/* All of g into d. busy: lr is not to be touched (it may have an address) */
static void get32(int d, unsigned g, bool busy)
{
    int c = A_LR;
    if (!busy || T.lr == LR_CPU) cpu_registers();
    else { state(LS_LDR, d, S_CPU); c = d; }
    if (g == SP) {                      /* (not busy) */
        low16(SP, d);
        ls(LS_STRH, d, c, 4 * SP);
        ls(LS_LDR, d, c, 4 * SP);
        return;
    }
    ls(LS_LDR, d, c, 4 * (int)g);
    arm_bfi(E, d, reg_of[g], 0, 16);
}
/* The host's flags stay. */
static void put32(unsigned g, int h)
{
    cpu_registers();
    ls(LS_STR, h, A_LR, 4 * (int)g);
    mov(reg_of[g], h);
    wrote(g, true);
}
/* The low half of h for P and A; t may be h */
static void half32(unsigned offset, int h, int t)
{
    arm_lsl(E, t, h, 16);
    state(LS_STR, t, offset);
}
/* The host's flags are those of the result p: what of them goes into memory.
 * r12 is lost; the host's flags stay. */
static void keep32(int p, bool sub, unsigned bits, unsigned need)
{
    if (need & (F_P | F_A)) half32(S_RES, p, A_R12);
    mrs(A_R12);
    if (sub) arm_dp_imm(E, DP_EOR, 0, A_R12, A_R12, 0x20000000u);
    if (bits) arm_dp_imm(E, DP_ORR, 0, A_R12, A_R12, bits);
    state(LS_STR, A_R12, S_NZ);
}
static bool is_sp(const x86_opd_t *o) { return o->kind == OPD_REG && o->reg == SP; }

static void alu32(const x86_insn_t *in)
{
    const unsigned op = in->sub, a = in->a.reg, b = in->b.reg;
    const bool memory = in->a.kind == OPD_MEM, neg = op == ALU_NEG, writes = op != ALU_CMP && op != ALU_TEST;
    const bool carry = op == ALU_ADC || op == ALU_SBB, logic = op == ALU_OR || op == ALU_AND || op == ALU_XOR || op == ALU_TEST;
    const bool sub = op == ALU_SUB || op == ALU_SBB || op == ALU_CMP || neg;
    const bool is_imm = !neg && in->b.kind == OPD_IMM, is_reg = !neg && in->b.kind == OPD_REG, same = !memory && is_reg && a == b;
    unsigned kinds, outs, keep = chain(&kinds, &outs);
    keep |= outs;
    if (kinds & K_BE && !sub && !logic) keep |= F_C | F_Z;      /* (no such condition) */
    const bool flags = keep || kinds;
    if (writes && (is_sp(&in->a) || (memory && is_sp(&in->b)))) { step(); return; }
    if (same && op == ALU_XOR && !flags) {
        cpu_registers();
        constant(reg_of[a], 0);
        ls(LS_STR, reg_of[a], A_LR, 4 * (int)a);
        wrote(a, false);
        T.zero8 |= (uint8_t)BIT(a);
        return;
    }

    /* the operands: p, q */
    stub_t *rare = NULL;
    ea_t m = AT(0);
    int p = A_R0, q = A_R12;
    if (memory && writes) {
        m = locate(in, S_CHANGE, 32, &rare);
        if (is_reg) get32(A_R12, b, true);
        p = other(m);
        if (carry) carry_in(op == ALU_SBB, p);
        access(LS_LDR, p, m);
    } else {
        if (memory || in->b.kind == OPD_MEM) load(in, 32, A_R12);
        if (!writes && !flags) return;
        T.r0 = R0_NONE;
        if (carry) carry_in(op == ALU_SBB, A_R0);
        if (memory) { p = A_R12; q = A_R0; }
        if (is_reg && !(same && logic)) get32(q, b, false);
        if (!memory) get32(p, a, false);
    }
    if (!logic && keep & F_A) {
        if (memory && writes) { half32(neg ? S_SRC : S_DST, p, p); access(LS_LDR, p, m); }
        else { half32(neg ? S_SRC : S_DST, p, A_LR); T.lr = LR_NONE; }
        if (neg) { arm_mov32(E, A_R12, 0); state(LS_STR, A_R12, S_DST); }
    }

    static const uint8_t host[10] = { DP_ADD, DP_ORR, DP_ADC, DP_SBC, DP_AND, DP_SUB, DP_EOR, DP_SUB, DP_AND, DP_RSB };
    const int s = flags && !logic, d = writes || logic || keep & (F_P | F_A) ? p : A_PC;
    const uint32_t imm = neg ? 0u : in->b.imm;
    if (same && logic && op != ALU_XOR) {}
    else if (is_imm && op == ALU_AND && arm_thumb_imm(imm) < 0 && arm_thumb_imm(~imm) >= 0) arm_dp_imm(E, DP_BIC, 0, p, p, ~imm);
    else if ((is_imm || neg) && arm_dp_imm(E, host[op], s, d, p, imm)) {}
    else {
        if (is_imm) arm_mov32(E, q, imm);
        arm_dp_reg(E, host[op], s, d, p, same && logic ? p : q, SH_LSL, 0);
    }
    if (logic && keep) arm_dp_imm(E, DP_ADD, 1, p, p, 0);
    else if (logic && kinds) arm_dp_imm(E, DP_SUB, 1, A_PC, p, 0);
    if (!logic && !neg && keep & F_A) {
        if (is_imm) arm_mov32(E, q, imm << 16);
        if (is_imm) state(LS_STR, q, S_SRC); else half32(S_SRC, q, q);
    }
    if (memory && writes) access(LS_STR, p, m);
    else if (writes && !(same && logic && op != ALU_XOR)) put32(a, p);
    if (keep) keep32(p, sub, logic ? 2u : 0u, keep);
    if (kinds) T.host = sub || (logic && !keep) ? HOST_SUB : HOST_ADD;
    if (rare) T.r0 = R0_NONE;
    rejoin(rare);
}

static void step32(const x86_insn_t *in)        /* INC, DEC */
{
    const bool memory = in->a.kind == OPD_MEM, dec = in->sub;
    const unsigned old_c = T.need[T.i] & F_C;
    unsigned kinds, outs, keep = chain(&kinds, &outs);
    keep = (keep | outs) & ~F_C;
    const bool from_memory = kinds & (K_B | K_BE);      /* (C is there) */
    if (from_memory) keep |= F_Z | F_S | F_O;
    if (is_sp(&in->a)) { step(); return; }
    stub_t *rare = NULL;
    ea_t m = AT(0);
    int p = A_R0;
    if (memory) {
        m = locate(in, S_CHANGE, 32, &rare);
        p = other(m);
        access(LS_LDR, p, m);
    } else {
        T.r0 = R0_NONE;
        get32(p, in->a.reg, false);
    }
    if (keep & F_A) {
        half32(S_DST, p, A_R12);
        arm_mov32(E, A_R12, 0x10000u);
        state(LS_STR, A_R12, S_SRC);
    }
    arm_dp_imm(E, dec ? DP_SUB : DP_ADD, keep || kinds, p, p, 1);
    if (memory) access(LS_STR, p, m); else put32(in->a.reg, p);
    if (keep) {
        if (keep & (F_P | F_A)) half32(S_RES, p, A_R12);
        mrs(A_R12);
        if (old_c) {
            state(LS_LDR, p, S_NZ);
            arm_ubfx(E, p, p, 29, 1);
            arm_bfi(E, A_R12, p, 29, 1);
        }
        state(LS_STR, A_R12, S_NZ);
    }
    if (kinds && !from_memory) T.host = HOST_ADD;
    if (rare) T.r0 = R0_NONE;
    rejoin(rare);
}

/* SHLD, SHRD by n (1 to 31) */
static void double_shift32(const x86_insn_t *in, int n, unsigned keep)
{
    const bool memory = in->a.kind == OPD_MEM, left = in->sub == SHIFT_SHLD;
    const int by = left ? SH_LSL : SH_LSR, back = left ? SH_LSR : SH_LSL;
    if (memory) {
        if (keep || in->sreg == SP) { step(); return; }
        stub_t *rare;
        const ea_t m = locate(in, S_CHANGE, 32, &rare);
        get32(A_R12, in->sreg, true);
        const int p = other(m);
        access(LS_LDR, p, m);
        arm_shift_imm(E, by, p, p, n);
        arm_dp_reg(E, DP_ORR, 0, p, p, A_R12, back, 32 - n);
        access(LS_STR, p, m);
        if (rare) T.r0 = R0_NONE;
        rejoin(rare);
        return;
    }
    T.r0 = R0_NONE;
    get32(A_R12, in->sreg, false);
    get32(A_R0, in->a.reg, false);
    if (!keep) {
        arm_shift_imm(E, by, A_R0, A_R0, n);
        arm_dp_reg(E, DP_ORR, 0, A_R0, A_R0, A_R12, back, 32 - n);
        put32(in->a.reg, A_R0);
        return;
    }
    T.lr = LR_NONE;
    arm_dp_reg(E, DP_ORR, 1, A_LR, A_PC, A_R0, by, n);          /* C */
    arm_dp_reg(E, DP_ORR, 0, A_LR, A_LR, A_R12, back, 32 - n);
    arm_dp_reg(E, DP_EOR, 0, A_R12, A_R0, A_LR, SH_LSL, 0);     /* bit 31: V */
    arm_dp_reg(E, DP_ORR, 1, A_LR, A_PC, A_LR, SH_LSL, 0);      /* N, Z */
    mrs(A_R0);
    arm_lsr(E, A_R12, A_R12, 31);
    arm_bfi(E, A_R0, A_R12, 28, 1);
    arm_dp_imm(E, DP_ORR, 0, A_R0, A_R0, 2);
    state(LS_STR, A_R0, S_NZ);
    if (keep & (F_P | F_A)) half32(S_RES, A_LR, A_R0);
    arm_mov(E, A_R0, A_LR);
    put32(in->a.reg, A_R0);
}

static void shift32(const x86_insn_t *in)
{
    const unsigned sub = in->sub == 6 ? 4 : in->sub, mine = sub < 4u ? F_C | F_O : F_ALL;
    const bool imm = in->b.kind == OPD_IMM, memory = in->a.kind == OPD_MEM, ring = sub < 2u;
    const int n = (int)(in->b.imm & 31u);
    unsigned kinds, outs, keep = chain(&kinds, &outs);
    keep = (keep | outs) & mine;
    if (is_sp(&in->a) || sub == 2 || sub == 3 || (!imm && (keep || kinds)) || (imm && !n && memory)) { step(); return; }
    if (imm && !n) return;
    if (sub == SHIFT_SHLD || sub == SHIFT_SHRD) { double_shift32(in, n, kinds ? keep | F_ALL : keep); return; }
    const bool in_host = !ring && !(kinds & ~(K_B | K_Z | K_S));
    if (kinds && !in_host) keep |= mine;
    stub_t *rare = NULL;
    ea_t m = AT(0);
    int p = A_R0;
    if (memory) {
        m = locate(in, S_CHANGE, 32, &rare);
        p = other(m);
        access(LS_LDR, p, m);
    } else {
        T.r0 = R0_NONE;
        get32(p, in->a.reg, false);
    }
    static const uint8_t host[8] = { SH_ROR, SH_ROR, 0, 0, SH_LSL, SH_LSR, 0, SH_ASR };
    if (!imm) {
        arm_dp_imm(E, DP_AND, 0, A_R12, reg_of[CX], 31);
        if (!sub) arm_dp_imm(E, DP_RSB, 0, A_R12, A_R12, 32);
        arm_shift_reg(E, host[sub], p, p, A_R12);
    } else if (ring || (!keep && !kinds)) arm_shift_imm(E, host[sub], p, p, sub ? n : 32 - n);
    else if (sub == 4 && keep & F_O) {                          /* V = C ^ N */
        if (n > 1) arm_shift_imm(E, SH_LSL, p, p, n - 1);
        arm_dp_reg(E, DP_ADD, 1, p, p, p, SH_LSL, 0);
    } else arm_dp_reg(E, DP_ORR, 1, p, A_PC, p, host[sub], n);
    if (memory) access(LS_STR, p, m); else put32(in->a.reg, p);
    if (keep && ring) {                 /* C: the bit that went around, V if it differs from its neighbour; the others stay */
        arm_dp_reg(E, DP_EOR, 0, A_R12, p, p, SH_LSL, sub ? 1 : 31);
        if (sub) arm_lsr(E, p, p, 31);
        arm_lsr(E, A_R12, A_R12, 31);
        arm_bfi(E, A_R12, p, 1, 1);
        state(LS_LDR, p, S_NZ);
        arm_bfi(E, p, A_R12, 28, 2);
        state(LS_STR, p, S_NZ);
    } else if (keep) {
        if (keep & (F_P | F_A)) half32(S_RES, p, A_R12);
        mrs(A_R12);
        arm_dp_imm(E, DP_ORR, 0, A_R12, A_R12, 2);
        if (sub == 5 && n == 1) {       /* V of a SHR by one: from the result */
            arm_lsr(E, p, p, 30);
            arm_bfi(E, A_R12, p, 28, 1);
        } else if (sub != 4) arm_dp_imm(E, DP_BIC, 0, A_R12, A_R12, 1u << 28);
        state(LS_STR, A_R12, S_NZ);
    }
    if (kinds && in_host) T.host = HOST_ADD;
    if (rare) T.r0 = R0_NONE;
    rejoin(rare);
}

/* [S|U]MULL lo, hi, n, m */
static void mull(bool is_signed, int lo, int hi, int n, int m) { arm_e32(E, (uint16_t)((is_signed ? 0xFB80u : 0xFBA0u) | n), (uint16_t)(lo << 12 | hi << 8 | m)); }
static void mul_div32(const x86_insn_t *in)
{
    const unsigned sub = in->sub;
    const bool is_mem = in->b.kind == OPD_MEM, to_reg = sub == MULDIV_IMUL2 || sub == MULDIV_IMUL3;
    const bool flags = T.need[T.i] & (F_C | F_O);
    if (to_reg && in->a.reg == SP) { step(); return; }
    if (is_mem) load(in, 32, A_R12);
    T.r0 = R0_NONE;
    if (!is_mem) get32(A_R12, in->b.reg, false);
    if (sub == 6 || sub == 7) {         /* 64 bits by 32: only what is 32 by 32; and exceptions are the interpreter's */
        get32(A_R0, DX, false);
        if (sub == 6) arm_dp_imm(E, DP_SUB, 1, A_PC, A_R0, 0);
        else {
            T.lr = LR_NONE;
            ls(LS_LDR, A_LR, A_LR, 4 * AX);     /* (its sign) */
            arm_dp_reg(E, DP_SUB, 1, A_PC, A_R0, A_LR, SH_ASR, 31);
        }
        leave_if(C_NE, X_AGAIN, in->ip);
        arm_dp_imm(E, DP_SUB, 1, A_PC, A_R12, 0);
        leave_if(C_EQ, X_AGAIN, in->ip);
        if (sub == 7) {
            arm_dp_imm(E, DP_ADD, 1, A_PC, A_R12, 1);
            leave_if(C_EQ, X_AGAIN, in->ip);
        }
        get32(A_R0, AX, false);
        if (sub == 6) arm_udiv(E, reg_of[AX], A_R0, A_R12); else arm_sdiv(E, reg_of[AX], A_R0, A_R12);
        arm_mls(E, reg_of[DX], reg_of[AX], A_R12, A_R0);
        put32(AX, reg_of[AX]);
        put32(DX, reg_of[DX]);
        return;
    }
    if (sub == MULDIV_IMUL3) arm_mov32(E, A_R0, in->a.imm);
    else get32(A_R0, to_reg ? in->a.reg : AX, false);
    if (to_reg && !flags) arm_mul(E, A_R0, A_R12, A_R0);
    else mull(sub != 4, A_R0, A_R12, A_R12, A_R0);
    put32(to_reg ? in->a.reg : AX, A_R0);
    if (!to_reg) put32(DX, A_R12);
    if (!flags) return;
    if (sub == 4) arm_dp_imm(E, DP_SUB, 1, A_R12, A_R12, 0);
    else arm_dp_reg(E, DP_SUB, 1, A_R12, A_R12, A_R0, SH_ASR, 31);
    arm_e16(E, 0xBF18);         /* IT NE */
    arm_e32(E, 0xF04F, 0x0C03); /* MOVNE r12, #3 */
    state(LS_LDR, A_R0, S_NZ);
    arm_bfi(E, A_R0, A_R12, 28, 2);
    state(LS_STR, A_R0, S_NZ);
}

static void move32(const x86_insn_t *in)
{
    const unsigned a = in->a.reg, b = in->b.reg;
    if (is_sp(&in->a) || (in->a.kind == OPD_MEM && is_sp(&in->b))) { step(); return; }
    if (in->a.kind == OPD_MEM) {
        stub_t *s;
        const ea_t m = locate(in, S_STORE, 32, &s);
        const int t = m.base == A_R12 ? A_R0 : A_R12;
        if (t == A_R0) T.r0 = R0_NONE;
        if (in->b.kind == OPD_IMM) arm_mov32(E, t, in->b.imm); else get32(t, b, true);
        access(LS_STR, t, m);
        if (s && s->kind == S_MARKED) s->kind = S_CHANGE;
        else if (s) {
            s->value = (value_t){ in->b.kind == OPD_IMM ? V_WIDE_IMM : V_WIDE, (uint8_t)b, 0 };
            s->wide = in->b.imm;
        }
        rejoin(s);
        return;
    }
    if (in->b.kind == OPD_REG && b != SP) {
        if (a == b) return;
        cpu_registers();
        ls(LS_LDRH, A_R12, A_LR, 4 * (int)b + 2);
        ls(LS_STRH, A_R12, A_LR, 4 * (int)a + 2);
        x86_insn_t low = *in;
        low.size = 16;
        move(&low);
        return;
    }
    if (in->b.kind == OPD_MEM) load(in, 32, A_R12);
    else if (in->b.kind == OPD_IMM) arm_mov32(E, A_R12, in->b.imm);
    else get32(A_R12, SP, false);
    put32(a, A_R12);
    if (in->b.kind == OPD_IMM && in->b.imm < 0x10000u) {
        T.high &= (uint8_t)~BIT(a);
        if (in->b.imm < 256u) T.zero8 |= (uint8_t)BIT(a);
    }
}

static void string32(const x86_insn_t *in)      /* DF is 0 */
{
    x86_insn_t m = *in;
    m.mem_direct = 0;
    m.disp = 0;
    m.mem_rm = 4;                               /* [SI] */
    stub_t *s;
    if (in->sub == STR_LODS) {
        load(&m, 32, A_R12);
        put32(AX, A_R12);
        advance(SI, 32);
        return;
    }
    m.mem_seg = 0;
    m.mem_rm = 5;                               /* ES:[DI] */
    clean(DI);
    if (in->sub == STR_STOS) {
        s = es_base(S_STORE, &m, 32);
        if (s) { s->value = (value_t){ V_WIDE, AX, 0 }; s->advance = BIT(DI); }
        get32(A_R12, AX, false);
    } else {
        s = es_base(S_CHANGE, &m, 32);
        clean(SI);
        access(LS_LDR, A_R12, AT_INDEX(in->mem_seg ? DATA : A_R0, reg_of[SI]));
        advance(SI, 32);
    }
    access(LS_STR, A_R12, AT_INDEX(A_R0, reg_of[DI]));
    advance(DI, 32);
    rejoin(s);
}

/* Can a trace have it, but for the interpreter at times? */
static bool wide_ok(const x86_insn_t *in)
{
    if (is_sp(&in->a) && in->op != XO_PUSH && !(in->op == XO_ALU && (in->sub == ALU_CMP || in->sub == ALU_TEST))) return false;
    if (in->a.kind == OPD_MEM && is_sp(&in->b)) return false;
    switch (in->op) {
    case XO_ALU: case XO_MOV: case XO_INCDEC: case XO_LEA: case XO_PUSH: case XO_MULDIV: return true;
    case XO_XCHG: return in->a.kind == OPD_REG && in->b.kind == OPD_REG && in->b.reg != SP;
    case XO_POP: return in->a.kind == OPD_REG;
    case XO_SHIFT: return in->sub != 2 && in->sub != 3 && !(in->a.kind == OPD_MEM && in->sub >= SHIFT_SHLD && in->sreg == SP);
    case XO_STR: return !in->rep && in->sub != STR_CMPS && in->sub != STR_SCAS && (in->sub != STR_MOVS || !in->mem_seg || in->mem_seg == 3);
    case XO_MISC: return in->sub == MISC_MOVZX || in->sub == MISC_MOVSX || in->sub == MISC_CBW || in->sub == MISC_CWD || in->sub == MISC_NOT;
    default: return false;
    }
}
static void wide_insn(const x86_insn_t *in)
{
    if (!wide_ok(in)) { step(); return; }
    const unsigned a = in->a.reg;
    switch (in->op) {
    case XO_ALU: alu32(in); break;
    case XO_MOV: move32(in); break;
    case XO_INCDEC: step32(in); break;
    case XO_SHIFT: shift32(in); break;
    case XO_MULDIV: mul_div32(in); break;
    case XO_STR: string32(in); break;
    case XO_LEA:
        offset_sum(A_R12, in);
        if (!in->mem_direct) arm_uxth(E, A_R12, A_R12);
        put32(a, A_R12);
        T.high &= (uint8_t)~BIT(a);
        break;
    case XO_XCHG: {
        if (a == in->b.reg) break;
        T.r0 = R0_NONE;
        cpu_registers();
        const int32_t x = 4 * (int32_t)a + 2, y = 4 * (int32_t)in->b.reg + 2;
        ls(LS_LDRH, A_R0, A_LR, x);
        ls(LS_LDRH, A_R12, A_LR, y);
        ls(LS_STRH, A_R0, A_LR, y);
        ls(LS_STRH, A_R12, A_LR, x);
        x86_insn_t low = *in;
        low.size = 16;
        exchange(&low);
        break;
    }
    case XO_PUSH:
        if (in->b.kind == OPD_MEM) load(in, 32, A_R12);
        else if (in->b.kind == OPD_IMM) arm_mov32(E, A_R12, in->b.imm);
        else get32(A_R12, in->b.reg, false);
        push32(A_R12);
        break;
    case XO_POP:
        pop32(A_R12);
        put32(a, A_R12);
        break;
    default:                            /* XO_MISC */
        switch (in->sub) {
        case MISC_CBW:                  /* CWDE */
            sext(A_R12, A_R1, 16);
            put32(AX, A_R12);
            break;
        case MISC_CWD:                  /* CDQ */
            cpu_registers();
            ls(LS_LDR, A_R12, A_LR, 4 * AX);
            arm_shift_imm(E, SH_ASR, A_R12, A_R12, 31);
            put32(DX, A_R12);
            break;
        case MISC_NOT:
            if (in->a.kind == OPD_MEM) {
                stub_t *rare;
                const ea_t m = locate(in, S_CHANGE, 32, &rare);
                access(LS_LDR, A_R12, m);
                arm_dp_reg(E, DP_ORN, 0, A_R12, A_PC, A_R12, SH_LSL, 0);
                access(LS_STR, A_R12, m);
                if (rare) T.r0 = R0_NONE;
                rejoin(rare);
                break;
            }
            get32(A_R12, a, false);
            arm_dp_reg(E, DP_ORN, 0, A_R12, A_PC, A_R12, SH_LSL, 0);
            put32(a, A_R12);
            break;
        default: {                      /* MOVZX, MOVSX */
            int h = A_R12;
            if (in->b.kind == OPD_MEM) load(in, in->size, A_R12);
            else h = in->size == 8 ? zext8(in->b.reg, A_R12) : in->sub == MISC_MOVSX ? low16(in->b.reg, A_R12) : zext16(in->b.reg, A_R12);
            if (in->sub == MISC_MOVSX) { sext(A_R12, h, in->size); h = A_R12; }
            put32(a, h);
            if (in->sub == MISC_MOVSX) break;
            T.high &= (uint8_t)~BIT(a);
            if (in->size == 8) T.zero8 |= (uint8_t)BIT(a);
            break;
        }
        }
    }
}
/* A write of 32 bits by ES in two, where S_ESH is 0; r0 = the offset. The
 * first may leave the trace: then the interpreter has all of it. */
static void wide_stub(const stub_t *s, const x86_insn_t *m, void (*write16)(void))
{
    const bool imm = s->value.kind == V_WIDE_IMM;
    offset_sum(A_R0, m);
#if defined(JIT16_EXACT) || defined(JIT16_FRAMES)       /* tools/fast16_test: also over the end of the segment */
    arm_uxth(E, A_R0, A_R0);
    arm_addw(E, A_R12, A_R0, 3);
    arm_dp_imm(E, DP_AND, 1, A_PC, A_R12, 0x10000u);
    const uint32_t whole = arm_branch_slot(E);
    const uint32_t cs = T.cs;
    sync_cs(state_of(s->i));
    arm_movw(E, A_R0, rec.in[s->i].ip);
    call_out(f16j_step, true);
    site_behind(s->i);
    sync_cs(cs);
    const uint32_t done = arm_branch_slot(E);
    arm_patch_branch(E, whole, E->pos, C_EQ);
#endif
    if (imm) arm_movw(E, A_R12, s->wide & 0xFFFFu); else mov(A_R12, reg_of[s->value.reg]);
    call_out(write16, true);
    site(s->i, rec.in[s->i].ip, T.n - s->i);
    offset_sum(A_R0, m);
    add_to(A_R0, A_R0, 2);
    if (imm) arm_movw(E, A_R12, s->wide >> 16);
    else {
        state(LS_LDR, A_R12, S_CPU);
        ls(LS_LDRH, A_R12, A_R12, 4 * s->value.reg + 2);
    }
    if (s->advance) arm_dp_imm(E, DP_ADD, 1, reg_of[DI], reg_of[DI], 4);
    call_out(write16, true);
    site_behind(s->i);
#if defined(JIT16_EXACT) || defined(JIT16_FRAMES)
    arm_patch_branch(E, done, E->pos, C_AL);
#endif
}
