#ifndef FAST16_JIT_H
#define FAST16_JIT_H

/* Traces for fast16 (fast16_jit.c). f16.table points to f16.mask + 1 (a
 * power of 2: 1 << JIT16_BITS, or more) pairs { IP | CS << 16, code | 1 }, -1
 * for none, and JIT16_PROBES - 1 more; before them there are
 * 1 << JIT16_COUNT_BITS bytes, jumps to addresses without a trace, up to 0.
 * f16.heat: halfwords, the heat of each trace. */
#ifndef JIT16_BITS
#define JIT16_BITS 9
#endif
#define JIT16_COUNT_BITS 10
#define JIT16_PROBES 4
#ifndef JIT16_TRACES
#define JIT16_TRACES 256
#endif
#define JIT16_SLICE 512                 /* f16j_refill: the traces look for interrupts after so many instructions */
#ifndef JIT16_MAX
#define JIT16_MAX 48u                   /* instructions of a trace, below a batch (f16j_refill) */
#endif
#define JIT16P_CODES 32                 /* protected mode: segments that are looked up in SRAM, powers of 2 */
#define JIT16P_DATAS 64
#define JIT32_RUN 512                   /* instructions between two starts at the head of a loop, at most (f32j_refill); */
#define JIT32P_RUN 1024                 /* with paging */
#define JIT32P_WALK 256                 /* and of the interpreter after a trace: it does not look where it is (CODE_TAIL) */
/* fast32p's table of pages: a word is the host's address of offset 0 as that
 * page has it, or from F32P_BAD on one that leads to no memory, whatever
 * offset of the page is added. An access there is an exception (f32p_trap()),
 * and the code of a trace needs no look at the word. */
#define F32P_BAD        0x40000000
#define F32P_UNKNOWN    0x60000000      /* nobody asked for the page yet */
#define F32P_BY_C       0x70000000      /* C does the accesses */
#define F32P_BELOW      0xCFFFE000      /* the first word: offsets from 80000000h to FFFh; */
#define F32P_ABOVE      0x4FFFE000      /* the last one: from 7FF000h to 7FFFFFFFh */
#define F32P_TRAP_FROM  0x4FFFE000      /* (up to 50800000h there are devices, of which a wild pointer can have one) */
#define F32P_TRAP_TO    0xD0000000

#ifndef __ASSEMBLER__
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint32_t traces, insns, bytes;      /* translated since the start */
    uint32_t live;                      /* now */
    uint32_t flushes, killed, links, attempts, cold, evicted, compactions;
    uint32_t trapped;                   /* exceptions: f32p_trap() */
    uint32_t shelved;                           /* came back from the shelf */
} jit16_stats_t;
extern jit16_stats_t jit16_stats;

/* In SRAM, for the traces of fast16 or those of fast32, while no display memory is lent to them */
typedef struct { uint32_t tag, code; } jit16_slot_t;    /* IP | CS << 16, or EIP; host address | 1 */
typedef struct {
    uint16_t heat[JIT16_TRACES];
    uint8_t count[1u << JIT16_COUNT_BITS];
    jit16_slot_t slot[(1u << JIT16_BITS) + JIT16_PROBES - 1u];
} jit16_tables_t;
extern jit16_tables_t jit16_tables;
extern uint16_t jit16_start[JIT16_TRACES + 1u];         /* of each, in words, and the end; by address */
extern uint16_t jit16_number[JIT16_TRACES];
/* The tables now: those, or larger ones. For the assembler, too */
extern struct jit_place { uint16_t *heat; jit16_slot_t *slot; uint32_t slots; /* that less 1 */ } jit16_place, jit32_place;

/* Records a path from here on. False: no place for it, or it is there. */
bool jit16_record_begin(uint32_t cs_base, uint32_t ip);
/* Can the instruction at ip be a part of the trace? 0 no, 1 by fast16, 2 only
 * by XRIP (translated all the same) */
unsigned jit16_record_insn(uint32_t cs_base, uint32_t ip);
/* It ran; the next one. False: the trace ends after it. */
bool jit16_record_next(uint32_t cs_base, uint32_t next_ip);
/* Translates what was recorded. stuck: the next one is not for fast16. */
bool jit16_record_end(bool stuck);

extern bool jit16_busy;                 /* fast16 runs, maybe a trace (a port handler can run guest code) */
extern bool jit16_on;                   /* it has its memory; else jit16_ready() may get it */
extern bool jit16_stale;                /* jit16_reset() is due, from outside */
extern bool jit16_lent;                 /* xlat_cache.c: its arena has PM32 code */
bool jit16_ready(void);
void jit16_reset(void);                 /* forgets all; not from within a trace */
void jit16_flush(void);                 /* the same, from anywhere */
void jit16_release(void);               /* its memory goes */
uint8_t *jit16_arena(uint32_t *size);   /* xlat_cache.c: SRAM for the traces */
void *jit16_memory(uint32_t size);      /* PSRAM */
extern const uint32_t jit16_memory_size;
void jit16_tick(uint32_t count);        /* so many instructions are to run: the counters start again, now and then */
void jit16_code_written(void);          /* xlat_write_lo .. xlat_write_hi */
void jit16_marked(uint32_t lo, uint32_t hi);            /* xlat_code_map has marks there now, */
void jit16_unmarked(void);              /* or has none */
void jit16_move(uint8_t *arena, uint32_t size);         /* forgets all; from here on the traces have their place there */
void jit16_protected_start(uint8_t *arena, uint32_t size);      /* they are of 16-bit protected mode now, */
void jit16_protected_stop(void);                        /* and are not any more: jit16_ready() */
bool jit16_protected_ready(uint32_t extended);          /* before fast16_run() */
void jit16_protected_tick(uint32_t ran);                /* as jit16_tick(), but how many have run */
void jit16_wrote(uint32_t linear, uint32_t size);       /* near their code; */
bool jit16_full(void);                  /* they could use more */

/* ---- the traces of fast32 (fast32_jit.c), while it is loaded ---- */
#ifndef JIT32_MEMORY
#define JIT32_MEMORY 212992u            /* PSRAM: the same as jit16_memory(), for both, and the shelf of fast32_jit.c; behind it is what the lent display memory had */
#endif
/* With so much room in SRAM (jit32_move()) the tables are larger ones. */
#ifndef JIT32_BIG
#define JIT32_BIG 0xE000u
#endif
#ifndef JIT32_TRACES
#define JIT32_TRACES 1450u
#define JIT32_SLOTS 2048u               /* (a table 0.85 full loses entries: they are looked for in JIT16_PROBES slots) */
#endif
#ifndef JIT32_FEW_TRACES                /* less than JIT32_TIGHT is lent */
#define JIT32_FEW_TRACES 900u
#define JIT32_FEW_SLOTS 1024u
#endif
/* As JIT16_HOT, JIT16_BATCH. Less than JIT32_TIGHT is full soon: a
 * trace must be worth more there. */
#ifndef JIT32_TIGHT
#define JIT32_TIGHT 0x12000u
#endif
#ifndef JIT32_HOT
#define JIT32_HOT (arena_size < JIT32_TIGHT ? 120u : 64u)
#endif
#ifndef JIT32_BATCH
#define JIT32_BATCH 2048u
#endif
#ifndef JIT32_PERIOD
#define JIT32_PERIOD (arena_size < JIT32_TIGHT ? 3072u : 6144u)
#endif
extern jit16_stats_t jit32_stats;
/* Its code was put in place: the rest of the arena is for traces, those of
 * fast32p (paged) or of fast32 */
void jit32_start(uint8_t *arena, uint32_t size, bool paged);
extern bool jit32_paged;
void jit32_stop(void);
void jit32_move(uint8_t *arena, uint32_t size);
bool jit32_full(void);
void jit32_flush(void);                 /* forgets all, from anywhere */
bool jit32_ready(uint32_t extended);    /* before fast32_run(): are there traces? */
extern bool jit32_running;              /* fast32_run() is on the stack */
extern uint32_t jit32_killed;           /* the trace that waits for a helper must end */
uint32_t jit32_read(uint32_t address, uint32_t size);           /* fast32.inl */
void jit32_write(uint32_t address, uint32_t value, uint32_t size);
void jit32_tick(uint32_t count);
void traces_room(void);                 /* xlat_cache.c: more SRAM for the traces, or less */
bool jit32_record_begin(uint32_t eip);
bool jit32_record_insn(uint32_t eip, const uint32_t gpr[8], const void *fpu);    /* (NULL: no x87 instructions now) */
bool jit32_record_next(uint32_t eip);
bool jit32_record_end(bool stuck);
void jit32_abandon(void);               /* a page fault ended the recording, if there was one */
uint32_t jit32_rest(uint32_t ret);      /* of a trace, after the call that returns there */
/* The traces of fast32p. An EIP is no address of physical memory: the code
 * is in a piece of memory that is in one piece on the host, too, with EIP 0
 * at host. All traces have the same: this returns their table, or NULL. An
 * epoch ends when the page table may be another one. */
void *jit32_piece(uint32_t host, uint32_t offset, uint32_t size, uint32_t epoch);
bool jit32_has_code(uint32_t physical, uint32_t size);          /* pages */
bool jit32_near_code(uint32_t physical, uint32_t size);         /* only while fast32p is in its arena */
uint32_t f32p_look(uint32_t offset);    /* fast32p.inl */
extern bool f32p_traps;                 /* an access at F32P_BAD and more is an exception: */
uint32_t f32p_trap(uint32_t pc, uint32_t address);              /* its handler asks where to go on */
uint8_t *f32p_direct_edge(uint32_t offset, uint32_t size, bool store);
uint32_t f32p_plain(uint32_t offset, bool *writable);
bool f32p_known(uint32_t k, uint32_t plain, bool store);
bool f32p_watched(uint32_t offset);     /* past_watch.inl: C is to do the accesses to its page */
bool f32p_sampled(uint32_t offset, uint32_t *value, uint32_t size, bool store);         /* did it? */
struct jit32_score { int16_t sum; uint16_t n, waits, uses, time; };     /* (waits: 1024 clocks, time: 8192) */
uint8_t *jit32_near(uint32_t pages);    /* so many pages of SRAM from the traces, which begin anew; 0: they have all again. NULL: no */
uint32_t jit32_near_most(void);          /* so many it can be */
bool jit32_roomy(uint32_t bytes);       /* they have so much more than they use */
void near_leaves(void);                 /* past_pages.inl: that goes away */
struct jit32_score *jit32_scores(void); /* of the physical pages; or NULL */
void jit32_known(uint32_t *pages);
void f32p_used(uint32_t offset, bool store);            /* accessed, dirty */
bool f32p_there(uint32_t offset, uint32_t size, bool write);
void f32p_protect(uint32_t physical);
/* Memory was written: is a trace gone? Only the range that has code needs a call. */
bool jit32_written(uint32_t address, uint32_t size);
extern uint32_t jit32_range[2];         /* from where, how much */
#define jit32_code (jit32_range[0])
#define jit32_code_size (jit32_range[1])
/* Where a store needs no such look */
extern uint32_t jit32_window, jit32_window_size, jit32_extended;
static inline void *jit32_slots(void) { return jit32_place.slot; }
void jit32_stack(uint32_t base, uint32_t mask);         /* another stack segment for fast32: without traces */
#ifndef JIT32_STAYS             /* until it has run so many instructions: */
#define JIT32_STAYS 1024u
#endif
void jit32_stack_stays(void);
bool jit32_traces(void);                /* does it have traces? */
/* A write by anyone but fast32 */
static inline void jit32_note_write(uint32_t address, uint32_t size)
{
    if (__builtin_expect(jit32_code_size && address < jit32_code + jit32_code_size && address + size > jit32_code, 0) &&
        jit32_written(address, size))
        jit32_killed = 1;
}

#if defined(XLAT_HOST_TEST)
void jit32_dump(const char *name);
void jit16_dump(const char *name);      /* the traces and their code, for tools/cycle_model */
#endif

#endif
#endif
