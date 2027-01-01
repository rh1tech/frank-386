/*
 * One x87 instruction for a trace of fast32 (f32j_x87 in fast32_m33.S), when
 * the host's single precision is not enough: a register that is no float, or
 * a precision of more than 24 bits. The trace has the operand, so nothing
 * here faults or looks where the guest's memory is, and the interpreter does
 * not run for it. What they come to is what fpu_exec1() and fpu_exec2() have.
 * code: opcode less D8 | group << 3 | ST(i) << 6 | X87T_MEM, for an operand in
 * memory: lo and hi have what is there; to be stored: lo is where (host).
 */
#define X87T_MEM 0x200u
LENT_CODE void jit32_x87(FPU *fpu, uint32_t code, uint32_t lo, uint32_t hi)
{
	const uint32_t op = code & 7u, group = code >> 3 & 7u, i = code >> 6 & 7u;
	typedef uint32_t __attribute__((may_alias, aligned(1))) word_t;
	union { uint32_t i[2]; float f; double d; } v = { .i = { lo, hi } };
	if (!(code & X87T_MEM)) {
		/* The frequent ones are here: fpu_exec1() is in flash, and FXCH was 320 clocks there. */
		const unsigned int top = fpu->top, k = (top + i) & 7;
		if (op == 0u) { fparith_registers(fpu, (int)group, 0, i); return; }
		if (op == 4u || op == 6u) {
			fparith_registers(fpu, (int)group, i, i);
			if (op == 6u) fppop(fpu);
			return;
		}
		if (op == 1u && !(fpu->wide & (1u << top | 1u << k))) {		/* floats */
			word_t *const f = (word_t *)(void *)fpu->f;
			const uint32_t a = f[top], b = f[k];
			if (group == 1u) {					/* FXCH */
				f[top] = b;
				f[k] = a;
				return;
			}
			if (group == 0u) {					/* FLD */
				fpu->top = (top - 1u) & 7;
				f[fpu->top] = b;
				fpu->wide &= ~(1u << fpu->top);
				return;
			}
			if (group == 4u && i < 2u) {				/* FCHS, FABS */
				f[top] = i ? a & 0x7fffffffu : a ^ 0x80000000u;
				return;
			}
		}
		(void)fpu_exec1(fpu, NULL, (int)op, (int)group, i);
		return;
	}
	if (group >= 2u && (op == 1u || op == 3u || op == 5u)) {	/* FST, FIST: 32, 32, 64 bits */
		word_t *const to = (word_t *)(uintptr_t)lo;
		if (op == 1u) {
			to[0] = fpsingle(fpu);
		} else if (op == 3u) {
			to[0] = (uint32_t)fptoint(fpround(fpget(fpu, 0), rounding(fpu)), 32);
		} else {
			v.d = fpget(fpu, 0);
			to[0] = v.i[0];
			to[1] = v.i[1];
		}
		if (group & 1u) fppop(fpu);
		return;
	}
	if (op == 1u) {							/* FLD, 32 bits */
		fpu->top = (fpu->top - 1) & 7;
		((word_t *)(void *)fpu->f)[fpu->top] = lo;
		fpu->wide &= ~(1u << fpu->top);
		return;
	}
	if (op == 0u) { fparith_float(fpu, (int)group, v.f); return; }
	const double d = op == 4u || op == 5u ? v.d : (double)(int32_t)lo;
	if (op & 1u) fppush(fpu, d);
	else fparith_double(fpu, (int)group, d);
}
