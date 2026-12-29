#ifndef FDOS_PSRAM_ALLOC_H
#define FDOS_PSRAM_ALLOC_H

#include <stdint.h>

/* Native arenas use the same physical pool as XMS EMBs. Sizes and offsets
 * are in bytes and multiples of 1 KiB. Native arenas have no guest handle. */
typedef struct fdos_psram_span {
    uint32_t base;
    uint32_t size;
    uint16_t owner;
    uint8_t locks;
    uint8_t used;
    /* task.c's: a block starts there, and none below it is free: where the
     * next search for one begins, not at the first of hundreds in use */
    uint32_t free_from;
} fdos_psram_span;

fdos_psram_span *fdos_native_span_next(uint16_t owner, fdos_psram_span *previous);
fdos_psram_span *fdos_native_span_reserve(uint16_t owner, uint32_t size);
uint32_t fdos_native_span_largest(void);
uint32_t fdos_native_span_capacity(const fdos_psram_span *span);
/* Callers grow within capacity; a size of zero releases the span. */
void fdos_native_span_set_size(fdos_psram_span *span, uint32_t size);
void fdos_native_span_release_owner(uint16_t owner);
/* The native stack arena (task.c) while no program has its stack there, if
 * it is that large: for the traces, which leave it in xlat_stacks_enter(). */
void *fdos_native_stack_arena_idle(uint32_t size);

#endif
