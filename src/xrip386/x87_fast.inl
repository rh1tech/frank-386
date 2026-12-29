/*
 * The x87 for 16-bit code, behind fpu.c: fast16 has one of these functions
 * for an instruction, for its interpreter (.Lm_x87, .Lr_x87, f16_fast_x87_m
 * and f16_fast_x87_r in fast16_m33.S) and for its traces (fast16_x87.inl),
 * where fpu_exec2() would go through the CPU's functions for each part of the
 * operand, all of it from flash. x87_quick.inc is before some of them.
 *
 * at: the operand in the host's memory, plain memory and without translated
 * code near it (or the CPU, for an instruction with registers only), code:
 * its place in x87_table, with the number of a register from bit 8 on. 0:
 * there is no such instruction, or not here, and nothing is done.
 *
 * What Win16 programs compute has 53 or 64 bits (CW), and they keep it in
 * doubles: a register that is no float is in st[], and the coprocessor does
 * the arithmetic without a look whether a float would do. The representation
 * of each value is the one of fpset(), and so is what they come to. What is
 * rare (a value with 80 bits, a denormal float, a precision of 24 bits with
 * doubles, rounding down) goes to the functions of fpu.c.
 *
 * They are there twice (this file includes itself): in the SRAM of fast32's
 * variant for 16-bit protected mode, and in flash for real mode, where that
 * SRAM is the traces'.
 */
#ifndef X87_TEXT

typedef uint32_t __attribute__((may_alias, aligned(1))) x87_u32;	/* (no LDRD or VLDR: guests have doubles anywhere) */
typedef uint16_t __attribute__((may_alias, aligned(1))) x87_u16;
typedef uint32_t __attribute__((may_alias)) x87_bits;
#define X87_F(fpu) ((x87_bits *)(fpu)->f)
#define X87_INLINE static inline __attribute__((always_inline))
#define X87_RARE static __attribute__((noinline, long_call, section(".hfa.x87_rare")))

X87_RARE uint32_t x87_exec(void *cpu, FPU *fpu, uint32_t code)
{
	const uint32_t op = code >> 3 & 7, group = code & 7, i = code >> 8;
	switch (op) {			/* what is not here has an exception or the CPU's flags */
	case 1: if ((group == 4 && (i & 2)) || (group == 5 && i == 7)) return 0; break;
	case 2: if (group != 5 || i != 1) return 0; break;
	case 3: if (group != 4 || i > 5) return 0; break;
	case 5: if (group > 5) return 0; break;
	case 7: if (group > 3 && (group != 4 || i)) return 0; break;
	default: break;
	}
	return fpu_exec1(fpu, cpu, (int)op, (int)group, i);
}
X87_RARE uint32_t x87_odd_float(FPU *fpu, uint32_t code, uint32_t b)
{
	const union union32 u = { .i = b };
	fparith_float(fpu, code & 7, u.f);
	return 1;
}
X87_RARE uint32_t x87_odd_double(FPU *fpu, uint32_t code, double b)
{
	fparith_double(fpu, code & 7, b);
	return 1;
}
X87_RARE uint32_t x87_odd_set(FPU *fpu, unsigned int k, double val)
{
	fpset(fpu, (int)k - fpu->top, val);
	return 1;
}
X87_RARE double x87_odd_get(FPU *fpu) { return fpget(fpu, 0); }
X87_RARE uint32_t x87_odd_single(FPU *fpu) { return fpsingle(fpu); }
X87_RARE int64_t x87_odd_integer(FPU *fpu, int bits) { return fptoint(fpround(fpget(fpu, 0), rounding(fpu)), bits); }
X87_RARE double x87_odd_int64(uint32_t lo, uint32_t hi) { return (double)(int64_t)((uint64_t)hi << 32 | lo); }

X87_INLINE float x87_float(uint32_t bits) { const union union32 u = { .i = bits }; return u.f; }
X87_INLINE uint32_t x87_high(double val) { const union union64 u = { .f = val }; return (uint32_t)(u.i >> 32); }
/* A denormal float: the coprocessor takes it for 0 */
X87_INLINE bool x87_tiny(uint32_t bits) { return (bits << 1) - 1u < 0xffffffu; }

#if defined(PICO_RP2350) && PICO_RP2350 && defined(__ARM_ARCH_8M_MAIN__) && !defined(__ARM_PCS_VFP)
/* dmul() with fewer registers */
X87_INLINE double x87_mul(double a, double b)
{
	uint32_t t, u, v;
	__asm__ volatile("mcrr p4, #1, %Q[a], %R[a], c0\n\tmcrr p4, #1, %Q[b], %R[b], c1\n\t"
			 "mrrc p4, #0, %Q[a], %R[a], c4\n\t"
			 "mrrc p4, #0, %Q[b], %R[b], c5\n\t"
			 "umull %[t], %[u], %Q[a], %Q[b]\n\t"
			 "movs %[v], #0\n\t"
			 "umlal %[u], %[v], %Q[a], %R[b]\n\t"
			 "umlal %[u], %[v], %R[a], %Q[b]\n\t"
			 "mcrr p4, #2, %[t], %[u], c0\n\t"
			 "movs %[t], #0\n\t"
			 "umlal %[v], %[t], %R[a], %R[b]\n\t"
			 "mcrr p4, #3, %[v], %[t], c0\n\t"
			 "cdp p4, #8, c0, c0, c0, #1\n\t"
			 "mrrc p4, #5, %Q[a], %R[a], c0"
			 : [a] "+&r"(a), [b] "+&r"(b), [t] "=&r"(t), [u] "=&r"(u), [v] "=&r"(v) : : "cc");
	return a;
}
/* dcp_double2float_m of the SDK: to the nearest */
X87_INLINE uint32_t x87_nearest_float(double a)
{
	uint32_t c;
	__asm__ volatile("mcrr p4, #1, %Q1, %R1, c0\n\t"		/* WXUP */
			 "cdp p4, #8, c0, c0, c2, #1\n\t"		/* NRDF */
			 "mrc p4, #0, %0, c0, c2, #5" : "=r"(c) : "r"(a));	/* RDFG */
	return c;
}
/* dcp_double2int_m: towards 0 */
X87_INLINE int32_t x87_chop(double a)
{
	int32_t c;
	__asm__ volatile("mcrr p4, #8, %Q1, %R1, c0\n\t"		/* WXDC */
			 "cdp p4, #0, c0, c0, c1, #0\n\t"
			 "cdp p4, #1, c0, c0, c1, #0\n\t"
			 "cdp p4, #8, c0, c0, c0, #2\n\t"		/* NTDC */
			 "mrc p4, #0, %0, c0, c3, #0" : "=r"(c) : "r"(a));	/* RDIC */
	return c;
}
double x87p_ddiv(double a, double b);	/* dcp_double.S: with x87p_table */
#else
X87_INLINE double x87_mul(double a, double b) { return a * b; }
X87_INLINE uint32_t x87_nearest_float(double a) { const union union32 u = { .f = (float)a }; return u.i; }
X87_INLINE int32_t x87_chop(double a) { return (int32_t)a; }
#define x87p_ddiv(a, b) ((a) / (b))
#endif

/* One register is empty now, or two */
X87_INLINE void x87_popped(FPU *fpu, unsigned int n)
{
	const unsigned int k = fpu->top;
	fpu->wide &= ~(n == 2 ? (0x101u << k | 0x101u << k >> 7) & 0xffu : 1u << k);
	fpu->top = (k + n) & 7;
#ifdef FPU_POPPED
	X87_F(fpu)[k] = FPU_POPPED;
	if (n == 2)
		X87_F(fpu)[(k + 1) & 7] = FPU_POPPED;
#endif
}
/* fpset(), for the register k */
X87_INLINE uint32_t x87_set(FPU *fpu, unsigned int k, double val)
{
	const union union64 u = { .f = val };
	const uint32_t lo = (uint32_t)u.i, hi = (uint32_t)(u.i >> 32), bit = 1u << k;
	if (!(lo << 3)) {
		if ((hi >> 20 & 0x7ff) - 897u >= 254u && (lo | hi << 1))
			return x87_odd_set(fpu, k, val);
		/* (the exponent's highest bit says on which side of 1 it is, and the lower ones are the same) */
		X87_F(fpu)[k] = (hi & 0xc0000000u) | ((hi << 3 | lo >> 29) & 0x3fffffffu);
		fpu->wide &= ~bit;
		return 1;
	}
	fpu->st[k] = val;
	fpu->wide |= bit;
	fpu->rawtagw |= bit;
	return 1;
}
X87_INLINE uint32_t x87_set_float(FPU *fpu, unsigned int k, uint32_t bits)
{
	X87_F(fpu)[k] = bits;
	fpu->wide &= ~(1u << k);
	return 1;
}
X87_INLINE unsigned int x87_push(FPU *fpu) { return fpu->top = (fpu->top - 1) & 7; }
X87_INLINE unsigned int x87_wide(const FPU *fpu, unsigned int k) { return fpu->wide >> k & 1; }
/* What the register k has, as a double. False: it is a denormal float, or only there with 80 bits */
X87_INLINE bool x87_get(const FPU *fpu, unsigned int k, double *val)
{
	if (!x87_wide(fpu, k)) {
		const uint32_t bits = X87_F(fpu)[k];
		*val = dfloat(x87_float(bits));
		return !x87_tiny(bits);
	}
	*val = fpu->st[k];
	return (fpu->rawtagw | fpu->rawtagr) >> k & 1;
}
#define X87_FN static __attribute__((noinline, section(X87_TEXT))) uint32_t

/* In SRAM for 16-bit protected mode ... */
#define X87(name) x87p_##name
#define X87_TEXT ".fast32s.text.x87"
#define X87_DATA ".fast32s.data.x87"
#define X87_DIV x87p_ddiv
#include "x87_fast.inl"
#undef X87
#undef X87_TEXT
#undef X87_DATA
#undef X87_DIV
/* ... and in flash for real mode */
#define X87(name) x87r_##name
#define X87_TEXT ".hfa.x87_text"
#define X87_DATA ".hfa.x87_data"
#define X87_DIV fpu_ddiv
#include "x87_fast.inl"
#undef X87
#undef X87_TEXT
#undef X87_DATA
#undef X87_DIV

#else /* ---- X87_TEXT ---- */

/* a op b, which is not FCOM */
X87_INLINE double X87(op)(unsigned int group, double a, double b)
{
	switch (group) {
	case 0: return dadd(a, b);
	case 1: return x87_mul(a, b);
	case 4: return dsub(a, b);
	case 5: return dsub(b, a);
	case 6: return X87_DIV(a, b);
	default: return X87_DIV(b, a);
	}
}
/* More than 24 bits, and x - x is +0? */
X87_INLINE bool X87(doubles)(const FPU *fpu) { return fpu->precise && fpu->rounding != 1; }

/* ST0 op a float */
X87_FN X87(arith32)(const void *at, FPU *fpu, uint32_t code)
{
	const uint32_t b = *(const x87_u32 *)at, group = code & 7;
	const unsigned int k = fpu->top;
	if (X87(doubles)(fpu)) {
		double a;
		if (x87_get(fpu, k, &a) && !x87_tiny(b))
			return x87_set(fpu, k, X87(op)(group, a, dfloat(x87_float(b))));
	} else if (!x87_wide(fpu, k)) {
		float c;
		if (host_arith(fpu, group, fpu->f[k], x87_float(b), &c)) {
			fpu->f[k] = c;
			return 1;
		}
	}
	return x87_odd_float(fpu, code, b);
}
/* or a double */
X87_FN X87(arith64)(const void *at, FPU *fpu, uint32_t code)
{
	const union union64 b = { .i = (uint64_t)((const x87_u32 *)at)[1] << 32 | ((const x87_u32 *)at)[0] };
	const unsigned int k = fpu->top;
	double a;
	if (X87(doubles)(fpu) && x87_get(fpu, k, &a))
		return x87_set(fpu, k, X87(op)(code & 7, a, b.f));
	return x87_odd_double(fpu, code, b.f);
}
/* or an integer: DA, DE */
X87_FN X87(arithi)(const void *at, FPU *fpu, uint32_t code)
{
	const double b = dint(code & 32 ? (int16_t)*(const x87_u16 *)at : (int32_t)*(const x87_u32 *)at);
	const unsigned int k = fpu->top;
	double a;
	if (X87(doubles)(fpu) && x87_get(fpu, k, &a))
		return x87_set(fpu, k, X87(op)(code & 7, a, b));
	return x87_odd_double(fpu, code, b);
}
/* ST0 = ST0 op ST(i), ST(i) = ST0 op ST(i), and that with a pop: D8, DC, DE */
X87_FN X87(arith)(void *cpu, FPU *fpu, uint32_t code)
{
	const unsigned int k = fpu->top, i = (k + (code >> 8)) & 7, group = code & 7, d = code & 32 ? i : k;
	if (X87(doubles)(fpu)) {
		double a, b;
		if (!x87_get(fpu, k, &a) || !x87_get(fpu, i, &b))
			return x87_exec(cpu, fpu, code);
		x87_set(fpu, d, X87(op)(group, a, b));
	} else {
		float c;
		if ((fpu->wide >> k | fpu->wide >> i) & 1 || !host_arith(fpu, group, fpu->f[k], fpu->f[i], &c))
			return x87_exec(cpu, fpu, code);
		fpu->f[d] = c;
	}
	if (code & 16)
		x87_popped(fpu, 1);
	return 1;
}

/* FCOM and what is like it: the bits of the status word, and pops */
X87_INLINE uint32_t X87(compares)(FPU *fpu, uint32_t bits, unsigned int pops)
{
	fpu->sw = (fpu->sw & ~(C0 | C2 | C3)) | bits;
	if (pops)
		x87_popped(fpu, pops);
	return 1;
}
X87_FN X87(com32)(const void *at, FPU *fpu, uint32_t code)
{
	const uint32_t b = *(const x87_u32 *)at;
	const unsigned int k = fpu->top;
	double a;
	if (!x87_wide(fpu, k))
		return X87(compares)(fpu, compared_floats(fpu->f[k], x87_float(b)), code & 1);
	if (x87_tiny(b) || !x87_get(fpu, k, &a))
		return x87_odd_float(fpu, code, b);
	return X87(compares)(fpu, compared(a, dfloat(x87_float(b))), code & 1);
}
X87_FN X87(com64)(const void *at, FPU *fpu, uint32_t code)
{
	const union union64 b = { .i = (uint64_t)((const x87_u32 *)at)[1] << 32 | ((const x87_u32 *)at)[0] };
	double a;
	if (!x87_get(fpu, fpu->top, &a))
		return x87_odd_double(fpu, code, b.f);
	return X87(compares)(fpu, compared(a, b.f), code & 1);
}
X87_FN X87(comi)(const void *at, FPU *fpu, uint32_t code)
{
	const double b = dint(code & 32 ? (int16_t)*(const x87_u16 *)at : (int32_t)*(const x87_u32 *)at);
	double a;
	if (!x87_get(fpu, fpu->top, &a))
		return x87_odd_double(fpu, code, b);
	return X87(compares)(fpu, compared(a, b), code & 1);
}
/* D8, DC: FCOM, FCOMP; DD: FUCOM, FUCOMP; DA E9: FUCOMPP; DE: FCOMP, FCOMPP */
X87_FN X87(com)(void *cpu, FPU *fpu, uint32_t code)
{
	const unsigned int k = fpu->top, i = (k + (code >> 8)) & 7, op = code >> 3 & 7;
	const unsigned int pops = op == 2 ? 2 : op == 6 ? (code & 1) + 1 : code & 1;
	uint32_t bits;
	if (op == 2 && code >> 8 != 1)
		return 0;
	if (!((fpu->wide >> k | fpu->wide >> i) & 1)) {
		bits = compared_floats(fpu->f[k], fpu->f[i]);
	} else {
		double a, b;
		if (!x87_get(fpu, k, &a) || !x87_get(fpu, i, &b))
			return x87_exec(cpu, fpu, code);
		bits = compared(a, b);
	}
	return X87(compares)(fpu, bits, pops);
}

X87_FN X87(fld32)(const void *at, FPU *fpu, uint32_t code)
{
	(void)code;
	return x87_set_float(fpu, x87_push(fpu), *(const x87_u32 *)at);
}
X87_FN X87(fld64)(const void *at, FPU *fpu, uint32_t code)
{
	const union union64 b = { .i = (uint64_t)((const x87_u32 *)at)[1] << 32 | ((const x87_u32 *)at)[0] };
	(void)code;
	return x87_set(fpu, x87_push(fpu), b.f);
}
X87_INLINE uint32_t X87(integer)(FPU *fpu, int32_t v)
{
	const unsigned int k = x87_push(fpu);
	if ((uint32_t)v + 0x1000000u <= 0x2000000u) {
		const union union32 u = { .f = (float)v };
		return x87_set_float(fpu, k, u.i);
	}
	return x87_set(fpu, k, dint(v));
}
X87_FN X87(fild32)(const void *at, FPU *fpu, uint32_t code)
{
	(void)code;
	return X87(integer)(fpu, (int32_t)*(const x87_u32 *)at);
}
X87_FN X87(fild16)(const void *at, FPU *fpu, uint32_t code)
{
	const union union32 u = { .f = (float)(int16_t)*(const x87_u16 *)at };
	(void)code;
	return x87_set_float(fpu, x87_push(fpu), u.i);
}
X87_FN X87(fild64)(const void *at, FPU *fpu, uint32_t code)
{
	const uint32_t lo = ((const x87_u32 *)at)[0], hi = ((const x87_u32 *)at)[1];
	(void)code;
	if (hi == (uint32_t)((int32_t)lo >> 31))
		return X87(integer)(fpu, (int32_t)lo);
	const double val = x87_odd_int64(lo, hi);
	return x87_set(fpu, x87_push(fpu), val);
}

X87_INLINE uint32_t X87(pops)(FPU *fpu, uint32_t code)
{
	if (code & 1)
		x87_popped(fpu, 1);
	return 1;
}
X87_FN X87(fst32)(void *at, FPU *fpu, uint32_t code)
{
	const unsigned int k = fpu->top;
	uint32_t bits;
	double a;
	if (!x87_wide(fpu, k))
		bits = X87_F(fpu)[k];
	else if (!fpu->rounding && x87_get(fpu, k, &a) && (x87_high(a) >> 20 & 0x7ff) - 897u < 253u)
		bits = x87_nearest_float(a);
	else
		bits = x87_odd_single(fpu);
	*(x87_u32 *)at = bits;
	return X87(pops)(fpu, code);
}
X87_FN X87(fst64)(void *at, FPU *fpu, uint32_t code)
{
	union union64 u;
	if (!x87_get(fpu, fpu->top, &u.f))
		u.f = x87_odd_get(fpu);
	((x87_u32 *)at)[0] = (uint32_t)u.i;
	((x87_u32 *)at)[1] = (uint32_t)(u.i >> 32);
	return X87(pops)(fpu, code);
}
/* ST0 as an integer of so many bits, or more of it: FIST */
X87_INLINE bool X87(rounded)(FPU *fpu, unsigned int bits, int32_t *res)
{
	const unsigned int k = fpu->top;
	double a;
	if (!x87_wide(fpu, k)) {
		if ((int32_t)(X87_F(fpu)[k] >> 23 & 0xff) - 127 >= (int32_t)bits - 1)
			return false;
#if defined(__ARM_FP)
		float v = fpu->f[k];
		__asm__ volatile("vmsr fpscr, %2\n\tvcvtr.s32.f32 %1, %1\n\tvmsr fpscr, %3\n\tvmov %0, %1"
				 : "=r"(*res), "+t"(v) : "r"(fpu->mode), "r"(0) : "cc");
		return true;
#else
		return false;
#endif
	}
	if (!x87_get(fpu, k, &a) || (int32_t)(x87_high(a) >> 20 & 0x7ff) - 1023 >= (bits == 16 ? 15 : 30))
		return false;
	if (!fpu->rounding) {			/* 1.5 * 2^52: the ones are its lowest bit then */
		const union union64 u = { .f = dadd(a, 6755399441055744.0) };
		*res = (int32_t)u.i;
	} else if (fpu->rounding == 3) {
		*res = x87_chop(a);
	} else {
		return false;
	}
	return true;
}
X87_FN X87(fist16)(void *at, FPU *fpu, uint32_t code)
{
	int32_t v;
	if (!X87(rounded)(fpu, 16, &v))
		v = (int32_t)x87_odd_integer(fpu, 16);
	*(x87_u16 *)at = (uint16_t)v;
	return X87(pops)(fpu, code);
}
X87_FN X87(fist32)(void *at, FPU *fpu, uint32_t code)
{
	int32_t v;
	if (!X87(rounded)(fpu, 32, &v))
		v = (int32_t)x87_odd_integer(fpu, 32);
	*(x87_u32 *)at = (uint32_t)v;
	return X87(pops)(fpu, code);
}
X87_FN X87(fist64)(void *at, FPU *fpu, uint32_t code)		/* (with a pop) */
{
	int32_t v;
	int64_t w;
	if (X87(rounded)(fpu, 32, &v))
		w = v;
	else
		w = x87_odd_integer(fpu, 64);
	((x87_u32 *)at)[0] = (uint32_t)w;
	((x87_u32 *)at)[1] = (uint32_t)(w >> 32);
	return X87(pops)(fpu, code);
}

X87_FN X87(fldcw)(const void *at, FPU *fpu, uint32_t code)
{
	(void)code;
	setcw(fpu, *(const x87_u16 *)at);
	return 1;
}
X87_FN X87(fnstcw)(void *at, FPU *fpu, uint32_t code)
{
	(void)code;
	*(x87_u16 *)at = fpu->cw;
	return 1;
}
X87_FN X87(fnstsw)(void *at, FPU *fpu, uint32_t code)
{
	(void)code;
	*(x87_u16 *)at = (uint16_t)((fpu->sw & 0xc7ff) | fpu->top << 11);
	return 1;
}
X87_FN X87(fnstsw_ax)(CPU *cpu, FPU *fpu, uint32_t code)
{
	if (code >> 8)
		return 0;
	cpu->gprx[AX_REG_IDX].r16 = (uint16_t)((fpu->sw & 0xc7ff) | fpu->top << 11);
	return 1;
}

/* The register to = from: false if that is only there with 80 bits, or was. */
X87_INLINE bool X87(copy)(FPU *fpu, unsigned int to, unsigned int from)
{
	const uint32_t f = X87_F(fpu)[from], bit = 1u << to;
	if (!x87_wide(fpu, from)) {
		x87_set_float(fpu, to, f);
		return true;
	}
	if (!(fpu->rawtagw >> from & 1))
		return false;
	fpu->st[to] = fpu->st[from];
	fpu->wide |= bit;
	fpu->rawtagw |= bit;
	return true;
}
X87_FN X87(fld)(void *cpu, FPU *fpu, uint32_t code)
{
	const unsigned int k = (fpu->top - 1) & 7, i = (fpu->top + (code >> 8)) & 7;
	if (!X87(copy)(fpu, k, i))
		return x87_exec(cpu, fpu, code);
	fpu->top = k;
	return 1;
}
X87_FN X87(fst)(void *cpu, FPU *fpu, uint32_t code)		/* DD: FST, FSTP; D9 and DF: FSTP */
{
	const unsigned int k = fpu->top, i = (k + (code >> 8)) & 7;
	if (i != k && !X87(copy)(fpu, i, k))
		return x87_exec(cpu, fpu, code);
	if ((code & 63) != 5 * 8 + 2)
		x87_popped(fpu, 1);
	return 1;
}
X87_FN X87(fxch)(void *cpu, FPU *fpu, uint32_t code)
{
	const unsigned int k = fpu->top, i = (k + (code >> 8)) & 7;
	const uint32_t both = 1u << k | 1u << i, wide = fpu->wide & both;
	if (wide & ~fpu->rawtagw)
		return x87_exec(cpu, fpu, code);
	const uint32_t f = X87_F(fpu)[k];
	X87_F(fpu)[k] = X87_F(fpu)[i];
	X87_F(fpu)[i] = f;
	if (wide) {
		const double d = fpu->st[k];
		fpu->st[k] = fpu->st[i];
		fpu->st[i] = d;
		fpu->rawtagw |= both;		/* (it is right where wide says so) */
		if (wide != both)
			fpu->wide ^= both;
	}
	return 1;
}
/* D9 E0: FCHS, FABS, FTST */
X87_FN X87(sign)(void *cpu, FPU *fpu, uint32_t code)
{
	const unsigned int k = fpu->top, i = code >> 8;
	uint32_t *const st = (uint32_t *)((x87_bits *)&fpu->st[k] + 1);
	x87_bits *const at = x87_wide(fpu, k) ? (x87_bits *)st : &X87_F(fpu)[k];
	if (x87_wide(fpu, k) & ~(fpu->rawtagw >> k) || i > 1)
		return x87_exec(cpu, fpu, code);
	*at = i ? *at & 0x7fffffffu : *at ^ 0x80000000u;
	return 1;
}
/* D9 E8: FLD1, FLDZ, and pi and the logarithms */
X87_FN X87(constant)(void *cpu, FPU *fpu, uint32_t code)
{
	const unsigned int i = code >> 8;
	if (i && i != 6)
		return x87_exec(cpu, fpu, code);
	return x87_set_float(fpu, x87_push(fpu), i ? 0 : 0x3f800000u);
}

/* op * 8 + group, and those with registers only from 64 on */
#define X87_ARITH(at, f, com) \
	[at] = X87(f), [at + 1] = X87(f), [at + 2] = X87(com), [at + 3] = X87(com), \
	[at + 4] = X87(f), [at + 5] = X87(f), [at + 6] = X87(f), [at + 7] = X87(f)
typedef uint32_t (*const X87(fn_t))();
__attribute__((used, section(X87_DATA))) X87(fn_t) X87(table)[128] = {
	X87_ARITH(0, arith32, com32),
	[8] = X87(fld32), [10] = X87(fst32), [11] = X87(fst32), [13] = X87(fldcw), [15] = X87(fnstcw),
	X87_ARITH(16, arithi, comi),
	[24] = X87(fild32), [26] = X87(fist32), [27] = X87(fist32),
	X87_ARITH(32, arith64, com64),
	[40] = X87(fld64), [42] = X87(fst64), [43] = X87(fst64), [47] = X87(fnstsw),
	X87_ARITH(48, arithi, comi),
	[56] = X87(fild16), [58] = X87(fist16), [59] = X87(fist16), [61] = X87(fild64), [63] = X87(fist64),

	X87_ARITH(64, arith, com),
	[72] = X87(fld), X87(fxch), x87_exec, X87(fst), X87(sign), X87(constant), x87_exec, x87_exec,
	[85] = X87(com),
	[92] = x87_exec,
	X87_ARITH(96, arith, com),
	[104] = x87_exec, X87(fxch), X87(fst), X87(fst), X87(com), X87(com),
	X87_ARITH(112, arith, com),
	[120] = x87_exec, X87(fxch), X87(fst), X87(fst), X87(fnstsw_ax),
};
#undef X87_ARITH
#endif
