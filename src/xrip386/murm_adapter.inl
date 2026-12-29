/* Host side of the pico-286 CPU port. CPU's ABI prefix is shared directly
 * with native BIOS and DOS. The interpreter's hidden state belongs to the
 * one guest CPU instantiated by pc_new(). */
#include "../bios/bios.h"

static bool open_bus(uint32_t address)
{
    return address >= phys_mem_size && !VGA_WINDOW(address);
}

static uint8_t __time_critical_func(physical_read_byte)(uint32_t address)
{
    return open_bus(address) ? 0xff : pload8(address);
}

static XRIP_RARE_FN void physical_write_byte(uint32_t address, uint8_t value)
{
    if (!open_bus(address))
        pstore8(address, value);
}

/* Split at unaligned accesses so VGA, EMS, and the top of RAM are decoded
 * for each byte when an operand crosses an address-window boundary. */
#define PHYSICAL_WIDE(bits, type)                                               \
static type __time_critical_func(bus_read##bits)(uint32_t address)          \
{                                                                               \
    if (!(address & (sizeof(type) - 1u)))                                       \
        return open_bus(address) ? (type)~0u : pload##bits(address);              \
    type value = 0;                                                             \
    for (unsigned byte = 0; byte < sizeof(type); ++byte)                          \
        value |= (type)physical_read_byte(address + byte) << (byte * 8);         \
    return value;                                                               \
}                                                                               \
static void __time_critical_func(bus_write##bits)(uint32_t address, type value) \
{                                                                               \
    if (!(address & (sizeof(type) - 1u))) {                                     \
        if (!open_bus(address)) pstore##bits(address, value);                    \
        return;                                                                 \
    }                                                                           \
    for (unsigned byte = 0; byte < sizeof(type); ++byte)                          \
        physical_write_byte(address + byte, (uint8_t)(value >> (byte * 8)));     \
}

PHYSICAL_WIDE(16, uint16_t)
PHYSICAL_WIDE(32, uint32_t)
#undef PHYSICAL_WIDE

static bool dispatch_int_hook(uint8_t vector)
{
    cpu_int_hook_t *hook = active_cpu->int_hooks[vector];
    if (!hook || protected_mode)
        return false;
    flags_now();
    const uint32_t saved_ip = firstip, saved_esp = first_esp;
    active_cpu->ip = active_cpu->next_ip = XRIP_IP;
#if XLAT_STREAM_TRACE
    const uint32_t st_t0 = stream_trace_now(), st_eax = dwordregs[regax];
    const uint32_t st_at = CS_BASE + XRIP_IP;
    stream_trace_native_enter();
#endif
    const bool handled = hook->handler(active_cpu, hook->opaque);
#if XLAT_STREAM_TRACE
    stream_trace_native_leave();
    ST_REC(ST_NATIVE, vector, 0u, st_at, st_eax, stream_trace_now() - st_t0,
           handled ? 0u : 1u, dwordregs[regax]);
#endif
    XRIP_IP = active_cpu->next_ip;
    firstip = saved_ip;
    first_esp = saved_esp;
    return handled;
}

static XRIP_RARE_FN void real_interrupt(uint8_t vector)
{
#if XLAT_STREAM_TRACE
    st_int(vector);     /* not while an IRQ is being delivered */
#endif
#if XLAT_WORKLOAD_PROFILE
    if (!wl_delivering)
        workload_int(vector, wl_mode());
#endif
    if (dispatch_int_hook(vector))
        return;
    const uint32_t destination = mem_read32(idtr.base + vector * 4u);
    push(makeflagsword());
    push(XRIP_CS);
    push(XRIP_IP);
    load_segment(regcs, destination >> 16);
    XRIP_IP = (uint16_t)destination;
    ifl = tf = false;
}

/* ---- INTs of a protected mode program that a native handler can take ----
 * A DPMI host (DOS/4GW, CWSDPMI) goes to real mode and back for them, 180
 * thousand clocks of its code with DOS/4GW, and many games ask for the mouse,
 * or change the bank of an SVGA mode, several times a frame. Only functions
 * that look at nothing but registers and run no guest code. */
static bool native_takes(uint8_t vector, uint32_t eax)
{
    const uint32_t ax = eax & 0xFFFFu;
    if (vector == 0x33) return (ax >= 3u && ax <= 6u) || ax == 0x0Bu;   /* where, which buttons, how far */
    /* The bank; and 1 to 3, 5 to 0Fh: the cursor, the page, scrolling, a
     * character, a pixel, the mode. (Those from 10h on can be errors, and tell
     * that on the stack of real mode.) */
    return vector == 0x10 && (ax == 0x4F05u || (ax >= 0x0100u && ax < 0x1000u && ax >> 8 != 4u));
}
/* Would it come to our stub in real mode? */
static bool native_vector(uint8_t vector)
{
    uint32_t to = pload32(vector * 4u);
    uint32_t at = (to >> 16 << 4) + (uint16_t)to;
    if (at != NATIVE_BIOS_STUB_PHYS + vector * NATIVE_BIOS_STUB_SIZE && pload8(at) == 0xEAu) {                          /* (where a PC has INT 10h: a JMP to it) */
        to = pload32(at + 1u);
        at = (to >> 16 << 4) + (uint16_t)to;
    }
    return at == NATIVE_BIOS_STUB_PHYS + vector * NATIVE_BIOS_STUB_SIZE && !active_cpu->int_hooks[vector];
}
bool cpu_native_vector(const CPU *cpu, uint8_t vector)
{
    return !cpu->bios && !protected_mode && native_vector(vector);
}
/* The vector in protected mode is as the host set it: its entries follow each
 * other at the same distance. */
static bool native_not_hooked(uint8_t vector)
{
    if ((vector + 2u) * 8u + 7u > idtr.limit) return false;
    uint32_t selector[5], offset[5];
    for (unsigned k = 0; k < 5; ++k) {
        const uint32_t at = idtr.base + (vector - 2u + k) * 8u, low = system_read32(at), high = system_read32(at + 4u);
        selector[k] = low >> 16;
        offset[k] = (low & 0xFFFFu) | (high & 0xFFFF0000u);
    }
    for (unsigned k = 0; k < 3; k += 2) {
        const uint32_t step = offset[k + 1u] - offset[k];
        if (step - 1u < 64u && offset[k + 2u] - offset[k + 1u] == step && selector[k] == selector[k + 1u] && selector[k] == selector[k + 2u])
            return true;
    }
    return false;
}
static XRIP_RARE_FN bool native_interrupt(uint8_t vector)
{
    if (v86_ran || active_cpu->bios || !protected_mode) return false;
    uint32_t call[8], own[8];                           /* DPMI's EDI ESI EBP - EBX EDX ECX EAX */
    uint32_t at = 0;
    const bool simulated = vector == 0x31;              /* AX=0300h: BL is the INT, ES:(E)DI its registers */
    if (simulated) {
        if ((uint16_t)dwordregs[regax] != 0x0300u || (!code32 && dwordregs[regdi] >> 16) || !(segregs[reges] & ~3u)) return false;
        vector = (uint8_t)dwordregs[regbx];
        if (vector != 0x33 && vector != 0x10) return false;
        at = segment_base[reges] + dwordregs[regdi];
        call[7] = mem_read32(at + 28u);
        if (!native_takes(vector, call[7]) || !native_vector(vector)) return false;
        for (unsigned k = 0; k < 7; ++k) call[k] = mem_read32(at + k * 4u);
    } else if (!native_takes(vector, dwordregs[regax]) || !native_vector(vector) || !native_not_hooked(vector)) {
        return false;
    }
    flags_now();
    const uint32_t flags = x86_flags.value;
    if (simulated)
        for (unsigned k = 0; k < 8; ++k) {
            own[k] = dwordregs[k];
            if (k != regsp) dwordregs[k] = call[7u - k];
        }
    const uint32_t ip = XRIP_IP;
    active_cpu->ip = active_cpu->next_ip = ip;
#if FAST16_STATS
    uint32_t stat_t0;
    const uint64_t noted = f16_native_begin(&stat_t0);
#endif
    rp2350_bios_handler(active_cpu, vector);
#if FAST16_STATS
    f16_native_end(vector, 0, stat_t0, noted);
#endif
    XRIP_IP = ip;
    x86_flags.value = flags;
    if (simulated) {
        uint32_t changed = 0;
        for (unsigned k = 0; k < 8; ++k) {
            const uint32_t now = dwordregs[k];
            dwordregs[k] = own[k];
            if (k == regsp || now == call[7u - k]) continue;
            call[7u - k] = now;
            changed |= 1u << (7u - k);
        }
        for (unsigned k = 0; k < 8; ++k)                /* (a page fault here: all of it again) */
            if (changed >> k & 1u) mem_write32(at + k * 4u, call[k]);
        x86_flags.bits.CF = 0;
    }
    return true;
}

static bool bios_escape_impl(uint8_t id, bool leaf)
{
    (void)leaf;
    /* Native BIOS stubs live at guest physical addresses, including the
     * sentinel used by nested BIOS and DOS far calls. */
    if (active_cpu->bios || protected_mode)
        return false;
    uint32_t address = CS_BASE + firstip;
    if (cr0 & CR0_PG)
        address = translate(address, false);
    const uint32_t stub = address - NATIVE_BIOS_STUB_PHYS;
    const bool in_table = stub < 256u * NATIVE_BIOS_STUB_SIZE &&
                          stub % NATIVE_BIOS_STUB_SIZE == 0;
    if (in_table ? id != stub / NATIVE_BIOS_STUB_SIZE
                 : address != NATIVE_BIOS_CALLBACK_PHYS || id != 0xff)
        return false;

    flags_now();
    const uint32_t saved_ip = firstip, saved_esp = first_esp;
    active_cpu->ip = active_cpu->next_ip = firstip;
#if XLAT_STREAM_TRACE
    const uint32_t st_t0 = stream_trace_now(), st_eax = dwordregs[regax];
    stream_trace_native_enter();
#endif
#if FAST16_STATS
    uint32_t stat_t0;
    const uint8_t stat_ah = (uint8_t)(dwordregs[regax] >> 8);
    const uint64_t noted = f16_native_begin(&stat_t0);
#endif
    const bool iret = rp2350_bios_handler(active_cpu, id);
#if FAST16_STATS
    f16_native_end(id, stat_ah, stat_t0, noted);
#endif
#if XLAT_STREAM_TRACE
    stream_trace_native_leave();
    ST_REC(ST_ESC, id, 0u, address, st_eax, stream_trace_now() - st_t0, 0, 0);
#endif
    XRIP_IP = active_cpu->next_ip;
    firstip = saved_ip;
    first_esp = saved_esp;
    if (iret)
        interrupt_return(false);
    return true;
}

static bool bios_escape(uint8_t id)
{
    return bios_escape_impl(id, false);
}

static void reset86(void)
{
    reset_protected_mode();
    nf_memset(active_cpu->gprx, 0, sizeof(active_cpu->gprx));
    nf_memset(segregs, 0, sizeof(segregs));
    nf_memset(segment_base, 0, sizeof(segment_base));
    nf_memset(debug_registers, 0, sizeof(debug_registers));
    cr2 = cr3 = 0;
    flush_tlb();
    flags_op = 0;
    x86_flags.value = 2u;
    supervisor_access = 0;
    active_cpu->intr = false;
    active_cpu->i286_irq_shadow = false;
    active_cpu->native_done = false;
    active_cpu->excno = 0;
    halted = pending_trap = false;
    XRIP_DX = 0x2308;
    load_segment(regcs, 0xf000);
    active_cpu->ip = active_cpu->next_ip = XRIP_IP = 0xfff0;
}

void xrip_reset_cpu(CPU *cpu)
{
    active_cpu = cpu;
    reset86();
}

#if XLAT
#include "../fdos/xlat/xlat.h"
#include "../sram9.h"
#include "hardware/structs/timer.h"   /* timer_hw->timerawl: time_us_32(), get_uticks() */

static uint8_t xlat_no_irq;   /* stays 0; RAM, read by generated code */
static xlat_rt_t xlat_state;
/* xlat_state is in use: a native handler run by an interpreted instruction
 * may run nested bursts; those stay in XRIP. */
static bool xlat_busy;
/* This burst ran translated code (statistics). */
static bool xlat_burst_native;
/* After this many consecutive cuts without a region, XRIP keeps the burst. */
#define XLAT_CUT_MISSES 4u
static uint8_t xlat_cut_misses;

/* Translated execution needs real mode with 16-bit code and stack, no trap,
 * no HLT, no IRQ shadow, no pending IRQ with IF set, direct fast memory. */
/* The machine mode translated code runs in: stays so for the burst. */
static __force_inline bool xlat_real_mode_ok(const CPU *cpu, uint32_t ip)
{
    return !(protected_mode || (cr0 & CR0_PE) || code32 || stack32 || !fast_memory_size || tf ||
             cpu->native_done || ip > 0xffffu) &&
           /* plain real-mode segments: translated code takes selector = base >> 4 */
           segment_base[reges] == (uint32_t)segregs[reges] << 4 &&
           segment_base[regcs] == (uint32_t)segregs[regcs] << 4 &&
           segment_base[regss] == (uint32_t)segregs[regss] << 4 &&
           segment_base[regds] == (uint32_t)segregs[regds] << 4;
}

static __time_critical_func() bool xlat_mode_ok(const CPU *cpu)
{
    return xlat_real_mode_ok(cpu, XRIP_IP);
}

/* XRIP must run the next instruction first (an IRQ to take, the STI / MOV SS
 * shadow, HLT, a trap): over after an instruction or the ISR. */
static __time_critical_func() bool xlat_moment_ok(const CPU *cpu)
{
    return !(halted || pending_trap || cpu->i286_irq_shadow || (cpu->intr && ifl));
}

static __time_critical_func() bool xlat_state_ok(const CPU *cpu)
{
    return xlat_mode_ok(cpu) && xlat_moment_ok(cpu);
}

/* ES and DS loaded by translated code (rt->seg_base) become XRIP's, and CS
 * after a far CALL / JMP / RETF there (rt->cs). */
static __time_critical_func() inline void xlat_segs_to_xrip(const xlat_rt_t *rt)
{
    if (segregs[regcs] != rt->cs)
        load_segment(regcs, rt->cs);
    if (segment_base[reges] != rt->seg_base[0])
        load_segment(reges, (uint16_t)(rt->seg_base[0] >> 4));
    if (segment_base[regds] != rt->seg_base[3])
        load_segment(regds, (uint16_t)(rt->seg_base[3] >> 4));
}

/* Called by translated code (xlat.h) for an x87 instruction or FWAIT, as
 * xrip_fpu() and op 9B: fpu.c with the operand decoded at translation and
 * its linear address checked by the code. The forms are those fpu.c does
 * without cpu_setexc (no fault_point here). 0: XRIP must do it (#NM). */
uint32_t __time_critical_func(xlat_rt_fpu)(xlat_rt_t *rt, uint32_t ctl, uint32_t addr)
{
    (void)rt;
    if (ctl & XLAT_FPU_WAIT)
        return (cr0 & 0x0a) != 0x0a;
    if (cr0 & 0x0c)
        return 0;
    if (xlat_stack_free() < XLAT_STACK_NEEDED)
        return 0;
    CPU *const cpu = active_cpu;    /* rt->gpr is cpu->gprx: FNSTSW AX */
    if (!cpu->fpu)
        return 1;
    const int op = (int)(ctl & 7u), group = (int)((ctl >> 3) & 7u);
    if (ctl & XLAT_FPU_MEM)
        fpu_exec2(cpu->fpu, cpu, true, op, group, 0, addr);
    else
        fpu_exec1(cpu->fpu, cpu, op, group, (ctl >> 6) & 7u);
    return 1;
}

/* Safe I/O does not dirty the translation cache. STI publishes its
 * shadow before returning to XRIP at the following guest instruction. */
uint32_t __time_critical_func(xlat_rt_io)(xlat_rt_t *rt, uint32_t ctl, uint32_t value)
{
    CPU *const cpu = active_cpu;
    if (ctl & (XLAT_IO_CLI | XLAT_IO_STI | XLAT_IO_SET_IF)) {
        const bool enable = (ctl & XLAT_IO_STI) ||
                            ((ctl & XLAT_IO_SET_IF) && value);
        const bool shadow = (ctl & XLAT_IO_STI) && !(rt->eflags & 0x200u);
        rt->eflags = (rt->eflags & ~0x200u) | (enable ? 0x200u : 0u);
        xlat_irq_source(rt, enable ? (const volatile uint8_t *)&cpu->intr : &xlat_no_irq, true);
        if (shadow)
            cpu->i286_irq_shadow = true;
        return XLAT_IO_DONE | ((shadow || *rt->intr) ? XLAT_IO_BOUNDARY : 0u);
    }
    if (xlat_stack_free() < XLAT_STACK_NEEDED)
        return 0;
    const uint16_t port = (uint16_t)ctl;
    const bool word = (ctl >> 16 & 0xfu) == 2u;
    if (ctl & XLAT_IO_OUT) {
        if (!pc_xlat_safe_out(cpu->cb.io, port, word))
            return 0;   /* synchronized XRIP handles DMA etc., no side effects yet */
        if (word)
            cpu->cb.io_write16(cpu->cb.io, port, (uint16_t)value);
        else
            cpu->cb.io_write8(cpu->cb.io, port, (uint8_t)value);
        return XLAT_IO_DONE | (*rt->intr ? XLAT_IO_BOUNDARY : 0u);
    }
    return XLAT_IO_DONE | (word ? (uint32_t)portin16(port) : (uint32_t)(uint8_t)portin(port));
}

/* Decoded scalar reads use precisely the memory functions of readrm8/16/32.
 * They need no GPR spill, segment reload or decoder. */
uint32_t __time_critical_func(xlat_bus_read)(uint32_t address, unsigned bytes)
{
    ++xlat_stats.bus_read;
    return bytes == 1 ? mem_read8(address) : bytes == 2 ? mem_read16(address) : mem_read32(address);
}

/* Only the VGA aperture is admitted by xlat_rt_string_fast. These are
 * exactly the physical bus callbacks used by XRIP for that aperture. */
uint32_t xlat_vga_read(uint32_t address, unsigned bytes)
{
    return bytes == 1 ? read86(address) : bytes == 2 ? readw86(address) : readdw86(address);
}

void __time_critical_func(xlat_vga_write)(uint32_t address, uint32_t value, unsigned bytes)
{
    if (bytes == 1)
        write86(address, (uint8_t)value);
    else if (bytes == 2)
        writew86(address, (uint16_t)value);
    else
        writedw86(address, value);
}

/* xlat.h: code at linear is in the direct guest memory (conventional
 * memory, or upper memory / ROM / HMA where far_direct_at() reaches it at
 * the same offset of fast_memory). */
bool __time_critical_func(xlat_code_direct)(uint32_t linear, uint32_t len)
{
    if (!len || !fast_memory_size)
        return len == 0;
    if (linear < fast_memory_size)
        return linear + len <= fast_memory_size;
    /* Not the system BIOS segment: its native stubs (NATIVE_BIOS_STUB_PHYS)
     * and the callback sentinel (NATIVE_BIOS_CALLBACK_PHYS) are escapes
     * XRIP recognises by address. */
    if (linear < 0x100000u && linear + len > 0xF0000u)
        return false;
    return linear + len > linear && far_direct_at(linear, len - 1u) == fast_memory + linear;
}

/* rt->umb_room: the upper memory far_direct_at() reaches at fast_memory +
 * linear from XLAT_UMB_BASE on, up to the EMS page frame if there is one. */
static uint32_t xlat_umb_room(void)
{
#if defined(NO_PAGING)
    if (!fast_memory_size || phys_mem_size < 0x100000u)
        return 0;
#if EMULATE_LTEMS
    const uint32_t end = EMS_START > XLAT_UMB_BASE ? (uint32_t)EMS_START : 0x100000u;
#else
    const uint32_t end = 0x100000u;
#endif
    return end > XLAT_UMB_BASE + XLAT_UMB_MARGIN ? end - XLAT_UMB_BASE - XLAT_UMB_MARGIN : 0;
#else
    return 0;
#endif
}

/* Shared entry for INT and far-transfer misses: follow at most one
 * actual ROM JMP FAR, then a verified native escape. Never infer the
 * destination from the original INT vector or bypass a guest ISR. */
typedef struct {
    uint16_t cs, ip;
    uint8_t id;
    bool jump;
} xlat_leaf_t;

static bool SRAM9_FN(xlat_leaf_target)(CPU *cpu, xlat_leaf_t *leaf)
{
    const uint32_t address = CS_BASE + XRIP_IP;
    if (cpu->bios || !xlat_state_ok(cpu) ||
        address < 0xf0000u || address >= 0x100000u)
        return false;
    leaf->cs = XRIP_CS;
    leaf->ip = (uint16_t)XRIP_IP;
    leaf->jump = getmem8(CS_BASE, XRIP_IP) == 0xea;
    if (leaf->jump) {
        if (XRIP_IP > 0xfffbu || address > 0xffffbu)
            return false;
        leaf->ip = getmem16(CS_BASE, XRIP_IP + 1u);
        leaf->cs = getmem16(CS_BASE, XRIP_IP + 3u);
    }
    const uint32_t base = (uint32_t)leaf->cs << 4;
    const uint32_t stub = base + leaf->ip - NATIVE_BIOS_STUB_PHYS;
    if (stub >= 256u * NATIVE_BIOS_STUB_SIZE ||
        stub % NATIVE_BIOS_STUB_SIZE || leaf->ip > 0xfffdu)
        return false;
    leaf->id = (uint8_t)(stub / NATIVE_BIOS_STUB_SIZE);
    return bios_xlat_can_dispatch(cpu, leaf->id) &&
           getmem8(base, leaf->ip) == 0x0f &&
           getmem8(base, leaf->ip + 1u) == 0xff &&
           getmem8(base, leaf->ip + 2u) == leaf->id;
}

static inline void xlat_prepare_insn(void)
{
    firstip = XRIP_IP;
    first_esp = dwordregs[regsp];
    reptype = segoverride = 0;
    opsize32 = addrsize32 = false;
    useseg = DS_BASE;
    pending_trap = false;
}

static inline void xlat_begin_insn(void)
{
    xlat_prepare_insn();
    ++retired;
}

static unsigned SRAM9_FN(xlat_leaf_run)(CPU *cpu, const xlat_leaf_t *leaf)
{
    unsigned steps = 1;
    if (leaf->jump) {
        xlat_begin_insn();
        load_segment(regcs, leaf->cs);
        XRIP_IP = leaf->ip;
        /* A far JMP with IF set does not inhibit an IRQ at its target. */
        if (!xlat_state_ok(cpu))
            return steps;
        ++steps;
    }
    xlat_begin_insn();
    StepIP(3);
    bios_escape_impl(leaf->id, true);
    xlat_stats.int_leaf++;
    return steps;
}

static unsigned __time_critical_func(xlat_direct_int)(CPU *cpu, uint8_t vector, uint32_t len)
{
    xlat_begin_insn();
    StepIP(len);
    const bool hooked = cpu->int_hooks[vector] != NULL;
    intcall86(vector);
    xlat_leaf_t leaf;
    if (!hooked && xlat_leaf_target(cpu, &leaf))
        return 1u + xlat_leaf_run(cpu, &leaf);
    return 1u;
}

static inline void xlat_load_guest(const xlat_rt_t *rt)
{
    XRIP_IP = rt->ip;
    flags_result = rt->lazy_result;
    flags_dst = rt->lazy_dst;
    flags_src = rt->lazy_src;
    flags_op = rt->lazy_op;
    flags_cf = rt->lazy_cf;
    x86_flags.value = rt->eflags;
    xlat_segs_to_xrip(rt);
}

static inline uint32_t xlat_save_guest(xlat_rt_t *rt, CPU *cpu)
{
    rt->ip = XRIP_IP;
    rt->lazy_result = flags_result;
    rt->lazy_dst = flags_dst;
    rt->lazy_src = flags_src;
    rt->lazy_op = flags_op;
    rt->lazy_cf = flags_cf;
    rt->eflags = x86_flags.value;
    rt->seg_base[0] = segment_base[reges];
    rt->seg_base[2] = segment_base[regss];
    rt->seg_base[3] = segment_base[regds];
    xlat_irq_source(rt, ifl ? (const volatile uint8_t *)&cpu->intr : &xlat_no_irq, true);
    const bool changed_cs = segregs[regcs] != rt->cs ||
                            segment_base[regcs] != rt->seg_base[1];
    const bool can_continue = fast_memory_size == rt->mem_size && xlat_state_ok(cpu);
    const bool valid = !can_continue || xlat_region_still_valid(rt);
    /* Publish CS even on STOP; the caller must not restore the old CS. */
    rt->cs = segregs[regcs];
    rt->seg_base[1] = segment_base[regcs];
    if (!can_continue || !valid ||
        (rt->wall_deadline && (int32_t)(*rt->clock - rt->wall_deadline) >= 0))
        return 0;
    if (changed_cs) {
        rt->ip &= 0xffffu;
        return 2;
    }
    return 1;
}

/* The trampoline has returned: GPRs, including SP, are already spilled.
 * Nonblocking audited ROM entries can continue in the same xlat_run. */
bool xlat_try_native_escape(xlat_rt_t *rt)
{
    CPU *const cpu = active_cpu;
    if (xlat_stack_free() < XLAT_STACK_NEEDED)
        return false;
    xlat_load_guest(rt);
    xlat_leaf_t leaf;
    if (!xlat_leaf_target(cpu, &leaf))
        return false;
    void *context[5];
    void **const outer_fault_point = fault_point;
    fault_point = context;
    unsigned steps;
    if (__builtin_setjmp(context)) {
        deliver_fault();
        steps = 1;
    } else {
        steps = xlat_leaf_run(cpu, &leaf);
    }
    fault_point = outer_fault_point;
    rt->budget -= (int32_t)steps;
    rt->exit_kind = xlat_save_guest(rt, cpu) ? XLAT_EXIT_BRANCH : XLAT_EXIT_STOP;
    xlat_stats.rom_dispatch++;
    return true;
}

/* The trampoline has already spilled registers. Dispatch a short,
 * dynamically generated INT/RETF without building a region for its stack
 * bytes. Execute RETF only when the actual INT returned to the same CS:IP
 * and the instruction is still CB. A guest ISR or hook is never bypassed. */
bool xlat_try_native_thunk(xlat_rt_t *rt, unsigned kind)
{
    CPU *const cpu = active_cpu;
    const uint32_t key = (uint32_t)rt->cs << 16 | (uint16_t)rt->ip;
    if (!kind || xlat_thunk_kind(rt, key) != kind ||
        xlat_stack_free() < XLAT_STACK_NEEDED)
        return false;
    const uint16_t cs = rt->cs, ip = (uint16_t)rt->ip;
    const uint32_t linear = rt->seg_base[1] + ip;
    const uint8_t vector = kind == 1u ? rt->mem[linear + 1u] : 0;
    if (kind == 1u && vector == 0x21u && ((rt->gpr[0] >> 8) & 0xffu) == 0x4bu)
        return false;  /* EXEC must unwind first */
    xlat_load_guest(rt);
    if (!xlat_state_ok(cpu))
        return false;
    void *context[5];
    void **const outer_fault_point = fault_point;
    fault_point = context;
    if (__builtin_setjmp(context)) {
        deliver_fault();
        --rt->budget;
    } else {
        if (kind == 1u) {
            ++xlat_stats.thunk_int;
            ++xlat_stats.int_direct;
            rt->budget -= (int32_t)xlat_direct_int(cpu, vector, 2u);
        }
        if ((kind == 2u || (XRIP_CS == cs && XRIP_IP == (uint16_t)(ip + 2u) &&
             fast_memory_size == rt->mem_size && rt->budget > 0 && xlat_state_ok(cpu) &&
             (!rt->wall_deadline || (int32_t)(*rt->clock - rt->wall_deadline) < 0) &&
             xlat_region_still_valid(rt) && getmem8(CS_BASE, XRIP_IP) == 0xcbu))) {
            xlat_prepare_insn();
            StepIP(1);
            far_return(false, 0);
            --rt->budget;
            ++xlat_stats.thunk_retf;
        }
    }
    fault_point = outer_fault_point;
    rt->exit_kind = xlat_save_guest(rt, cpu) ? XLAT_EXIT_BRANCH : XLAT_EXIT_STOP;
    return true;
}

/* Decoded string continuation for VGA/MMIO, DF=1, segment wrap and
 * writes to cached source. Reuse XRIP's memory semantics, not its loop
 * or decoder. REP can be interrupted between elements. */
static void xlat_direct_string(xlat_rt_t *rt, CPU *cpu, uint32_t ctl, uint8_t op)
{
    const unsigned len = (ctl >> 8) & 15u;
    const uint8_t bytes = (uint8_t)(1u << ((ctl >> XLAT_XS_SIZE_SHIFT) & 3u));
    const bool rep = (ctl & XLAT_XS_REP) != 0;
    xlat_prepare_insn();
    const uint16_t next = (uint16_t)(XRIP_IP + len);
    useseg = segment_base[(ctl >> XLAT_XS_SEG_SHIFT) & 3u];
    reptype = rep ? 1 : 0;    /* F2 and F3 are identical for MOVS/STOS/OUTS */
    opsize32 = bytes == 4;
    xlat_stats.string_calls++;
    if (rep && !XRIP_CX) {
        XRIP_IP = next;
        return;
    }
    do {
        if (!xlat_state_ok(cpu) ||
            (rt->wall_deadline && (int32_t)(*rt->clock - rt->wall_deadline) >= 0))
            return;
        XRIP_IP = next;
        string_step(op, bytes);
        ++xlat_stats.string_elems;
        --rt->budget;   /* slow-path work, counted by xlat_enter */
        if (xlat_write_hi && !xlat_region_still_valid(rt))
            return;    /* re-decode modified REP before another element */
        if (!rep || !XRIP_CX) {
            XRIP_IP = next;
            return;
        }
        if (rt->budget_limit && rt->budget <= 0)
            return;
    } while (true);
}

/* Consume the STI shadow with the exact decoded successor (POP DS/ES).
 * Pending IRQs are checked before STI, and after POP, never in between
 * while the shadow is set. */
static void xlat_direct_sti_pop(CPU *cpu, uint32_t ctl)
{
    xlat_prepare_insn();
    StepIP(1);
    if (!ifl)
        cpu->i286_irq_shadow = true;
    ifl = 1;
    if (cpu->intr && !cpu->i286_irq_shadow)
        return;
    cpu->i286_irq_shadow = false;
    xlat_prepare_insn();
    StepIP(1);
    load_segment((ctl & 1u) ? regds : reges, pop());
    ++xlat_stats.shadow_pop;
}

/* Called by translated code: execute one instruction or a native helper.
 * Registers are in cpu->gprx; lazy flags come from and go back to rt. */
#if FAST16_JIT      /* only the older JIT calls it, from flash itself */
uint32_t xlat_interp_one(xlat_rt_t *rt, uint32_t flags)
#else
uint32_t __time_critical_func(xlat_interp_one)(xlat_rt_t *rt, uint32_t flags)
#endif
{
    CPU *const cpu = active_cpu;
    if (xlat_stack_free() < XLAT_STACK_NEEDED)
        return 0;   /* XRIP runs it after the exit, from a shallower stack */
    xlat_load_guest(rt);

    const bool str = (flags & XLAT_XI_STRING) != 0;
    const bool shadow = (flags & XLAT_XI_STI_POP) != 0;
    const bool ordinary = !str && !shadow;
    const bool iret = ordinary && (flags & XLAT_XI_IRET);
    const bool outs = ordinary && (flags & XLAT_XI_OUTS) &&
        pc_xlat_safe_out(cpu->cb.io, XRIP_DX, (flags & XLAT_XI_OUTS_WORD) != 0);
    if ((str || shadow || iret || outs) && !xlat_state_ok(cpu))
        return 0;
    const bool direct = ordinary && (flags & XLAT_XI_INT_MASK) && xlat_state_ok(cpu);
    const uint8_t vector = !direct ? 0 :
        (flags & XLAT_XI_INT3) ? 3 : getmem8(CS_BASE, (uint16_t)(XRIP_IP + 1u));
    /* EXEC can synchronously run a whole child. Unwind the trampoline
     * before dispatch so the child can enter its own JIT normally. */
    if (direct && vector == 0x21 && XRIP_AH == 0x4b)
        return 0;
    if (!direct && !str && !shadow && !iret && !outs) {
        xlat_stats.interp++;
        if (flags & 4u) {
            xlat_stats.side_interp++;
            xlat_note_side(rt);
        }
#if XLAT_LOG
        xlat_prof_note((flags & 4u) ? XLAT_PROF_SIDE : XLAT_PROF_INTERP,
                       (uint32_t)rt->cs << 16 | (rt->ip & 0xffffu), rt->seg_base[1] + (rt->ip & 0xffffu),
                       rt->mem, rt->mem_size, 1);
#endif
    }

    void *context[5];
    void **const outer_fault_point = fault_point;
    fault_point = context;
    if (__builtin_setjmp(context))
        deliver_fault();
    else if (str)
        xlat_direct_string(rt, cpu, flags, (flags & XLAT_XS_STOS) ? 0xaa : 0xa4);
    else if (shadow)
        xlat_direct_sti_pop(cpu, flags);
    else if (outs) {
        /* The decoded forms have 16-bit addresses and no segment override.
         * Keep all elements in one helper; string_step preserves DF, the
         * high halves of SI/CX, I/O ordering and the restart IP. Unsafe
         * ports still use the original single-instruction XRIP path. */
        const uint32_t ctl = (flags & 0xf00u) |
            (((flags >> 8) & 15u) == 2 ? XLAT_XS_REP : 0u) |
            ((flags & XLAT_XI_OUTS_WORD) ? 1u << XLAT_XS_SIZE_SHIFT : 0u) |
            (regds << XLAT_XS_SEG_SHIFT);
        xlat_direct_string(rt, cpu, ctl, 0x6e);
    } else if (iret) {
        /* Same real-mode stack and flag semantics as opcode CF. The
         * common save/dispatch path checks restored TF/IF and pending IRQ. */
        xlat_prepare_insn();
        StepIP(1);
        interrupt_return(false);
    } else if (direct) {
        xlat_stats.int_direct++;
        xlat_direct_int(cpu, vector, (flags & XLAT_XI_INT3) ? 1u : 2u);
    } else
        run_instructions(1);
    fault_point = outer_fault_point;

    return xlat_save_guest(rt, cpu);
}

#if XLAT_PRECOMPILE
static void xrip_service_precompile(CPU *cpu, uint32_t ip)
{
    const uint32_t linear = segment_base[regcs] + ip;
    if ((!xlat_load_exec_pending && !xlat_load_page_test(linear)) ||
        xlat_busy || !xlat_real_mode_ok(cpu, ip) || (cr0 & CR0_PG))
        return;
#if defined(__ARM_ARCH_8M_MAIN__)      /* not in tools/fast16_test */
    uint32_t ipsr, primask, basepri;
    __asm volatile("mrs %0, ipsr\n\tmrs %1, primask\n\tmrs %2, basepri"
                   : "=r"(ipsr), "=r"(primask), "=r"(basepri));
    if (ipsr || primask || basepri)
        return;
#endif
    xlat_load_service(fast_memory, fast_memory_size,
                      (uint32_t)segregs[regcs] << 16 | ip, &timer_hw->timerawl);
}
#endif

/* Translated code is entered only here, at the start of a burst: one lookup
 * per burst, nothing in run_instructions(). Returns the guest instructions
 * accounted to translated code (0: nothing ran, the state is untouched).
 * DOS programs run in nested bursts (exec_run_process() inside INT 21h), so
 * nested bursts are included; xlat_run() checks the stack before translating. */
#if XLAT_PM32
/* PM32 never reloads real-mode selectors. The currently implemented XRIP
 * ordinary memory semantics use segment bases, not cached access limits. */
static pm32_runtime_t pm32_state PM32_SRAM_DATA(runtime) = {0};
#if XLAT_PM32_POLL_AB
bool pm32_preset_low(uint32_t ip)
{
    if(protected_mode || !fast_memory || ip>=fast_memory_size ||
       xlat_stack_free()<XLAT_STACK_NEEDED+512u) return false;
    pm32_state.x.mem=fast_memory;
    pm32_runtime_set_memory(&pm32_state,fast_memory_size,PM32_EXT_BASE+extended_memory_size);
    pm32_state.x.clock=&timer_hw->timerawl;
    return pm32_cache_preset(&pm32_state,ip);
}
#endif
static bool pm32_compile_allowed;
/* Protected-mode port access cannot call check_io_permission here: it can
 * fault, and a native frame has not installed XRIP's fault point. Refuse
 * CPL>IOPL so XRIP performs the TSS bitmap check or raises #GP. */
extern bool pc_xlat_safe_out32(uint16_t port);
static __attribute__((noinline,section(".hfa.pm32_io"))) uint32_t
pm32_rt_io(void *runtime,uint32_t ctl,uint32_t value)
{
#if XLAT_STREAM_TRACE
    stream_trace_count(ST_CNT_IO);
#endif
    pm32_runtime_t *const p=runtime;
    xlat_rt_t *const rt=&p->x;
    CPU *const cpu=active_cpu;
    if(cpl>((rt->eflags>>12)&3u)) return 0;
    if(ctl&(PM32_IO_CLI|PM32_IO_STI)) {
        const bool enable=(ctl&PM32_IO_STI)!=0;
        const bool shadow=enable&&!(rt->eflags&0x200u);
        rt->eflags=(rt->eflags&~0x200u)|(enable?0x200u:0u);
        rt->intr=enable?(const volatile uint8_t *)&cpu->intr:&xlat_no_irq;
        if(shadow) cpu->i286_irq_shadow=true;
        return (shadow||*rt->intr)?2u:1u;
    }
    if(xlat_stack_free()<XLAT_STACK_NEEDED) return 0;
    const uint16_t port=(uint16_t)ctl;
    const unsigned bytes=(ctl>>16)&15u;
    if(ctl&PM32_IO_OUT) {
        if(bytes!=1u&&bytes!=2u&&bytes!=4u) return 0;
        if(bytes==4 ? !pc_xlat_safe_out32(port) :
                      !pc_xlat_safe_out(cpu->cb.io,port,bytes==2)) return 0;
        /* OUTS from VGA must not read a latch until every port refusal
         * (including IOPL and stack space above) has been ruled out. */
        if(ctl&PM32_IO_VGA_SRC) {
            if(!p->vga_read||value<0xa0000u||value>0xc0000u-bytes) return 0;
            value=p->vga_read(value,bytes);
        }
        if(bytes==4) cpu->cb.io_write32(cpu->cb.io,port,value);
        else if(bytes==2) portout16(port,(uint16_t)value);
        else portout(port,(uint8_t)value);
    } else {
        /* PIO data reads may invoke a transfer-completion callback. Keep
         * these and the Emulink data stream on the synchronized path. */
        if(port==0x1f0u||port==0x170u||port==0xf1f4u) return 0;
        /* Otherwise use the same read path as RM16, including the distinct
         * dword callback without truncation. */
        p->io_value=bytes==1?(uint8_t)portin(port):bytes==2?portin16(port):
                    cpu->cb.io_read32(cpu->cb.io,port);
    }
    return *rt->intr?2u:1u;
}

/* All admitted forms are known not to call cpu_setexc. The generated
 * guard validates the full direct memory range, including every write
 * page, before invoking fpu.c; no guest exception/longjmp is legal here. */
static __attribute__((noinline,section(".hfa.pm32_fpu"))) uint32_t
pm32_rt_fpu(xlat_rt_t *rt,uint32_t ctl,uint32_t addr)
{
#if XLAT_STREAM_TRACE
    stream_trace_count(ST_CNT_FPU);
#endif
    if(ctl&PM32_FPU_CTL_WAIT) return (cr0&0x0au)!=0x0au;
    if((cr0&0x0cu)||xlat_stack_free()<XLAT_STACK_NEEDED) return 0;
    CPU *const cpu=active_cpu;
    if(!cpu->fpu) return 1; /* same as xrip_fpu after #NM check */
    const int op=(int)(ctl&7u),group=(int)((ctl>>3)&7u);
    if(ctl&PM32_FPU_CTL_MEM) {
        fpu_exec2(cpu->fpu,cpu,(ctl&PM32_FPU_CTL_OP16)!=0,op,group,0,addr);
        return 1;
    }
    /* FCMOV reads EFLAGS; FCOMI/FUCOMI (and pop variants) write them.
     * Synchronize only these flags for the existing CPU callbacks. */
    const bool cpu_flags=((op==2||op==3)&&group<=3)||
                         ((op==3||op==7)&&(group==5||group==6));
    if(cpu_flags) {
        x86_flags.value=xlat_rt_resolve(rt);
        flags_op=0;
        flags_cf=(uint8_t)(x86_flags.value&1u);
    }
    fpu_exec1(cpu->fpu,cpu,op,group,(ctl>>6)&7u);
    if(cpu_flags) {
        rt->eflags=x86_flags.value;
        rt->lazy_op=0;
        rt->lazy_cf=(uint8_t)(rt->eflags&1u);
    }
    return 1;
}
/* System operations in the already admitted flat, non-paged PM32 context.
 * Descriptor memory must be direct RAM: a refusal must not change VGA
 * latches or a live code page. Null/invalid query selectors are normal ZF=0. */
static inline bool pm32_system_span(const pm32_runtime_t *p,uint32_t at,unsigned bytes,bool write)
{
    if(!((at<p->x.mem_size && bytes<=p->x.mem_size-at) ||
         (at>=PM32_EXT_BASE && at<p->ext_end && bytes<=p->ext_end-at))) return false;
    return !write || (!p->write_pages[at>>PM32_PAGE_SHIFT] &&
                      !p->write_pages[(at+bytes-1u)>>PM32_PAGE_SHIFT]);
}
/* All operands, including the call/return stack and descriptor accessed
 * bit, are checked before mutation. Only flat code32 at the same CPL is
 * eligible; gates, task switches and privilege changes remain XRIP. */
static __attribute__((noinline,section(".hfa.pm32_far"))) uint32_t
pm32_rt_far(pm32_runtime_t *p,uint32_t ctl,uint32_t value)
{
#if XLAT_STREAM_TRACE
    stream_trace_count(ST_CNT_SYS);
#endif
    xlat_rt_t *const rt=&p->x;
    const unsigned op=ctl&255u, bytes=(ctl&PM32_SYS_OP16)?2u:4u;
    const bool call=op==PM32_SYS_FAR_CALL, ret=op==PM32_SYS_FAR_RET;
    uint32_t target=value, sp=rt->sp;
    uint16_t selector=(uint16_t)(ctl>>16);
    const uint32_t ss_base=rt->seg_base[PM32_SS];
    if(ret) {
        if(!pm32_system_span(p,ss_base+sp,2u*bytes,false)) return 0;
        target=bytes==2?mem_read16(ss_base+sp):mem_read32(ss_base+sp);
        selector=(uint16_t)(bytes==2?mem_read16(ss_base+sp+bytes):mem_read32(ss_base+sp+bytes));
        if((selector&3u)!=cpl) return 0;
    } else if(ctl&PM32_SYS_INDIRECT) {
        if(!pm32_system_span(p,value,bytes+2u,false)) return 0;
        target=bytes==2?mem_read16(value):mem_read32(value);
        selector=mem_read16(value+bytes);
    }
    const uint32_t at=descriptor_address(selector);
    descriptor_t d;
    if(!(selector&~3u)||!at||!pm32_system_span(p,at,8,false)||
       !read_descriptor(selector,&d)||!is_code(d)||!is_present(d)||
       !is_big(d)||descriptor_base(d)) return 0;
    if(!ret && !(is_conforming(d)?descriptor_dpl(d)<=cpl:
                  descriptor_dpl(d)==cpl&&(selector&3u)<=cpl)) return 0;
    if(!(d.high&0x100u)&&!pm32_system_span(p,at+4u,4,true)) return 0;
    if(call) {
        const uint32_t dst=sp-2u*bytes;
        if(!pm32_system_span(p,ss_base+dst,2u*bytes,true)) return 0;
        /* XRIP pushes CS, then return offset, at the operand size. */
        if(bytes==2) {
            mem_write16(ss_base+sp-2u,rt->cs); mem_write16(ss_base+dst,(uint16_t)rt->ip);
        } else {
            mem_write32(ss_base+sp-4u,rt->cs); mem_write32(ss_base+dst,rt->ip);
        }
        rt->sp=dst;
    } else if(ret) rt->sp=sp+2u*bytes+(uint16_t)value;
    mark_accessed(selector,&d);
    /* Same base, width and privilege: no change to decoder defaults.
     * Update both live and interpreter-visible selector, not global EIP. */
    segregs[regcs]=(selector&~3u)|cpl;
    rt->cs=p->segment_selectors[PM32_CS]=segregs[regcs];
    rt->ip=target;
    return 1;
}
/* Fast INT/IRET for a flat, same-privilege target. A refusal has no
 * architectural effects; the synchronized transfer path owns all faults,
 * gate/task transitions and non-direct memory. */
static __attribute__((noinline,section(".hfa.pm32_interrupt"))) uint32_t
pm32_rt_interrupt(pm32_runtime_t *p,uint32_t ctl,uint32_t value)
{
    xlat_rt_t *const rt=&p->x;
    const unsigned op=ctl&255u;
    uint32_t saved_flags=xlat_rt_resolve(rt), target, next_sp, new_flags;
    uint16_t selector;
    unsigned bytes;
    descriptor_t code;
    const bool returning=op==PM32_SYS_IRET;
    if(op==PM32_SYS_INTO && !(saved_flags&0x800u)) return 1;
    const uint32_t ss_base=rt->seg_base[PM32_SS];
    if(returning) {
        if(saved_flags&0x4000u) return 0; /* NT: task return */
        bytes=(ctl&PM32_SYS_OP16)?2u:4u;
        if(!pm32_system_span(p,ss_base+rt->sp,3u*bytes,false)) return 0;
        target=bytes==2u?mem_read16(ss_base+rt->sp):mem_read32(ss_base+rt->sp);
        selector=(uint16_t)(bytes==2u?mem_read16(ss_base+rt->sp+bytes):mem_read32(ss_base+rt->sp+bytes));
        const uint32_t popped=bytes==2u?mem_read16(ss_base+rt->sp+2u*bytes):mem_read32(ss_base+rt->sp+2u*bytes);
        if((selector&3u)!=cpl || (bytes==4u&&!cpl&&(popped&0x20000u))) return 0;
        /* Same mask and old-CPL/IOPL rules as set_flags(). */
        uint32_t mask=bytes==4u?0x17fd5u:0x7fd5u;
        if(cpl) mask&=~0x3000u;
        if(cpl>((saved_flags>>12)&3u)) mask&=~0x200u;
        new_flags=(saved_flags&~mask)|(popped&mask);
        if(new_flags&0x100u) return 0; /* next instruction needs single-step */
        next_sp=rt->sp+3u*bytes;
    } else {
        const unsigned vector=value&255u;
        const uint32_t at=idtr.base+8u*vector;
        if(8u*vector+7u>idtr.limit || !pm32_system_span(p,at,8,false)) return 0;
        const descriptor_t gate={system_read32(at),system_read32(at+4u)};
        const unsigned gate_type=system_type(gate);
        if(is_segment(gate)||(gate_type&7u)<6u||descriptor_dpl(gate)<cpl||!is_present(gate)) return 0;
        bytes=(gate_type&8u)?4u:2u;
        selector=(uint16_t)(gate.low>>16);
        target=gate_offset(gate);
        next_sp=rt->sp-3u*bytes;
        if(!pm32_system_span(p,ss_base+next_sp,3u*bytes,true)) return 0;
        new_flags=saved_flags&~0x34100u;
        if(!(gate_type&1u)) new_flags&=~0x200u;
    }
    const uint32_t desc_at=descriptor_address(selector);
    if(!(selector&~3u)||!desc_at||!pm32_system_span(p,desc_at,8,false)||
       !read_descriptor(selector,&code)||!is_code(code)||!is_present(code)||
       !is_big(code)||descriptor_base(code)) return 0;
    if(!returning && !is_conforming(code) && descriptor_dpl(code)!=cpl) return 0;
    if(!(code.high&0x100u)&&!pm32_system_span(p,desc_at+4u,4,true)) return 0;
    if(!returning) {
        const uint32_t pushed=(2u|(saved_flags&0x7fd5u))|(saved_flags&0x30000u);
        if(bytes==2u) {
            mem_write16(ss_base+rt->sp-2u,(uint16_t)pushed);
            mem_write16(ss_base+rt->sp-4u,rt->cs);
            mem_write16(ss_base+next_sp,(uint16_t)rt->ip);
        } else {
            mem_write32(ss_base+rt->sp-4u,pushed);
            mem_write32(ss_base+rt->sp-8u,rt->cs);
            mem_write32(ss_base+next_sp,rt->ip);
        }
    }
    mark_accessed(selector,&code);
    segregs[regcs]=(selector&~3u)|cpl;
    rt->cs=p->segment_selectors[PM32_CS]=segregs[regcs];
    rt->sp=next_sp; rt->ip=target;
    rt->eflags=new_flags; rt->lazy_op=0; rt->lazy_cf=(uint8_t)(new_flags&1u);
    rt->intr=(new_flags&0x200u)?(const volatile uint8_t *)&active_cpu->intr:&xlat_no_irq;
    return 1;
}
static __attribute__((noinline,section(".hfa.pm32_system"))) uint32_t
pm32_rt_system(void *runtime,uint32_t ctl,uint32_t value)
{
#if XLAT_STREAM_TRACE
    stream_trace_count(ST_CNT_SYS);
#endif
    pm32_runtime_t *const p=runtime;
    xlat_rt_t *const rt=&p->x;
    const unsigned op=ctl&255u;
    const bool narrow=(ctl&PM32_SYS_OP16)!=0;
    const uint16_t selector=(uint16_t)value;
    if(op>=PM32_SYS_FAR_CALL&&op<=PM32_SYS_FAR_RET)
        return pm32_rt_far(p,ctl,value);
    if(op>=PM32_SYS_INT&&op<=PM32_SYS_IRET)
        return pm32_rt_interrupt(p,ctl,value);
    if(op==PM32_SYS_HLT) return 0; /* complete after synchronizing */
    if(op==PM32_SYS_LMSW) {
        if(cpl) return 0;
        set_cr0((cr0&~0xeu)|(value&15u)|(cr0&CR0_PE));
        return 1;
    }
    if(op>=PM32_SYS_CR_READ&&op<=PM32_SYS_DR_WRITE) {
        if(cpl) return 0;
        const unsigned special_reg=(ctl>>PM32_SYS_REG_SHIFT)&7u;
        if(op==PM32_SYS_DR_READ) p->io_value=debug_registers[special_reg];
        else if(op==PM32_SYS_DR_WRITE) debug_registers[special_reg]=value;
        else {
            uint32_t *control=special_reg==0?&cr0:special_reg==2?&cr2:special_reg==3?&cr3:NULL;
            if(!control) return 0;
            if(op==PM32_SYS_CR_READ) p->io_value=*control;
            else if(special_reg==0) {
                if((cr0^value)&(CR0_PE|CR0_PG)) {
                    p->io_value=value; return 3; /* commit after native exit */
                }
                set_cr0(value);
            } else {
                *control=value;
                if(special_reg==3) flush_tlb();
            }
        }
        return 1;
    }
    if(op==PM32_SYS_SLDT||op==PM32_SYS_STR||op==PM32_SYS_SMSW) {
        p->io_value=op==PM32_SYS_SLDT?ldtr_selector:op==PM32_SYS_STR?tr_selector:cr0;
        return 1;
    }
    if(op==PM32_SYS_CLEAR_TS) {
        if(cpl) return 0;
        cr0&=~8u; return 1;
    }
    if(op>=PM32_SYS_SGDT&&op<=PM32_SYS_LIDT) {
        const bool load=op>=PM32_SYS_LGDT;
        if((load&&cpl)||!pm32_system_span(p,value,6,!load)) return 0;
        table_register_t *table=(op==PM32_SYS_SIDT||op==PM32_SYS_LIDT)?&idtr:&gdtr;
        if(load) {
            table->limit=mem_read16(value);
            table->base=mem_read32(value+2)&(narrow?0xffffffu:UINT32_MAX);
        } else {
            mem_write16(value,(uint16_t)table->limit);
            mem_write32(value+2,table->base);
        }
        return 1;
    }
    const bool segment=op<=PM32_GS&&op!=PM32_CS;
    const bool query=op>=PM32_SYS_LAR&&op<=PM32_SYS_VERW;
    const bool ldt=op==PM32_SYS_LLDT, task=op==PM32_SYS_LTR;
    if(!segment&&!query&&!ldt&&!task) return 0;
    if((ldt||task)&&cpl) return 0;
    const uint32_t at=descriptor_address(selector);
    const bool valid=(selector&~3u)&&at;
    descriptor_t d={0};
    if(valid) {
        if(!pm32_system_span(p,at,8,false)) return 0;
        if(!read_descriptor(selector,&d)) return 0;
    }
    if(query) {
        const bool limit=op==PM32_SYS_LSL;
        const bool ok=valid&&(op==PM32_SYS_VERR||op==PM32_SYS_VERW?
            descriptor_verifiable(selector,d,op==PM32_SYS_VERW):descriptor_query_allowed(selector,d,limit));
        const uint32_t f=xlat_rt_resolve(rt);
        rt->eflags=(f&~0x40u)|(ok?0x40u:0u);
        rt->lazy_op=0; rt->lazy_cf=(uint8_t)(f&1u);
        if(ok) p->io_value=limit?descriptor_limit(d):d.high&(narrow?0xff00u:0x00ffff00u);
        return 1;
    }
    if(segment) {
        const bool was_segmented=pm32_nonflat(p);
        if(!(selector&~3u)) {
            if(op==PM32_SS) return 0;
            segregs[op]=selector; segment_base[op]=0;
        } else {
            if(!valid||!segment_load_allowed(op,selector,d)||!is_present(d)) return 0;
            if(!(d.high&0x100u)&&!pm32_system_span(p,at+4,4,true)) return 0;
            install_segment(op,selector,d);
        }
        p->segment_selectors[op]=selector;
        if(op==PM32_FS||op==PM32_GS) p->fs_gs_base[op-PM32_FS]=segment_base[op];
        else rt->seg_base[op]=segment_base[op];
        if(op==PM32_SS&&(ctl&PM32_SYS_SHADOW)) {
            active_cpu->i286_irq_shadow=true; pending_trap=false;
            return 2;
        }
        /* A flat block cannot use a newly nonzero base. Stop only after
         * committing the instruction; begin() selects the new model.
         * A segmented block remains correct even when a base becomes zero. */
        return (!was_segmented&&pm32_nonflat(p))||
               (op==PM32_SS&&!stack32)?2u:1u;
    }
    if(ldt&&!(selector&~3u)) {
        ldtr_selector=selector; ldtr=(table_register_t){0,0}; return 1;
    }
    if(!valid||is_segment(d)||!is_present(d)) return 0;
    if(ldt) {
        if(system_type(d)!=2) return 0;
        ldtr_selector=selector; ldtr=(table_register_t){descriptor_base(d),descriptor_limit(d)};
    } else {
        if((system_type(d)&7)!=1||!pm32_system_span(p,at+4,4,true)) return 0;
        d.high|=0x200u; system_write32(at+4,d.high);
        tr_selector=selector; tr=(table_register_t){descriptor_base(d),descriptor_limit(d)};
        tss32=(system_type(d)&8)!=0;
    }
    return 1;
}
/* The trampoline has saved the guest registers, released the active cache
 * and published flags. Execute the already decoded transfer once, with
 * the normal XRIP exception frame installed. The fault EIP/SP describe
 * the original instruction, but a successful CALL/INT saves next EIP. */
static __attribute__((noinline,section(".hfa.pm32_transfer"))) void
pm32_complete_transfer(void)
{
    const uint32_t ctl=pm32_state.transfer_ctl, value=pm32_state.io_value;
    const unsigned op=ctl&255u;
    const bool wide=(ctl&PM32_SYS_OP16)==0;
    pm32_state.x.exit_kind=XLAT_EXIT_STOP;
    xlat_prepare_insn();
    XRIP_IP+=(ctl>>PM32_TRANSFER_LEN_SHIFT)&15u;
    if(op==PM32_SYS_INT || op==PM32_SYS_INTO) {
        if(op!=PM32_SYS_INTO || of) intcall86((uint8_t)value);
    } else if(op==PM32_SYS_IRET) {
        interrupt_return(wide);
    } else if(op==PM32_SYS_HLT) {
        if(cpl) raise_fault(13,0);
        halted=true;
    } else if(op==PM32_SYS_FAR_RET) {
        far_return(wide,(uint16_t)value);
    } else if(ctl&PM32_SYS_INDIRECT) {
        /* The narrow XRIP FF group also reads the offset before dispatch. */
        if(!wide) (void)mem_read16(value);
        if(op==PM32_SYS_FAR_CALL) {
            if(wide) far_call(mem_read16(value+4u),mem_read32(value),true);
            else far_call(mem_read16(value+2u),mem_read16(value),false);
        } else {
            if(wide) far_jump(mem_read16(value+4u),mem_read32(value));
            else far_jump(mem_read16(value+2u),mem_read16(value));
        }
    } else if(op==PM32_SYS_FAR_CALL) {
        far_call((uint16_t)(ctl>>16),value,wide);
    } else {
        far_jump((uint16_t)(ctl>>16),value);
    }
}
static bool pm32_mode_ok(const CPU *cpu)
{
    return protected_mode && (cr0 & CR0_PE) && !(cr0 & CR0_PG) && !v86 &&
           code32 && stack32 && a20_enabled && !tf && !cpu->native_done &&
           fast_memory && fast_memory_size && extended_memory_size &&
           extended_memory_size <= 0xf00000u &&
           extended_memory == fast_memory + PM32_EXT_BASE &&
           !segment_base[regcs];
}
#if XLAT_STREAM_TRACE
/* Counted VGA aperture callbacks of native PM32 code. */
static uint32_t st_vga_read(uint32_t address, unsigned bytes)
{
    stream_trace_count(ST_CNT_VGA);
    return xlat_vga_read(address, bytes);
}
static void st_vga_write(uint32_t address, uint32_t value, unsigned bytes)
{
    stream_trace_count(ST_CNT_VGA);
    xlat_vga_write(address, value, bytes);
}
static uint32_t st_vga_copy(uint32_t src, uint32_t dst, uint32_t len)
{
    stream_trace_count(ST_CNT_VGA);
    return pc_guest_video_copy(src, dst, len);
}
#endif
static __attribute__((noinline)) uint32_t pm32_enter(CPU *cpu, uint32_t count, uint32_t t0)
{
#if XLAT_WORKLOAD_PROFILE
    /* Reference capture: XRIP runs every guest instruction (wl_dispatch).
     * Real-time IRQ/PIT and device emulation remain enabled. */
    return 0;
#endif
    if (!count) return 0;
    if (!pm32_mode_ok(cpu)) {
#if XLAT_LOG
        ++pm32_stats.mode_skip;
#endif
#if XLAT_STREAM_TRACE
        ST_REC(ST_PM32_SKIP, ST_SKIP_MODE, ST_MODE(), CS_BASE + XRIP_IP, XRIP_CS, 0, 0, 0);
#endif
        return 0;
    }
    if (!xlat_moment_ok(cpu)) {
#if XLAT_LOG
        ++pm32_stats.moment_skip;
#endif
#if XLAT_STREAM_TRACE
        ST_REC(ST_PM32_SKIP, ST_SKIP_MOMENT, 3u, XRIP_IP, 0, 0, 0, 0);
#endif
        return 0;
    }
    const bool segmented=(segment_base[reges]|segment_base[regss]|segment_base[regds])!=0u;
    if (!pm32_cache_probe_mode(fast_memory, fast_memory_size,
                          PM32_EXT_BASE + extended_memory_size, XRIP_IP,
                          pm32_compile_allowed, segmented)) {
#if XLAT_LOG
        ++pm32_stats.gate_skips;
#endif
#if XLAT_STREAM_TRACE
        ST_REC(ST_PM32_SKIP, ST_SKIP_GATE, 3u, XRIP_IP, ST_PM32_GET(why), 0, 0, 0);
#endif
        return 0;
    }
    if (xlat_stack_free() < XLAT_STACK_NEEDED + 512u) {
#if XLAT_LOG
        ++pm32_stats.stack_skip;
#endif
#if XLAT_STREAM_TRACE
        ST_REC(ST_PM32_SKIP, ST_SKIP_STACK, 3u, XRIP_IP, 0, 0, 0, 0);
#endif
        return 0;
    }
    pm32_runtime_t *const p = &pm32_state;
    xlat_rt_t *const rt = &p->x;
    rt->mem = fast_memory;
    pm32_runtime_set_memory(p, fast_memory_size, PM32_EXT_BASE + extended_memory_size);
    rt->seg_base[PM32_ES] = segment_base[reges];
    rt->seg_base[PM32_CS] = 0;
    rt->seg_base[PM32_SS] = segment_base[regss];
    rt->seg_base[PM32_DS] = segment_base[regds];
    p->fs_gs_base[0] = segment_base[regfs];
    p->fs_gs_base[1] = segment_base[reggs];
    for (unsigned i = 0; i < 6; ++i)
        p->segment_selectors[i] = segregs[i];
    /* Unlimited mode runs to the same wall deadline as RM16. Limited
     * mode cannot consume more than the caller's remaining credit. */
    const uint32_t initial = config_get_mips_limit() > 0 && count < 0x7fffffffu
                             ? count : 0x7fffffffu;
    rt->budget = (int32_t)initial;
    rt->clock = &timer_hw->timerawl;
    rt->wall_deadline = (t0 + XLAT_SLICE_US) | 1u;
    rt->intr = ifl ? (const volatile uint8_t *)&cpu->intr : &xlat_no_irq;
    rt->gpr = (uint32_t *)cpu->gprx;
    rt->lazy_result = flags_result;
    rt->lazy_dst = flags_dst;
    rt->lazy_src = flags_src;
    rt->lazy_op = flags_op;
    rt->eflags = x86_flags.value;
    rt->lazy_cf = flags_op ? flags_cf : (uint8_t)(rt->eflags & 1u);
    rt->cs = segregs[regcs];
    rt->ip = XRIP_IP;
    p->condition = xlat_rt_cond;
    p->resolve = xlat_rt_resolve;
    p->fpu = pm32_rt_fpu;
    p->io = pm32_rt_io;
    p->system = pm32_rt_system;
#if XLAT_STREAM_TRACE
    p->vga_read = st_vga_read;
    p->vga_write = st_vga_write;
    p->vga_copy = st_vga_copy;
#else
    p->vga_read = xlat_vga_read;
    p->vga_write = xlat_vga_write;
    p->vga_copy = pc_guest_video_copy;
#endif
    xlat_armed = false;
    xlat_cut = false;
    xlat_busy = true;
    bool continuation = false;
    for (;;) {
#if XLAT_STREAM_TRACE
        const uint32_t st_ip = rt->ip;
#endif
        uint32_t entry = continuation
            ? pm32_cache_continue(p, &pm32_compile_allowed)
            : pm32_cache_begin(p, &pm32_compile_allowed);
        if (!entry) {
#if XLAT_STREAM_TRACE
            ST_REC(ST_PM32_SKIP, ST_SKIP_BEGIN | (continuation ? 0x80u : 0u), 3u, st_ip,
                   ST_PM32_GET(why), 0, 0, 0);
#endif
            break;
        }
        continuation = true;
        uint32_t before = (uint32_t)rt->budget;
        uint32_t start = timer_hw->timerawl;
        void (*tramp)(pm32_runtime_t *, uint32_t) =
            (void (*)(pm32_runtime_t *, uint32_t))(uintptr_t)pm32_cache_entry();
#if XLAT_LOG
        p->side_kind=PM32_SIDE_OTHER; p->side_addr=0;
#endif
#if XLAT_STREAM_TRACE
        stream_trace_snap_t st_snap;
        stream_trace_snap(&st_snap);
        start = timer_hw->timerawl;   /* without the snapshot */
#endif
        tramp(p, entry);
        const uint32_t elapsed = timer_hw->timerawl - start;
        pm32_stats.us += elapsed;
        pm32_cache_end();
#if XLAT_STREAM_TRACE
        {
            const uint32_t k = rt->exit_kind;
            const unsigned exit = k < 4u ? k : k == PM32_EXIT_DE ? 4u : k == PM32_EXIT_BR ? 5u :
                                  k == PM32_EXIT_CR0 ? 6u : k == PM32_EXIT_TRANSFER ? 7u : 15u;
            const unsigned side = k == XLAT_EXIT_SIDE ? (unsigned)p->side_kind & 3u : 0u;
            ST_REC(ST_PM32, exit | side << 4 | (ST_PM32_GET(newpass) ? 0x40u : 0u), 3u,
                   st_ip, rt->ip, before - (uint32_t)rt->budget, elapsed,
                   k == XLAT_EXIT_SIDE ? p->side_addr : 0u);
            stream_trace_pm32_run(&st_snap, st_ip, rt->ip);
        }
#endif
#if XLAT_LOG
        if(rt->exit_kind<4u) ++pm32_stats.exit_count[rt->exit_kind];
        else if(rt->exit_kind==PM32_EXIT_DE||rt->exit_kind==PM32_EXIT_BR||
                rt->exit_kind==PM32_EXIT_CR0||rt->exit_kind==PM32_EXIT_TRANSFER)
            ++pm32_stats.exit_count[XLAT_EXIT_STOP];
        if(rt->exit_kind==XLAT_EXIT_SIDE) {
            unsigned kind=PM32_PROF_SIDE;
            if(p->side_kind==PM32_SIDE_MEMORY) { ++pm32_stats.side_memory; kind=PM32_PROF_MEMORY; }
            if(p->side_kind==PM32_SIDE_CODE) { ++pm32_stats.side_code; kind=PM32_PROF_CODE; }
            pm32_profile_note(kind,rt->ip,p->side_addr,rt->mem,rt->mem_size,p->ext_end);
        }
#endif
        if ((uint32_t)rt->budget != before)
            pm32_cache_credit(elapsed < XLAT_SLICE_US ? elapsed : XLAT_SLICE_US);
        /* A missing external target may now be compiled without first
         * executing it in XRIP. Never retry an unexecuted or side exit. */
        if ((uint32_t)rt->budget == before || rt->exit_kind != XLAT_EXIT_BRANCH ||
            rt->budget <= 0 || *rt->intr ||
            (int32_t)(timer_hw->timerawl - rt->wall_deadline) >= 0)
            break;
    }
    xlat_busy = false;
    const uint32_t used = initial - (uint32_t)rt->budget;
    if (!used)
        return 0;
    XRIP_IP = rt->ip;
    x86_flags.value = rt->eflags;
    flags_result = rt->lazy_result;
    flags_dst = rt->lazy_dst;
    flags_src = rt->lazy_src;
    flags_op = rt->lazy_op;
    flags_cf = rt->lazy_cf;
    retired += used;
    pm32_stats.insns += used;
    if(rt->exit_kind==PM32_EXIT_CR0) {
        /* No live trampoline, active cache pass or stale guest GPRs.
         * set_paging may flush both caches and change physical callbacks. */
        const uint32_t value=p->io_value;
        rt->exit_kind=XLAT_EXIT_STOP;
        set_cr0(value);
    }
    return used;
}
#endif

static __time_critical_func() uint32_t xlat_enter(CPU *cpu, uint32_t count, uint32_t t0,
                                                  bool at_start)
{
#if XLAT_LOG
#define XLAT_ENTER_NOTE(s_why, c_why) (xlat_stats.enter_why[at_start ? (s_why) : (c_why)]++)
#else
#define XLAT_ENTER_NOTE(s_why, c_why) ((void)0)
#endif
    if (at_start)
        xlat_cut_misses = 0;
#if XLAT_PM32
    pm32_cut_armed = false;
    if (at_start)
        pm32_compile_allowed = true;
    if (protected_mode && !xlat_busy) {
        xlat_armed = false;
        xlat_fn_key = UINT32_MAX;
        if (F32_ON) return 0;       /* fast32.inl */
#if XLAT_LOG
        const uint32_t pm32_start = timer_hw->timerawl;
        ++pm32_stats.ctx_calls;
#endif
        const uint32_t used = pm32_enter(cpu, count, t0);
#if XLAT_LOG
        pm32_stats.ctx_us += timer_hw->timerawl - pm32_start;
        if (used) {
            ++pm32_stats.ctx_runs;
            if (used < 8u) ++pm32_stats.short_runs;
        }
#endif
        if (pm32_rearm_cuts(used, pm32_state.x.exit_kind))
            xlat_cut_misses = 0;
        else if (xlat_cut_misses < XLAT_CUT_MISSES && (used || !at_start))
            ++xlat_cut_misses;
        return used;
    }
#endif
#if XLAT_WORKLOAD_PROFILE
    /* RM16 JIT entry is off too: see pm32_enter. */
    xlat_armed = false;
    return 0;
#endif
    if (xlat_policy == XLAT_POLICY_NEVER || (FAST16_JIT && xlat_policy == XLAT_POLICY_FASTER)) {
        xlat_armed = false;
        return 0;
    }
    if (xlat_busy || !xlat_mode_ok(cpu)) {
        XLAT_ENTER_NOTE(xlat_busy ? XLAT_ENTER_S_BUSY : XLAT_ENTER_S_MODE, XLAT_ENTER_C_MODE);
        xlat_armed = false;
        return 0;
    }
    if (!xlat_moment_ok(cpu)) {
        XLAT_ENTER_NOTE(XLAT_ENTER_S_MOMENT, XLAT_ENTER_C_MOMENT);
        /* An IRQ pending at the burst start (the usual case after a timer
         * tick): XRIP takes it, and the first taken branch to a loop head
         * after the IRET comes back here. Disarmed, the whole burst ran in
         * XRIP, the interrupted loop included. */
        xlat_armed = true;
        return 0;
    }
#if XLAT_PRECOMPILE
    if (xlat_load_exec_pending || xlat_load_page_test(segment_base[regcs] + XRIP_IP)) {
        xrip_service_precompile(cpu, XRIP_IP);
        /* Preparation is not guest execution. Do not start a native slice
         * with a deadline already spent by a newly loaded image. */
        if ((int32_t)(timer_hw->timerawl - t0) >= (int32_t)XLAT_SLICE_US ||
            !xlat_moment_ok(cpu)) {
            xlat_armed = true;
            return 0;
        }
    }
#endif
    xlat_rt_t *const rt = &xlat_state;
    rt->mem = fast_memory;
    rt->mem_size = fast_memory_size;
    rt->umb_room = xlat_umb_room();
    rt->seg_base[0] = segment_base[reges];
    rt->seg_base[1] = segment_base[regcs];
    rt->seg_base[2] = segment_base[regss];
    rt->seg_base[3] = segment_base[regds];
    const uint32_t initial = count < XLAT_SLICE_CHECK ? count : XLAT_SLICE_CHECK;
    rt->budget = (int32_t)initial;
    rt->clock = &timer_hw->timerawl;
    rt->wall_deadline = (t0 + XLAT_SLICE_US) | 1u;
    rt->budget_limit = config_get_mips_limit() > 0 ? count : 0u;
    /* Limited mode replenishes its remaining credit only in xlat_run. */
    rt->deadline = rt->budget_limit ? t0 : rt->wall_deadline;
    rt->extra = 0;
    /* With IF clear an IRQ cannot be taken: the back edges need not stop. */
    xlat_irq_source(rt, ifl ? (const volatile uint8_t *)&cpu->intr : &xlat_no_irq, false);
    rt->gpr = (uint32_t *)cpu->gprx;
    rt->lazy_result = flags_result;
    rt->lazy_dst = flags_dst;
    rt->lazy_src = flags_src;
    rt->lazy_op = flags_op;
    rt->lazy_cf = flags_cf;
    rt->eflags = x86_flags.value;
    rt->cs = segregs[regcs];
    rt->ip = XRIP_IP;
    rt->fn_key = xlat_fn_key;   /* The target can differ from the current PC after an IRQ. */
    xlat_fn_key = UINT32_MAX;
    /* No burst cut while translated code runs: the instructions it hands to
     * XRIP (xlat_interp_one) must run, not stop at a marked branch target. */
    xlat_armed = false;
    xlat_cut = false;
    xlat_busy = true;
#if XLAT_LOG
    const uint32_t miss_key = (uint32_t)rt->cs << 16 | (rt->ip & 0xffffu);
    const uint32_t miss_linear = segment_base[regcs] + (rt->ip & 0xffffu);
#endif
#if FAST16_STATS
    const uint32_t stat_t0 = timer_hw->timerawl;
#endif
    const bool ran = xlat_run(rt);
    xlat_busy = false;
#if FAST16_STATS
    fast16_stats.jit_us += timer_hw->timerawl - stat_t0;
    if (ran) {
        const int32_t stat_n = (int32_t)(initial + rt->extra) - rt->budget;
        fast16_stats.jit_insns += stat_n > 0 ? (uint32_t)stat_n : 0u;
        fast16_stats.jit_enters++;
    } else {
        fast16_stats.jit_misses++;
    }
#endif
#if XLAT_LOG
    if (!ran)
        xlat_note_miss(miss_key, miss_linear, !at_start);
#endif
    /* A successful entry ends the streak of misses. A hot CALL requesting
     * compilation is a sample, so leave room for subsequent marked targets. */
    if (ran)
        xlat_cut_misses = 0;
    else if (!at_start && rt->fn_key == UINT32_MAX) {
        xlat_cut_misses++;
#if XLAT_LOG
        if (xlat_cut_misses == XLAT_CUT_MISSES)
            xlat_stats.cut_disarms++;
#endif
    }
    xlat_armed = xlat_cut_misses < XLAT_CUT_MISSES;
    XLAT_ENTER_NOTE(ran ? XLAT_ENTER_S_RAN : XLAT_ENTER_S_NONE, ran ? XLAT_ENTER_C_RAN : XLAT_ENTER_C_NONE);
#undef XLAT_ENTER_NOTE
    if (!ran)
        return 0;
    /* Segment registers changed by interpreted instructions are XRIP's own
     * state already. The FLAGS image comes back from rt: interpreted
     * instructions keep the two equal, and the shift / MUL / DIV helpers
     * (xlat_rt_shift, xlat_rt_muldiv) write their flags only there. */
    XRIP_IP = rt->ip;
    x86_flags.value = rt->eflags;
    xlat_segs_to_xrip(rt);
    flags_result = rt->lazy_result;
    flags_dst = rt->lazy_dst;
    flags_src = rt->lazy_src;
    flags_op = rt->lazy_op;
    flags_cf = rt->lazy_cf;
    /* initial + extra - budget instructions ran (more than count when the
     * burst went on to its deadline); XRIP runs what is left of count. */
    const int32_t used = (int32_t)(initial + rt->extra) - rt->budget;
    const uint32_t ran_insns = used > 0 ? (uint32_t)used : 0;
    retired += ran_insns;
    return ran_insns;
}
#endif

static __force_inline void xrip_bind_memory(void)
{
#if !defined(NO_PAGING)
    const bool paged = ega128_paging_active();
    const bool direct = !paged && PC_RAM == (uint8_t *)0x11000000u;
#else
    const bool direct = true;
#endif
    const uint32_t new_size = direct && phys_mem_size >= 0xa0000u ? 0xa0000u : 0;
#if XLAT
    if (fast_memory_size && (fast_memory != PC_RAM || fast_memory_size != new_size)) {
#if XLAT_PRECOMPILE
        xlat_load_reset();
#endif
        xlat_flush();
    }
#endif
    fast_memory = PC_RAM;
    fast_memory_size = new_size;
    extended_memory = PC_RAM + HMA_START;
    extended_memory_size = direct && phys_mem_size > HMA_START
                           ? phys_mem_size - HMA_START : 0;
#if !defined(NO_PAGING)
    ega128_map.cpu_limit = paged && phys_mem_size >= EGA128_LOW_SIZE ? EGA128_LOW_SIZE : 0;
#endif
}

#if XLAT && XLAT_PRECOMPILE
void xrip_precompile_exec(CPU *cpu, uint32_t linear, uint32_t size)
{
    if (!size || cpu->next_ip > 0xffffu || (cr0 & CR0_PG))
        return;
#if FAST16_JIT && !XLAT_LOG
    if (xlat_policy != XLAT_POLICY_ALWAYS) {    /* nothing of it would run */
        xlat_release_due();
#if FAST16_STATS
        (void)jit16_memory(0);                  /* the counters, in JITMODE 1 too */
#endif
        return;
    }
#endif
    if (!xlat_busy)
        xrip_bind_memory();
    const uint32_t key = (uint32_t)segregs[regcs] << 16 | cpu->next_ip;
    xlat_load_exec(linear, size, key);
    xrip_service_precompile(cpu, cpu->next_ip);
}
#endif

#if FAST16 && defined(NO_PAGING)
#define RUN_GUEST(n) run_guest(n)
#elif FAST16                    /* where it has a place in SRAM: fast16_load() */
#define RUN_GUEST(n) (f16_variant != F16_ABSENT ? run_guest(n) : run_instructions(n))
#else
#define RUN_GUEST(n) run_instructions(n)
#endif

void __time_critical_func(xrip_step_cpu)(CPU *cpu, int count)
{
    active_cpu = cpu;
    XRIP_IP = cpu->next_ip;
    if (!(cr0 & CR0_PG))
        xrip_bind_memory();
#if XLAT
    static uint32_t burst_seq;   /* changes if this burst runs nested bursts */
    const uint32_t seq0 = ++burst_seq;
    const unsigned long retired0 = retired;
    const uint32_t compile0 = xlat_stats.translate_us;
#if XLAT_LOG
    const uint32_t svc0 = xlat_stats.svc_n;
    uint32_t burst_xrip_us = 0, burst_xrip_insns = 0;   /* in run_instructions() */
#endif
    const uint32_t t0 = timer_hw->timerawl;
#if XLAT_STREAM_TRACE
    const uint32_t st_lin0 = CS_BASE + XRIP_IP, st_mark0 = st_chunk_mark();
    const uint32_t st_pm32_compile0 = pm32_stats.compile_us;
#endif
    uint32_t xlat_used = xlat_enter(cpu, (uint32_t)count, t0, true);
    xlat_burst_native = xlat_used != 0;
#endif

    void *context[5];
    void **const outer_fault_point = fault_point;
    fault_point = context;
    if (__builtin_setjmp(context)) {
#if XLAT && XLAT_PM32
        pm32_cut_armed = false;
#endif
        deliver_fault();
    }
#if XLAT
    else {
        /* XRIP runs what is left of the burst. A taken branch to a marked
         * loop head (xlat_entry_map) stops it there: translated code goes
         * on, then XRIP again. Translated code that cannot be entered there
         * disarms the check for the rest of the burst. */
        uint32_t left = (uint32_t)count;
#if XLAT_LOG
        uint32_t xrip_ran = 0, xrip_us = 0;
#if XLAT_PM32
        bool pm32_sampled=false;
#endif
#endif
        for (;;) {
#if XLAT_PM32
            /* Faults discovered by native DIV/BOUND must be delivered
             * before any IRQ, deadline check or new guest instruction.
             * The native trampoline has saved GPRs, pm32_enter has saved
             * EIP/flags and released the cache; fault_point is installed. */
            if(xlat_used && protected_mode && code32 &&
               (pm32_state.x.exit_kind==PM32_EXIT_DE||pm32_state.x.exit_kind==PM32_EXIT_BR)) {
                const uint8_t vector=pm32_state.x.exit_kind==PM32_EXIT_DE?0u:5u;
                pm32_state.x.exit_kind=XLAT_EXIT_STOP;
                xlat_prepare_insn();
                cpu_fault(vector);
            }
            if(xlat_used && protected_mode && code32 &&
               pm32_state.x.exit_kind==PM32_EXIT_TRANSFER)
                pm32_complete_transfer();
            /* Only a genuine side exit needs a single refused instruction.
             * A branch miss has already tried the target; let XRIP run. */
            const bool pm32_resume = xlat_used && protected_mode && code32 &&
                pm32_state.x.exit_kind == XLAT_EXIT_SIDE &&
                xlat_cut_misses < XLAT_CUT_MISSES;
#endif
            left = xlat_used >= left ? 0 : left - xlat_used;
            xlat_used = 0;
            if (!left || (int32_t)(timer_hw->timerawl - t0) >= (int32_t)XLAT_SLICE_US)
                break;
            xlat_cut = false;
            const unsigned long r0 = retired;
#if XLAT_LOG
            const uint32_t tx = timer_hw->timerawl;
#endif
#if XRIP_CLICK_PROFILE
            const bool pm32 = protected_mode && code32;
            const uint32_t pc_before = pm32 ? CS_BASE + XRIP_IP : 0;
#endif
#if FAST16_JIT
            /* (fast16 looks at the IRQs itself) */
            static uint32_t span = 1024u;       /* instructions for some 200 us */
            const uint32_t check = xlat_policy != XLAT_POLICY_ALWAYS && (!protected_mode || F32_ON) ? span : XLAT_XRIP_CHECK;
            const uint32_t span_t = timer_hw->timerawl;
#else
            const uint32_t check = XLAT_XRIP_CHECK;
#endif
            uint32_t chunk = left < check ? left : check;
#if XLAT_PM32
            /* PM32 follows a known branch target instead of bouncing on
             * every uncompiled instruction. Keep periodic chunk probes for
             * discovery, fall-through and collisions in the hint table. */
            if (pm32_resume)
                chunk = 1;
            const bool pm32_credit = protected_mode && code32 && !xlat_busy && !F32_ON;
            pm32_cut_armed = pm32_credit && pm32_mode_ok(cpu) &&
                xlat_cut_misses < XLAT_CUT_MISSES;
            const uint32_t pm32_t = pm32_credit ? timer_hw->timerawl : 0;
#if XLAT_LOG
            if(pm32_credit) {
                pm32_sampled=true;
                /* Sample the chunk START at full EIP, not its end weighted
                 * by all retired instructions. Nonflat CS is not direct. */
                pm32_profile_note(PM32_PROF_XRIP,XRIP_IP,CS_BASE+XRIP_IP,
                    pm32_mode_ok(cpu)?fast_memory:NULL,fast_memory_size,PM32_EXT_BASE+extended_memory_size);
            }
#endif
#endif
#if XLAT_STREAM_TRACE
            const uint32_t st_lin = CS_BASE + XRIP_IP, st_mark = st_chunk_mark();
            const uint32_t st_excl = stream_trace_excl_us(), st_t = timer_hw->timerawl;
#endif
            RUN_GUEST(chunk);
            const uint32_t ran = (uint32_t)(retired - r0);
#if FAST16_JIT
            if (check >= 1024u && chunk == check) {
                const uint32_t us = timer_hw->timerawl - span_t;
                if (us < 125u && ran >= chunk) { if (span < 32768u) span *= 2u; }
                else if (us > 250u) span = span > 2048u ? span / 2u : 1024u;
            }
#endif
#if XLAT_STREAM_TRACE
            st_chunk(st_mark, st_lin, ran, st_t, st_excl,
                     (chunk == 1u ? 1u : 0u) | (burst_seq != seq0 ? 2u : 0u));
#endif
#if XLAT_PM32
            pm32_cut_armed = false;
            if (pm32_credit && ran && burst_seq == seq0) {
                const uint32_t elapsed = timer_hw->timerawl - pm32_t;
                pm32_cache_credit(elapsed < XLAT_SLICE_US ? elapsed : XLAT_SLICE_US);
#if XLAT_LOG
                if(xlat_stats.svc_n==svc0) pm32_stats.xrip_steps+=ran;
#endif
            }
#endif
#if XLAT_LOG
            const uint32_t elapsed = timer_hw->timerawl - tx;
            xrip_ran += ran;
            xrip_us += elapsed;
#if XRIP_CLICK_PROFILE
            if (click_profile_recording && ran && burst_seq == seq0 && xlat_stats.svc_n == svc0)
                click_profile_step(tx, elapsed, ran, pm32 && protected_mode && code32, pc_before);
#endif
#endif
            left = ran >= left ? 0 : left - ran;
            if (!left || cpu->native_done || halted ||
                (int32_t)(timer_hw->timerawl - t0) >= (int32_t)XLAT_SLICE_US)
                break;
            if (!xlat_cut) {
#if XLAT_PM32
                if (ran && protected_mode && code32 && !xlat_busy) {
                    /* Admission gate samples cold continuations without
                     * marshalling state. They must still be able to warm. */
                    xlat_used = xlat_enter(cpu, left, t0, false);
                    if (xlat_used)
                        xlat_burst_native = true;
#if XLAT_LOG
                    else if (pm32_resume)
                        ++pm32_stats.side_misses;
#endif
                    continue;
                }
#endif
                if (!ran)
                    break;
                continue;
            }
            xlat_stats.cuts++;
            xlat_used = xlat_enter(cpu, left, t0, false);   /* sets xlat_armed */
            if (xlat_used) {
                xlat_stats.cut_entries++;
                xlat_burst_native = true;
            }
        }
        /* A compiler checkpoint or native back edge may return because a
         * real IRQ arrived after the CPU burst deadline. Guest registers
         * are synchronized now and fault_point is installed. Deliver it
         * before returning to device polling, even with no burst credit.
         * Do not fetch another guest opcode merely to take the IRQ. */
        if (cpu->intr && ifl && !cpu->i286_irq_shadow && !cpu->native_done && !pending_trap) {
#if XRIP_HW_IRQ_BRIDGE
            xrip_irq_boundary(cpu, xrip_bridge_begin());
#else
            xrip_irq_boundary(cpu, false);
#endif
        }
        xlat_cut = false;
#if XLAT_LOG
        /* Do not charge nested guest execution to the outer caller's PC.
         * Use the same exclusion as the burst totals below. */
        if (xrip_ran && burst_seq == seq0 && xlat_stats.svc_n == svc0) {
#if XLAT_PM32
            if(!pm32_sampled && !(protected_mode && code32))
#endif
            {
                xlat_prof_note(XLAT_PROF_XRIP, (uint32_t)segregs[regcs] << 16 | (XRIP_IP & 0xffffu),
                               segment_base[regcs] + (XRIP_IP & 0xffffu), fast_memory,
                               fast_memory_size, xrip_ran);
                xlat_prof_page(segment_base[regcs] + (XRIP_IP & 0xffffu), xrip_ran);
            }
            if (xlat_burst_native)
                xlat_stats.xrip_tail += xrip_ran;
        }
        burst_xrip_us = xrip_us;
        burst_xrip_insns = xrip_ran;
#endif
    }
    xlat_armed = false;
#if XLAT_PM32
    pm32_cut_armed = false; /* also on the setjmp/fault exit */
#endif
#else
    else
        RUN_GUEST((uint32_t)count);
#endif
    fault_point = outer_fault_point;
#if XLAT
    const uint32_t us = timer_hw->timerawl - t0;
    const uint32_t n = (uint32_t)(retired - retired0);
    const uint32_t compile_us = xlat_stats.translate_us - compile0;
#if XLAT_STREAM_TRACE
    ST_REC(ST_BURST, (xlat_burst_native ? 1u : 0u) | (burst_seq != seq0 ? 2u : 0u),
           st_mark0 & 0xffu, st_lin0, st_mark0 >> 16, n, us,
           compile_us + (pm32_stats.compile_us - st_pm32_compile0));
#endif
    if (burst_seq == seq0 && n && us > compile_us) {
        const uint32_t guest_us = us - compile_us;
        /* Limit credit from bursts that ran a slow host or device handler. */
        xlat_compile_credit(guest_us < XLAT_SLICE_US ? guest_us : XLAT_SLICE_US);
    }
#if XLAT_LOG
    {
        if (burst_seq != seq0 || xlat_stats.svc_n != svc0) {
            /* nested bursts or device service: a native handler ran guest
             * code or waited (the burst is not CPU time) */
        } else if (xlat_burst_native) {
            xlat_stats.xlat_bursts++;
            xlat_stats.xlat_us += us;
            xlat_stats.xlat_insns += n;
            xlat_stats.mix_xrip_us += burst_xrip_us;
            xlat_stats.mix_xrip_insns += burst_xrip_insns;
            xlat_stats.xlat_hist[xlat_us_bucket(us)]++;
        } else if (n) {   /* include deadline-limited XRIP bursts */
            xlat_stats.xrip_bursts++;
            xlat_stats.xrip_us += us;
            xlat_stats.xrip_insns += n;
            xlat_stats.xrip_hist[xlat_us_bucket(us)]++;
        }
    }
#endif
#endif
    flags_now();
    cpu->ip = cpu->next_ip = XRIP_IP;
}

static uint8_t get_reg8(CPU *cpu, u8 index)
{
    return ((uint8_t *)cpu->gprx)[byteregtable[index]];
}
static uint16_t get_reg16(const CPU *cpu, u8 index) { return cpu->gprx[index].r16; }
static uint32_t get_reg32(CPU *cpu, u8 index) { return cpu->gprx[index].r32; }
static void set_reg8(CPU *cpu, u8 index, u8 value)
{
    ((uint8_t *)cpu->gprx)[byteregtable[index]] = value;
}
static void set_reg16(CPU *cpu, u8 index, u16 value) { cpu->gprx[index].r16 = value; }
static void set_reg32(CPU *cpu, u8 index, u32 value) { cpu->gprx[index].r32 = value; }
uint16_t xrip_get_seg16(const CPU *cpu, u8 index)
{
    (void)cpu;
    return segregs[index];
}
void xrip_set_seg16(CPU *cpu, u8 index, u16 selector)
{
    (void)cpu;
    load_segment(index, selector);
}
uint32_t xrip_get_flags(CPU *cpu, u32 mask)
{
    flags_now();
    return cpu->flags.value & mask;
}
void xrip_set_cpu_flags(CPU *cpu, uword set, uword clear)
{
    flags_now();
    cpu->flags.value = ((cpu->flags.value | set) & ~clear & cpu->flags_mask) | 2;
}
static void set_flag(CPU *cpu, u32 mask, bool value)
{
    xrip_set_cpu_flags(cpu, value ? mask : 0, value ? 0 : mask);
}
void xrip_enable_fpu(CPU *cpu)
{
    if (cpu->fpu) fpu_delete(cpu->fpu);
    cpu->fpu = fpu_new();
}
void xrip_raise_irq(CPU *cpu)
{
#if XLAT && XLAT_EVENT_GATE
    __atomic_store_n(&cpu->intr, true, __ATOMIC_SEQ_CST);
    /* Publish the request before testing the current IF source. The state
     * is static SRAM, so a delayed producer can only cause an extra exit.
     * No guest register or compiler context is changed here. */
    if (__atomic_load_n(&xlat_state.intr, __ATOMIC_SEQ_CST) == (const volatile uint8_t *)&cpu->intr)
        xlat_irq_close(&xlat_state, timer_hw->timerawl);
#else
    cpu->intr = true;
#endif
#if XRIP_HW_IRQ_BRIDGE
    xrip_bridge_raise();
#endif
}
void xrip_set_exception(CPU *cpu, int exception, uword error)
{
    cpu->excno = exception;
    cpu->excerr = error;
    if (fault_point) {
        const bool pushes_error = exception == 8 || (exception >= 10 && exception <= 14);
        raise_fault((uint8_t)exception, pushes_error ? (int32_t)error : NO_ERROR_CODE);
    }
}
void xrip_abort_cpu(CPU *cpu, int code)
{
    (void)cpu;
    panic("XRIP 386 abort %d", code);
}

/* apps/api/cpu.h */
static inline __attribute__((always_inline)) void cpu_switch(CPU *cpu, cpu_switch_t *save, const cpu_switch_t *load)
{
    flags_now();
    if (save) {
        for (unsigned i = 0; i < 8u; ++i) save->gpr[i] = cpu->gprx[i].r32;
        for (unsigned i = 0; i < 6u; ++i) {
            save->seg[i] = segregs[i];
            save->base[i] = segment_base[i];
        }
        save->ip = cpu->next_ip;
        save->flags = cpu->flags.value;
        save->cr0 = cr0;
        save->level = cpl;
        save->cs32 = code32;
        save->ss32 = stack32;
        save->gdt_base = gdtr.base, save->gdt_limit = gdtr.limit;
        save->idt_base = idtr.base, save->idt_limit = idtr.limit;
        save->ldt = ldtr_selector, save->ldt_base = ldtr.base, save->ldt_limit = ldtr.limit;
        save->tr = tr_selector, save->tr_base = tr.base, save->tr_limit = tr.limit;
        save->tss32 = tss32;
    }
    if (!load) return;
    for (unsigned i = 0; i < 8u; ++i) cpu->gprx[i].r32 = load->gpr[i];
    if ((cr0 ^ load->cr0) & CR0_PE) set_cr0(cr0 ^ CR0_PE);
    for (unsigned i = 0; i < 6u; ++i) {
        segregs[i] = (uint16_t)load->seg[i];
        segment_base[i] = load->base[i];
    }
    cpl = protected_mode ? load->level & 3u : 0u;
    set_code32(load->cs32 != 0);
    stack32 = load->ss32 != 0;
    gdtr = (table_register_t) {load->gdt_base, load->gdt_limit};
    idtr = (table_register_t) {load->idt_base, load->idt_limit};
    ldtr_selector = (uint16_t)load->ldt, ldtr = (table_register_t) {load->ldt_base, load->ldt_limit};
    tr_selector = (uint16_t)load->tr, tr = (table_register_t) {load->tr_base, load->tr_limit};
    tss32 = load->tss32 != 0;
    cpu->flags.value = (load->flags & cpu->flags_mask) | 2;
    cpu->ip = cpu->next_ip = load->ip;
    cpu->prefetch_base = (u32)-1;
    cpu->i286_irq_shadow = false;
}
#if FAST16_JIT && FAST32
/* (twice in each call of WINN: f16s_gate()) */
static void F32_SIXTEEN(cpu_switch_near)(CPU *cpu, cpu_switch_t *save, const cpu_switch_t *load) { cpu_switch(cpu, save, load); }
#endif
void xrip_cpu_switch(CPU *cpu, cpu_switch_t *save, const cpu_switch_t *load)
{
#if FAST16_JIT && FAST32
    if (fast32_loaded && fast32_16) {
        cpu_switch_near(cpu, save, load);
        return;
    }
#endif
    cpu_switch(cpu, save, load);
}

CPU *cpu_new(int gen, CPU_CB **callbacks)
{
    static CPU_ext_accessors_t accessors = {
        .get_reg8 = get_reg8, .get_reg16 = get_reg16, .get_reg32 = get_reg32,
        .set_reg8 = set_reg8, .set_reg16 = set_reg16, .set_reg32 = set_reg32,
        .get_seg16 = xrip_get_seg16, .set_seg16 = xrip_set_seg16, .get_flags = xrip_get_flags,
        .set_flag = set_flag, .set_flags = xrip_set_cpu_flags, .enable_fpu = xrip_enable_fpu,
        .reset = xrip_reset_cpu, .step = xrip_step_cpu, .raise_irq = xrip_raise_irq,
        .setexc = xrip_set_exception, .abort = xrip_abort_cpu,
    };
    (void)gen;
    CPU *cpu = calloc(1, sizeof(*cpu));
    if (!cpu) return NULL;
    cpu->gen = 3;
    cpu->flags_mask = 0x00037fd7u;
    cpu->ext_accessors = &accessors;
    read86 = physical_read_byte;
    readw86 = bus_read16;
    readdw86 = bus_read32;
    write86 = physical_write_byte;
    writew86 = bus_write16;
    writedw86 = bus_write32;
    cpu_set_a20(cpu, 1);
    xrip_reset_cpu(cpu);
#if XRIP_HW_IRQ_BRIDGE
    xrip_bridge_init();
#endif
    if (callbacks) *callbacks = &cpu->cb;
    return cpu;
}

void cpu_intcall(CPU *cpu, uint8_t vector)
{
    XRIP_IP = cpu->next_ip;
    void *context[5];
    void **const outer_fault_point = fault_point;
    const uint32_t saved_ip = firstip, saved_esp = first_esp;
    firstip = XRIP_IP;
    first_esp = dwordregs[regsp];
    fault_point = context;
    if (__builtin_setjmp(context))
        deliver_fault();
    else
        external_interrupt(vector);
    fault_point = outer_fault_point;
    firstip = saved_ip;
    first_esp = saved_esp;
    cpu->next_ip = cpu->ip = XRIP_IP;
}

void cpu_save_regs(const CPU *cpu, CPU_regs *regs)
{
    flags_now();
    __builtin_memcpy(regs->gprx, cpu->gprx, sizeof(regs->gprx));
    regs->flags = cpu->flags;
    regs->es = XRIP_ES;
    regs->ds = XRIP_DS;
    regs->fs = XRIP_FS;
    regs->gs = XRIP_GS;
}

void cpu_restore_regs(CPU *cpu, const CPU_regs *regs)
{
    flags_op = 0;
    cpu->flags = regs->flags;
    load_segment(reges, regs->es);
    load_segment(regds, regs->ds);
    load_segment(regfs, regs->fs);
    load_segment(reggs, regs->gs);
    __builtin_memcpy(cpu->gprx, regs->gprx, sizeof(cpu->gprx));
}

cpu_int_hook_t *cpu_set_int_hook(CPU *cpu, u8 vector, cpu_int_hook_t *hook)
{
    cpu_int_hook_t *old = cpu->int_hooks[vector];
    cpu->int_hooks[vector] = hook;
    return old;
}

unsigned long cpui386_get_cycle(const CPU *cpu) { (void)cpu; return retired; }

void cpu_set_a20(CPU *cpu, int enabled)
{
    /* Match the platform's existing always-enabled A20 policy. */
    (void)enabled;
    cpu->a20_mask = UINT32_MAX;
    a20_enabled = true;
}
int cpu_get_a20(CPU *cpu) { (void)cpu; return 1; }

#define FPU_MEMORY(bits, type)                                                  \
LENT_CODE bool cpu_load##bits(void *cpu, int segment, uword address, type *value)          \
{                                                                              \
    (void)cpu; (void)segment; *value = lent_read##bits(address); return true;      \
}                                                                              \
LENT_CODE bool cpu_store##bits(void *cpu, int segment, uword address, type value)          \
{                                                                              \
    (void)cpu; (void)segment; lent_write##bits(address, value); return true;       \
}
FPU_MEMORY(8, uint8_t)
FPU_MEMORY(16, uint16_t)
FPU_MEMORY(32, uint32_t)
#undef FPU_MEMORY

bool bios_15h_E820h(CPU *cpu)
{
    /* Same physical memory map as the existing i386 backend. */
    const uint32_t index = cpu->gprx[regbx].r32;
    if (cpu->gprx[regax].r32 != 0xe820u ||
        cpu->gprx[regdx].r32 != 0x534d4150u ||
        cpu->gprx[regcx].r32 < 20 || index > 2 ||
        (index == 2 && phys_mem_size <= HMA_START)) {
        set_flag(cpu, CF, true);
        return true;
    }
    const uint32_t dst = segment_base[reges] + cpu->gprx[regdi].r16;
    const uint32_t base = index == 0 ? 0 : index == 1 ? 0xa0000u : HMA_START;
    const uint32_t length = index == 0 ? 0xa0000u : index == 1 ? 0x60000u
                                                             : phys_mem_size - HMA_START;
    pstore32(dst, base);
    pstore32(dst + 4, 0);
    pstore32(dst + 8, length);
    pstore32(dst + 12, 0);
    pstore32(dst + 16, index == 1 ? 2 : 1);
    cpu->gprx[regax].r32 = 0x534d4150u;
    cpu->gprx[regbx].r32 = index == 2 ? 0 : index + 1;
    cpu->gprx[regcx].r32 = 20;
    set_flag(cpu, CF, false);
    return true;
}

bool bios_15h_89h(CPU *cpu)
{
    const uint32_t table = segment_base[reges] + cpu->gprx[regsi].r16;
    const table_register_t gdt = {pload32(table + 0x0a) & 0xffffffu,
                                  pload16(table + 0x08)};
    if (!gdt.base || gdt.limit < 0x37) {
        cpu->gprx[regax].r8[1] = 0x86;
        set_flag(cpu, CF, true);
        return true;
    }
    const uint8_t master_mask = portin(0x21), slave_mask = portin(0xa1);
    portout(0x20, 0x11);
    portout(0x21, cpu->gprx[regbx].r8[0]);
    portout(0x21, 4);
    portout(0x21, 1);
    portout(0x21, master_mask);
    portout(0xa0, 0x11);
    portout(0xa1, cpu->gprx[regbx].r8[1]);
    portout(0xa1, 2);
    portout(0xa1, 1);
    portout(0xa1, slave_mask);

    gdtr = gdt;
    idtr = (table_register_t){pload32(table + 0x12) & 0xffffffu, pload16(table + 0x10)};
    const uint32_t return_ip = pop();
    (void)pop(); /* caller's real-mode CS is replaced by selector 30h */
    const uint16_t return_flags = pop();
    set_cr0(cr0 | CR0_PE);
    load_segment(regds, 0x18);
    load_segment(reges, 0x20);
    load_segment(regss, 0x28);
    set_code_segment(0x30, code_descriptor(0x30), 0, return_ip);
    decodeflagsword(return_flags & ~CF);
    cpu->next_ip = cpu->ip = XRIP_IP;
    cpu->gprx[regax].r8[1] = 0;
    return false; /* The native BIOS escape must not run another IRET. */
}

bool cpu_pending_trap(void) { return pending_trap; }
void cpu_pending_trap_set(bool value) { pending_trap = value; }

/* XRIP owns IRQ shadow after the legacy 286 object is removed. */
bool __not_in_flash_func(cpu_irq_shadow)(const CPU *cpu) { return cpu->i286_irq_shadow; }
void __not_in_flash_func(cpu_irq_shadow_set)(CPU *cpu, bool value) { cpu->i286_irq_shadow = value; }

#if FAST16_STATS
void xrip_debug_state(xrip_debug_t *d)
{
    memcpy(d->gpr, dwordregs, sizeof(d->gpr));
    d->eflags = flags_now()->value;
    d->ip = XRIP_IP;
    memcpy(d->seg, segregs, sizeof(d->seg));
    memcpy(d->base, segment_base, sizeof(d->base));
    d->pe = protected_mode;
    d->cs32 = code32;
    d->is_halted = halted;
    d->in_shadow = active_cpu->i286_irq_shadow;
    d->irq = active_cpu->intr;
    d->at_native_end = active_cpu->native_done;
    d->jit_busy = xlat_busy;
    d->in_fault_scope = fault_point != NULL;
}
#endif
