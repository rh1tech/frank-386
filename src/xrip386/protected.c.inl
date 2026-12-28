/* Derived from xrip/pico-286, 572890a. See LICENSE.pico-286. */
// Protected mode and paging of the 386, from the Intel 80386 Programmer's Reference Manual
// (docs/intel/i386-prm-1986.txt): chapters 5 (segments, paging), 6 (protection), 9 (interrupts)
// 15 (V86 mode) and 17 (instructions). Included by cpu.c after cpu386.c.inl.
// Fast, not exact: no segment limit or write-protect checks on memory access, task switches
// only with a 386 TSS, no debug traps.
#pragma once

static uint32_t cr2, cr3;
static uint32_t debug_registers[8]; // only stored

typedef struct {
    uint32_t base, limit;
} table_register_t;

static table_register_t gdtr, idtr;
static uint16_t ldtr_selector, tr_selector;
static table_register_t ldtr, tr;
static bool tss32; // TR holds a 386 TSS (else a 286 TSS)

// ---- Paging (chapter 5.2): page walk with two direct-mapped TLBs -------------------------------
// While CR0.PG is set, read86..writedw86 point to the paged_ functions below. A page in plain guest
// memory gets an entry in tlb[], which leads from the linear address straight to the host's; all
// others (VGA, the EMS frame, no memory) are in device_tlb[] and go on to the physical functions
// that were there before.

#define TLB_SIZE 64
#define DEVICE_TLB_SIZE 16 /* the VGA window */
#define PAGE_MASK 0xFFFFF000u
#define TLB_NONE 0xFFFu    /* no page */

typedef struct {
    uint32_t read, write; // linear page, + 1 for CPL 3, whose accesses of this kind need no page walk
    uint32_t host; // host address of linear address 0, as this page is mapped
} tlb_entry_t;

typedef struct {
    uint32_t page; // linear address >> 12; ~0 = empty
    uint32_t frame; // physical address of the page
    bool user, writable, dirty; // U/S and R/W of directory and table together, D set
} device_tlb_entry_t;

static tlb_entry_t tlb[TLB_SIZE];
static device_tlb_entry_t device_tlb[DEVICE_TLB_SIZE];
static uint32_t fast_size, extended_size; // what is direct memory without paging
#if !defined(NO_PAGING)
static uint32_t cached_limit; // the same for the page cache: ega128_map.cpu_limit
#endif
static read86_t physical_read8;
static read86w_t physical_read16;
static read86dw_t physical_read32;
static write86_t physical_write8;
static write86w_t physical_write16;
static write86dw_t physical_write32;

static uint32_t paging_changes; // so often the TLBs were emptied

static void flush_tlb(void) {
    paging_changes++;
    for (int i = 0; i < TLB_SIZE; i++) tlb[i].read = tlb[i].write = TLB_NONE;
    for (int i = 0; i < DEVICE_TLB_SIZE; i++) device_tlb[i].page = ~0u;
}

#if FAST32
static bool f32p_inside; // fast32p.inl: fast32p_run() waits for this access
static void f32p_fault(void);
#endif

static __attribute__((noreturn)) void page_fault(uint32_t linear, uint8_t error_code) {
#if FAST32
    if (f32p_inside) f32p_fault();
#endif
    cr2 = linear;
    raise_fault(14, error_code);
}

#if F32_PAST_PAGES
#include "past_pages.inl"
#else
#define past_by(physical) 0u
#define past_read(physical, width) \
    ((width) == 1 ? physical_read8(physical) : (width) == 2 ? physical_read16(physical) : physical_read32(physical))
#define past_write(physical, v, width) \
    ((width) == 1 ? physical_write8(physical, (uint8_t) (v)) : (width) == 2 ? physical_write16(physical, (uint16_t) (v)) \
                                                                         : physical_write32(physical, v))
#define PHYSICAL(host) ((uint32_t) (uintptr_t) (host) - (uint32_t) (uintptr_t) fast_memory)
#endif
#define table_read32(physical) past_read(physical, 4u)
#define table_write32(physical, v) past_write(physical, v, 4u)

// The host's address of a whole page of plain guest memory, or NULL
static LENT_CODE uint8_t *direct_frame(uint32_t frame) {
    if (frame < fast_size) return fast_memory + frame + past_by(frame);
    if (frame - HMA_START < extended_size && extended_size - (frame - HMA_START) >= 0x1000u)
        return extended_memory + (frame - HMA_START) + past_by(frame);
    return NULL;
}

/* Pages with the code of traces have no entry for writes: paged_write_slow()
 * tells of those. */
#if FAST16_JIT && FAST32
#define HAS_CODE(frame) jit32_has_code(frame, 0x1000u)
static LENT_CODE bool unchanged_code(uint32_t physical, uint32_t v, uint32_t width)
{
    if (!HAS_CODE(physical & PAGE_MASK)) return false;
    uint32_t was;
    const uint8_t *const at = fast_memory + physical + past_by(physical);
    was = width == 1u ? *at : width == 2u ? *(const uint16_t *)(const void *)at : *(const uint32_t *)(const void *)at;
    if (was == v) return true;
    if (AWAY(jit32_written)(physical, width)) jit32_killed = 1;
    return false;
}
#define SAME_CODE(physical, v, width) (jit32_code_size && unchanged_code(physical, v, width))
#else
#define HAS_CODE(frame) false
#define SAME_CODE(physical, v, width) false
#endif
#define PAGE_FAULT(linear, error_code) do { AWAY(page_fault)(linear, error_code); __builtin_unreachable(); } while (0)
static LENT_CODE uint32_t page_walk(uint32_t linear, bool write) {
    const bool user = USER_ACCESS;
    const uint8_t error_code = (write ? 2 : 0) | (user ? 4 : 0);
    const uint32_t directory_address = (cr3 & PAGE_MASK) + (linear >> 22) * 4;
    const uint32_t directory = table_read32(directory_address);
    if (!(directory & 1)) PAGE_FAULT(linear, error_code);
    const uint32_t table_address = (directory & PAGE_MASK) + ((linear >> 12) & 0x3FF) * 4;
    const uint32_t table = table_read32(table_address);
    if (!(table & 1)) PAGE_FAULT(linear, error_code);
    const bool user_page = directory & table & 4, writable = directory & table & 2;
    if (user && (!user_page || (write && !writable))) PAGE_FAULT(linear, error_code | 1);
    // the 386 sets the accessed bits, and the dirty bit on a write
    if (!(directory & 0x20)) table_write32(directory_address, directory | 0x20);
    const uint32_t new_table = table | 0x20 | (write ? 0x40 : 0);
    if (new_table != table) table_write32(table_address, new_table);
    const uint32_t frame = new_table & PAGE_MASK, page = linear & PAGE_MASK;
    uint8_t *const host = direct_frame(frame);
    if (host) { // for this level; the other one comes here for itself
        tlb_entry_t *entry = &tlb[(linear >> 12) & (TLB_SIZE - 1)];
        entry->read = page | user;
        entry->write = new_table & 0x40 && (writable || !user) && !HAS_CODE(frame) ? page | user : TLB_NONE;
        entry->host = (uint32_t) (uintptr_t) host - page;
#if F32_PAST_PAGES // (an interrupt came to past_fault() meanwhile)
        if (host != direct_frame(frame)) entry->read = entry->write = TLB_NONE;
#endif
    } else {
        device_tlb[(linear >> 12) & (DEVICE_TLB_SIZE - 1)] =
            (device_tlb_entry_t) {linear >> 12, frame, user_page, writable, new_table & 0x40};
    }
    return frame | (linear & 0xFFF);
}

static LENT_CODE uint32_t translate(uint32_t linear, bool write) {
    const device_tlb_entry_t *entry = &device_tlb[(linear >> 12) & (DEVICE_TLB_SIZE - 1)];
    if (entry->page == linear >> 12 && (!write || entry->dirty) &&
        (!USER_ACCESS || (entry->user && (!write || entry->writable)))) {
        return entry->frame | (linear & 0xFFF);
    }
    return page_walk(linear, write);
}

// What tlb[] does not have. A word or dword that crosses a page goes in parts; both pages are
// looked up before the first part is written.
static LENT_CODE uint32_t paged_read_slow(uint32_t a, uint32_t width) {
    if ((a & 0xFFF) + width > 0x1000u) {
        uint32_t value = 0;
        for (uint32_t i = 0; i < width; i++) value |= (uint32_t) past_read(translate(a + i, false), 1u) << i * 8;
        return value;
    }
    const uint32_t physical = translate(a, false);
    return past_read(physical, width);
}
static LENT_CODE void paged_write_slow(uint32_t a, uint32_t v, uint32_t width) {
    if ((a & 0xFFF) + width > 0x1000u) {
        (void) translate(a, true);
        (void) translate(a + width - 1, true);
        for (uint32_t i = 0; i < width; i++) {
            const uint32_t physical = translate(a + i, true);
            const uint8_t byte = (uint8_t) (v >> i * 8);
            if (!SAME_CODE(physical, byte, 1)) past_write(physical, byte, 1u);
        }
        return;
    }
    const uint32_t physical = translate(a, true);
    if (SAME_CODE(physical, v, width)) return;
    past_write(physical, v, width);
}

// The page of the last byte is what has to match: another one than the first byte's never does.
#define TLB_HIT(entry, kind, a, width) \
    likely((entry)->kind == ((((a) + (width) - 1u) & PAGE_MASK) | USER_ACCESS))
#define TLB_ENTRY(a) (&tlb[((a) >> 12) & (TLB_SIZE - 1)])
#define TLB_HOST(entry, a) ((void *) (uintptr_t) ((entry)->host + (a)))

static __time_critical_func() uint8_t paged_read8(uint32_t a) {
    const tlb_entry_t *const entry = TLB_ENTRY(a);
    return TLB_HIT(entry, read, a, 1) ? *(uint8_t *) TLB_HOST(entry, a) : (uint8_t) LENT(paged_read_slow)(a, 1);
}
static __time_critical_func() uint16_t paged_read16(uint32_t a) {
    const tlb_entry_t *const entry = TLB_ENTRY(a);
    if (!TLB_HIT(entry, read, a, 2)) return (uint16_t) LENT(paged_read_slow)(a, 2);
    uint16_t value;
    __builtin_memcpy(&value, TLB_HOST(entry, a), 2);
    return value;
}
static __time_critical_func() uint32_t paged_read32(uint32_t a) {
    const tlb_entry_t *const entry = TLB_ENTRY(a);
    if (!TLB_HIT(entry, read, a, 4)) return LENT(paged_read_slow)(a, 4);
    uint32_t value;
    __builtin_memcpy(&value, TLB_HOST(entry, a), 4);
    return value;
}
static __time_critical_func() void paged_write8(uint32_t a, uint8_t v) {
    const tlb_entry_t *const entry = TLB_ENTRY(a);
    if (TLB_HIT(entry, write, a, 1)) *(uint8_t *) TLB_HOST(entry, a) = v;
    else LENT(paged_write_slow)(a, v, 1);
}
static __time_critical_func() void paged_write16(uint32_t a, uint16_t v) {
    const tlb_entry_t *const entry = TLB_ENTRY(a);
    if (TLB_HIT(entry, write, a, 2)) __builtin_memcpy(TLB_HOST(entry, a), &v, 2);
    else LENT(paged_write_slow)(a, v, 2);
}
static __time_critical_func() void paged_write32(uint32_t a, uint32_t v) {
    const tlb_entry_t *const entry = TLB_ENTRY(a);
    if (TLB_HIT(entry, write, a, 4)) __builtin_memcpy(TLB_HOST(entry, a), &v, 4);
    else LENT(paged_write_slow)(a, v, 4);
}

/* Mode transitions and system instructions are cold relative to the
 * real-mode execution path. Keep them in flash rather than the startup
 * heap's RAM region; noinline below keeps cold bodies out of RAM callers. */
static void set_paging(bool on) {
    if (on == (read86 == paged_read8)) return;
#if XLAT
    xlat_paging();      /* direct backing / paging transition */
#endif
    if (on) {
        fast_size = fast_memory_size;
        extended_size = extended_memory_size;
        fast_memory_size = extended_memory_size = 0;
#if !defined(NO_PAGING)
        cached_limit = ega128_map.cpu_limit;
        ega128_map.cpu_limit = 0;
#endif
        physical_read8 = read86, physical_read16 = readw86, physical_read32 = readdw86;
        physical_write8 = write86, physical_write16 = writew86, physical_write32 = writedw86;
        read86 = paged_read8, readw86 = paged_read16, readdw86 = paged_read32;
        write86 = paged_write8, writew86 = paged_write16, writedw86 = paged_write32;
    } else {
        fast_memory_size = fast_size;
        extended_memory_size = extended_size;
#if !defined(NO_PAGING)
        ega128_map.cpu_limit = cached_limit;
#endif
        read86 = physical_read8, readw86 = physical_read16, readdw86 = physical_read32;
        write86 = physical_write8, writew86 = physical_write16, writedw86 = physical_write32;
    }
    flush_tlb();
}

static void set_cr0(uint32_t value) {
    value |= CR0_ET;
    const uint32_t changed = cr0 ^ value;
#if XLAT_STREAM_TRACE
    st_cr0(value);
#endif
#if XLAT_WORKLOAD_PROFILE
    workload_cr0(cr0, value);
#endif
    cr0 = value;
    protected_mode = (cr0 & CR0_PE) && !v86;
    if (!(cr0 & CR0_PE)) cpl = 0;
    if (changed & CR0_PG) set_paging(cr0 & CR0_PG);
}

// ---- Descriptors (chapter 5.1) ----------------------------------------------------------------

typedef struct {
    uint32_t low, high;
} descriptor_t;

static __time_critical_func() INLINE uint32_t descriptor_base(descriptor_t d) {
    return d.low >> 16 | (d.high & 0xFF) << 16 | (d.high & 0xFF000000u);
}

static __time_critical_func() INLINE uint32_t descriptor_limit(descriptor_t d) {
    const uint32_t limit = (d.low & 0xFFFF) | (d.high & 0xF0000);
    return d.high & (1u << 23) ? limit << 12 | 0xFFF : limit; // G: 4K units
}

static __time_critical_func() INLINE bool is_present(descriptor_t d) { return d.high >> 15 & 1; }
static __time_critical_func() INLINE uint8_t descriptor_dpl(descriptor_t d) { return d.high >> 13 & 3; }
static __time_critical_func() INLINE bool is_segment(descriptor_t d) { return d.high >> 12 & 1; } // code or data, not system
static __time_critical_func() INLINE bool is_code(descriptor_t d) { return is_segment(d) && (d.high >> 11 & 1); }
static __time_critical_func() INLINE bool is_conforming(descriptor_t d) { return is_code(d) && (d.high >> 10 & 1); }
static __time_critical_func() INLINE uint8_t system_type(descriptor_t d) { return d.high >> 8 & 0xF; }
static __time_critical_func() INLINE bool is_big(descriptor_t d) { return d.high >> 22 & 1; } // D/B: 32-bit
static __time_critical_func() INLINE uint32_t gate_offset(descriptor_t d) { // 286 gates (type < 8) have a 16-bit offset
    return (d.low & 0xFFFF) | (system_type(d) & 8 ? d.high & 0xFFFF0000u : 0);
}

static __time_critical_func() uint32_t system_read32(uint32_t linear) {
    supervisor_access = 1;
    const uint32_t value = mem_read32(linear);
    supervisor_access = 0;
    return value;
}

static __time_critical_func() uint16_t system_read16(uint32_t linear) {
    supervisor_access = 1;
    const uint16_t value = mem_read16(linear);
    supervisor_access = 0;
    return value;
}

static __time_critical_func() void system_write16(uint32_t linear, uint16_t value) {
    supervisor_access = 1;
    mem_write16(linear, value);
    supervisor_access = 0;
}

static __time_critical_func() void system_write32(uint32_t linear, uint32_t value) {
    supervisor_access = 1;
    mem_write32(linear, value);
    supervisor_access = 0;
}

// Linear address of a selector's descriptor in the GDT or LDT; 0 if it is outside the table.
static __time_critical_func() uint32_t descriptor_address(uint16_t selector) {
    const table_register_t *table = selector & 4 ? &ldtr : &gdtr;
    if ((selector | 7u) > table->limit) return 0;
    return table->base + (selector & ~7u);
}

// Reads a descriptor; false for a null selector or one outside its table.
static __time_critical_func() bool read_descriptor(uint16_t selector, descriptor_t *d) {
    const uint32_t address = descriptor_address(selector);
    if (!(selector & ~3u) || !address) return false;
    d->low = system_read32(address);
    d->high = system_read32(address + 4);
    return true;
}

static __time_critical_func() void mark_accessed(uint16_t selector, descriptor_t *d) {
    if (!(d->high & 0x100)) {
        d->high |= 0x100;
        system_write32(descriptor_address(selector) + 4, d->high);
    }
}

// SS needs a writable data segment at the CPL; the others a data or readable code segment that the
// CPL and RPL may use (DPL >= both, or conforming code).
static inline bool segment_load_allowed(uint8_t segment, uint16_t selector, descriptor_t d) {
    const bool readable_or_writable = d.high >> 9 & 1;
    return is_segment(d) && (segment == regss
                             ? !is_code(d) && readable_or_writable && (selector & 3) == cpl && descriptor_dpl(d) == cpl
                             : (!is_code(d) || readable_or_writable) &&
                               (is_conforming(d) || (descriptor_dpl(d) >= cpl && descriptor_dpl(d) >= (selector & 3))));
}
static inline void install_segment(uint8_t segment, uint16_t selector, descriptor_t d) {
    mark_accessed(selector, &d);
    segregs[segment] = selector;
    segment_base[segment] = descriptor_base(d);
    if (segment == regss) stack32 = is_big(d);
    if (segment == regcs) set_code32(is_big(d));
}
static __time_critical_func() void load_segment_protected(uint8_t segment, uint16_t selector) {
    if (!(selector & ~3u)) { // a null selector: allowed, but not for SS
        if (segment == regss) raise_fault(13, 0);
        segregs[segment] = selector;
        segment_base[segment] = 0;
        return;
    }
    descriptor_t d;
    if (!read_descriptor(selector, &d) || !segment_load_allowed(segment, selector, d)) raise_fault(13, selector & ~3u);
    if (!is_present(d)) raise_fault(segment == regss ? 12 : 11, selector & ~3u);
    install_segment(segment, selector, d);
}

// ---- Control transfers (chapter 6.3) ----------------------------------------------------------

// The descriptor of a far transfer target: #GP if it is not code, #NP if not present.
static __time_critical_func() descriptor_t code_descriptor(uint16_t selector) {
    descriptor_t d;
    if (!(selector & ~3u)) raise_fault(13, 0);
    if (!read_descriptor(selector, &d) || !is_code(d)) raise_fault(13, selector & ~3u);
    if (!is_present(d)) raise_fault(11, selector & ~3u);
    return d;
}

static __time_critical_func() void set_code_segment(uint16_t selector, descriptor_t d, uint8_t privilege, uint32_t offset) {
    mark_accessed(selector, &d);
    segregs[regcs] = (selector & ~3u) | privilege;
    segment_base[regcs] = descriptor_base(d);
    set_code32(is_big(d));
    cpl = privilege;
    xrip_ip = offset;
}

static __time_critical_func() void load_stack(uint16_t selector, uint32_t esp) {
    descriptor_t d;
    if (!read_descriptor(selector, &d) || !is_segment(d)) raise_fault(10, selector & ~3u); // #TS
    if (!is_present(d)) raise_fault(12, selector & ~3u);
    segregs[regss] = selector;
    segment_base[regss] = descriptor_base(d);
    stack32 = is_big(d);
    if (stack32) dwordregs[regsp] = esp;
    else XRIP_SP = esp;
}

// The stack for a more privileged level comes from the TSS: SS0:ESP0 and so on.
static __time_critical_func() void load_inner_stack(uint8_t level) {
    if (tss32) {
        const uint32_t esp = system_read32(tr.base + 4 + level * 8);
        load_stack(system_read16(tr.base + 8 + level * 8), esp);
    } else {
        const uint16_t sp = system_read16(tr.base + 2 + level * 4);
        load_stack(system_read16(tr.base + 4 + level * 4), sp);
    }
}

static __time_critical_func() void push_sized(uint32_t value, bool size32) {
    if (size32) push32(value);
    else push((uint16_t) value);
}

static __time_critical_func() uint32_t pop_sized(bool size32) {
    return size32 ? pop32() : pop();
}

// A far JMP or CALL straight to a code segment keeps the CPL: the segment must be conforming with
// DPL <= CPL, or non-conforming with DPL = CPL and RPL <= CPL.
static __time_critical_func() void check_direct_code(uint16_t selector, descriptor_t code) {
    const bool allowed = is_conforming(code) ? descriptor_dpl(code) <= cpl
                                             : descriptor_dpl(code) == cpl && (selector & 3) <= cpl;
    if (!allowed) raise_fault(13, selector & ~3u);
}

// A call gate must be visible from the CPL and the RPL of its selector.
static __time_critical_func() void check_gate(uint16_t selector, descriptor_t gate) {
    if (descriptor_dpl(gate) < cpl || descriptor_dpl(gate) < (selector & 3)) raise_fault(13, selector & ~3u);
    if (!is_present(gate)) raise_fault(11, selector & ~3u);
}

// system_read32() and so on for what is lent (lent_code.h)
#define LENT_SYSTEM(bits) \
static inline __attribute__((always_inline)) uint##bits##_t lent_system_read##bits(uint32_t linear) { \
    supervisor_access = 1; \
    const uint##bits##_t value = lent_read##bits(linear); \
    supervisor_access = 0; \
    return value; \
} \
static inline __attribute__((always_inline)) void lent_system_write##bits(uint32_t linear, uint##bits##_t value) { \
    supervisor_access = 1; \
    lent_write##bits(linear, value); \
    supervisor_access = 0; \
}
LENT_SYSTEM(16)
LENT_SYSTEM(32)

// LLDT and task switches: a null selector leaves no LDT.
static LENT_CODE void load_ldtr(uint16_t selector) {
    descriptor_t d;
    ldtr_selector = selector;
    ldtr = (table_register_t) {0, 0};
    if (!(selector & ~3u)) return;
    if (!AWAY(read_descriptor)(selector, &d) || is_segment(d) || system_type(d) != 2) AWAY(raise_fault)(13, selector & ~3u);
    if (!is_present(d)) AWAY(raise_fault)(11, selector & ~3u);
    ldtr = (table_register_t) {descriptor_base(d), descriptor_limit(d)};
}

static void set_tss_busy(uint16_t selector, bool busy) {
    const uint32_t address = descriptor_address(selector) + 4;
    const uint32_t high = system_read32(address);
    system_write32(address, busy ? high | 0x200 : high & ~0x200u);
}

// ---- Task switch (chapter 7), 386 TSS only ----------------------------------------------------
// The current state goes into the current TSS, the new one comes from the TSS (or task gate) at
// selector. EIP must already be the return address. CALL (and INT through a task gate) links the
// new task back to the old one and sets NT; IRET with NT goes back along that link.

enum { TASK_JMP, TASK_CALL, TASK_IRET };

static __attribute__((noinline)) void task_v86_segments(const uint8_t *order, const uint16_t *segments) {
    for (int i = 0; i < 6; i++) load_segment(order[i], segments[i]);
}

// The 386 TSS: EIP at 20h, EFLAGS 24h, EAX..EDI 28h-44h, ES CS SS DS FS GS 48h-5Ch, LDT 60h, CR3 1Ch
static LENT_CODE void task_switch(uint16_t selector, uint8_t reason, int32_t error_code) {
    descriptor_t d;
    if (!AWAY(read_descriptor)(selector, &d) || is_segment(d)) AWAY(raise_fault)(13, selector & ~3u);
    if (system_type(d) == 5) { // a task gate in the GDT or LDT
        if (!is_present(d)) AWAY(raise_fault)(11, selector & ~3u);
        selector = d.low >> 16;
        if ((selector & 4) || !AWAY(read_descriptor)(selector, &d) || is_segment(d)) AWAY(raise_fault)(13, selector & ~3u);
    }
    if (system_type(d) != (reason == TASK_IRET ? 0xB : 9)) { // a busy, or an available, 386 TSS
        if ((system_type(d) & 7) == 1 || (system_type(d) & 7) == 3) AWAY(printf)("[CPU] 286 TSS is not emulated\r\n");
        AWAY(raise_fault)(13, selector & ~3u);
    }
    if (!is_present(d)) AWAY(raise_fault)(11, selector & ~3u);
    if (descriptor_limit(d) < 0x67 || !tss32) AWAY(raise_fault)(10, selector & ~3u);

    uint32_t flags = AWAY(makeflagsword)() | (x86_flags.value & 0x30000);
    if (reason == TASK_IRET) flags &= ~0x4000u; // the old task leaves its nested state
    lent_system_write32(tr.base + 0x20, xrip_ip);
    lent_system_write32(tr.base + 0x24, flags);
    for (int r = 0; r < 8; r++) lent_system_write32(tr.base + 0x28 + r * 4, dwordregs[r]);
    static const uint8_t order[6] = {reges, regcs, regss, regds, regfs, reggs};
    for (int i = 0; i < 6; i++) lent_system_write16(tr.base + 0x48 + i * 4, segregs[order[i]]);
    if (reason != TASK_CALL) AWAY(set_tss_busy)(tr_selector, false);
    if (reason != TASK_IRET) AWAY(set_tss_busy)(selector, true);

    const uint32_t base = descriptor_base(d);
    if (reason == TASK_CALL) lent_system_write16(base, tr_selector); // back link
    // read the whole new state before CR3 changes the address space
    const uint32_t new_cr3 = lent_system_read32(base + 0x1C), new_eip = lent_system_read32(base + 0x20);
    uint32_t new_flags = lent_system_read32(base + 0x24), registers[8];
    uint16_t segments[6];
    for (int r = 0; r < 8; r++) registers[r] = lent_system_read32(base + 0x28 + r * 4);
    for (int i = 0; i < 6; i++) segments[i] = lent_system_read16(base + 0x48 + i * 4);
    const uint16_t ldt = lent_system_read16(base + 0x60);

    tr_selector = selector;
    tr = (table_register_t) {base, descriptor_limit(d)};
    cr0 |= 8; // TS
    if (cr0 & CR0_PG) {
        cr3 = new_cr3;
        AWAY(flush_tlb)();
    }
    if (reason == TASK_CALL) new_flags |= 0x4000; // NT
    x86_flags.value = (new_flags & 0x37FD5) | 2; // (makeflagsword() left no lazy ones)
    memcpy(dwordregs, registers, sizeof registers);
    load_ldtr(ldt);
    protected_mode = !v86;
    if (v86) { // a V86 task: segments as in real mode
        cpl = 3;
        stack32 = 0;
        set_code32(0);
        AWAY(task_v86_segments)(order, segments);
        xrip_ip = new_eip & 0xFFFF;
    } else {
        const uint16_t cs = segments[1];
        AWAY(set_code_segment)(cs, AWAY(code_descriptor)(cs), cs & 3, new_eip);
        for (int i = 0; i < 6; i++) {
            if (order[i] != regcs) AWAY(load_segment_protected)(order[i], segments[i]);
        }
    }
    if (error_code != NO_ERROR_CODE) AWAY(push32)(error_code);
}

static __time_critical_func() void far_jump(uint16_t selector, uint32_t offset) {
    if (!protected_mode) {
        xrip_ip = offset;
        load_segment(regcs, selector);
        XLAT_BRANCH_SEEN();
        return;
    }
    descriptor_t d;
    if (!read_descriptor(selector, &d)) raise_fault(13, selector & ~3u);
    if (!is_segment(d)) { // a call gate, to the same privilege level
        const uint8_t type = system_type(d);
        if (type != 4 && type != 0xC) {
            LENT(task_switch)(selector, TASK_JMP, NO_ERROR_CODE);
            return;
        }
        check_gate(selector, d);
        selector = d.low >> 16;
        offset = gate_offset(d);
        const descriptor_t code = code_descriptor(selector);
        if (is_conforming(code) ? descriptor_dpl(code) > cpl : descriptor_dpl(code) != cpl) raise_fault(13, selector & ~3u);
        set_code_segment(selector, code, cpl, offset);
        return;
    }
    const descriptor_t code = code_descriptor(selector);
    check_direct_code(selector, code);
    set_code_segment(selector, code, cpl, offset);
}

static __time_critical_func() void far_call(uint16_t selector, uint32_t offset, bool size32) {
    if (!protected_mode) {
        push_sized(XRIP_CS, size32);
        push_sized(xrip_ip, size32);
        xrip_ip = offset;
        load_segment(regcs, selector);
        return;
    }
    descriptor_t d;
    if (!read_descriptor(selector, &d)) raise_fault(13, selector & ~3u);
    if (is_segment(d)) {
        const descriptor_t code = code_descriptor(selector);
        check_direct_code(selector, code);
        push_sized(XRIP_CS, size32);
        push_sized(xrip_ip, size32);
        set_code_segment(selector, code, cpl, offset);
        return;
    }
    const uint8_t type = system_type(d);
    if (type != 4 && type != 0xC) {
        LENT(task_switch)(selector, TASK_CALL, NO_ERROR_CODE);
        return;
    }
    check_gate(selector, d);
    const bool gate32 = type == 0xC;
    const uint16_t target = d.low >> 16;
    const descriptor_t code = code_descriptor(target);
    const uint8_t privilege = is_conforming(code) ? cpl : descriptor_dpl(code);
    if (privilege > cpl) raise_fault(13, target & ~3u);
    if (privilege < cpl) { // to an inner level: new stack, copy the parameters
        const uint8_t count = d.high & 0x1F;
        const uint16_t old_ss = XRIP_SS;
        const uint32_t old_esp = stack_top(), old_base = SS_BASE;
        uint32_t parameters[32];
        for (uint8_t i = 0; i < count; i++) {
            const uint32_t address = old_base + old_esp + i * (gate32 ? 4 : 2);
            parameters[i] = gate32 ? mem_read32(address) : mem_read16(address);
        }
        cpl = privilege;
        load_inner_stack(privilege);
        push_sized(old_ss, gate32);
        push_sized(old_esp, gate32);
        for (int i = count - 1; i >= 0; i--) push_sized(parameters[i], gate32);
    }
    push_sized(XRIP_CS, gate32);
    push_sized(xrip_ip, gate32);
    set_code_segment(target, code, privilege, gate_offset(d));
}

// After a return to an outer level, ES, DS, FS and GS that the new level may not use become null.
static __time_critical_func() void null_inner_segments(void) {
    static const uint8_t data_registers[4] = {reges, regds, regfs, reggs};
    for (int i = 0; i < 4; i++) {
        const uint8_t segment = data_registers[i];
        descriptor_t d;
        if (read_descriptor(segregs[segment], &d) && !is_conforming(d) && descriptor_dpl(d) < cpl) {
            segregs[segment] = 0;
            segment_base[segment] = 0;
        }
    }
}

static __time_critical_func() void far_return(bool size32, uint16_t release) {
    const uint32_t offset = pop_sized(size32);
    const uint16_t selector = pop_sized(size32);
    stack_add(release);
    if (!protected_mode) {
        xrip_ip = offset;
        load_segment(regcs, selector);
        XLAT_BRANCH_SEEN();
        return;
    }
    const uint8_t privilege = selector & 3;
    if (privilege < cpl) raise_fault(13, selector & ~3u);
    const descriptor_t code = code_descriptor(selector);
    if (privilege > cpl) { // to an outer level: its stack was saved after the return address
        const uint32_t esp = pop_sized(size32);
        const uint16_t ss = pop_sized(size32);
        set_code_segment(selector, code, privilege, offset);
        load_stack(ss, esp);
        stack_add(release);
        null_inner_segments();
        return;
    }
    set_code_segment(selector, code, privilege, offset);
}

// ---- Interrupts and exceptions (chapter 9) ------------------------------------------------------

static __time_critical_func() void protected_interrupt(uint8_t vector, int32_t error_code, bool software) {
#if XLAT_STREAM_TRACE
    if (software) st_int(vector);
#endif
#if XLAT_WORKLOAD_PROFILE
    if (software) workload_int(vector, wl_mode());
#endif
    const bool from_v86 = v86;
    if (from_v86 && software && iopl < 3) raise_fault(13, 0);
    const uint16_t idt_error = vector * 8 + 2 + !software; // bit 0 (EXT): not caused by INT n
    if (vector * 8u + 7 > idtr.limit) raise_fault(13, idt_error);
    const descriptor_t gate = {system_read32(idtr.base + vector * 8), system_read32(idtr.base + vector * 8 + 4)};
    const uint8_t type = system_type(gate);
    if (type == 5) { // a task gate: the TSS selector is in it
        if (software && descriptor_dpl(gate) < cpl) raise_fault(13, idt_error);
        if (!is_present(gate)) raise_fault(11, idt_error);
        LENT(task_switch)(gate.low >> 16, TASK_CALL, error_code);
        return;
    }
    if (is_segment(gate) || (type & 7) < 6) raise_fault(13, idt_error); // 286/386 interrupt and trap gates
    if (software && descriptor_dpl(gate) < cpl) raise_fault(13, idt_error);
    if (!is_present(gate)) raise_fault(11, idt_error);
    const bool gate32 = type & 8;
    const uint16_t selector = gate.low >> 16;
    const descriptor_t code = code_descriptor(selector);
    const uint8_t privilege = is_conforming(code) ? cpl : descriptor_dpl(code);
    if (privilege > cpl || (from_v86 && privilege)) raise_fault(13, selector & ~3u);
    const uint32_t flags = makeflagsword() | (x86_flags.value & 0x30000); // with RF and VM
    if (privilege < cpl) { // from V86 mode too: CPL 3 to 0
        const uint16_t old_ss = XRIP_SS;
        const uint32_t old_esp = dwordregs[regsp];
        cpl = privilege;
        load_inner_stack(privilege);
        if (from_v86) { // the V86 segment registers go on the stack and become null
            static const uint8_t saved[4] = {reggs, regfs, regds, reges};
            for (int i = 0; i < 4; i++) {
                push_sized(segregs[saved[i]], gate32);
                segregs[saved[i]] = 0;
                segment_base[saved[i]] = 0;
            }
        }
        push_sized(old_ss, gate32);
        push_sized(old_esp, gate32);
    }
    push_sized(flags, gate32);
    push_sized(XRIP_CS, gate32);
    push_sized(xrip_ip, gate32);
    if (error_code != NO_ERROR_CODE) push_sized(error_code, gate32);
    set_code_segment(selector, code, privilege, gate_offset(gate));
    x86_flags.value &= ~0x34100u; // TF, NT, RF, VM
    protected_mode = 1;
    if (!(type & 1)) ifl = 0; // an interrupt gate, not a trap gate
}

// IRETD at CPL 0 with VM set in the popped EFLAGS: the V86 task's ESP, SS, ES, DS, FS, GS follow.
static __time_critical_func() void enter_v86(uint32_t offset, uint16_t selector, uint32_t flags) {
    const uint32_t esp = pop32();
    const uint16_t ss = pop32(), es = pop32(), ds = pop32(), fs = pop32(), gs = pop32();
    flags_now()->value = flags & 0x37FD5;
    protected_mode = 0; // segment loads work as in real mode now
    cpl = 3;
    stack32 = 0;
    set_code32(0);
    load_segment(regcs, selector);
    load_segment(regss, ss);
    load_segment(reges, es);
    load_segment(regds, ds);
    load_segment(regfs, fs);
    load_segment(reggs, gs);
    dwordregs[regsp] = esp;
    xrip_ip = offset & 0xFFFF;
}

static __time_critical_func() void interrupt_return(bool size32) {
    if (v86) check_v86_iopl(); // with IOPL 3 it works as in real mode
#if XLAT_STREAM_TRACE
    st_iret();
#endif
#if XLAT_WORKLOAD_PROFILE
    wl_iret_hook();
#endif
    if (!protected_mode) {
        xrip_ip = pop_sized(size32);
        load_segment(regcs, pop_sized(size32));
        set_flags(pop_sized(size32), size32 ? 0x17FD5 : 0x7FD5);
        XLAT_BRANCH_SEEN();
        return;
    }
    if (nt) { // return to the task in the back link
        LENT(task_switch)(system_read16(tr.base), TASK_IRET, NO_ERROR_CODE);
        return;
    }
    const uint32_t offset = pop_sized(size32);
    const uint16_t selector = pop_sized(size32);
    const uint32_t flags = pop_sized(size32);
    if (size32 && (flags & 0x20000) && cpl == 0) {
        enter_v86(offset, selector, flags);
        return;
    }
    const uint8_t privilege = selector & 3;
    if (privilege < cpl) raise_fault(13, selector & ~3u);
    const descriptor_t code = code_descriptor(selector);
    set_flags(flags, size32 ? 0x17FD5 : 0x7FD5); // with the old CPL
    if (privilege > cpl) {
        const uint32_t esp = pop_sized(size32);
        const uint16_t ss = pop_sized(size32);
        set_code_segment(selector, code, privilege, offset);
        load_stack(ss, esp);
        null_inner_segments();
        return;
    }
    set_code_segment(selector, code, privilege, offset);
}

// An interrupt that does not come from INT n: an IRQ or the single-step trap.
static __time_critical_func() void external_interrupt(uint8_t vector) {
    if (cr0 & CR0_PE) protected_interrupt(vector, NO_ERROR_CODE, false);
    else real_interrupt(vector);
}

// exec86() comes here after raise_fault(): the instruction is undone (EIP, ESP) and the exception
// goes through the IDT. A fault while delivering one is a double fault; one more resets the CPU.
static __time_critical_func() void deliver_fault(void) {
    static uint8_t depth;
    supervisor_access = 0;
    xrip_ip = firstip;
    dwordregs[regsp] = first_esp;
    if (depth == 2) {
        printf("[CPU] triple fault: reset\r\n");
        depth = 0;
        reset86();
        return;
    }
    if (depth++ == 1) {
        fault_vector = 8;
        fault_error = 0;
    }
    if (cr0 & CR0_PE) protected_interrupt(fault_vector, fault_error, false);
    else real_interrupt(fault_vector);
    depth = 0;
}

// IN, OUT, INS, OUTS: every port byte needs a 0 bit in the I/O permission bitmap of the 386 TSS
// (its offset is at 66h); otherwise #GP(0).
static __time_critical_func() void check_io_permission(uint16_t port, uint8_t size) {
    if (!tss32) raise_fault(13, 0);
    const uint32_t byte = system_read16(tr.base + 0x66) + port / 8u;
    if (byte + 1 > tr.limit) raise_fault(13, 0);
    if (system_read16(tr.base + byte) >> (port & 7) & ((1u << size) - 1)) raise_fault(13, 0);
}

// ---- System instructions ----------------------------------------------------------------------

static __time_critical_func() void privileged(void) {
    if (cpl) raise_fault(13, 0);
}

// VERR and VERW: can this selector be read (or written) at the current privilege?
static inline bool descriptor_visible(uint16_t selector, descriptor_t d) {
    return is_conforming(d) || (descriptor_dpl(d) >= cpl && descriptor_dpl(d) >= (selector & 3));
}
static inline bool descriptor_verifiable(uint16_t selector, descriptor_t d, bool write) {
    if (!is_segment(d) || !descriptor_visible(selector, d)) return false;
    const bool code = is_code(d), readable_or_writable = d.high >> 9 & 1;
    return write ? !code && readable_or_writable : !code || readable_or_writable;
}
static bool verify_segment(uint16_t selector, bool write) {
    descriptor_t d;
    return read_descriptor(selector, &d) && descriptor_verifiable(selector, d, write);
}

// LAR and LSL: ZF = 1 and the access rights or the limit, if the descriptor is visible.
static inline bool descriptor_query_allowed(uint16_t selector, descriptor_t d, bool limit) {
    // system types LAR accepts: TSS, LDT, gates; LSL: TSS and LDT
    const uint16_t valid_types = limit ? 0x0A0E : 0x1A3E;
    return (is_segment(d) || (valid_types >> system_type(d) & 1)) && descriptor_visible(selector, d);
}
static __attribute__((noinline)) void load_access_or_limit(bool limit) {
    modregrm();
    const uint16_t selector = readrm16(rm);
    descriptor_t d;
    zf = 0;
    if (!read_descriptor(selector, &d) || !descriptor_query_allowed(selector, d, limit)) return;
    zf = 1;
    putreg_sized(reg, limit ? descriptor_limit(d) : d.high & (opsize32 ? 0x00FFFF00u : 0xFF00));
}

// 0F 00 group: SLDT, STR, LLDT, LTR, VERR, VERW. Only in protected mode.
static __attribute__((noinline)) bool group6(void) {
    modregrm();
    switch (reg) {
        case 0: writerm16(rm, ldtr_selector); return true;
        case 1: writerm16(rm, tr_selector); return true;
        case 2: // LLDT
            privileged();
            load_ldtr(readrm16(rm));
            return true;
        case 3: { // LTR: an available TSS, which becomes busy
            privileged();
            const uint16_t selector = readrm16(rm);
            descriptor_t d;
            if (!read_descriptor(selector, &d) || is_segment(d) || (system_type(d) & 7) != 1) raise_fault(13, selector & ~3u);
            if (!is_present(d)) raise_fault(11, selector & ~3u);
            d.high |= 0x200;
            system_write32(descriptor_address(selector) + 4, d.high);
            tr_selector = selector;
            tr = (table_register_t) {descriptor_base(d), descriptor_limit(d)};
            tss32 = system_type(d) & 8;
            return true;
        }
        case 4:
        case 5:
            zf = verify_segment(readrm16(rm), reg == 5);
            return true;
    }
    return false;
}

// 0F 01 group: SGDT, SIDT, LGDT, LIDT, SMSW, LMSW
static __attribute__((noinline)) bool group7(void) {
    modregrm();
    switch (reg) {
        case 0:
        case 1: { // SGDT, SIDT: 16-bit limit, 32-bit base
            if (mode == 3) return false;
            const table_register_t *table = reg ? &idtr : &gdtr;
            mem_write16(ea, (uint16_t) table->limit);
            mem_write32(ea + 2, table->base);
            return true;
        }
        case 2:
        case 3: { // LGDT, LIDT: a 16-bit operand size loads a 24-bit base
            if (mode == 3) return false;
            privileged();
            table_register_t *table = reg == 3 ? &idtr : &gdtr;
            table->limit = mem_read16(ea);
            table->base = mem_read32(ea + 2) & (opsize32 ? 0xFFFFFFFFu : 0x00FFFFFFu);
            return true;
        }
        case 4: // SMSW: a 32-bit register gets all of CR0
            if (mode == 3 && opsize32) dwordregs[rm] = cr0;
            else writerm16(rm, (uint16_t) cr0);
            return true;
        case 6: { // LMSW: PE, MP, EM, TS; PE cannot be cleared this way
            privileged();
            const uint16_t value = readrm16(rm);
            set_cr0((cr0 & ~0xEu) | (value & 0xF) | (cr0 & CR0_PE));
            return true;
        }
    }
    return false;
}

// MOV to and from CR0, CR2, CR3 and DR0-DR7. The r/m byte always names a register.
static __attribute__((noinline)) bool move_special(uint8_t opcode) {
    modregrm();
    privileged();
    const bool to_register = !(opcode & 2), debug = opcode & 1;
    if (debug) {
        if (to_register) dwordregs[rm] = debug_registers[reg];
        else debug_registers[reg] = dwordregs[rm];
        return true;
    }
    uint32_t *control = reg == 0 ? &cr0 : reg == 2 ? &cr2 : reg == 3 ? &cr3 : NULL;
    if (!control) return false;
    if (to_register) {
        dwordregs[rm] = *control;
    } else if (reg == 0) {
        set_cr0(dwordregs[rm]);
    } else {
        *control = dwordregs[rm];
        if (reg == 3) flush_tlb();
    }
    return true;
}

// 0F system instructions; false if the opcode is not one of them (or not valid here).
static __time_critical_func() __attribute__((noinline)) bool op_0f_system(uint8_t opcode) {
    switch (opcode) {
        case 0x00: return protected_mode && group6();
        case 0x01: return group7();
        case 0x02:
        case 0x03:
            if (!protected_mode) return false;
            load_access_or_limit(opcode == 0x03);
            return true;
        case 0x06: // CLTS
            privileged();
            cr0 &= ~8u;
            return true;
        case 0x20: case 0x21: case 0x22: case 0x23:
            return move_special(opcode);
        case 0xFF: // our BIOS escape (cpu.c)
            return bios_escape(fetch8());
    }
    return false;
}

// 63 ARPL: raise the RPL of the r/m selector to the RPL of the register. Only in protected mode.
static __attribute__((noinline)) void adjust_rpl(void) {
    if (!protected_mode) {
        cpu_fault(6);
        return;
    }
    modregrm();
    const uint16_t selector = readrm16(rm), source = getreg16(reg);
    zf = (selector & 3) < (source & 3);
    if (zf) writerm16(rm, (selector & ~3u) | (source & 3));
}

static __attribute__((noinline)) void reset_protected_mode(void) {
    set_cr0(CR0_ET);
    stack32 = 0;
    set_code32(0);
    gdtr = (table_register_t) {0, 0xFFFF};
    idtr = (table_register_t) {0, 0x3FF};
    ldtr = tr = (table_register_t) {0, 0};
    ldtr_selector = tr_selector = 0;
    tss32 = false;
}
