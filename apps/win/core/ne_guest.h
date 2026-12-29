/*
 * ne_guest.h - Native WINN's guest-memory NE staging and 16-bit descriptors.
 *
 * A staging operation runs entirely in DOS real mode. It allocates DOS-owned
 * memory, writes a GDT and relocated NE segments, and emits FAR-callable x86
 * thunks. It does NOT load GDTR, enable PE or start a Win16 task.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#ifndef WINN_NE_GUEST_H
#define WINN_NE_GUEST_H

#include <stddef.h>
#include <stdint.h>
#include "ne.h"

/* (Word for Windows 1.0 has 196) */
#define WIN_NE_GUEST_MAX_SEGMENTS 1024u
#define WIN_NE_THUNK_BYTES 16u /* includes FAR return + Pascal stack adjustment */
/* the thunk segment (ne_boot.h) up to its boot code: the API thunks */
#define WIN_NE_GUEST_ACTIVE_THUNKS 640u   /* Delphi with its libraries: 490 */
/* The program's PSP (its own selector, ES after InitTask): the command line
 * at 81h, as DOS has it, but ending with a NUL (Windows). */
#define WIN_NE_GUEST_PSP_BYTES 256u
/* GDT entries for the program's global memory blocks (GlobalAlloc) */
#define WIN_NE_GUEST_GLOBALS 256u
/* Service numbers beyond KERNEL's (its ordinals), USER's (0x1000 + n) and
 * GDI's (0x3000 + n): KEYBOARD's, and KERNEL.102 DOS3Call, whose thunk is
 * an INT 21h of its own (the registers are its arguments) */
#define WIN_NE_SERVICE_KEYBOARD 0x4000u
#define WIN_NE_SERVICE_DOS3CALL 102u
/* USER's keybd_event and mouse_event: their arguments are the registers
 * (AX pushed by the thunk, the first word of the service's stack below the
 * caller's return address; the others as the gateway saved them) */
#define WIN_NE_SERVICE_KEYBD_EVENT 0x1121u
#define WIN_NE_SERVICE_MOUSE_EVENT 0x112bu
#define WIN_NE_SERVICE_SHELL    0x6000u
/* WIN87EM's: __FPMATH (1) is x86 code of WINN's (the coprocessor is the
 * emulator's own); the rest native */
#define WIN_NE_SERVICE_WIN87EM  0x7000u
#define WIN_NE_SERVICE_FPMATH   (WIN_NE_SERVICE_WIN87EM + 1u)
/* Windows' own DLLs WINN has (ne_guest_sys.c): TOOLHELP */
#define WIN_NE_SERVICE_TOOLHELP 0x8800u
/* the native DLLs' (core/windll.c): 9000h + the DLL's slot << 10 + the
 * export's place in its table (below 1024: its ordinal may be more); 12
 * slots */
#define WIN_NE_SERVICE_DLL      0x9000u
#define WIN_NE_DLL_SERVICE(slot, n) ((uint16_t)(WIN_NE_SERVICE_DLL + ((unsigned)(slot) << 10) + (n)))
/* A function of Windows' WINN has not (of its modules, or of Windows' own
 * ones it has nothing of): the program loads, its call of it ends it, as
 * Windows' "undefined dynalink" would. C000h + the module (its index, 5
 * bits) << 9 + the ordinal (504 + n: the nth imported by name) */
#define WIN_NE_SERVICE_UNDEFINED 0xC000u
_Static_assert(WIN_NE_SERVICE_DLL + (12u << 10) == WIN_NE_SERVICE_UNDEFINED, "the DLLs' services");
/* GetWinFlags: protected mode, a 386, 386 enhanced mode (WINN runs 32-bit
 * programs, Win32's), a coprocessor */
#define WIN_NE_WINFLAGS         0x0425u

/* Guest linear allocations must be addressable via an x86 segment base and
 * remain allocated until the entire staged image is released. The callbacks
 * must not switch the shared CPU to protected mode. */
typedef struct {
    int (*alloc)(void *opaque, uint32_t bytes, uint32_t *linear);
    void (*free)(void *opaque, uint32_t linear);
    int (*write)(void *opaque, uint32_t linear, const void *bytes, uint32_t size);
    /* the allocation at linear made bytes long where it is: 0 if it cannot
     * be (what follows is in use); NULL: never */
    int (*resize)(void *opaque, uint32_t linear, uint32_t bytes);
    /* below 1M, where Real Mode reaches it (the trampoline, the PSP, the
     * descriptor table, GlobalDOSAlloc's); NULL: alloc's is */
    int (*alloc_low)(void *opaque, uint32_t bytes, uint32_t *linear);
    /* extended memory of any size (a Win32 program's), 16-aligned; NULL:
     * none */
    int (*alloc_ext)(void *opaque, uint32_t bytes, uint32_t *linear);
    /* code was written into the guest's memory: the emulator forgets what it
     * made of the code that was there before; NULL: it keeps nothing */
    void (*code)(void *opaque);
    /* the emulator's function that puts the CPU into another mode at once
     * (apps/api/cpu.h's cpu_switch_fn); NULL, or none: the trampoline's code */
    void *(*mode_switch)(void);
} win_ne_guest_io;

/* the guest memory WINN may read and write directly: below 1M, and the
 * programs' blocks of extended memory (ne_guest_dos.c, the host's) */
int win_ne_guest_mapped(uint32_t linear, uint32_t bytes);

/* the programs' memory (WINN's trace): the bytes their blocks have in DOS
 * memory and in extended memory, what they may have of that; the largest
 * block DOS has free in conventional memory, and with the UMBs */
typedef struct {
    uint32_t dos_used, ext_used, ext_size, dos_free, dos_free_umb, ext_blocks;
} win_ne_mem_info;
void win_ne_guest_mem_info(win_ne_mem_info *m);
/* Largest available extended-memory block, respecting [memory] ext.
 * Safe from a Win16 thunk: does not call DOS. */
uint32_t win_ne_guest_free_space(void);
/* the extended memory given back (WINN ends) */
void win_ne_guest_mem_end(void);

typedef struct {
    uint32_t linear;
    uint32_t size;
    uint16_t selector;
    uint16_t flags;
    /* a program's or a DLL's segment as Windows' memory manager has it:
     * one that may be out of memory (WIN_NE_VM_DEMAND: a code segment
     * loaded on call, or discardable), out now (WIN_NE_VM_ABSENT: its
     * descriptor not present, linear 0); when it was used last (loaded,
     * found loaded: the least recently is discarded first) */
    uint8_t vm;
    uint32_t used;
} win_ne_guest_segment;
#define WIN_NE_VM_DEMAND  1u
#define WIN_NE_VM_ABSENT  2u
/* NE segment flags */
#define WIN_NE_SEG_PRELOAD     0x0040u
#define WIN_NE_SEG_DISCARDABLE 0x1000u

/* A DLL the program imports from (or loads): its module name, its file,
 * its segments (dll_segments[first ..], count of them), its DGROUP (a
 * segment number of its own, 0 none), its entry (LibEntry, selector and
 * offset; cs 0 none) and local heap's size; when it was loaded completely
 * (its dependencies first: the order its entries are called in), whether
 * that has been done. */
#define WIN_NE_GUEST_FOUND 32u
#define WIN_NE_GUEST_DLLS 32u
#define WIN_NE_GUEST_DLL_SEGMENTS 256u   /* Delphi with OLE 2: 218 in 16 DLLs */
typedef struct {
    char name[9];
    char path[160];
    uint16_t first, count, auto_data;
    uint16_t cs, ip, heap_size;
    uint8_t order, initialized;
} win_ne_guest_dll;

typedef struct {
    win_ne_info info;
    win_ne_guest_io io;
    void *opaque;
    win_ne_guest_segment *segments; /* 1-based; 0 unused */
    uint32_t gdt_linear, thunk_linear;
    uint16_t gdt_limit;
    /* the thunk segment as ring 0 code (WINN's) and as ring 3 code (the
     * thunks and stubs the program calls), the call gates to ring 0 (its
     * API calls, its entry's and its procedures' return), the TSS, the
     * ring 0 area's data */
    uint16_t thunk_selector, thunk3_selector;
    uint16_t api_gate, exit_gate, cbret_gate, tss_selector, ring0_selector;
    uint16_t bios_selector;        /* the BIOS data area (__0040H): 40h */
    win_ne_guest_segment psp;       /* a data segment of its own */
    /* its global memory blocks, a selector each (0: a free entry) */
    win_ne_guest_segment globals[WIN_NE_GUEST_GLOBALS];
    uint16_t cs, ip, ss, sp;
    uint16_t thunk_count;
    /* Each active slot holds a Win16 service with a known Pascal ABI. */
    uint16_t thunk_services[WIN_NE_GUEST_ACTIVE_THUNKS];
    /* Owned host-side descriptor image; copied into guest RAM on success. */
    uint8_t *gdt;
    char path[160];                 /* the program's file (DLLs are looked for by it) */
    /* its DLLs, their segments (selectors after the GDT's extras) */
    win_ne_guest_dll dlls[WIN_NE_GUEST_DLLS];
    uint16_t dll_count, dll_segment_count;
    uint8_t dll_order;
    win_ne_guest_segment dll_segments[WIN_NE_GUEST_DLL_SEGMENTS];
    uint8_t dll_error;                  /* why the last one did not load, LoadLibrary's: 2 no
                                         * file, 8 no memory, 11 not one WINN can load */
    /* the functions it imports by name that WINN has not (its calls of
     * them end it: WIN_NE_SERVICE_UNDEFINED) */
    char undefined[8][32];
    /* a self-loading one's (WIN_NE_SELF_LOADING): its module database (a
     * global block: the selector its loader is given as hModule), the
     * segment its loader is loading (0: none), the loader's stack (a
     * global block) */
    uint16_t module_db, loading, loader_stack;
    /* where win_ne_guest_find() found a selector last, by its low bits */
    uint16_t found[WIN_NE_GUEST_FOUND];
} win_ne_guest_image;

/* The service of a guest without a program (win_ne_guest_load's path NULL):
 * its entry, a thunk of it; it stays there (ne_exec.c's win_ne_host_open) */
#define WIN_NE_SERVICE_PARK 0x2700u

/* Complete staging is atomic with respect to allocations (all allocated
 * guest blocks are freed on error). Only services with implemented Win16
 * argument marshalling are resolved. Unsupported imports return WIN_NE_UNRESOLVED;
 * no ARM code address is exposed to guest execution. path NULL: no program,
 * a stack only, for the DLLs WINN itself runs there. */
int win_ne_guest_load(const char *path, win_ne_guest_image *out,
                      const win_ne_guest_io *io, void *opaque);
void win_ne_guest_release(win_ne_guest_image *image);

/* The first import a program needs that WINN does not have (the load
 * fails with WIN_NE_UNRESOLVED): 1 with it in u, 0 if there is none. */
typedef struct {
    char module[16];
    char name[40];
    uint16_t ordinal;               /* 0: by name */
} win_ne_unresolved;
int win_ne_guest_unresolved(const char *path, win_ne_unresolved *u);
/* a WIN_NE_SERVICE_UNDEFINED call's text: "MODULE.ordinal", "MODULE.Name" */
void win_ne_guest_undefined_text(const win_ne_guest_image *g, uint16_t service, char *out,
                                 size_t cap);

/* A global memory block of the program (DOS memory, a data selector of its
 * own, zeroed): its selector, 0 if there is no memory or no entry left.
 * Resized (moved: same selector), freed (all of them go with the image). */
uint16_t win_ne_guest_global_alloc(win_ne_guest_image *g, uint32_t bytes);
/* the same below 1M (GlobalDOSAlloc, DPMI 0100h) */
uint16_t win_ne_guest_global_alloc_low(win_ne_guest_image *g, uint32_t bytes);
int win_ne_guest_global_realloc(win_ne_guest_image *g, uint16_t sel, uint32_t bytes,
                                int (*read)(void *, uint32_t, void *, uint32_t));
/* A copy of it with selectors of its own (over 64 KB, the ones behind sel's
 * taken); sel is still there, for the caller to free. 0: no memory. */
uint16_t win_ne_guest_global_moved(win_ne_guest_image *g, uint16_t sel, uint32_t bytes,
                                   int (*read)(void *, uint32_t, void *, uint32_t));
int win_ne_guest_global_free(win_ne_guest_image *g, uint16_t sel);
/* Selectors of its own (AllocSelector ...), global entries with no memory
 * of their own (flags WIN_NE_GUEST_ALIAS; freed as a global block is): a
 * copy of another's descriptor (like 0: base 0, limit 0), code, data or as
 * that one (-1). A descriptor's base, limit and kind (0 if the selector is
 * none of the program's); an alias's set, another's kind alone. A kind:
 * code (1) or data (0), with WIN_NE_SEL_32BIT 32-bit (D, B), as DPMI makes
 * them for the 386 code of 16-bit DLLs (WINMEM32.DLL's, codecs'). */
#define WIN_NE_SEL_CODE  1
#define WIN_NE_SEL_32BIT 2
#define WIN_NE_GUEST_ALIAS 0x8000u
/* a self-loading module's segment its loader allocated (MyAlloc): in its
 * slot, a global block as GlobalAlloc's are (GlobalReAlloc, GlobalFree
 * ...); its other bits the NE segment's flags */
#define WIN_NE_GUEST_MYALLOC 0x4000u
/* Extra selectors of a huge GlobalAlloc block: descriptors, not owners. */
#define WIN_NE_GUEST_HUGE_TAIL 0x2000u
uint16_t win_ne_guest_selector_alloc(win_ne_guest_image *g, uint16_t like, int code);
int win_ne_guest_selector_get(const win_ne_guest_image *g, uint16_t sel, uint32_t *base,
                              uint32_t *limit, int *code);
/* a selector of the program's (one it may load): 1 */
int win_ne_guest_selector_live(const win_ne_guest_image *g, uint16_t sel);
int win_ne_guest_selector_set(win_ne_guest_image *g, uint16_t sel, uint32_t base,
                              uint32_t limit, int code);
/* n empty selectors one after the other (AllocSelectorArray): the first */
uint16_t win_ne_guest_selector_array(win_ne_guest_image *g, unsigned n);
/* GetProcAddress of a module WINN has (0 KERNEL, 1 USER, 2 GDI, 3
 * KEYBOARD, 4 SHELL, 5 WIN87EM, 6 TOOLHELP;
 * win_ne_guest_module gives the number of a name, -1 for none): a thunk's
 * far address, made now if the program had none for it, 0 if WINN has not
 * the function. */
uint32_t win_ne_guest_proc(win_ne_guest_image *g, unsigned module, uint16_t ordinal,
                           const char *name);
/* ... as an import is resolved: one WINN has not, an undefined call's
 * (WIN_NE_SERVICE_UNDEFINED: the program's call of it ends it) */
uint32_t win_ne_guest_import_proc(win_ne_guest_image *g, unsigned module, uint16_t ordinal,
                                  const char *name);
/* ... the thunk of a service, a native DLL's (WIN_NE_DLL_SERVICE) */
uint32_t win_ne_guest_thunk(win_ne_guest_image *g, uint16_t id);
/* Win16 SetWindowsHook's initial system procedure: a callable FARPROC
 * returning zero, with a PASCAL HOOKPROC's eight argument bytes. */
uint32_t win_ne_guest_hook_terminator(const win_ne_guest_image *g);
/* Native DLLs (core/windll.c, through ne_guest_sys.c; none in a program
 * without them): the service of a module's export, the DLL loaded and the
 * current task's use of it counted (1), no native DLL of the name (0), one
 * without that function by name (-1); has: the same, the DLL let go after;
 * the bytes of a service's PASCAL arguments; its name */
int win_ne_native_import(const char *module, uint16_t ordinal, const char *name, uint16_t *id);
int win_ne_native_has(const char *module, uint16_t ordinal, const char *name);
/* a use of win_ne_native_import's let go (its id) */
void win_ne_native_unref(uint16_t id);
uint16_t win_ne_native_args(uint16_t id);
const char *win_ne_native_name(uint16_t id, char *buf, unsigned cap);
int win_ne_guest_module(const char *name);
/* ... and the name of number m (NULL past them) */
const char *win_ne_guest_module_name(int m);
/* DLLs. LoadLibrary: the DLL's index (loaded now if it was not: its
 * segments, its descriptors in the guest's GDT, the DLLs it needs), -1 if
 * it cannot be; its entry is the caller's to call. The far address of one
 * of its exports (by ordinal, or by name), 0 if none. Its instance handle
 * (its DGROUP's selector, else its first segment's). The file a module
 * (an instance handle: the program's, a DLL's) has its resources in. */
int win_ne_guest_load_library(win_ne_guest_image *g, const char *name);
/* ... its file in the Windows or the system directory (or where name says)
 * without a program: 1 with it in path */
int win_ne_guest_find_library(const char *name, char *path, size_t cap);
uint32_t win_ne_guest_dll_proc(win_ne_guest_image *g, int dll, uint16_t ordinal,
                               const char *name);
uint16_t win_ne_guest_dll_instance(const win_ne_guest_image *g, int dll);
int win_ne_guest_dll_of(const win_ne_guest_image *g, uint16_t instance);
const char *win_ne_guest_path_of(const win_ne_guest_image *g, uint16_t instance,
                                 const char *program);
/* the segment (the program's, its PSP, a global block, a DLL's) a selector
 * is of, NULL if none; it made bigger (a data segment) */
win_ne_guest_segment *win_ne_guest_segment_of(win_ne_guest_image *g, uint16_t sel);
int win_ne_guest_grow(win_ne_guest_image *g, uint16_t sel, uint32_t bytes,
                      int (*read)(void *, uint32_t, void *, uint32_t));
/* the initial SP (the header's 0) in a stack segment of size bytes: in
 * DGROUP after the data and the stack, the local heap above it */
uint16_t win_ne_guest_stack_top(const win_ne_guest_image *g, uint32_t size);
/* The program's module database built, for its loader (WIN_NE_SELF_LOADING)
 * or once it asks for its module by its instance (a global block,
 * g->module_db: the NE header and tables as Windows keeps them, the segment
 * table's entries with their handles, the module references the handles
 * modref gives for the names); its selector, 0 if it cannot be */
uint16_t win_ne_guest_module_db(win_ne_guest_image *g,
                                uint16_t (*modref)(void *opaque, const char *module),
                                void *opaque);
/* KERNEL's MyAlloc for its loader: a zeroed block for one of its segments
 * (code but for DATA flags), in the slot of the segment being loaded
 * (g->loading), or the first free one, else a global block; of 0 bytes a
 * handle only (in a slot: GlobalReAlloc gives it its memory); its selector
 * (its handle as well), 0 if there is no memory */
uint16_t win_ne_guest_myalloc(win_ne_guest_image *g, uint16_t flags, uint32_t bytes);
/* its loader loaded segment k (LoadAppSeg's answer, handle): the program's
 * segment k from now on, DGROUP grown by its local heap and stack, the
 * database's entry; 0 if handle is no block of the program's */
int win_ne_guest_selfloaded(win_ne_guest_image *g, uint16_t k, uint16_t handle,
                            int (*read)(void *, uint32_t, void *, uint32_t));
/* Windows' virtual memory of segments (the memory manager of Windows 3.x):
 * a program's and its DLLs' code segments without PRELOAD are loaded when
 * first used (their descriptors not present: the #NP the CPU raises, the
 * service WIN_NE_SERVICE_NP, loads one from its file, fixups and all, and
 * the instruction runs again), DISCARDABLE ones are discarded when memory
 * runs out (the least recently used first, of every program) and loaded
 * again the same way. win_ne_guest_present: the segment of the selector in
 * memory, loaded now if it was not (1), not one of these (-1), no memory
 * or no file for it (0). The bytes of the discardable code in memory (all
 * the programs'); discarded until largest bytes are free (GlobalCompact:
 * what is free then, the largest block). */
#define WIN_NE_SERVICE_NP 0x2500u

/* A Win32 program's call (pe: its win_pe_ctx) of a native DLL's export
 * (its slot's) that only Win16 callers have: its arguments as a Win16
 * caller's PASCAL ones (frame, bytes), its far pointers the program's flat
 * addresses; the DLL's WINDLL_ result (*value). And pe_api.c's, pe_user.c's
 * help: the program's memory (write 1: to it), a task's program (NULL:
 * none of them), its procedure called with a DLL's words (n 8: a driver
 * callback's handle, message, three DWORDs; n 14: DDEML's two WORDs, six
 * DWORDs) */
int win_dll_call_flat(int slot, uint16_t ordinal, const uint8_t *frame, unsigned bytes, void *pe,
                      uint32_t *value);
int win_pe_flat_mem(void *pe, uint32_t addr, void *buf, uint32_t n, int write);
void *win_pe_task_ctx(uint16_t task);
uint32_t win_pe_task_callback(void *pe, uint32_t proc, const uint16_t *words, int n);
/* a block of n bytes of the program's heap (its address), or (free_it)
 * the one at n freed */
uint32_t win_pe_task_alloc(void *pe, uint32_t n, int free_it);
int win_ne_guest_present(win_ne_guest_image *g, uint16_t sel);
/* the segment of a selector, in memory or not; NULL: none of the program's */
win_ne_guest_segment *win_ne_guest_find(win_ne_guest_image *g, uint16_t sel);
uint32_t win_ne_guest_discardable(void);
uint32_t win_ne_guest_compact(uint32_t bytes);

/* the name of a service (a Win16 function), NULL if WINN has none */
const char *win_ne_service_name(uint16_t service);
win_ne_guest_segment *win_ne_guest_global(win_ne_guest_image *g, uint16_t sel);

/* The marshalling of a generic function (core/ne_sigs.h) by its service
 * number, NULL if it is not one: "result:arguments" */
const char *win_ne_generic_sig(uint16_t service);

/* Returns the DOS INT 21h-backed guest allocator on the RP2350 target.
 * Allocation/free must run before entering protected mode or after leaving it. */
#if defined(__arm__) || defined(__thumb__) || defined(WINN_NE_HOST)
const win_ne_guest_io *win_ne_guest_dos_io(void);
#endif

#endif /* WINN_NE_GUEST_H */
