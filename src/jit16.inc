/*
 * frank-386 — a JIT for 16-bit real mode (included by i386.c, after cpu_exec1).
 *
 * Blocks of straight-line real-mode code, from a loop head (cpu_exec1's loop
 * enters here when IP moved backwards or more than 15 bytes), compiled once
 * one has been entered JIT_THRESH times. A block is Thumb-2 that calls one
 * helper per guest instruction, its operands decoded at compile time:
 *
 *	mov r0, r4 ; movw/movt r1, desc ; movw/movt r2, aux ; bl helper
 *	cbnz r0, next ; movw r1, #ip ; movs r0, #k ; b exit    (bail)
 *
 * so the fetch from guest memory, the prefix loop, the decode and the
 * dispatch are gone; what an instruction does is the interpreter's own
 * macros (AOP_helper and the rest), so its flags are the interpreter's.
 *
 * A helper returns 0 when it would need the slow path (a TLB miss, a store
 * into a page holding compiled code): nothing has changed, the block returns
 * how many instructions it has done and the interpreter runs that one. A
 * branch, CALL or RET ends a block; its helper sets next_ip.
 *
 * Self-modifying code: a page whose code is compiled is marked (jit_pages);
 * it gets no write tag in the TLB, so a guest store to it takes translate's
 * slow path, which flushes the cache (translate_laddr). The JIT's own stores
 * bail for a marked page (jit_wr_ok). DMA, the IDE and INT 13h disks and the
 * H: redirector write guest memory without the CPU: they call
 * jit_note_write(), and a hit flushes before the next block runs.
 *
 * Only real mode (CR0.PE 0): blocks are flushed when protected mode is seen.
 */

#define JIT_CACHE_BYTES (24 * 1024)
#define JIT_TAB_N       512u
#ifndef JIT_THRESH
#define JIT_THRESH      8u
#endif
#define JIT_MAX_INSNS   32u
#define JIT_NO_CODE     0xFFFFu
#define JIT_PAGES       (8u * 1024 * 1024 / 4096)

struct jit_ent {
	uint32_t key;           /* the block's CS base >> 4 << 16 | IP (its code has IPs in it) */
	uint16_t count;         /* entries until compiled */
	uint16_t off;           /* halfword offset + 1 into jit_code; 0 none; JIT_NO_CODE: can't */
};

static uint16_t jit_code[JIT_CACHE_BYTES / 2] __attribute__((aligned(4)));
static uint32_t jit_used;               /* halfwords */
static struct jit_ent jit_tab[JIT_TAB_N];
uint32_t jit_pages[JIT_PAGES / 32];
volatile uint8_t jit_dirty;
uint32_t jit_stat_runs, jit_stat_insns, jit_stat_blocks, jit_stat_flushes, jit_stat_bails;

static inline bool jit_page_marked(uword page)
{
	return page < JIT_PAGES && (jit_pages[page >> 5] >> (page & 31) & 1);
}

static void jit_flush(void)
{
	/* a block that had code is compiled again at its next entry: a full
	 * cache would otherwise send every hot block back to the interpreter
	 * for JIT_THRESH entries */
	for (unsigned i = 0; i < JIT_TAB_N; i++) {
		struct jit_ent *e = &jit_tab[i];
		e->count = e->off && e->off != JIT_NO_CODE ? JIT_THRESH - 1 : 0;
		e->off = 0;
	}
	memset(jit_pages, 0, sizeof jit_pages);
	jit_used = 0;
	jit_dirty = 0;
	jit_stat_flushes++;
}

/* (guest_mem.h, disk.c, netredirect.c: memory written without the CPU) */
void jit_note_write(uint32_t addr, uint32_t len)
{
	if (!len)
		return;
	for (uint32_t p = addr >> 12; p <= (addr + len - 1) >> 12; p++)
		if (jit_page_marked(p)) {
			jit_dirty = 1;
			return;
		}
}

/* ---- operands ---- */

/* desc: [2:0] rm, [5:3] reg, [7:6] mod, [10:8] segment (7: the default),
 * [31:16] displacement (sign-extended disp8, or disp16) */
#define D_RM(d)  ((d) & 7)
#define D_REG(d) (((d) >> 3) & 7)
#define D_MOD(d) (((d) >> 6) & 3)
#define D_SEG(d) (((d) >> 8) & 7)
#define D_DISP(d) ((d) >> 16)

static inline __attribute__((always_inline)) uword jit_ea16(CPUI386 *cpu, uint32_t d, int *seg)
{
	int rm = D_RM(d), mod = D_MOD(d);
	uword a;
	if (rm == 6 && mod == 0)
		a = D_DISP(d);
	else {
		switch (rm) {
		case 0: a = REGi(3) + REGi(6); break;
		case 1: a = REGi(3) + REGi(7); break;
		case 2: a = REGi(5) + REGi(6); break;
		case 3: a = REGi(5) + REGi(7); break;
		case 4: a = REGi(6); break;
		case 5: a = REGi(7); break;
		case 6: a = REGi(5); break;
		default: a = REGi(3); break;
		}
		a += D_DISP(d);
	}
	a &= 0xffff;
	int s = D_SEG(d);
	if (s == 7)
		s = (rm == 2 || rm == 3 || (mod != 0 && rm == 6)) ? SEG_SS : SEG_DS;
	*seg = s;
	return a;
}

/* may this store go ahead (not into compiled code)? */
static inline __attribute__((always_inline)) bool jit_wr_ok(CPUI386 *cpu, int seg, uword addr, int size)
{
	uword lin = cpu->seg[seg].base + addr;
	return !jit_page_marked(lin >> 12) && !jit_page_marked((lin + size - 1) >> 12);
}

/* the TLB missed: the full translation, but never a store into compiled code */
static bool __not_in_flash_func(jit_mem_slow)(CPUI386 *cpu, OptAddr *res, int rwm, int seg, uword addr, int size)
{
	if ((rwm & 2) && !jit_wr_ok(cpu, seg, addr, size))
		return false;
	return translate(cpu, res, rwm, seg, addr, size, cpu->cpl);
}

/* seg:addr for SIZE bytes into m; false = bail. The TLB's hit inline: a page
 * holding compiled code never has a write tag, so a write hit needs no other
 * check (jit_compile clears it, tlb_tag_identity doesn't set it). */
#define JIT_AT(m, RWM, sg, addr, SIZE) ({ \
	uword _lin = cpu->seg[sg].base + (addr); \
	struct tlb_entry *_e = &cpu->tlb.tab[(_lin >> 12) % tlb_size]; \
	bool _ok = true; \
	if (likely((((RWM) & 2) ? _e->wtag : _e->rtag) == (_lin >> 12) && \
		   (_lin & 0xfff) <= 0x1000u - (SIZE) && cpu->seg[sg].limit)) { \
		(m)->res = ADDR_OK1; \
		(m)->addr1 = _e->xaddr ^ _lin; \
	} else \
		_ok = jit_mem_slow(cpu, (m), RWM, sg, addr, SIZE); \
	_ok; })

/* an E operand that is memory: false = bail */
#define JIT_MEM(BITS, RWM) \
	int seg; \
	uword addr = jit_ea16(cpu, d, &seg); \
	OptAddr meml; \
	if (!JIT_AT(&meml, RWM, seg, addr, BITS / 8)) \
		return 0;

/* E as a local: v loaded from the register or memory (rwm 3 when st),
 * operated on by cpu_exec1's macros through lvb/svb, lvw/svw, stored back
 * by JIT_E_PUT */
#define JIT_E_GET(b8, st) \
	int rm = D_RM(d); \
	bool mem = D_MOD(d) != 3; \
	OptAddr meml; \
	uint32_t v; \
	if (mem) { \
		int seg; \
		uword addr = jit_ea16(cpu, d, &seg); \
		if (!JIT_AT(&meml, (st) ? 3 : 1, seg, addr, (b8) ? 1 : 2)) \
			return 0; \
		v = (b8) ? laddr8(&meml) : laddr16(&meml); \
	} else \
		v = (b8) ? lreg8(rm) : lreg16(rm);
#define JIT_E_PUT(b8) do { \
	if (mem) { if (b8) saddr8(&meml, v); else saddr16(&meml, v); } \
	else { if (b8) sreg8(rm, v); else sreg16(rm, v); } \
} while (0)
#define lvb(a) ((u8)v)
#define svb(a, x) (v = (u8)(x))
#define lvw(a) ((u16)v)
#define svw(a, x) (v = (u16)(x))

#define JH static int __not_in_flash_func

/* x OP y, the 8 ALU operations of 00..3F and group 1 by index (8: TEST),
 * on 8- or 16-bit values; the lazy flags as cpu_exec1's AOP/LOP/ACOP
 * helpers set them. The result (sign-extended). */
static inline __attribute__((always_inline)) uint32_t jit_alu_core(CPUI386 *cpu, int op, uint32_t x, uint32_t y, bool b8)
{
	int32_t a = b8 ? (s8)x : (s16)x, c = b8 ? (s8)y : (s16)y, r;
	switch (op) {
	case 1: r = a | c; cpu->cc.op = CC_OR; goto logic;
	case 4: case 8: r = a & c; cpu->cc.op = CC_AND; goto logic;
	case 6: r = a ^ c; cpu->cc.op = CC_XOR; goto logic;
	case 0: r = a + c; cpu->cc.op = CC_ADD; break;
	case 2: { int cf = get_CF(cpu); r = a + c + cf; cpu->cc.op = cf ? CC_ADC : CC_ADD; break; }
	case 3: { int cf = get_CF(cpu); r = a - c - cf; cpu->cc.op = cf ? CC_SBB : CC_SUB; break; }
	default: r = a - c; cpu->cc.op = CC_SUB; break;
	}
	r = b8 ? (s8)r : (s16)r;
	cpu->cc.src1 = a;
	cpu->cc.src2 = c;
	cpu->cc.dst = r;
	cpu->cc.mask = CF | PF | AF | ZF | SF | OF;
	return r;
logic:
	cpu->cc.dst = r;
	cpu->cc.mask = CF | PF | ZF | SF | OF;
	return r;
}

/* ALU and TEST, every form: aux [3:0] the operation (8 TEST), bit 4 8-bit,
 * bit 5 into G (Gb,Eb / Gv,Ev), bit 6 the source is the immediate aux >> 16
 * (the accumulator forms: desc mod 3, rm 0) */
JH(jh_alu)(CPUI386 *cpu, uint32_t d, uint32_t aux)
{
	int op = aux & 15, rm = D_RM(d), reg = D_REG(d);
	bool b8 = aux & 16, tog = aux & 32;
	uint32_t y = (aux & 64) ? aux >> 16 : (b8 ? lreg8(reg) : lreg16(reg));
	if (D_MOD(d) == 3) {
		uint32_t x = b8 ? lreg8(rm) : lreg16(rm);
		if (tog) { uint32_t t = x; x = y; y = t; }
		uint32_t r = jit_alu_core(cpu, op, x, y, b8);
		if (op >= 7)
			return 1;
		int dr = tog ? reg : rm;
		if (b8) sreg8(dr, r); else sreg16(dr, r);
		return 1;
	}
	int seg;
	uword addr = jit_ea16(cpu, d, &seg);
	OptAddr meml;
	bool st = !tog && op < 7;
	if (!JIT_AT(&meml, st ? 3 : 1, seg, addr, b8 ? 1 : 2))
		return 0;
	uint32_t x = b8 ? laddr8(&meml) : laddr16(&meml);
	if (tog) {
		uint32_t r = jit_alu_core(cpu, op, y, x, b8);
		if (op < 7) { if (b8) sreg8(reg, r); else sreg16(reg, r); }
		return 1;
	}
	uint32_t r = jit_alu_core(cpu, op, x, y, b8);
	if (st) { if (b8) saddr8(&meml, r); else saddr16(&meml, r); }
	return 1;
}

/* MOV: aux 0 Eb,Gb  1 Ev,Gv  2 Gb,Eb  3 Gv,Ev  4 Eb,Ib  5 Ev,Iw (imm in aux >> 16) */
JH(jh_mov)(CPUI386 *cpu, uint32_t d, uint32_t aux)
{
	int rm = D_RM(d), reg = D_REG(d), k = aux & 7;
	uword imm = aux >> 16;
	if (D_MOD(d) == 3) {
		switch (k) {
		case 0: sreg8(rm, lreg8(reg)); break;
		case 1: sreg16(rm, lreg16(reg)); break;
		case 2: sreg8(reg, lreg8(rm)); break;
		case 3: sreg16(reg, lreg16(rm)); break;
		case 4: sreg8(rm, imm); break;
		default: sreg16(rm, imm); break;
		}
		return 1;
	}
	bool b8 = !(k & 1), load = k == 2 || k == 3;
	int seg;
	uword addr = jit_ea16(cpu, d, &seg);
	OptAddr meml;
	if (!JIT_AT(&meml, load ? 1 : 2, seg, addr, b8 ? 1 : 2))
		return 0;
	if (load) {
		if (b8) sreg8(reg, laddr8(&meml)); else sreg16(reg, laddr16(&meml));
		return 1;
	}
	uint32_t v = k >= 4 ? imm : b8 ? lreg8(reg) : lreg16(reg);
	if (b8) saddr8(&meml, v); else saddr16(&meml, v);
	return 1;
}

/* INC/DEC r16 (aux = reg | dec << 3), and FE/FF /0 /1 (desc; aux bit 4: 8-bit) */
JH(jh_incdec)(CPUI386 *cpu, uint32_t d, uint32_t aux)
{
	bool dec = aux & 8, b8 = aux & 16;
	if (aux & 32) {                         /* 40..4F: the register in aux */
		int r = aux & 7;
		if (dec) { DECw(r, lreg16, sreg16) } else { INCw(r, lreg16, sreg16) }
		return 1;
	}
	JIT_E_GET(b8, 1)
	if (b8) { if (dec) { DECb(0, lvb, svb) } else { INCb(0, lvb, svb) } }
	else { if (dec) { DECw(0, lvw, svw) } else { INCw(0, lvw, svw) } }
	JIT_E_PUT(b8);
	return 1;
}

/* the stack, 16-bit (real mode: SS's B bit is clear) */
static inline __attribute__((always_inline)) int jit_push16(CPUI386 *cpu, u16 v)
{
	uword sp = (lreg16(4) - 2) & 0xffff;
	OptAddr m;
	if (!JIT_AT(&m, 2, SEG_SS, sp, 2))
		return 0;
	saddr16(&m, v);
	sreg16(4, sp);
	return 1;
}

/* PUSH r16 (aux = reg), PUSH imm (aux = imm | 1 << 16) */
JH(jh_push)(CPUI386 *cpu, uint32_t d, uint32_t aux)
{
	(void)d;
	return jit_push16(cpu, (aux >> 16) ? (u16)aux : lreg16(aux & 7));
}

JH(jh_pop)(CPUI386 *cpu, uint32_t d, uint32_t aux)
{
	(void)d;
	uword sp = lreg16(4);
	OptAddr m;
	if (!JIT_AT(&m, 1, SEG_SS, sp, 2))
		return 0;
	u16 v = laddr16(&m);
	sreg16(4, (sp + 2) & 0xffff);
	sreg16(aux & 7, v);         /* (POP SP: the popped value, as cpu_exec1) */
	return 1;
}

JH(jh_lea)(CPUI386 *cpu, uint32_t d, uint32_t aux)
{
	(void)aux;
	int seg;
	sreg16(D_REG(d), jit_ea16(cpu, d, &seg));
	return 1;
}

/* XCHG Eb,Gb / Ev,Gv (aux 8-bit), XCHG AX,r16 (aux = reg | 1 << 8) */
JH(jh_xchg)(CPUI386 *cpu, uint32_t d, uint32_t aux)
{
	if (aux & 0x100) {
		int r = aux & 7;
		u16 t = lreg16(0);
		sreg16(0, lreg16(r));
		sreg16(r, t);
		return 1;
	}
	int rm = D_RM(d), reg = D_REG(d);
	if (D_MOD(d) == 3) {
		if (aux & 1) { u8 t = lreg8(rm); sreg8(rm, lreg8(reg)); sreg8(reg, t); }
		else { u16 t = lreg16(rm); sreg16(rm, lreg16(reg)); sreg16(reg, t); }
		return 1;
	}
	if (aux & 1) { JIT_MEM(8, 3) u8 t = laddr8(&meml); saddr8(&meml, lreg8(reg)); sreg8(reg, t); }
	else { JIT_MEM(16, 3) u16 t = laddr16(&meml); saddr16(&meml, lreg16(reg)); sreg16(reg, t); }
	return 1;
}

/* shifts, group 2: desc (reg = the operation), aux = count source:
 * 0 one, 1 CL, 2 imm (in aux >> 8); bit 4: 8-bit */
JH(jh_shift)(CPUI386 *cpu, uint32_t d, uint32_t aux)
{
	int op = D_REG(d);
	uword n = (aux & 3) == 0 ? 1 : (aux & 3) == 1 ? lreg8(1) : (aux >> 8) & 0xff;
	bool b8 = aux & 16;
	JIT_E_GET(b8, 1)
#define JIT_SH(BW, la, sa) \
	switch (op) { \
	case 0: { ROL ## BW(0, n, la, sa, limm, 0) break; } \
	case 1: { ROR ## BW(0, n, la, sa, limm, 0) break; } \
	case 2: { RCL ## BW(0, n, la, sa, limm, 0) break; } \
	case 3: { RCR ## BW(0, n, la, sa, limm, 0) break; } \
	case 5: { SHR ## BW(0, n, la, sa, limm, 0) break; } \
	case 7: { SAR ## BW(0, n, la, sa, limm, 0) break; } \
	default: { SHL ## BW(0, n, la, sa, limm, 0) break; } \
	}
	if (b8) { JIT_SH(b, lvb, svb) } else { JIT_SH(w, lvw, svw) }
#undef JIT_SH
	JIT_E_PUT(b8);
	return 1;
}

/* group 3 /2 NOT, /3 NEG, /4 MUL, /5 IMUL (DIV can fault: not compiled); aux 8-bit */
JH(jh_grp3)(CPUI386 *cpu, uint32_t d, uint32_t aux)
{
	int op = D_REG(d);
	bool b8 = aux;
	JIT_E_GET(b8, op <= 3)
#define JIT_G3(BW, la, sa) \
	switch (op) { \
	case 2: { NOT ## BW(0, la, sa) break; } \
	case 3: { NEG ## BW(0, la, sa) break; } \
	case 4: { MUL ## BW(0, la, sa) break; } \
	default: { IMUL ## BW(0, la, sa) break; } \
	}
	if (b8) { JIT_G3(b, lvb, svb) } else { JIT_G3(w, lvw, svw) }
#undef JIT_G3
	if (op <= 3)
		JIT_E_PUT(b8);
	return 1;
}

/* the one-byte flag and conversion instructions: aux = the opcode */
JH(jh_misc)(CPUI386 *cpu, uint32_t d, uint32_t aux)
{
	(void)d;
	switch (aux) {
	case 0x98: sreg16(0, sext8(lreg8(0))); break;                    /* CBW */
	case 0x99: sreg16(2, sext16(lreg16(0)) >> 16); break;            /* CWD */
	case 0xf8: cpu->flags &= ~CF; cpu->cc.mask &= ~CF; break;        /* CLC */
	case 0xf9: cpu->flags |= CF; cpu->cc.mask &= ~CF; break;         /* STC */
	case 0xf5: { int cf = get_CF(cpu); SET_BIT(cpu->flags, !cf, CF); cpu->cc.mask &= ~CF; break; }  /* CMC */
	case 0xfc: cpu->flags &= ~DF; break;                             /* CLD */
	case 0xfd: cpu->flags |= DF; break;                              /* STD */
	default: break;                                                  /* NOP */
	}
	return 1;
}

/* the block enders: they set next_ip (aux low half: the IP after the instruction) */

/* Jcc: desc = the condition, aux = next | rel << 16 */
JH(jh_jcc)(CPUI386 *cpu, uint32_t d, uint32_t aux)
{
	int b1 = d;
	COND()
	cpu->next_ip = cond ? (uword)((aux + (aux >> 16)) & 0xffff) : (aux & 0xffff);
	return 1;
}

/* JMP rel: aux = next | rel << 16 */
JH(jh_jmp)(CPUI386 *cpu, uint32_t d, uint32_t aux)
{
	(void)d;
	cpu->next_ip = (aux + (aux >> 16)) & 0xffff;
	return 1;
}

JH(jh_call)(CPUI386 *cpu, uint32_t d, uint32_t aux)
{
	(void)d;
	if (!jit_push16(cpu, aux & 0xffff))
		return 0;
	cpu->next_ip = (aux + (aux >> 16)) & 0xffff;
	return 1;
}

/* RET, RET imm16 (aux = imm) */
JH(jh_ret)(CPUI386 *cpu, uint32_t d, uint32_t aux)
{
	(void)d;
	uword sp = lreg16(4);
	OptAddr m;
	if (!JIT_AT(&m, 1, SEG_SS, sp, 2))
		return 0;
	cpu->next_ip = laddr16(&m);
	sreg16(4, (sp + 2 + aux) & 0xffff);
	return 1;
}

/* LOOPNE LOOPE LOOP JCXZ (desc = the opcode), aux = next | rel << 16 */
JH(jh_loop)(CPUI386 *cpu, uint32_t d, uint32_t aux)
{
	uword next = aux & 0xffff, to = (aux + (aux >> 16)) & 0xffff;
	if (d == 0xe3) {
		cpu->next_ip = lreg16(1) == 0 ? to : next;
		return 1;
	}
	sreg16(1, lreg16(1) - 1);
	bool take = lreg16(1) != 0;
	if (d == 0xe1) take = take && get_ZF(cpu);
	else if (d == 0xe0) take = take && !get_ZF(cpu);
	cpu->next_ip = take ? to : next;
	return 1;
}

/* ---- Thumb-2 ---- */

static uint32_t jit_pos;                /* halfword index being written */
static bool jit_full;

static inline void jit_h(uint16_t h)
{
	if (jit_pos < JIT_CACHE_BYTES / 2)
		jit_code[jit_pos++] = h;
	else
		jit_full = true;
}

static void jit_movw(int rd, uint32_t v, bool top)
{
	uint16_t imm = top ? v >> 16 : v & 0xffff;
	jit_h((top ? 0xF2C0 : 0xF240) | ((imm >> 1) & 0x400) | (imm >> 12));
	jit_h(((imm << 4) & 0x7000) | (rd << 8) | (imm & 0xff));
}

static void jit_imm(int rd, uint32_t v)
{
	jit_movw(rd, v, false);
	if (v >> 16)
		jit_movw(rd, v, true);
}

/* BL (link) or B.W to a halfword index or an address */
static bool jit_branch(uintptr_t from, uintptr_t to, bool link)
{
	int32_t off = (int32_t)(to - (from + 4));
	if (off < -(1 << 24) || off >= (1 << 24))
		return false;
	uint32_t s = (off >> 24) & 1, i1 = (off >> 23) & 1, i2 = (off >> 22) & 1;
	uint32_t j1 = (!i1) ^ s, j2 = (!i2) ^ s;
	jit_h(0xF000 | (s << 10) | ((off >> 12) & 0x3ff));
	jit_h((link ? 0xD000 : 0x9000) | (j1 << 13) | (j2 << 11) | ((off >> 1) & 0x7ff));
	return true;
}

static inline uintptr_t jit_addr(uint32_t pos) { return (uintptr_t)&jit_code[pos]; }

/* ---- the compiler ---- */

typedef int (*jit_helper)(CPUI386 *, uint32_t, uint32_t);
typedef uint32_t (*jit_block)(CPUI386 *);

static uint32_t jit_exits[JIT_MAX_INSNS + 1];   /* b.w exit sites to patch */
static int jit_nexits;

/* a helper's call and its bail (k: instructions before it; ip: its own IP) */
static bool jit_emit_call(jit_helper h, uint32_t d, uint32_t aux, unsigned k, uword ip, bool ends)
{
	jit_h(0x4620);                          /* mov r0, r4 */
	jit_imm(1, d);
	jit_imm(2, aux);
	if (!jit_branch(jit_addr(jit_pos), (uintptr_t)h & ~1u, true))
		return false;
	if (ends) {
		/* cbz r0, bail; movs r0, #k + 1; pop {r4, pc} */
		uint32_t cb = jit_pos;
		jit_h(0);
		jit_h(0x2000 | (k + 1));
		jit_h(0xBD10);
		uint32_t off = (jit_pos - cb - 2) * 2;
		jit_code[cb] = 0xB100 | ((off >> 1 & 0x20) << 4) | ((off >> 1 & 0x1f) << 3);
	} else {
		/* cbnz r0, next */
		uint32_t cb = jit_pos;
		jit_h(0);
		jit_movw(1, ip, false);
		jit_h(0x2000 | k);
		jit_exits[jit_nexits++] = jit_pos;
		jit_h(0);
		jit_h(0);
		uint32_t off = (jit_pos - cb - 2) * 2;
		jit_code[cb] = 0xB900 | ((off >> 1 & 0x20) << 4) | ((off >> 1 & 0x1f) << 3);
		return true;
	}
	/* the bail of an ender */
	jit_movw(1, ip, false);
	jit_h(0x2000 | k);
	jit_exits[jit_nexits++] = jit_pos;
	jit_h(0);
	jit_h(0);
	return true;
}

/* ---- native code: register and immediate forms (they can't fault) ---- */

/* a guest register's offset in CPUI386 (8-bit: AL..BH) */
static inline uint32_t jit_goff(int r, bool b8)
{
	return b8 && r > 3 ? (r - 4) * 4 + 1 : r * 4;
}

/* ARM rt = guest register r: zero-extended (ldrb/ldrh) or sign-extended */
static void jit_ldg(int rt, int r, bool b8, bool sx)
{
	uint32_t o = jit_goff(r, b8);
	if (sx) {
		jit_h(b8 ? 0xF994 : 0xF9B4);    /* ldrsb.w / ldrsh.w rt, [r4, #o] */
		jit_h(rt << 12 | o);
	} else
		jit_h((b8 ? 0x7800 | o << 6 : 0x8800 | (o >> 1) << 6) | 4 << 3 | rt);
}

static void jit_stg(int rt, int r, bool b8)
{
	uint32_t o = jit_goff(r, b8);
	jit_h((b8 ? 0x7000 | o << 6 : 0x8000 | (o >> 1) << 6) | 4 << 3 | rt);
}

_Static_assert(offsetof(CPUI386, cc.mask) < 4096, "str.w's imm12");

/* str.w rt, [r4, #o] */
static void jit_str(int rt, uint32_t o)
{
	jit_h(0xF8C4);
	jit_h(rt << 12 | o);
}

/* MOV between registers (src, dst) */
static void jit_nat_mov(int dst, int src, bool b8)
{
	jit_ldg(0, src, b8, false);
	jit_stg(0, dst, b8);
}

static void jit_nat_mov_ri(int dst, uint32_t imm, bool b8)
{
	if (b8)
		jit_h(0x2000 | (imm & 0xff));   /* movs r0, #imm */
	else
		jit_movw(0, imm & 0xffff, false);
	jit_stg(0, dst, b8);
}

/* what the lazy flags hold at this point of the block being compiled: set
 * by an instruction of it whose kind is known, a Jcc after it tests them
 * natively. SUB: cc.src1 - cc.src2 (SUB, CMP); LOGIC: cc.dst with CF = OF = 0
 * (AND, OR, XOR, TEST); DST: only cc.dst's ZF and SF (ADD, ADC, SBB, INC, DEC) */
enum { JCC_NONE, JCC_SUB, JCC_LOGIC, JCC_DST };
static int jit_cck;

static int jit_cck_of(int op)
{
	return op == 5 || op == 7 ? JCC_SUB : op == 1 || op == 4 || op == 6 || op == 8 ? JCC_LOGIC : JCC_DST;
}

/* register dst = dst OP src (or the immediate), op as jh_alu's (8: TEST);
 * ADC/SBB (they read CF) are left to the helper */
static bool jit_nat_alu(int op, bool b8, int dst, int src, bool imm, uint32_t ival)
{
	if (op == 2 || op == 3)
		return false;
	jit_ldg(0, dst, b8, true);
	if (imm)
		jit_imm(1, b8 ? (uint32_t)(int32_t)(s8)ival : (uint32_t)(int32_t)(s16)ival);
	else
		jit_ldg(1, src, b8, true);
	int res, cc;
	uint32_t mask;
	switch (op) {
	case 1: jit_h(0x4308); res = 0; cc = CC_OR; break;      /* orrs r0, r1 */
	case 4: case 8: jit_h(0x4008); res = 0; cc = CC_AND; break;     /* ands r0, r1 */
	case 6: jit_h(0x4048); res = 0; cc = CC_XOR; break;     /* eors r0, r1 */
	case 0: jit_h(0x1842); res = 2; cc = CC_ADD; break;     /* adds r2, r0, r1 */
	default: jit_h(0x1A42); res = 2; cc = CC_SUB; break;    /* subs r2, r0, r1 */
	}
	if (res == 2) {
		jit_h(b8 ? 0xB252 : 0xB212);    /* sxtb / sxth r2, r2 */
		jit_str(0, offsetof(CPUI386, cc.src1));
		jit_str(1, offsetof(CPUI386, cc.src2));
		mask = CF | PF | AF | ZF | SF | OF;
	} else
		mask = CF | PF | ZF | SF | OF;
	jit_str(res, offsetof(CPUI386, cc.dst));
	jit_h(0x2300 | cc);                     /* movs r3, #cc */
	jit_str(3, offsetof(CPUI386, cc.op));
	jit_movw(3, mask, false);
	jit_str(3, offsetof(CPUI386, cc.mask));
	if (op < 7)
		jit_stg(res, dst, b8);
	jit_cck = jit_cck_of(op);
	return true;
}

/* INC/DEC r16 when CF is dead (jit_cf_dead): INCDEC_helper less its CF save */
static void jit_nat_incdec(int r, bool dec)
{
	jit_ldg(0, r, false, true);
	jit_h(dec ? 0x3801 : 0x3001);           /* subs / adds r0, #1 */
	jit_h(0xB200);                          /* sxth r0, r0 */
	jit_str(0, offsetof(CPUI386, cc.dst));
	jit_h(0x2300 | (dec ? CC_DEC16 : CC_INC16));
	jit_str(3, offsetof(CPUI386, cc.op));
	jit_movw(3, PF | AF | ZF | SF | OF, false);
	jit_str(3, offsetof(CPUI386, cc.mask));
	jit_stg(0, r, false);
	jit_cck = JCC_DST;
}

/* Is CF written after the instruction at page offset off (k-th, IP ip) by
 * one the block will hold, before anything reads it, can bail or ends the
 * block? Only the native forms that can't bail are looked through. */
static bool jit_cf_dead(const u8 *base, uword off, unsigned k, uword ip)
{
	while (k < JIT_MAX_INSNS && off <= 0x1000 - 16 && ((ip + 15) & 0xffff) > ip) {
		const u8 *p = base + off;
		u8 b = p[0], m = p[1];
		int n, aop = (b >> 3) & 7, gop = (m >> 3) & 7;
		bool kill = true;
		if (b >= 0x40 && b <= 0x4f) { n = 1; kill = false; }
		else if (b >= 0x88 && b <= 0x8b && m >= 0xc0) { n = 2; kill = false; }
		else if (b >= 0xb0 && b <= 0xb7) { n = 2; kill = false; }
		else if (b >= 0xb8 && b <= 0xbf) { n = 3; kill = false; }
		else if (b < 0x40 && (b & 7) < 4 && aop != 2 && aop != 3 && m >= 0xc0) n = 2;
		else if (b < 0x40 && (b & 7) == 4 && aop != 2 && aop != 3) n = 2;
		else if (b < 0x40 && (b & 7) == 5 && aop != 2 && aop != 3) n = 3;
		else if (b >= 0x80 && b <= 0x83 && m >= 0xc0 && gop != 2 && gop != 3) n = b == 0x81 ? 4 : 3;
		else if ((b == 0x84 || b == 0x85) && m >= 0xc0) n = 2;
		else if (b == 0xa8) n = 2;
		else if (b == 0xa9) n = 3;
		else return false;
		if (kill)
			return true;
		off += n;
		k++;
		ip = (ip + n) & 0xffff;
	}
	return false;
}

/* the enders, natively: r0 = the count, r1 = the next IP, then the block's
 * exit (it follows) stores it. A condition c (ARM) picks r12 = the target. */
static void jit_nat_go(unsigned k, uword next, uword to)
{
	jit_h(0x2000 | (k + 1));                /* movs r0, #k + 1 */
	jit_movw(1, next, false);
	jit_movw(12, to, false);
}

static void jit_nat_take_if(int c)
{
	jit_h(0xBF08 | c << 4);                 /* it c */
	jit_h(0x4661);                          /* mov r1, r12 */
}

/* ldr.w rt, [r4, #o] */
static void jit_ldr(int rt, uint32_t o)
{
	jit_h(0xF8D4);
	jit_h(rt << 12 | o);
}

/* Jcc on the flags kind jit_cck, x86 condition cc: false if it can't */
static bool jit_nat_jcc(int cc, unsigned k, uword next, uword to)
{
	static const int8_t sub[16] = { -1, -1, 3, 2, 0, 1, 9, 8, 4, 5, -1, -1, 11, 10, 13, 12 };
	/* (CF = 0: B never, AE always; BE = E; A = NE) */
	static const int8_t logic[16] = { -1, -1, 16, 17, 0, 1, 0, 1, 4, 5, -1, -1, 11, 10, 13, 12 };
	static const int8_t dst[16] = { -1, -1, -1, -1, 0, 1, -1, -1, 4, 5, -1, -1, -1, -1, -1, -1 };
	int c = jit_cck == JCC_SUB ? sub[cc] : jit_cck == JCC_LOGIC ? logic[cc] : jit_cck == JCC_DST ? dst[cc] : -1;
	if (c < 0)
		return false;
	if (c >= 16) {
		jit_h(0x2000 | (k + 1));
		jit_movw(1, c == 16 ? next : to, false);
		return true;
	}
	jit_nat_go(k, next, to);
	if (jit_cck == JCC_SUB && c != 4 && c != 5) {
		jit_ldr(2, offsetof(CPUI386, cc.src1));
		jit_ldr(3, offsetof(CPUI386, cc.src2));
		jit_h(0x429A);                  /* cmp r2, r3 */
	} else {
		jit_ldr(2, offsetof(CPUI386, cc.dst));
		jit_h(0x2A00);                  /* cmp r2, #0 */
	}
	jit_nat_take_if(c);
	return true;
}

/* LOOP (e2), JCXZ (e3) */
static void jit_nat_loop(bool jcxz, unsigned k, uword next, uword to)
{
	jit_nat_go(k, next, to);
	jit_h(0x88A2);                          /* ldrh r2, [r4, #4] (CX) */
	if (jcxz)
		jit_h(0x2A00);                  /* cmp r2, #0 */
	else {
		jit_h(0x3A01);                  /* subs r2, #1 */
		jit_h(0x80A2);                  /* strh r2, [r4, #4] */
		jit_h(0x0412);                  /* lsls r2, r2, #16 */
	}
	jit_nat_take_if(jcxz ? 0 : 1);
}

/* the instruction at p (IP ip): its helper, or false to end the block before it */
static int jit_compile_insn(const u8 *base, uword off, uword ip, unsigned k, bool *ends)
{
	const u8 *p = base + off;
	int seg = 7, n = 0;
	u8 b;
	for (;;) {
		b = p[n++];
		if (b == 0x26) seg = SEG_ES;
		else if (b == 0x2e) seg = SEG_CS;
		else if (b == 0x36) seg = SEG_SS;
		else if (b == 0x3e) seg = SEG_DS;
		else if (b == 0x64) seg = SEG_FS;
		else if (b == 0x65) seg = SEG_GS;
		else break;
		if (n > 4) return 0;
	}
	uint32_t d = (uint32_t)seg << 8;
#define MODRM() do { \
		u8 m = p[n++]; \
		d |= m; \
		int mod = m >> 6, rm = m & 7; \
		if (mod == 1) { d |= (uint32_t)(u16)(s8)p[n] << 16; n++; } \
		else if (mod == 2 || (mod == 0 && rm == 6)) { d |= (uint32_t)(p[n] | p[n + 1] << 8) << 16; n += 2; } \
	} while (0)
#define NATIVE() do { *ends = false; return n; } while (0)
#define NATIVE_END() do { *ends = true; return n; } while (0)
#define CALL(h, aux, end) do { \
		*ends = (end); \
		if ((h) == jh_alu) jit_cck = jit_cck_of((aux) & 15); \
		else if ((h) == jh_incdec) jit_cck = JCC_DST; \
		else if ((h) != jh_mov && (h) != jh_push && (h) != jh_pop && (h) != jh_lea && (h) != jh_xchg) \
			jit_cck = JCC_NONE; \
		uword _next = (ip + n) & 0xffff; (void)_next; \
		if (!jit_emit_call(h, d, (aux), k, ip, end)) return 0; \
		return n; \
	} while (0)
	uword next;
	if (b < 0x40 && (b & 7) < 4) {                       /* ALU Eb,Gb Ev,Gv Gb,Eb Gv,Ev */
		MODRM();
		if (D_MOD(d) == 3 && jit_nat_alu((b >> 3) & 7, !(b & 1), (b & 2) ? D_REG(d) : D_RM(d),
						 (b & 2) ? D_RM(d) : D_REG(d), false, 0))
			NATIVE();
		CALL(jh_alu, ((b >> 3) & 7) | ((b & 1) ? 0 : 16) | ((b & 2) ? 32 : 0), false);
	}
	if (b < 0x40 && (b & 7) == 4) {                      /* ALU AL,Ib */
		d |= 0xc0 | ((b >> 3) & 7) << 3;                /* mod 3, rm 0, reg = the operation */
		u8 i = p[n++];
		if (jit_nat_alu((b >> 3) & 7, true, 0, 0, true, i))
			NATIVE();
		CALL(jh_alu, ((b >> 3) & 7) | 16 | 64 | (uint32_t)i << 16, false);
	}
	if (b < 0x40 && (b & 7) == 5) {                      /* ALU AX,Iw */
		d |= 0xc0 | ((b >> 3) & 7) << 3;
		u16 i = p[n] | p[n + 1] << 8;
		n += 2;
		if (jit_nat_alu((b >> 3) & 7, false, 0, 0, true, i))
			NATIVE();
		CALL(jh_alu, ((b >> 3) & 7) | 64 | (uint32_t)i << 16, false);
	}
	if (b >= 0x40 && b <= 0x4f) {                        /* INC/DEC r16 */
		if (n == 1 && jit_cf_dead(base, off + 1, k + 1, (ip + 1) & 0xffff)) {
			jit_nat_incdec(b & 7, b & 8);
			NATIVE();
		}
		CALL(jh_incdec, (b & 7) | (b & 8) | 32, false);
	}
	if (b >= 0x50 && b <= 0x57) CALL(jh_push, b & 7, false);
	if (b >= 0x58 && b <= 0x5f) CALL(jh_pop, b & 7, false);
	if (b == 0x68) { u16 i = p[n] | p[n + 1] << 8; n += 2; CALL(jh_push, i | 0x10000u, false); }
	if (b == 0x6a) { u16 i = (u16)(s8)p[n++]; CALL(jh_push, i | 0x10000u, false); }
	if ((b >= 0x70 && b <= 0x7f) || b == 0xeb || (b >= 0xe0 && b <= 0xe3)) {
		s8 rel = p[n++];
		next = (ip + n) & 0xffff;
		uint32_t aux = next | (uint32_t)(u16)rel << 16;
		uword to = (next + rel) & 0xffff;
		d = b;
		if (b <= 0x7f) {
			if (jit_nat_jcc(b & 15, k, next, to))
				NATIVE_END();
			CALL(jh_jcc, aux, true);
		}
		if (b == 0xeb) {
			jit_h(0x2000 | (k + 1));        /* movs r0, #k + 1 */
			jit_movw(1, to, false);
			NATIVE_END();
		}
		if (b >= 0xe2) {
			jit_nat_loop(b == 0xe3, k, next, to);
			NATIVE_END();
		}
		CALL(jh_loop, aux, true);
	}
	if (b == 0x80 || b == 0x82 || b == 0x81 || b == 0x83) {
		MODRM();
		uint32_t i;
		if (b == 0x81) { i = p[n] | p[n + 1] << 8; n += 2; }
		else if (b == 0x83) { i = (u16)(s8)p[n++]; }
		else { i = p[n++]; }
		if (D_MOD(d) == 3 && jit_nat_alu(D_REG(d), !(b & 1), D_RM(d), 0, true, i))
			NATIVE();
		CALL(jh_alu, D_REG(d) | (b & 1 ? 0 : 16) | 64 | i << 16, false);
	}
	if (b == 0x84 || b == 0x85) {
		MODRM();
		if (D_MOD(d) == 3 && jit_nat_alu(8, b == 0x84, D_RM(d), D_REG(d), false, 0))
			NATIVE();
		CALL(jh_alu, 8 | (b == 0x84 ? 16 : 0), false); }
	if (b == 0xa8) { d |= 0xc0; u8 i = p[n++]; if (jit_nat_alu(8, true, 0, 0, true, i)) NATIVE(); CALL(jh_alu, 8 | 16 | 64 | (uint32_t)i << 16, false); }
	if (b == 0xa9) { d |= 0xc0; u16 i = p[n] | p[n + 1] << 8; n += 2; if (jit_nat_alu(8, false, 0, 0, true, i)) NATIVE(); CALL(jh_alu, 8 | 64 | (uint32_t)i << 16, false); }
	if (b == 0x86 || b == 0x87) { MODRM(); CALL(jh_xchg, b == 0x86, false); }
	if (b >= 0x88 && b <= 0x8b) {
		MODRM();
		if (D_MOD(d) == 3) {
			if (b & 2) jit_nat_mov(D_REG(d), D_RM(d), !(b & 1));
			else jit_nat_mov(D_RM(d), D_REG(d), !(b & 1));
			NATIVE();
		}
		CALL(jh_mov, b & 3, false);
	}
	if (b == 0x8d) {
		MODRM();
		if (D_MOD(d) == 3) return 0;
		CALL(jh_lea, 0, false);
	}
	if (b == 0x90 || b == 0x98 || b == 0x99 || b == 0xf5 || (b >= 0xf8 && b <= 0xf9) || b == 0xfc || b == 0xfd)
		CALL(jh_misc, b, false);
	if (b >= 0x91 && b <= 0x97) CALL(jh_xchg, (b & 7) | 0x100, false);
	if (b >= 0xb0 && b <= 0xb7) { u8 i = p[n++]; jit_nat_mov_ri(b & 7, i, true); NATIVE(); }
	if (b >= 0xb8 && b <= 0xbf) { u16 i = p[n] | p[n + 1] << 8; n += 2; jit_nat_mov_ri(b & 7, i, false); NATIVE(); }
	if (b == 0xc0 || b == 0xc1) { MODRM(); u8 i = p[n++]; CALL(jh_shift, 2 | (b == 0xc0 ? 16 : 0) | (uint32_t)i << 8, false); }
	if (b >= 0xd0 && b <= 0xd3) { MODRM(); CALL(jh_shift, ((b >> 1) & 1) | (b & 1 ? 0 : 16), false); }
	if (b == 0xc2) { u16 i = p[n] | p[n + 1] << 8; n += 2; CALL(jh_ret, i, true); }
	if (b == 0xc3) CALL(jh_ret, 0, true);
	if (b == 0xc6 || b == 0xc7) {
		MODRM();
		if (D_REG(d) != 0) return 0;
		uint32_t i;
		if (b == 0xc6) i = p[n++];
		else { i = p[n] | p[n + 1] << 8; n += 2; }
		CALL(jh_mov, (b == 0xc6 ? 4 : 5) | i << 16, false);
	}
	if (b == 0xe8 || b == 0xe9) {
		u16 rel = p[n] | p[n + 1] << 8;
		n += 2;
		next = (ip + n) & 0xffff;
		if (b == 0xe9) {
			jit_h(0x2000 | (k + 1));
			jit_movw(1, (next + rel) & 0xffff, false);
			NATIVE_END();
		}
		CALL(jh_call, next | (uint32_t)rel << 16, true);
	}
	if (b == 0xf6 || b == 0xf7) {
		MODRM();
		int op = D_REG(d);
		if (op == 0 || op == 1) {
			uint32_t i;
			if (b == 0xf6) i = p[n++];
			else { i = p[n] | p[n + 1] << 8; n += 2; }
			if (D_MOD(d) == 3 && jit_nat_alu(8, b == 0xf6, D_RM(d), 0, true, i))
				NATIVE();
			CALL(jh_alu, 8 | (b == 0xf6 ? 16 : 0) | 64 | i << 16, false);
		}
		if (op >= 6) return 0;                  /* DIV, IDIV: #DE */
		CALL(jh_grp3, b == 0xf6, false);
	}
	if (b == 0xfe || b == 0xff) {
		MODRM();
		int op = D_REG(d);
		if (op > 1) return 0;
		CALL(jh_incdec, (op ? 8 : 0) | (b == 0xfe ? 16 : 0), false);
	}
	return 0;
#undef MODRM
#undef NATIVE
#undef NATIVE_END
#undef CALL
}

/* compile the block at CS:IP (linear lin); its halfword offset + 1, or 0 */
static uint32_t __attribute__((noinline)) jit_compile(CPUI386 *cpu, uword lin, uword ip)
{
	if (!plain_page(cpu, lin))
		return 0;
	const u8 *base = cpu->phys_mem + (lin & ~0xfffu);
	uword off = lin & 0xfff;
	if (jit_used + 64 + JIT_MAX_INSNS * 32 > JIT_CACHE_BYTES / 2)
		jit_flush();
	jit_pos = jit_used;
	jit_full = false;
	jit_nexits = 0;
	uint32_t start = jit_pos;
	jit_h(0xB510);                          /* push {r4, lr} */
	jit_h(0x4604);                          /* mov r4, r0 */
	unsigned k = 0;
	bool ended = false;
	jit_cck = JCC_NONE;
	while (k < JIT_MAX_INSNS && off <= 0x1000 - 16 && ((ip + 15) & 0xffff) > ip) {
		bool ends = false;
		int n = jit_compile_insn(base, off, ip, k, &ends);
		if (!n || jit_full)
			break;
		k++;
		off += n;
		ip = (ip + n) & 0xffff;
		if (ends) {
			ended = true;
			break;
		}
	}
	if (!k || jit_full) {
		jit_pos = start;
		return 0;
	}
	if (!ended) {
		/* the instruction after the last: where the interpreter goes on */
		jit_movw(1, ip, false);
		jit_h(0x2000 | k);
	}
	/* exit: str r1, [r4, #next_ip]; pop {r4, pc} */
	uint32_t exitpos = jit_pos;
	jit_h(0xF8C4);
	jit_h((1 << 12) | offsetof(CPUI386, next_ip));
	jit_h(0xBD10);
	if (jit_full) {
		jit_pos = start;
		return 0;
	}
	uint32_t save = jit_pos;
	for (int i = 0; i < jit_nexits; i++) {
		jit_pos = jit_exits[i];
		jit_branch(jit_addr(jit_exits[i]), jit_addr(exitpos), false);
	}
	jit_pos = save;
	jit_used = (jit_pos + 1) & ~1u;         /* (blocks start word-aligned) */
	/* the page's code is compiled: stores to it go the slow way */
	uword page = lin >> 12;
	if (page < JIT_PAGES) {
		jit_pages[page >> 5] |= 1u << (page & 31);
		struct tlb_entry *e = &cpu->tlb.tab[page % tlb_size];
		if (e->wtag == page)
			e->wtag = -1;
	}
	__asm volatile ("dsb\n\tisb" ::: "memory");
	jit_stat_blocks++;
	return start + 1;
}

/* from cpu_exec1's loop head (real mode): the instructions compiled blocks ran
 * from CS:IP, one after another while each lands on the next and the slice
 * has budget left (IRQs wait for the slice's end in the interpreter too); 0
 * if none ran. cpu->next_ip is where to go on; *bailed: it is an instruction
 * a block gave back, for the interpreter. */
static int __not_in_flash_func(jit_enter)(CPUI386 *cpu, int budget, bool *bailed)
{
	if (jit_dirty)
		jit_flush();
	if ((cpu->cr0 & 1) || !cpu->code16) {
		if (jit_used)
			jit_flush();
		return 0;
	}
	int total = 0;
	*bailed = false;
	do {
		uword ip = cpu->next_ip, csb = cpu->seg[SEG_CS].base;
		uword lin = csb + ip;
		if ((csb & 15) || csb > 0xffff0)
			break;
		uint32_t key = csb << 12 | ip;
		struct jit_ent *e = &jit_tab[(lin ^ (lin >> 9)) & (JIT_TAB_N - 1)];
		if (e->key != key) {
			e->key = key;
			e->count = 0;
			e->off = 0;
		}
		if (!e->off) {
			if (++e->count < JIT_THRESH)
				break;
			uint32_t o = jit_compile(cpu, lin, ip);
			e->off = o ? o : JIT_NO_CODE;
			if (!o)
				break;
		}
		if (e->off == JIT_NO_CODE)
			break;
		jit_block fn = (jit_block)(jit_addr(e->off - 1) | 1);
		uint32_t n = fn(cpu);
		jit_stat_runs++;
		jit_stat_insns += n;
		if (!n) {
			jit_stat_bails++;
			*bailed = true;
			break;
		}
		total += n;
		/* (a store into a compiled page flushed the cache: look again) */
		if (jit_dirty)
			jit_flush();
	} while (total < budget);
	return total;
}
