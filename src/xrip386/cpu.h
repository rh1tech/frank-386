/* Derived from xrip/pico-286, 572890a. See LICENSE.pico-286. */
#pragma once

#define reges 0
#define regcs 1
#define regss 2
#define regds 3
#define regfs 4
#define reggs 5

// eax
#define regal 0
#define regah 1
// 2, 3

// ecx
#define regcl 4
#define regch 5
// 6, 7

// edx
#define regdl 8
#define regdh 9
// 10, 11

// ebx
#define regbl 12
#define regbh 13
// 14, 14



// Memory at a linear segment base plus an offset
#define getmem8(base, offset)  mem_read8((base) + (offset))
#define getmem16(base, offset) mem_read16((base) + (offset))
#define putmem8(base, offset, value)  mem_write8((base) + (offset), value)
#define putmem16(base, offset, value) mem_write16((base) + (offset), value)
#define signext(value)  (int16_t)(int8_t)(value)
#define getreg16(regid) wordregs[(regid) << 1]
#define getreg8(regid)  byteregs[byteregtable[regid]]
#define putreg16(regid, writeval) wordregs[(regid) << 1] = writeval
#define putreg8(regid, writeval)  byteregs[byteregtable[regid]] = writeval
#define getsegreg(regid)            segregs[regid]

// The arithmetic flags may still be in the last ALU operation: flags_now() (emulator.h) puts them in
#define cf  flags_now()->bits.CF
#define pf  flags_now()->bits.PF
#define af  flags_now()->bits.AF
#define zf  flags_now()->bits.ZF
#define sf  flags_now()->bits.SF
#define of  flags_now()->bits.OF
#define tf  x86_flags.bits.TF
#define ifl x86_flags.bits.IF
#define df  x86_flags.bits.DF
#define iopl x86_flags.bits.IOPL
#define nt  x86_flags.bits.NT
#define v86 x86_flags.bits.VM

#define XRIP_FL_CF    cf
#define XRIP_FL_PF    pf
#define XRIP_FL_AF    af
#define XRIP_FL_ZF    zf
#define XRIP_FL_SF    sf
#define XRIP_FL_TF    tf
#define XRIP_FL_IFL   ifl
#define XRIP_FL_DF    df
#define XRIP_FL_OF    of

#define FLAG_CF_OF_MASK ((1u << 11) | 1)
#define FLAG_CF_AF_MASK ((1u << 4) | 1)

#define XRIP_CS    segregs[regcs]
#define XRIP_DS    segregs[regds]
#define XRIP_ES    segregs[reges]
#define XRIP_SS    segregs[regss]
#define XRIP_FS    segregs[regfs]
#define XRIP_GS    segregs[reggs]

// The base address the CPU keeps for each segment register (real mode: selector * 16)
#define CS_BASE   segment_base[regcs]
#define DS_BASE   segment_base[regds]
#define ES_BASE   segment_base[reges]
#define SS_BASE   segment_base[regss]
#define FS_BASE   segment_base[regfs]
#define GS_BASE   segment_base[reggs]

#define XRIP_AX    wordregs[regax << 1]
#define XRIP_BX    wordregs[regbx << 1]
#define XRIP_CX    wordregs[regcx << 1]
#define XRIP_DX    wordregs[regdx << 1]
#define XRIP_SI    wordregs[regsi << 1]
#define XRIP_DI    wordregs[regdi << 1]
#define XRIP_BP    wordregs[regbp << 1]
#define XRIP_SP    wordregs[regsp << 1]
#if FAST16
typedef struct { // fast16_m33.S; valid only while it runs
    uint32_t result, nz, dst, src; // its flags
    uint32_t cbase, window; // the code segment's host address, IPs below window may run
    uint32_t left, kept; // instructions: after this batch; kept during a prefixed one
    uint32_t override, start; // a prefixed instruction and where it starts
    const uint8_t *code_map; // blocks with translated code
    uint16_t *sreg;
    uint32_t armed; // look jump targets up in entry_map
    const uint8_t *entry_map;
    uint32_t limit, cut;
    uint32_t ret; // fast16_jit.c: an instruction run for a trace: where the trace goes on
    uint16_t *heat; // fast16_jit.h: of the traces
    uint32_t killed; // the code of a trace was written
    uint32_t code_map_host; // code_map for host addresses
    uint32_t extended; // protected mode: so much from 1 MB on is direct; else 0
    uint32_t stack; // SP counts from here: the base of SS, with ESP and the upper half of it
    uint32_t upper; // so much from C0000 on is direct, too (but the EMS window); 0 with paging
    void *table; // fast16_jit.h: traces by CS:IP; NULL: only cut at entry_map's targets
    uint32_t mask; // of its index
} f16_state_t;
#endif
// The CPU state used at every instruction (cpu.c). One struct, so the RP2350 code reaches all of it
// from one base register instead of loading each address. Macros keep the short names; cpu.c and
// fpu.c add the ones for the decoder fields.
typedef struct {
    uint32_t ip32;
    uint8_t *fast_memory; // conventional RAM, read and written directly below fast_memory_size
    uint32_t fast_memory_size; // 0 (while paging is on, and in sst_test): always read86/write86
    uint8_t *extended_memory; // the memory from 1 MB (HMA_START), the same way while A20 is on
    uint32_t extended_memory_size; // 0 (while paging is on, and in sst_test): always read86/write86
    uint32_t useseg; // base of the segment used for memory operands
    uint32_t ea; // linear address of the memory operand
    uint32_t firstip; // EIP of the current instruction, with its prefixes
    uint32_t first_esp; // ESP before the current instruction: a fault puts it back
    uint32_t flags_result, flags_dst, flags_src; // the last ALU operation, for its flags (cpu.c)
    uint16_t disp16;
    uint8_t mode, reg, rm; // the ModR/M byte
    /* The four per-instruction decoder defaults form one aligned SRAM word.
     * code32_word is prepared only when CS's default size changes. */
    uint8_t code32; // D bit of CS (default operand and address size)
    uint8_t stack32; // B bit of SS (the stack uses ESP)
    uint8_t flags_op; // kind and size of that operation; 0: x86_flags has all the flags
    uint8_t reptype, segoverride;
    uint8_t opsize32, addrsize32; // operand and address size of the current instruction: 1 = 32-bit
    uint8_t flags_cf; // its CF
    uint8_t a20_enabled;
    unsigned long retired; // one increment per executed instruction
    uint32_t code32_word; // 0, 0, code32, code32; one aligned reset of four bytes
    uint32_t segment_base[6]; // keep segment bases in the hot CPU state
#if FAST16 && defined(NO_PAGING)
    f16_state_t f16;
#endif
    uint16_t selector[6];
#if FAST16 && FAST16_JIT
    struct { // fast16_jit.c: for the traces of fast16
        uint32_t es_host, ss_host; // as host addresses; es_host 0: C does the accesses
        void *cpu;
        uint32_t mode, known[2]; // the kind of traces for SS and DS as they are in known
        uint32_t ss_clean;
        union {
            /* The 64 KB from selector s on have no translated code and are all
             * conventional memory if s > edge[s >> 8] */
            uint16_t edge[256];
            struct { // the same for protected mode (fast16_prot.inl)
                uint32_t stack_data, plain; // the selectors SS | DS << 16 of known; may traces run with them?
                uint32_t es, es_base; // what es_host is of
                void *code; // the code segments by number, which mode has << 16
                uint32_t level;
            } prot;
        };
        uint32_t fpu; // the FPU if x87_fast.inl may run its instructions now, or 0 (x87_ready())
    } t16;
#endif
} cpu_state_t;
/* level: the current privilege level: 0 in real mode, 3 in V86 mode. supervisor: descriptor
 * tables and the TSS are read at privilege 0 from CPL 3 too. user: both, for one comparison. */
typedef struct {
    uint32_t base, limit;
} table_register_t;
typedef struct { /* fast16_m33.S reads all of it (P_* there) */
    table_register_t gdt, ldt;
    union { struct { uint8_t level, supervisor; }; uint16_t user; } access;
} protection_t;
extern protection_t xrip_protection;
/* Declare these before the field-alias macros below. */
#if defined(__arm__) || defined(__thumb__)
_Static_assert(__builtin_offsetof(cpu_state_t, code32) == 53 &&
               __builtin_offsetof(cpu_state_t, stack32) == 54 &&
               __builtin_offsetof(cpu_state_t, flags_op) == 55 &&
               __builtin_offsetof(cpu_state_t, reptype) == 56 &&
               __builtin_offsetof(cpu_state_t, segoverride) == 57 &&
               __builtin_offsetof(cpu_state_t, opsize32) == 58 &&
               __builtin_offsetof(cpu_state_t, addrsize32) == 59 &&
               __builtin_offsetof(cpu_state_t, retired) == 64 &&
               __builtin_offsetof(cpu_state_t, code32_word) == 68 &&
               __builtin_offsetof(cpu_state_t, segment_base) == 72 &&
               (__builtin_offsetof(cpu_state_t, segment_base) + 24u == 96),
               "XRIP decoder word alignment changed");
#if FAST16 && !defined(NO_PAGING)
_Static_assert(sizeof(f16_state_t) == 100, "fast16_m33.S: S_F16"); // (the offsets: as below)
#elif FAST16
_Static_assert(__builtin_offsetof(cpu_state_t, f16.result) == 96 &&
               __builtin_offsetof(cpu_state_t, f16.cbase) == 112 &&
               __builtin_offsetof(cpu_state_t, f16.left) == 120 &&
               __builtin_offsetof(cpu_state_t, f16.override) == 128 &&
               __builtin_offsetof(cpu_state_t, f16.code_map) == 136 &&
               __builtin_offsetof(cpu_state_t, f16.sreg) == 140 &&
               __builtin_offsetof(cpu_state_t, f16.armed) == 144 &&
               __builtin_offsetof(cpu_state_t, f16.entry_map) == 148 &&
               __builtin_offsetof(cpu_state_t, f16.limit) == 152 &&
               __builtin_offsetof(cpu_state_t, f16.cut) == 156 &&
               __builtin_offsetof(cpu_state_t, f16.ret) == 160 &&
               __builtin_offsetof(cpu_state_t, f16.heat) == 164 &&
               __builtin_offsetof(cpu_state_t, f16.killed) == 168 &&
               __builtin_offsetof(cpu_state_t, f16.code_map_host) == 172 &&
               __builtin_offsetof(cpu_state_t, f16.extended) == 176 &&
               __builtin_offsetof(cpu_state_t, f16.stack) == 180 &&
               __builtin_offsetof(cpu_state_t, f16.upper) == 184 &&
               __builtin_offsetof(cpu_state_t, f16.table) == 188 &&
               __builtin_offsetof(cpu_state_t, f16.mask) == 192 &&
               __builtin_offsetof(cpu_state_t, selector) == 196,
               "fast16_m33.S uses these offsets");
#if FAST16_JIT
_Static_assert(__builtin_offsetof(cpu_state_t, t16.es_host) == 208 &&
               __builtin_offsetof(cpu_state_t, t16.cpu) == 216 &&
               __builtin_offsetof(cpu_state_t, t16.known) == 224 &&
               __builtin_offsetof(cpu_state_t, t16.ss_clean) == 232 &&
               __builtin_offsetof(cpu_state_t, t16.edge) == 236 &&
               __builtin_offsetof(cpu_state_t, t16.fpu) == 748,
               "fast16_m33.S uses these offsets");
#endif
#endif
#endif
extern cpu_state_t cpu_state;
#define ip32 cpu_state.ip32
#define fast_memory cpu_state.fast_memory
#define fast_memory_size cpu_state.fast_memory_size
#define extended_memory cpu_state.extended_memory
#define extended_memory_size cpu_state.extended_memory_size
#define a20_enabled cpu_state.a20_enabled
#define XRIP_IP    ip32
#define xrip_ip        ip32

#define XRIP_AL    byteregs[regal]
#define XRIP_BL    byteregs[regbl]
#define XRIP_CL    byteregs[regcl]
#define XRIP_DL    byteregs[regdl]
#define XRIP_AH    byteregs[regah]
#define XRIP_BH    byteregs[regbh]
#define XRIP_CH    byteregs[regch]
#define XRIP_DH    byteregs[regdh]

static void modregrm(void);
