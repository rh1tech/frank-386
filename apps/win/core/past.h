/*
 * past.h - blocks of pixels written to PSRAM past the XIP cache (see
 * src/xrip386/past_cache.h for the clocks). For memory that no interrupt
 * reads: the screen's shadow copy, bitmaps. Each returns how many bytes it
 * did, whole 8-byte lines, or 0: SRAM, a host, an odd address.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#ifndef WIN_PAST_H
#define WIN_PAST_H

#include <stdint.h>

#if defined(__ARM_ARCH_8M_MAIN__) || defined(PAST_LINE)         /* (a test has its own) */
#include "../../../src/xrip386/past_cache.h"

/* The 8 bytes of v over and over. */
static inline uint32_t past_pattern(uint8_t *d, const uint32_t v[2], uint32_t bytes)
{
    const uint32_t a = v[0], b = v[1];
    bytes &= ~7u;
    if (!past_drop(d, 0, bytes))
        return 0;
    for (volatile uint32_t *p = PAST_AT(d), *const end = p + bytes / 4u; p != end; p += 2) {
        p[0] = a;
        p[1] = b;
    }
    PAST_FENCE();
    return bytes;
}
#else
static inline uint32_t past_pattern(uint8_t *d, const uint32_t v[2], uint32_t bytes)
{
    (void)d; (void)v; (void)bytes;
    return 0;
}
static inline uint32_t past_copy(uint8_t *d, const uint8_t *s, uint32_t bytes)
{
    (void)d; (void)s; (void)bytes;
    return 0;
}
#endif

#endif /* WIN_PAST_H */
