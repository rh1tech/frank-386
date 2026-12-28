/*
 * ne.h - Win16 NE metadata reader and relocatable staged image loader.
 *
 * Allocates and relocates segment data using selectors and native API thunk
 * addresses supplied by the caller. It does not install CPU descriptors,
 * select a protected-mode context or execute the NE entry point.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#ifndef WINN_NE_H
#define WINN_NE_H

#include <stdint.h>

enum {
    WIN_NE_OK = 0,
    WIN_NE_NO_FILE = -1,
    WIN_NE_NOT_NE = -2,
    WIN_NE_BAD_IMAGE = -3,
    WIN_NE_IO_ERROR = -4,
    WIN_NE_CANCELLED = -5,
    WIN_NE_UNSUPPORTED = -6,
    WIN_NE_NO_MEMORY = -7,
    WIN_NE_UNRESOLVED = -8
};

/* WINN-specific WinExec error codes (WinExec treats values < 32 as errors). */
enum {
    WIN_EXEC_NE_REQUIRES_386 = 12,
    WIN_EXEC_NE_UNSUPPORTED = 13
};

typedef enum {
    WIN_NE_LAUNCH_OTHER = 0,       /* not a valid Windows NE image */
    WIN_NE_LAUNCH_READY,           /* eligible for the restricted 386 runner */
    WIN_NE_LAUNCH_REQUIRES_386,    /* valid Windows NE, but CPU < 386 */
    WIN_NE_LAUNCH_UNSUPPORTED      /* Windows NE layout not yet supported */
} win_ne_launch_status;

typedef struct {
    uint16_t cs_index, ip, ss_index, sp;
    uint16_t segment_count, module_count;
    uint16_t auto_data;            /* the DGROUP segment, 0: none */
    uint16_t heap_size, stack_size;     /* added to it when it is loaded */
    uint32_t fixup_records, import_records;
    uint8_t target_os;
    uint16_t module_flags;         /* 8000h: a library (DLL) */
} win_ne_info;

/* A self-loading module (Word for Windows 1.x, Excel 2.x ...): segment 1,
 * an ordinary one, holds its loader (a SELFLOADHEADER at offset 0: BootApp,
 * LoadAppSeg ...), which loads the others itself, in its own format: their
 * entries' sizes and relocations on disk mean what the loader has them
 * mean. Only segment 1 is read and relocated; the others get a selector
 * each (no memory: the loader allocates it, MyAlloc) */
#define WIN_NE_SELF_LOADING 0x0800u
#define WIN_NE_LOADER_SEGMENT(info, i) \
    (!((info)->module_flags & WIN_NE_SELF_LOADING) || (i) == 1u)

/* This describes one IMPORT fixup record, not each location in its source
 * chain. module_index is 1-based as in the NE file. ordinal is zero for a
 * name import. Source types and relocation flags are the on-disk NE values.
 */
typedef struct {
    uint16_t segment_index, source_offset, module_index, ordinal;
    uint8_t source_type, flags;
    char module[256];
    char procedure[256];
} win_ne_import;

typedef int (*win_ne_import_cb)(void *opaque, const win_ne_import *imp);

/* A staged NE image. Segment slots are 1-based, matching NE fixup indices.
 * data buffers are owned by the image and may later be copied into guest
 * memory at the linear base of each protected-mode selector. The selector
 * values are provided by the caller; this loader does not install the GDT.
 */
typedef struct {
    uint8_t *data;
    uint32_t size;             /* allocated, zero-initialised bytes (max 65536) */
    uint16_t selector;
    uint16_t flags;
} win_ne_segment_image;

typedef struct {
    win_ne_info info;
    win_ne_segment_image *segments; /* array [0..segment_count], slot 0 unused */
} win_ne_image;

/* Assign a selector for a loaded segment. Must return 1 on success.
 * Size 0: a self-loading module's segment its loader loads (a selector
 * only, WIN_NE_SELF_LOADING).
 * The caller retains ownership of selectors / descriptor allocations.
 * A failure rolls back image buffers but not external selector allocations.
 */
typedef int (*win_ne_selector_cb)(void *opaque, uint16_t index,
                                  uint16_t flags, uint32_t size,
                                  uint16_t *selector);

/* Resolve a target DLL import to a guest-callable FAR address. The service
 * thunk allocator can use imp.module, imp.ordinal or imp.procedure. The
 * callback must NOT return an ARM function pointer as a guest address.
 * Return 1 with a selector:offset, or 0 if unresolved.
 */
typedef int (*win_ne_resolve_cb)(void *opaque, const win_ne_import *imp,
                                 uint16_t *selector, uint16_t *offset);

/* Reads, allocates, and relocates NE segments in host memory, including
 * 16-bit fixed internal and imported source chains. It does not yet launch
 * Win16 applications or allocate guest physical memory / descriptors.
 * Supports fixed and movable internal entry fixups; rejects OS fixups.
 * On failure frees all buffers, clears image, and reports a negative code.
 */
int win_ne_load_image(const char *path, win_ne_image *image,
                      win_ne_selector_cb assign, win_ne_resolve_cb resolve,
                      void *opaque);
void win_ne_free_image(win_ne_image *image);
/* A segment's data, its fixups applied: 1 once it is where it belongs (data
 * is the loader's, the next segment's after it). */
typedef int (*win_ne_store_cb)(void *opaque, uint16_t index, uint16_t flags,
                               uint8_t *data, uint32_t size);
/* The same without an image: all the segments have their selectors first,
 * then one after the other is read, relocated and given to store, so that
 * no more than one is in memory here (a module's DLLs are loaded as their
 * first import is resolved, each with one of its own). */
int win_ne_load_segments(const char *path, win_ne_selector_cb assign,
                         win_ne_resolve_cb resolve, win_ne_store_cb store, void *opaque);
/* No memory for a segment's data: 1 if some was made free (to try again);
 * NULL: there is none to be had. */
extern int (*win_ne_make_room)(void);
/* A segment loaded again from the file (when it is not present: loaded on
 * call, or discarded): its data and its fixups (resolve as for
 * win_ne_load_image) into data, bytes long (segs[segno].size, zeroed by the
 * caller); segs [0..info->segment_count] the module's segments as they were
 * given their selectors (their data unused). WIN_NE_OK or an error. */
int win_ne_load_segment(const char *path, const win_ne_info *info, unsigned segno,
                        const win_ne_segment_image *segs, uint8_t *data, uint32_t bytes,
                        win_ne_resolve_cb resolve, void *opaque);
/* called as the file is read (WINN's win_busy: the cursor follows the
 * mouse while a big program loads); NULL: nothing */
extern void (*win_ne_reading)(void);

/* On success fills info and invokes cb for each import relocation record.
 * Callback returning nonzero aborts with WIN_NE_CANCELLED. No guest state is
 * modified. Output is cleared on failure. */
int win_ne_scan(const char *path, win_ne_info *info,
                win_ne_import_cb cb, void *opaque);

/* Classify the file independently of CPU capability. A valid Windows NE
 * must not be diagnosed as an invalid native ARM/EZ application on a 286.
 * This only checks the current runner's segment layout, not its supported
 * x86 instructions/imports (those are validated at task execution). */
win_ne_launch_status win_ne_classify_launch(const char *path, unsigned cpu_gen);

/* A resource of the program: its type (RT_MENU 4, RT_DIALOG 5, RT_STRING 6,
 * RT_ACCELERATOR 9 ...), and its number id or, not NULL, its name ("#12"
 * is number 12). WIN_NE_OK with the bytes in *data (malloc'd: the caller
 * frees them), WIN_NE_UNRESOLVED when there is none. */
int win_ne_resource(const char *path, uint16_t type, uint16_t id, const char *name,
                    uint8_t **data, uint32_t *bytes);
/* where a resource is in the file (its offset), its size */
int win_ne_resource_place(const char *path, uint16_t type, uint16_t id, const char *name,
                          uint32_t *place, uint32_t *bytes);
/* User-defined resource types, e.g. EXEFILE. The resource identifier may
 * independently be numeric or a string. */
int win_ne_resource_named_type(const char *path, const char *type_name, uint16_t id,
                               const char *name, uint8_t **data, uint32_t *bytes);
int win_ne_resource_named_type_place(const char *path, const char *type_name, uint16_t id,
                                     const char *name, uint32_t *place, uint32_t *bytes);
/* ... the n-th resource of the type (0 the first), as it is in the table */
int win_ne_resource_nth(const char *path, uint16_t type, int n, uint8_t **data,
                        uint32_t *bytes);
/* An entry of a module (an exported procedure): by its ordinal, its flags
 * (1: exported, 2: uses the module's DGROUP) and where it is (a segment
 * number, an offset). WIN_NE_OK, WIN_NE_UNRESOLVED for an unused ordinal,
 * WIN_NE_CANCELLED past the last. The ordinal of an exported name (the
 * resident and the non-resident names, any case), 0 if none. */
int win_ne_entry(const char *path, uint16_t ordinal, uint8_t *flags, uint16_t *segment,
                 uint16_t *offset);
uint16_t win_ne_ordinal(const char *path, const char *name);
/* Each entry of the module in a segment (its number): its flags, offset */
int win_ne_entries(const char *path, unsigned segment,
                   void (*each)(void *opaque, uint8_t flags, uint16_t offset), void *opaque);
/* The module's description (the first entry of its non-resident names):
 * 1 with it in buf, 0 if there is none */
int win_ne_description(const char *path, char *buf, uint32_t cap);
/* Its name (the first of its resident names, not always the file's) */
int win_ne_module_name(const char *path, char *buf, uint32_t cap);

#endif
