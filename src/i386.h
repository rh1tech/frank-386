#ifndef I386_H
#define I386_H

#include <stdbool.h>
#include <stdint.h>

typedef uint32_t u32;
typedef uint16_t u16;
typedef uint8_t u8;

typedef int32_t s32;
typedef int16_t s16;
typedef int8_t s8;

typedef u32 uword;
typedef s32 sword;

/* Enable optimized register layout (union-based) */
#ifndef I386_OPT1
#define I386_OPT1
#endif

/* Forward declaration for FPU */
typedef struct FPU FPU;

/* CPU callback structure - must be defined before CPUI386 */
typedef struct {
	void *pic;
	int (*pic_read_irq)(void *);

	void *io;
	u8 (*io_read8)(void *, int);
	void (*io_write8)(void *, int, u8);
	u16 (*io_read16)(void *, int);
	void (*io_write16)(void *, int, u16);
	u32 (*io_read32)(void *, int);
	void (*io_write32)(void *, int, u32);
	int (*io_read_string)(void *, int, uint32_t, int, int);
	int (*io_write_string)(void *, int, uint32_t, int, int);

	void *iomem;
	u8 (*iomem_read8)(void *, uword);
	void (*iomem_write8)(void *, uword, u8);
	u16 (*iomem_read16)(void *, uword);
	void (*iomem_write16)(void *, uword, u16);
	u32 (*iomem_read32)(void *, uword);
	void (*iomem_write32)(void *, uword, u32);
	bool (*iomem_write_string)(void *, uword, uint8_t *, int);
} CPU_CB;

/* TLB entry structure */
struct tlb_entry {
	/* the page number again when an access may skip the checks: a read
	 * (rtag) or a write (wtag, the PTE's dirty bit already set) that the
	 * current privilege passes, to plain memory; else -1 */
	uword rtag, wtag;
	uintptr_t hbase;        /* with a tag: + the linear address = the host's */
	uword lpgno;
	uword xaddr;
	int (*pte_lookup)[2];
	u8 *ppte;
#if UINTPTR_MAX == 0xffffffffu && (FX_KERNEL || !defined(PICO_ON_DEVICE))
	u32 pad;                /* (32 bytes: an index is a shift; fastloop_m33.S relies on it.
				 * murm386 without the kernel: 28, 2 KB of SRAM heap back) */
#endif
};

/*
 * CPUI386 structure - main CPU state
 * Defined here so JIT compiler can access fields directly
 */
struct CPUI386 {
#ifdef I386_OPT1
	union {
		u32 r32;
		u16 r16;
		u8 r8[2];
	} gprx[8];
#else
	uword gpr[8];
#endif
	uword ip, next_ip;
	uword flags;
	uword flags_mask;
	int cpl;
	bool code16;
	uword sp_mask;
	bool halt;

	FPU *fpu;

	struct {
		uword sel;
		uword base;
		uword limit;
		uword flags;
	} seg[8];

	struct {
		uword base;
		uword limit;
	} idt, gdt;

	uword cr0, cr2, cr3;

	uword dr[8];

	struct {
		unsigned long laddr;
		uword xaddr;
	} ifetch;

	struct {
		int op;
		uword dst;
		uword dst2;
		uword src1;
		uword src2;
		uword mask;
	} cc;

	struct {
		int size;
		struct tlb_entry *tab;
	} tlb;

	u8 *phys_mem;
	u32 prefetch_base;
	u8  prefetch[16] __attribute__((aligned(4)));
	long phys_mem_size;

	long cycle;

	int excno;
	uword excerr;

	bool intr;
	CPU_CB cb;

	int gen;
	struct {
		uword cs, eip, esp;
	} sysenter;

	/* INT 2Fh network attached drive handler hook */
	bool (*int2f_handler)(struct CPUI386 *cpu, void *opaque);
	void *int2f_opaque;

	u32 a20_mask;  /* 0xFFFFFFFF = A20 on, 0xFFEFFFFF = A20 off */

	/* frank-react hooks (NULL = original tiny386 behaviour). */
	bool (*hle_trap)(struct CPUI386 *cpu);   /* 0F FF: false = leave cpu_exec1 */
	void (*exc_hook)(struct CPUI386 *cpu, int excno, uword excerr);
	void *hle_opaque;
	bool stop;                               /* hle_trap returned false (cpu_exec1 left early) */
};

typedef struct CPUI386 CPUI386;

CPUI386 *cpui386_new(int gen, char *phys_mem, long phys_mem_size, CPU_CB **cb);
void cpui386_delete(CPUI386 *cpu);
void cpui386_enable_fpu(CPUI386 *cpu);
void cpui386_reset(CPUI386 *cpu);
void cpui386_reset_pm(CPUI386 *cpu, uint32_t start_addr);
/* frank-react: CR0.PG|WP on with page directory cr3 (also: switch spaces); TLB flush */
void cpui386_set_paging(CPUI386 *cpu, uint32_t cr3);
void cpui386_flush_tlb(CPUI386 *cpu);
/* frank-react: a thread's CPU state (cpui386_ctx_size bytes) */
unsigned long cpui386_ctx_size(void);
void cpui386_ctx_save(CPUI386 *cpu, void *buf);
void cpui386_ctx_restore(CPUI386 *cpu, const void *buf);
void cpui386_step(CPUI386 *cpu, int stepcount);
void cpui386_raise_irq(CPUI386 *cpu);
void cpui386_set_gpr(CPUI386 *cpu, int i, u32 val);
long cpui386_get_cycle(CPUI386 *cpu);
bool cpui386_tlb_has(CPUI386 *cpu, uint32_t va);
void cpui386_debug_fetch(CPUI386 *cpu, uint32_t out[8]);
void cpui386_ip_ring(uint32_t *out, int n);  /* the last n instructions' addresses (host builds; else 0) */
void cpui386_get_state(CPUI386 *cpu, uint32_t *cs, uint32_t *ip, int *halt);

bool cpu_load8(CPUI386 *cpu, int seg, uword addr, u8 *res);
bool cpu_store8(CPUI386 *cpu, int seg, uword addr, u8 val);
bool cpu_load16(CPUI386 *cpu, int seg, uword addr, u16 *res);
bool cpu_store16(CPUI386 *cpu, int seg, uword addr, u16 val);
bool cpu_load32(CPUI386 *cpu, int seg, uword addr, u32 *res);
bool cpu_store32(CPUI386 *cpu, int seg, uword addr, u32 val);
void cpu_setax(CPUI386 *cpu, u16 ax);
u16 cpu_getax(CPUI386 *cpu);
void cpu_setexc(CPUI386 *cpu, int excno, uword excerr);
void cpu_setflags(CPUI386 *cpu, uword set_mask, uword clear_mask);
uword cpu_getflags(CPUI386 *cpu);
void cpu_abort(CPUI386 *cpu, int code);

// Register accessors for disk/BIOS emulation
// 8-bit registers
u8 cpu_get_al(CPUI386 *cpu);
u8 cpu_get_ah(CPUI386 *cpu);
u8 cpu_get_bl(CPUI386 *cpu);
u8 cpu_get_bh(CPUI386 *cpu);
u8 cpu_get_cl(CPUI386 *cpu);
u8 cpu_get_ch(CPUI386 *cpu);
u8 cpu_get_dl(CPUI386 *cpu);
u8 cpu_get_dh(CPUI386 *cpu);
void cpu_set_al(CPUI386 *cpu, u8 val);
void cpu_set_ah(CPUI386 *cpu, u8 val);
void cpu_set_bl(CPUI386 *cpu, u8 val);
void cpu_set_bh(CPUI386 *cpu, u8 val);
void cpu_set_cl(CPUI386 *cpu, u8 val);
void cpu_set_ch(CPUI386 *cpu, u8 val);
void cpu_set_dl(CPUI386 *cpu, u8 val);
void cpu_set_dh(CPUI386 *cpu, u8 val);
// 16-bit registers
u16 cpu_get_bx(CPUI386 *cpu);
u16 cpu_get_cx(CPUI386 *cpu);
u16 cpu_get_dx(CPUI386 *cpu);
u16 cpu_get_es(CPUI386 *cpu);
void cpu_set_bx(CPUI386 *cpu, u16 val);
void cpu_set_cx(CPUI386 *cpu, u16 val);
void cpu_set_dx(CPUI386 *cpu, u16 val);
// Carry flag
u16 cpu_get_bp(CPUI386 *cpu);
u16 cpu_get_si(CPUI386 *cpu);
u16 cpu_get_di(CPUI386 *cpu);
void cpu_set_si(CPUI386 *cpu, u16 val);
void cpu_set_di(CPUI386 *cpu, u16 val);
u16 cpu_get_ds(CPUI386 *cpu);
u16 cpu_get_ss(CPUI386 *cpu);
void cpu_set_cf(CPUI386 *cpu, int val);
int cpu_get_cf(CPUI386 *cpu);
// Physical memory access
u8 *cpu_get_phys_mem(CPUI386 *cpu);
long cpu_get_phys_mem_size(CPUI386 *cpu);
// A20 gate control
void cpu_set_a20(CPUI386 *cpu, int enabled);
int cpu_get_a20(CPUI386 *cpu);

typedef bool (*int2f_handler_t)(CPUI386 *cpu, void *opaque);
void cpu_set_int2f_handler(CPUI386 *cpu, int2f_handler_t handler, void *opaque);

/* Profiling support (enable with -DI386_PROFILE) */
#ifdef I386_PROFILE
void i386_profile_dump(void);
void i386_profile_reset(void);
#endif

/* the CPU's SRAM variant (NX with the JIT: an overlay, i386.c), once, before it runs */
void cpui386_select_core(bool jit);

#endif /* I386_H */
