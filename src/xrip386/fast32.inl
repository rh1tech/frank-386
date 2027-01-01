/*
 * fast32: the C side of fast32_m33.S, a threaded interpreter in SRAM for
 * flat 32-bit protected-mode code; fast32p.inl has that for paging. What it
 * does not take (segment loads, INT, IRET, far transfers, ...) run_guest()
 * hands to run_instructions(). tools/fast16_test compares the two.
 */

/* What fast32_m33.S calls stays in flash: its SRAM is for the traces. */
#define F32_CODE(name) __attribute__((noinline, used)) name
#define F32_LENT(name) LENT_CODE name     /* (lent_code.h) */
/* But for this: often enough to be worth more there than traces are. (Behind
 * fast32 in its arena: only while F32_ON.) */
#if defined(NO_PAGING) && defined(__ARM_ARCH_8M_MAIN__)
#define F32_HOT(name) __attribute__((noinline, used, section(".fast32.both"))) name
#define F32_FLAT(name) __attribute__((noinline, used, section(".fast32.text"))) name     /* only in this variant */
#define F32_PAGED(name) __attribute__((noinline, used, section(".fast32p.text"))) name
#define F32_SIXTEEN(name) __attribute__((noinline, used, section(".fast32s.text"))) name
#define F32_PAGED_DATA __attribute__((section(".fast32p.data")))
#else
#define F32_HOT(name) F32_CODE(name)
#define F32_FLAT(name) F32_CODE(name)
#define F32_PAGED(name) F32_CODE(name)
#define F32_SIXTEEN(name) F32_CODE(name)
#define F32_PAGED_DATA
#endif
#if !(defined(NO_PAGING) && defined(__ARM_ARCH_8M_MAIN__))
#include "fast32_arena.h"       /* tools/fast16_test: no access before fast32_load() */
#endif

/* As fast16_run(); extended: the size of extended memory, ports: I/O needs
 * no look at the permission map. */
uint32_t fast32_run(uint32_t limit, CPU *cpu, uint32_t extended, uint32_t ports);
/* Its state (X_*) lies below its tables. */
extern uint32_t fast32_tables[];
#define F32_WINDOW (fast32_tables[-12])         /* stores that need no look at translated code */
#define F32_WINDOW_SIZE (fast32_tables[-11])
#define F32_TABLE (fast32_tables[-13])          /* the traces, or 0 */
#define F32_CUT (fast32_tables[-14])            /* one should start here */
#define F32_SS (fast32_tables[-16])             /* the stack segment: its base, */
#define F32_SM (fast32_tables[-17])             /* and FFFFFFFFh with ESP or FFFFh with SP */
#define F32_ES_PREFIX (fast32_tables[0x26])     /* with a base: only as F32_NOT_HERE, for XRIP */
#define F32_DS_PREFIX (fast32_tables[0x3E])
#define F32_NOT_HERE (fast32_tables[0x06])

/* JITMODE 0 has the PM32 translator instead */
#if XLAT
#define F32_ON (xlat_policy != XLAT_POLICY_ALWAYS)
#else
#define F32_ON 1
#endif

/* Its code is in place: over the SRAM of the translators, from the first
 * time to the end of the program (xlat_cache.c). */
#if XLAT
#define f32_here() (fast32_loaded || fast32_load((uint32_t)retired))
#define f32_there() fast32_loaded
#else
#define f32_here() fast32_test_here()
#define f32_there() true
#define fast32_keeps() true
#endif
#if XLAT && !FAST16_JIT
#define fast32_keeps() false
#endif

/* May it run now? 32-bit code, flat but for the stack and ES (an interrupt
 * handler gets that from whatever it interrupts and may never look at it),
 * no paging, no single step, no interrupt shadow, all memory direct. */
static inline __attribute__((always_inline)) bool f32_ready(const CPU *c)
{
    return code32 && protected_mode &&
           !(v86 | tf | halted | pending_trap | c->i286_irq_shadow) && a20_enabled &&
           !(segment_base[regcs] | segment_base[regds]) &&
           fast_memory_size == F16_LIMIT && extended_memory_size > 0x10000u &&
           extended_memory == fast_memory + 0x100000u && !(cr0 & CR0_PG);
}

#include "../fpu_state.h"
/* x87 instructions run in fast32 while no exception waits for them (CR0.EM,
 * CR0.TS) and there is an FPU: its place, and the handlers, in the tables. */
extern const uint32_t fast32_x87[8];
static __attribute__((noinline)) void f32_x87_tables(uint32_t *tables, const uint32_t *handlers, uint32_t fpu)
{
    static const uint32_t none[] = { [FPU_WIDE / 4] = UINT32_MAX };
    tables[-20] = fpu;
    tables[-29] = fpu ? fpu : (uint32_t)(uintptr_t)none;        /* (traces) */
    for (unsigned k = 0; k < 8u; ++k) tables[0xD8u + k] = fpu ? handlers[k] : tables[0x06];
}
static inline void f32_x87(uint32_t *tables, const uint32_t *handlers)
{
    const uint32_t fpu = cr0 & 0x0Cu ? 0u : (uint32_t)(uintptr_t)active_cpu->fpu;
    if (tables[-20] != fpu || !tables[-29]) f32_x87_tables(tables, handlers, fpu);
}
/* One that needs more than the host's single precision, by fpu.c: D8 to DF
 * less D8. False: XRIP does it (#UD, or it uses EFLAGS). */
static inline __attribute__((always_inline)) uint32_t f32_fpu_body(uint32_t opcode, uint32_t modrm, uint32_t address, bool opsz16)
{
    CPU *const c = active_cpu;
    const uint32_t group = modrm >> 3 & 7u, st = modrm & 7u;
    if (modrm < 0xC0u)
        return (opcode == 1u && group == 1u) || (opcode == 3u && (group == 4u || group == 6u)) || (opcode == 5u && group == 5u)
                   ? false : fpu_exec2(c->fpu, c, opsz16, (int)opcode, (int)group, 0, address);
    switch (opcode) {
    case 1: if (modrm == 0xEFu || (group == 4u && (st & 2u))) return false; break;
    case 2: if (modrm != 0xE9u) return false; break;
    case 3: if (group != 4u || st > 5u) return false; break;
    case 5: if (group > 5u) return false; break;
    case 7: if (group > 3u && modrm != 0xE0u) return false; break;
    default: break;
    }
    return LENT(fpu_exec1)(c->fpu, c, (int)opcode, (int)group, st);
}
uint32_t F32_CODE(f32_fpu)(uint32_t opcode, uint32_t modrm, uint32_t address) { return f32_fpu_body(opcode, modrm, address, false); }
/* One in 16-bit protected mode, all of it by fpu.c, or WAIT. False: XRIP does it. */
uint32_t F32_CODE(f16_x87)(uint32_t address, uint32_t modrm, uint32_t opcode)
{
    if (opcode == 0x9Bu) return (cr0 & 0x0Au) != 0x0Au;
    if (cr0 & (CR0_PG | 0x0Cu) || !active_cpu->fpu) return false;
    const uint32_t done = f32_fpu_body(opcode - 0xD8u, modrm, address, true);
    F16_WRITTEN();
    return done;
}

/* Another stack segment for fast32: with base 0 and ESP, or the handlers of
 * fast32_own_stack, and other traces. */
F16_JIT(static uint32_t f32_stack_ran;)          /* with it, without traces (f32_traces()) */
static __attribute__((noinline)) void f32_stack(uint32_t base, uint32_t mask)
{
    extern const uint32_t fast32_own_stack[][3], fast32_own_stack_end[][3];
    const bool own = base || !(mask + 1u == 0u), was = F32_SS || F32_SM + 1u != 0u;
    if (own != was)
        for (const uint32_t (*e)[3] = fast32_own_stack; e != fast32_own_stack_end; ++e)
            for (uint32_t at = (*e)[0]; at >> 16; at += 8u - 0x10000u) fast32_tables[(uint16_t)at] = (*e)[own ? 2 : 1];
    F32_SS = base;
    F32_SM = mask;
#if FAST16_STATS
    fast16_stats.stacks++;
#endif
#if FAST16_JIT
    jit32_stack(base, mask);
    f32_stack_ran = 0;
#endif
}

/* In protected mode what loads a segment register goes to f16_protected(),
 * and more instructions run there than in real mode: change fast16's tables.
 * Without the I/O privilege (Win16 programs under WINN: CPL 3, IOPL 0) ports,
 * CLI and STI are XRIP's, which looks at the TSS or faults. */
extern uint32_t fast16_tables[1024];
enum { F16_REAL, F16_PROTECTED, F16_NO_IO };    /* what they are for */
static uint8_t f16_tables_are;
typedef struct { uint32_t real, own; } f16_entry_t;
static __attribute__((always_inline)) inline void f16_entries(const f16_entry_t *e, const f16_entry_t *end, bool own)
{
    const uint32_t from = (uint32_t)(uintptr_t)fast16_tables & ~0x3FFFFFu;      /* (the place of the entry is above that) */
    for (; e != end; ++e) {
        const uint32_t real = e->real - from, other = e->own - from;
        uint32_t to = from + ((own ? other : real) & 0x3FFFFFu);
#if defined(__ARM_ARCH_8M_MAIN__)
        if (to & 0x200000u) to -= 0x10200000u;          /* (IN_FLASH) */
#endif
        for (uint32_t n = 0; n <= other >> 22; ++n) fast16_tables[(real >> 22) + n] = to;
    }
}
static __attribute__((noinline)) void f16_tables(uint8_t what)
{
    extern const f16_entry_t fast16_protected[], fast16_io[], fast16_protected_end[];
    const bool real = what == F16_REAL;
    if (real != (f16_tables_are == F16_REAL)) {
        extern const f16_entry_t fast16_own[], fast16_own_end[];
        f16_entries(fast16_protected, fast16_io, !real);
        if (real || fast32_16) f16_entries(fast16_own, fast16_own_end, !real);  /* (what is only there with that variant) */
    }
    if ((what == F16_NO_IO) != (f16_tables_are == F16_NO_IO)) f16_entries(fast16_io, fast16_protected_end, what == F16_NO_IO);
    f16_tables_are = what;
}
/* The other variant of fast32 comes: nothing may lead into this one. */
void fast32_tables_away(void) { if (f16_tables_are != F16_REAL) f16_tables(F16_REAL); }

/* With paging fast16 has conventional memory only (f32p_low_there()): nothing
 * it does may fault. 0: a segment here is all in it; more can be ORed. */
static inline __attribute__((always_inline)) uint32_t f16_beyond(uint32_t base) { return (base | (base + 0x70000u)) >> 20; }
static __attribute__((noinline)) void f16_accessed(uint16_t selector, descriptor_t d) { mark_accessed(selector, &d); }
/* A code segment for a direct transfer at the same level, 16-bit */
static __attribute__((always_inline)) inline bool f16_code(uint16_t selector, uint16_t offset, bool from_stack)
{
    descriptor_t d;
    if (!AWAY(read_descriptor)(selector, &d) || !is_code(d) || !is_present(d) || is_conforming(d) || is_big(d) ||
        descriptor_dpl(d) != cpl || (from_stack ? (selector & 3u) != cpl : (selector & 3u) > cpl) ||
        (cr0 & CR0_PG && f16_beyond(descriptor_base(d))))
        return false;
    AWAY(set_code_segment)(selector, d, cpl, offset);
    return true;
}

/* What the stack of fast16 counts from */
static inline uint32_t f16_stack(void) { return SS_BASE + (stack32 ? dwordregs[regsp] & 0xFFFF0000u : 0u); }

/* A far call through a gate to an inner level, 16-bit code (WINN: every call
 * of a Windows function), if nothing can fault; else, or if it is something
 * else, false. fast16's tables stay: what they leave to XRIP at the outer
 * level it can do at the inner one, and WINN's code there is one OUT. */
static inline __attribute__((always_inline)) bool f16_through_gate(uint16_t selector, uint32_t ip)
{
    descriptor_t gate, code, stack;
    if (cr0 & CR0_PG || !read_descriptor(selector, &gate)) return false;
    const uint32_t type = gate.high >> 8 & 0x1Fu;           /* 4 and Ch: a call gate of the 286, the 386 */
    if ((type | 8u) != 0x0Cu || !is_present(gate) || descriptor_dpl(gate) < cpl || descriptor_dpl(gate) < (selector & 3u) ||
        !read_descriptor((uint16_t)(gate.low >> 16), &code) || !is_code(code) || !is_present(code) || is_conforming(code) || is_big(code) ||
        descriptor_dpl(code) >= cpl)
        return false;
    const uint32_t level = descriptor_dpl(code);            /* as load_inner_stack() */
    const uint16_t ss = system_read16(tr.base + 4u + level * (tss32 ? 8u : 4u) + (tss32 ? 4u : 0u));
    if (!read_descriptor(ss, &stack) || !is_segment(stack) || !is_present(stack))
        return false;
    const uint16_t sp = tss32 || type != 4u || gate.high & 0x1Fu || stack32 || is_big(stack) ? 0u : system_read16(tr.base + 2u + level * 4u);
    if (sp < 8u) {                                          /* a gate of the 386, with parameters, ... */
        XRIP_IP = ip;
        far_call(selector, 0, false);
        return true;
    }
    const uint32_t base = descriptor_base(stack);
    mem_write32(base + sp - 4u, (uint32_t)XRIP_SS << 16 | XRIP_SP);
    mem_write32(base + sp - 8u, (uint32_t)XRIP_CS << 16 | (uint16_t)ip);
    XRIP_SS = ss;
    SS_BASE = base;
    XRIP_SP = (uint16_t)(sp - 8u);
    set_code_segment((uint16_t)(gate.low >> 16), code, (uint8_t)level, gate.low & 0xFFFFu);
    return true;
}
static __attribute__((noinline)) bool f16_gate(uint16_t selector, uint32_t ip) { return f16_through_gate(selector, ip); }
#if FAST16_JIT
/* The same for f16_fast_far, with the OUT that WINN has behind its gate: a
 * call of Windows is over here, and nothing of it is in flash, where it and
 * WINN would take the cache from each other. 0: nothing is done; 1: go on;
 * 2: leave fast16_run(). */
uint32_t F32_SIXTEEN(f16s_gate)(uint32_t selector, uint32_t ip)
{
    if (!f16_through_gate((uint16_t)selector, ip)) return 0;
    const uint32_t out = stack32 || cpl > iopl ? 0u : mem_read16(CS_BASE + XRIP_IP);
    cpu_state.f16.stack = f16_stack();
    if ((out & 0xFFu) != 0xE7u) return stack32 ? 2u : 1u;
    uint32_t kept[sizeof(f16_state_t) / 4u];    /* (who handles the port may run the guest: f16_out()) */
    volatile uint32_t *const now = (volatile uint32_t *)&cpu_state.f16;
    for (uint32_t k = 0; k < sizeof(kept) / 4u; ++k) kept[k] = now[k];
    XRIP_IP += 2u;
    port_write_sized((uint16_t)(out >> 8), XRIP_AX, 2);
    for (uint32_t k = 0; k < sizeof(kept) / 4u; ++k) now[k] = kept[k];
    return 2;
}
#endif

/* An instruction that loads a segment register; ip: after its ModR/M and
 * displacement. 0: nothing is done, XRIP runs it; 2: SP is not enough any
 * more. */
uint32_t F32_LENT(f16_protected)(uint32_t address, uint32_t modrm, uint32_t opcode, uint32_t ip)
{
    uint8_t segment = opcode == 0x07 || opcode == 0xC4 ? reges : regds;
    uint32_t offset = 0, target;
    uint16_t selector;
    const uint32_t field = modrm >> 3 & 7u, stack = cpu_state.f16.stack;
    switch (opcode) {
        case 0x17: segment = regss; goto pop;
        case 0xA1: segment = regfs; goto pop;           /* 0F A1, 0F A9 */
        case 0xA9: segment = reggs; goto pop;
        case 0x07: case 0x1F: pop:
            selector = lent_read16(stack + XRIP_SP);
            break;
        case 0x8E:
            if (field > 5u || field == regcs) return false;
            segment = (uint8_t)field;
            selector = modrm >= 0xC0u ? (uint16_t)dwordregs[modrm & 7u] : lent_read16(address);
            break;
        case 0xC4: case 0xC5:
            offset = lent_read16(address);
            selector = lent_read16(address + 2u);
            break;
        case 0xCA: case 0xCB: {
            const uint16_t sp = XRIP_SP;
            const uint32_t release = opcode == 0xCA ? lent_read16(CS_BASE + ip) : 0u;
            offset = lent_read16(stack + sp);
            if ((stack32 && release > 64u) || !f16_code(lent_read16(stack + (uint16_t)(sp + 2u)), (uint16_t)offset, true))
                return false;
            XRIP_SP = (uint16_t)(sp + 4u + release);
            return true;
        }
        default:
            if (opcode == 0xFF) {
                target = lent_read32(address);
            } else {
                target = lent_read32(CS_BASE + ip);
                ip += 4u;
            }
            {
                const uint16_t cs = XRIP_CS;
                const bool call = opcode == 0x9A || (opcode == 0xFF && field == 3u);
                if (!f16_code((uint16_t)(target >> 16), (uint16_t)target, false)) {
                    if (!call || !AWAY(f16_gate)((uint16_t)(target >> 16), ip)) return false;
                    cpu_state.f16.stack = f16_stack();
                    return stack32 ? 2u : true;
                }
                if (call) {
                    const uint16_t sp = (uint16_t)(XRIP_SP - 2u);
                    lent_write16(stack + sp, cs);
                    XRIP_SP = (uint16_t)(sp - 2u);
                    lent_write16(stack + XRIP_SP, (uint16_t)ip);
                }
            }
            return true;
    }
    if (selector & ~3u) {
        descriptor_t d;
        if (!AWAY(read_descriptor)(selector, &d) || !segment_load_allowed(segment, selector, d) || !is_present(d) ||
            (cr0 & CR0_PG && f16_beyond(descriptor_base(d))))
            return false;
        if (!(d.high & 0x100u)) AWAY(f16_accessed)(selector, d);
        segregs[segment] = selector;
        segment_base[segment] = descriptor_base(d);
        if (segment == regss) stack32 = is_big(d);
    } else {
        if (segment == regss) return false;
        segregs[segment] = selector;
        segment_base[segment] = 0;
    }
    if (opcode < 0x20u || (opcode & 0xF7u) == 0xA1u) XRIP_SP += 2u;
    else if (opcode != 0x8Eu) putreg16(field, (uint16_t)offset);
    XRIP_IP = ip;
    if (segment != regss) return true;
    active_cpu->i286_irq_shadow = true;         /* (run_protected() ends it with the next ESP) */
    cpu_state.f16.stack = f16_stack();
    return stack32 ? 2u : true;
}
/* LAR; the new ZF */
uint32_t F32_CODE(f16_lar)(uint32_t selector, uint32_t to)
{
    descriptor_t d;
    if (!read_descriptor((uint16_t)selector, &d) || !descriptor_query_allowed((uint16_t)selector, d, false)) return false;
    dwordregs[to] = d.high & 0x00FFFF00u;
    return true;
}
void F32_CODE(f16_write32)(uint32_t address, uint32_t value) { mem_write32(address, value); F16_WRITTEN(); }

#if FAST16_JIT
/* What a trace leaves to C: memory other than that it knows (fast32_jit.c) */
static uint32_t f32p_base;
uint32_t jit32_read(uint32_t address, uint32_t size)
{
    return read_sized(jit32_paged ? f32p_base + address : address, (uint8_t)size);
}
/* Code that patches code often writes what is there. */
static bool f32_same(uint32_t address, uint32_t value, uint32_t size)
{
    uint32_t was = value;
    if (address - 0x100000u >= extended_memory_size - 4u) return false;
    memcpy(&was, fast_memory + address, size);
    return was == value;
}
void jit32_write(uint32_t address, uint32_t value, uint32_t size)
{
    if (jit32_paged) { write_sized(f32p_base + address, value, (uint8_t)size); return; }
    if (f32_same(address, value, size)) return;
    if (size == 1u && address - 0xA0000u < 0x20000u) iomem_write8(g_pc, address, (uint8_t)value);
    else write_sized(address, value, (uint8_t)size);    /* (tells jit32_note_write() of code) */
}
#endif

#if FAST16_JIT
#define F32_SAME(address, value, size) f32_same(address, value, size)
#else
#define F32_SAME(address, value, size) false
#endif
/* Memory that is not conventional or extended RAM, or has code */
uint32_t F32_CODE(f32_read8)(uint32_t address) { return mem_read8(address); }
uint32_t F32_CODE(f32_read16)(uint32_t address) { return mem_read16(address); }
uint32_t F32_CODE(f32_read32)(uint32_t address) { return mem_read32(address); }
void F32_CODE(f32_write8)(uint32_t address, uint8_t value)
{
    if (address - 0xA0000u < 0x20000u) iomem_write8(g_pc, address, value);
    else if (!F32_SAME(address, value, 1)) mem_write8(address, value);
}
void F32_CODE(f32_write16)(uint32_t address, uint16_t value)
{
    if (!F32_SAME(address, value, 2)) mem_write16(address, value);
}
void F32_CODE(f32_write32)(uint32_t address, uint32_t value)
{
    if (!F32_SAME(address, value, 4)) mem_write32(address, value);
}

/* Ports, as f16_in() and f16_out(). */
uint32_t F32_HOT(f32_in)(uint16_t port, uint32_t size, uint32_t ip)
{
    XRIP_IP = ip;
    set_accumulator(port_read_sized(port, (uint8_t)size), (uint8_t)size);
    return XRIP_IP != ip || !protected_mode || active_cpu->native_done;
}
uint32_t F32_HOT(f32_out)(uint16_t port, uint32_t size, uint32_t ip)
{
    XRIP_IP = ip;
    port_write_sized(port, accumulator((uint8_t)size), (uint8_t)size);
    return XRIP_IP != ip || !f32_ready(active_cpu) || active_cpu->native_done;
}

/* For the traces (f32j_in8): ports that neither look at the CPU nor change it */
uint32_t F32_HOT(jit32_in8)(uint32_t port)
{
#if FAST16_JIT
    const uint32_t value = jit16_in(port);
    if (value != ~0u) return value;
#endif
    return port_read_sized((uint16_t)port, 1);
}
void F32_HOT(jit32_out)(uint32_t port, uint32_t value, uint32_t size)
{
#if FAST16_JIT
    if (jit16_out(port, value, size)) return;       /* (a call: this SRAM is full) */
#endif
    port_write_sized((uint16_t)port, size == 1 ? (uint8_t)value : (uint16_t)value, (uint8_t)size);
}

/* RCL and RCR by more than one: XRIP's own, on EFLAGS. */
uint32_t F32_CODE(f32_rotate)(uint32_t field, uint32_t count, uint32_t value, uint32_t bits)
{
    reg = (uint8_t)field;
    if (bits == 32u) return shift32(value, (uint8_t)count);
    if (bits == 8u) return op_grp2_8((uint8_t)count, (uint8_t)value);
    oper1 = (uint16_t)value;
    return op_grp2_16((uint8_t)count);
}

/* EDX:EAX by a dword; false: #DE. r32: EAX, ECX, EDX */
static inline __attribute__((always_inline)) uint32_t f32_quotient(uint32_t by, uint32_t is_signed, uint32_t *r32)
{
    const uint64_t n = (uint64_t)r32[2] << 32 | r32[0];
    if (!by) return false;
    const bool minus = is_signed && (int64_t)n < 0, other = is_signed && (int32_t)by < 0;
    const uint64_t a = minus ? 0u - n : n;
    const uint32_t d = other ? 0u - by : by;
    uint32_t hi = (uint32_t)(a >> 32), lo = (uint32_t)a;
    if (hi >= d) return false;
    /* Knuth's D with 16-bit digits: hi < d */
    uint32_t q, r;
    if (!hi) {
        q = lo / d;
        r = lo - q * d;
    } else {
        const unsigned s = (unsigned)__builtin_clz(d);
        const uint32_t v = d << s, vh = v >> 16, vl = v & 0xFFFFu;
        const uint32_t u = s ? hi << s | lo >> (32u - s) : hi, w = lo << s;
        uint32_t q1 = u / vh, t = u - q1 * vh;
        while (q1 >> 16 || q1 * vl > (t << 16 | w >> 16)) {
            --q1;
            t += vh;
            if (t >> 16) break;
        }
        const uint32_t m = (u << 16 | w >> 16) - q1 * v;
        uint32_t q0 = m / vh;
        t = m - q0 * vh;
        while (q0 >> 16 || q0 * vl > (t << 16 | (w & 0xFFFFu))) {
            --q0;
            t += vh;
            if (t >> 16) break;
        }
        r = ((m << 16 | (w & 0xFFFFu)) - q0 * v) >> s;
        q = q1 << 16 | q0;
    }
    if (is_signed) {
        if (minus != other ? q > 0x80000000u : q > 0x7FFFFFFFu) return false;
        if (minus != other) q = 0u - q;
        if (minus) r = 0u - r;
    }
    r32[0] = q;
    r32[2] = r;
    return true;
}
/* (fast32p has little room for traces: from flash there) */
uint32_t F32_CODE(f32p_divide)(uint32_t by, uint32_t is_signed, uint32_t *r32) { return f32_quotient(by, is_signed, r32); }
uint32_t F32_FLAT(f32_divide)(uint32_t by, uint32_t is_signed, uint32_t *r32) { return f32_quotient(by, is_signed, r32); }

/* n bytes at a linear address that are RAM */
static inline __attribute__((always_inline)) uint8_t *f32_direct(uint32_t address, uint32_t n)
{
    if (address - 0x100000u < extended_memory_size)
        return n <= extended_memory_size - (address - 0x100000u) ? fast_memory + address : NULL;
    return address < F16_LIMIT && n <= F16_LIMIT - address ? fast_memory + address : NULL;
}

#if F32_PAST_CACHE
#include "past_cache.h"
#ifndef PAST_ALLOWED    /* no IRQ reads the guest's memory then (pc_audio_pump()) */
extern volatile unsigned char arm_native_app_depth;
#define PAST_ALLOWED() (!arm_native_app_depth)
#endif
/* 64 bytes or more. Not where the last block was: that is in the cache still. */
static bool f32_new_place(const uint8_t *d)
{
    static const uint8_t *last;
    const bool is = d != last && PAST_ALLOWED();
    last = d;
    return is;
}
static uint32_t F32_CODE(f32_fill_blocks)(uint8_t *d, uint32_t v, uint32_t bytes)
{
    return f32_new_place(d) ? past_fill(d, v, bytes) : 0u;
}
#endif
static inline __attribute__((always_inline)) void f32_fill(uint8_t *d, uint32_t v, uint32_t bytes)
{
    uint32_t k = 0;
#if F32_PAST_CACHE
    if (bytes >= 64u) {
        if ((uintptr_t)d & 4u && !((uintptr_t)d & 3u)) { __builtin_memcpy(d, &v, 4); d += 4; bytes -= 4u; }
        k = f32_fill_blocks(d, v, bytes);
    }
#endif
    for (; k + 4u <= bytes; k += 4u) __builtin_memcpy(d + k, &v, 4);
    for (; k < bytes; ++k, v >>= 8) d[k] = (uint8_t)v;
}

/* PSRAM gives the lines of the cache twice as fast one behind the other as
 * here and there: from it to it 64 bytes at once, not a word from here and one
 * to there. How many bytes that were: */
static inline __attribute__((always_inline)) uint32_t f32_copy_body(uint8_t *d, const uint8_t *s, uint32_t bytes)
{
    uint32_t v[16], k = 0;
#if F32_PAST_CACHE
    if (f32_new_place(d)) {
        const uint32_t head = -(uintptr_t)d & 7u;
        for (; k < head; ++k) d[k] = s[k];
        k += past_copy(d + k, s + k, bytes - k);
    }
#endif
    for (; k + sizeof(v) <= bytes; k += sizeof(v)) {
        for (unsigned i = 0; i < 16u; ++i) __builtin_memcpy(&v[i], s + k + 4u * i, 4);
        for (unsigned i = 0; i < 16u; ++i) __builtin_memcpy(d + k + 4u * i, &v[i], 4);
    }
    return k;
}
static uint32_t F32_CODE(f32_copy_blocks)(uint8_t *d, const uint8_t *s, uint32_t bytes) { return f32_copy_body(d, s, bytes); }
static uint32_t F32_PAGED(f32p_copy_blocks)(uint8_t *d, const uint8_t *s, uint32_t bytes) { return f32_copy_body(d, s, bytes); }
#if F32_PAST_PAGES      /* (memory by either address) */
#define F32_SAME_CHIP(d, s) (!IS_NEAR(d) && !IS_NEAR(s) && PHYSICAL(d) < 0x1000000u && ((uintptr_t)(d) >> 24 == (uintptr_t)(s) >> 24 || (uintptr_t)(d) - (uintptr_t)(s) + 0x1000000u - PAST_ALIAS < 0x2000000u || (uintptr_t)(s) - (uintptr_t)(d) + 0x1000000u - PAST_ALIAS < 0x2000000u))
#else
#define F32_SAME_CHIP(d, s) ((uintptr_t)(d) >> 24 == (uintptr_t)(s) >> 24)
#endif
/* MOVS of a block that does not start within what it is copied from; near: fast32p asks, and is there */
static inline __attribute__((always_inline)) void f32_copy(uint8_t *d, const uint8_t *s, uint32_t bytes, bool near)
{
    uint32_t k = 0;
    if (bytes >= 64u && F32_SAME_CHIP(d, s))
        k = near ? f32p_copy_blocks(d, s, bytes) : f32_copy_blocks(d, s, bytes);
    if (!(d < s && d + 4 > s))
        for (; k + 4u <= bytes; k += 4u) {
            uint32_t v;
            __builtin_memcpy(&v, s + k, 4);
            __builtin_memcpy(d + k, &v, 4);
        }
    for (; k < bytes; ++k) d[k] = s[k];
}

static bool f32_elements(uint32_t opcode, uint32_t rep, uint32_t size, uint32_t count, uint32_t n);
/* MOVS, STOS, LODS, CMPS, SCAS with ESI, EDI, ECX: up to max elements. True
 * when the instruction is complete. */
static inline __attribute__((always_inline)) bool f32_blocks(uint32_t opcode, uint32_t rep, uint32_t wide, uint32_t max)
{
    CPU *const c = active_cpu;
#define active_cpu c
    const uint32_t size = opcode & 1u ? wide : 1u;
    const uint32_t kind = opcode & 0xFEu;
    const uint32_t count = rep ? dwordregs[regcx] : 1u;
    if (!count)
        return true;
    const uint32_t ds = DS_BASE, es = ES_BASE;      /* (DS has one only in 16-bit code) */
    const uint32_t si = ds + dwordregs[regsi], di = es + dwordregs[regdi];     /* (linear) */
    const uint32_t n = count < max ? count : max;
    const uint32_t bytes = n * size;

    if (!df && (kind == 0xA4 || kind == 0xAA)) {
        uint8_t *const d = f32_direct(di, bytes);
        const uint8_t *s = NULL;
        uint32_t moved = 0;
        if (d && kind == 0xAA) {
            uint32_t v = accumulator((uint8_t)size);
            if (size == 1u) v *= 0x01010101u;
            else if (size == 2u) v *= 0x00010001u;
            f32_fill(d, v, bytes);
            moved = bytes;
        } else if (d && !(di > si && di < si + bytes) && (s = f32_direct(si, bytes))) {
            f32_copy(d, s, bytes, false);
            moved = bytes;
        } else if (!d && kind == 0xA4 && n > 1u && di - 0xA0000u < 0x10000u) {
            /* the device takes the block at once, or whole elements of a part of it */
            moved = pc_guest_video_copy(si, di, bytes) & ~(size - 1u);
        }
        if (moved) {
            JIT32_NOTE(di, moved);
            if (kind == 0xA4) dwordregs[regsi] = si + moved - ds;
            dwordregs[regdi] = di + moved - es;
            if (!rep) return true;
            dwordregs[regcx] = count - moved / size;
            return moved == count * size;
        }
    }
    return f32_elements(opcode, rep, size, count, n);
#undef active_cpu
}
bool F32_CODE(f32_string)(uint32_t opcode, uint32_t rep, uint32_t wide, uint32_t max) { return f32_blocks(opcode, rep, wide, max); }  /* fast16 */
bool F32_FLAT(f32_string_near)(uint32_t opcode, uint32_t rep, uint32_t wide, uint32_t max) { return f32_blocks(opcode, rep, wide, max); }
/* n of count elements, one by one */
static bool F32_CODE(f32_elements)(uint32_t opcode, uint32_t rep, uint32_t size, uint32_t count, uint32_t n)
{
    CPU *const c = active_cpu;
#define active_cpu c
    const uint32_t kind = opcode & 0xFEu, ds = DS_BASE, es = ES_BASE;
    const int32_t step = df ? -(int32_t)size : (int32_t)size;
    uint32_t si = ds + dwordregs[regsi], di = es + dwordregs[regdi];     /* (linear) */
    bool stop = false;
    uint32_t a = 0, b = 0, done = 0;
    while (done < n && !stop) {
        ++done;
        switch (kind) {
            case 0xA4:
                write_sized(di, read_sized(si, (uint8_t)size), (uint8_t)size);
                si += step;
                di += step;
                break;
            case 0xAA:
                write_sized(di, accumulator((uint8_t)size), (uint8_t)size);
                di += step;
                break;
            case 0xAC:
                set_accumulator(read_sized(si, (uint8_t)size), (uint8_t)size);
                si += step;
                break;
            default:
                if (kind == 0xA6) {
                    a = read_sized(si, (uint8_t)size);
                    si += step;
                } else {
                    a = accumulator((uint8_t)size);
                }
                b = read_sized(di, (uint8_t)size);
                di += step;
                stop = rep && (rep == 1u ? a != b : a == b);
                break;
        }
    }
    if (kind == 0xA6 || kind == 0xAE)
        compare_sized(a, b, (uint8_t)size);
    dwordregs[regsi] = si - ds;
    dwordregs[regdi] = di - es;
    if (rep)
        dwordregs[regcx] = count - done;
    return stop || count == done;
#undef active_cpu
}

/* One instruction that neither fast32 nor fast16 takes, as run_instructions()
 * does it, but without that loop: it is in flash, and a handler of an
 * interrupt with its DOS extender has dozens of these. exec386() has the most
 * of them. How many it did: 0, 1, or up to max elements of REP MOVS and STOS. */
#define F32_REP 256u            /* (an IRQ waits for them) */
uint32_t f32_rep(CPU *c, uint32_t opcode, uint32_t max);
static uint32_t F32_HOT(f32_step)(CPU *c, uint32_t max)
{
    const bool shadow = c->i286_irq_shadow;
    if (c->native_done || halted || tf || XLAT_CUT_PENDING() || (c->intr && ifl && !shadow)) return 0;
    const uint32_t ip = XRIP_IP;
    firstip = ip;                               /* (with paging the opcode can fault) */
    first_esp = dwordregs[regsp];
    reptype = 0;
    segoverride = 0;
    opsize32 = addrsize32 = code32;
    useseg = DS_BASE;
    uint8_t opcode;
    for (;;) {
        unsigned segment;
        opcode = getmem8(CS_BASE, XRIP_IP);
        StepIP(1);
        switch (opcode) {
        case 0x66: opsize32 = !code32; continue;
        case 0x67: addrsize32 = !code32; continue;
        case 0x26: segment = reges; break;
        case 0x2E: segment = regcs; break;
        case 0x36: segment = regss; break;
        case 0x3E: segment = regds; break;
        case 0x64: segment = regfs; break;
        case 0x65: segment = reggs; break;
        case 0xF2: case 0xF3: reptype = opcode - 0xF1u; continue;
        default: goto decoded;
        }
        useseg = segment_base[segment];
        segoverride = 1;
    }
decoded:
    c->i286_irq_shadow = false;
    pending_trap = false;
    ++retired;                                  /* (a fault does not come back) */
    if (reptype) {
        const uint8_t kind = opcode & 0xFEu;
        if (kind != 0xA4 && kind != 0xAA) goto not_here;
        max = f32_rep(c, opcode, max < F32_REP ? max : F32_REP);
        retired += max - 1u;
        return max;
    }
    switch (opcode) {
    case 0x0F: {
        const uint8_t second = getmem8(CS_BASE, XRIP_IP);
        if (second == 0xFFu || (second == 0x22u && !fast32_keeps())) break;     /* what may take this code away */
        if ((second & 0xF6u) != 0xA0u) {
            if (!((opsize32 | addrsize32) && exec386(opcode, 1))) op_0f();
            return 1u;
        }
        /* PUSH and POP of FS and GS */
        StepIP(1);
        const unsigned segment = second & 8u ? reggs : regfs;
        if (second & 1u) load_segment(segment, opsize32 ? (uint16_t)pop32() : pop());
        else if (opsize32) push32(segregs[segment]);
        else push(segregs[segment]);
        return 1u;
    }
    case 0x8C:
        if (opsize32) break;
        modregrm();
        if (reg > reggs) cpu_fault(6);
        else writerm16(rm, segregs[reg]);
        return 1u;
    case 0x8E:
        modregrm();
        if (reg > reggs || reg == regcs) {
            cpu_fault(6);
            return 1u;
        }
        load_segment(reg, readrm16(rm));
        if (reg == regss) c->i286_irq_shadow = true;
        return 1u;
    case 0x90: return 1u;
    case 0xFA: case 0xFB:
        if (cpl > iopl) raise_fault(13, 0);
        if (opcode == 0xFB && !ifl) c->i286_irq_shadow = true;
        ifl = opcode & 1u;
        return 1u;
    case 0x6C: case 0x6D: case 0x6E: case 0x6F:
    case 0xF0: break;
    default:
        if (!(opsize32 | addrsize32)) break;
        if (exec386(opcode, 1)) return 1u;
        /* 16-bit operands behind 32-bit addresses, or the other way round */
        if (opcode == 0x89 || opcode == 0x8B) {
            modregrm();
            if (opcode == 0x89) writerm16(rm, getreg16(reg));
            else putreg16(reg, readrm16(rm));
            return 1u;
        }
        if ((opcode & 0xFEu) == 0xF6u && !(getmem8(CS_BASE, XRIP_IP) & 0x38u)) {
            modregrm();                         /* TEST */
            if (opcode & 1u) {
                const uint32_t value = readrm16(rm);
                logic_flags(16, value & getmem16(CS_BASE, XRIP_IP));
                StepIP(2);
            } else {
                const uint32_t value = readrm8(rm);
                logic_flags(8, value & getmem8(CS_BASE, XRIP_IP));
                StepIP(1);
            }
            return 1u;
        }
    }
not_here:
    --retired;
    c->i286_irq_shadow = shadow;
    XRIP_IP = ip;
    return 0;
}

#include "fast32p.inl"

/* The same for fast16 on 16-bit protected-mode code. I/O and CLI: see
 * f16_tables(). With a 32-bit stack (DOS extenders: the way of an IRQ) it still
 * counts in SP, from f16.stack, and SP must not leave the 64 KB: not near
 * their ends, F16_STACK_BATCH instructions at a time. */
#define F16_STACK_BATCH 64u
static bool f16_all_low(void)
{
    const uint32_t *const base = segment_base;
    return !(f16_beyond(base[regcs]) | f16_beyond(base[regds]) | f16_beyond(base[reges]) | f16_beyond(base[regfs]) |
             f16_beyond(base[reggs]) | f16_beyond(f16_stack()) | f16_beyond(gdtr.base) | f16_beyond(ldtr.base)) && f32p_low_there();
}
static inline __attribute__((always_inline)) bool f16_protected_ready(const CPU *c)
{
    return !(code32 | v86 | tf | halted | pending_trap | c->i286_irq_shadow) && a20_enabled &&
           (!stack32 || XRIP_SP - 0x1000u < 0xE000u) &&
           extended_memory == fast_memory + 0x100000u &&
           (cr0 & CR0_PG ? f16_all_low() : fast_memory_size == F16_LIMIT && extended_memory_size > 0x10000u);
}
