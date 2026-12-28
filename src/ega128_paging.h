#ifndef EGA128_PAGING_H
#define EGA128_PAGING_H

#include <stdbool.h>
#include <stdint.h>

#if !defined(NO_PAGING)
typedef uint8_t  (*ega128_read8_fn)(uint32_t addr);
typedef uint16_t (*ega128_read16_fn)(uint32_t addr);
typedef uint32_t (*ega128_read32_fn)(uint32_t addr);
typedef void (*ega128_write8_fn)(uint32_t addr, uint8_t value);
typedef void (*ega128_write16_fn)(uint32_t addr, uint16_t value);
typedef void (*ega128_write32_fn)(uint32_t addr, uint32_t value);
typedef uint8_t *(*ega128_guest_ptr_fn)(uint32_t addr, bool write_access);
typedef uint8_t *(*ega128_span_ptr_fn)(uint32_t addr, uint32_t *span, bool write_access);

extern ega128_read8_fn ega128_mem_read8;
extern ega128_read16_fn ega128_mem_read16;
extern ega128_read32_fn ega128_mem_read32;
extern ega128_write8_fn ega128_mem_write8;
extern ega128_write16_fn ega128_mem_write16;
extern ega128_write32_fn ega128_mem_write32;
extern ega128_guest_ptr_fn ega128_guest_ptr;
extern ega128_span_ptr_fn ega128_mem_span_ptr;

#ifdef __cplusplus
extern "C" {
#endif
void ega128_select_direct_backend(void);

#define EGA128_VIRTUAL_RAM_SIZE (8u << 20)
/* DOS programs touch little in many places: idle, a file manager takes 46 KB
 * in pages of 2 KB, which push each other out of a cache of 40 KB all the
 * time, and 28 KB in pages of 1 KB. */
#define EGA128_PAGE_SIZE        1024u

/* Where the pages are in the cache. Those of the first megabyte and the HMA
 * have an entry each: 0 is not in the cache, else the number of its slot + 1.
 * The VGA aperture and the EMS page frame are never entered there, so a CPU
 * access that finds its page needs no other check. All other pages share
 * the hints behind them, which may be about another page. */
#define EGA128_LOW_SIZE         0x110000u
#define EGA128_LOW_PAGES        (EGA128_LOW_SIZE / EGA128_PAGE_SIZE)
#define EGA128_PAGE_HINTS       128u
#define EGA128_CACHE_PAGES_MAX  192u    /* RAM_PAGES_MAX_SIZE (mem.h) */

typedef struct {
    uint8_t *cache;         /* ram_pages, less a page: for an entry as it is */
    uint32_t cpu_limit;     /* linear addresses below are looked up by the CPU; 0: guest paging, or direct memory */
    uint8_t dirty[1u + EGA128_CACHE_PAGES_MAX];     /* by entry too */
    uint8_t slot[EGA128_LOW_PAGES + EGA128_PAGE_HINTS];
} ega128_map_t;
extern ega128_map_t ega128_map;

/* The same for fast16p_m33.S (which knows the offsets), in the SRAM that is
 * lent to it: main.c. There delta is the host's address less the guest's, or
 * 0 for a page that is not in the cache. */
typedef struct {
    uint8_t dirty[EGA128_LOW_PAGES];    /* written to since it was read in, beside ega128_map.dirty */
    uint8_t seam[16];                   /* code on both sides of the end of a page */
    uint32_t code;                      /* host address of the page the CPU runs from: it keeps its slot */
    uint32_t window;
    uint32_t delta[EGA128_LOW_PAGES];
} ega128_fast_t;
_Static_assert(EGA128_PAGE_SIZE == 1024u && EGA128_LOW_PAGES == 1088u && sizeof(ega128_fast_t) == 1088u * 5u + 24u,
               "fast16_m33.S: PAGE_BITS, PAGES, P_*");
/* Keeps map up to date from now on, along with ega128_map. */
void ega128_fast_start(ega128_fast_t *map);

/* The host address of size bytes at an address below EGA128_LOW_SIZE. False:
 * the page is not in the cache, or they are not in one page. */
static inline __attribute__((always_inline)) bool ega128_cached(uint32_t addr, uint32_t size, bool write_access, uint8_t **at)
{
    const uint32_t entry = ega128_map.slot[addr / EGA128_PAGE_SIZE];
    const uint32_t off = addr % EGA128_PAGE_SIZE;
    if (!entry || off > EGA128_PAGE_SIZE - size)
        return false;
    if (write_access)
        ega128_map.dirty[entry] = 1;
    *at = ega128_map.cache + (entry * EGA128_PAGE_SIZE | off);
    return true;
}

bool ega128_paging_init(void);
bool ega128_paging_active(void);
/* Card sectors that the page file has while paging runs. Nobody else may write
 * them, also not when DOS deleted the file and takes them for free ones. */
bool ega128_pagefile_overlaps(uint32_t lba, uint32_t count);
void *ega128_pin_pages(uint32_t addr, uint32_t bytes);
void ega128_unpin_pages(const void *ptr, uint32_t bytes);
const char *ega128_paging_post_label(void);
uint8_t  ega128_pload8(uint32_t addr);
uint16_t ega128_pload16(uint32_t addr);
uint32_t ega128_pload32(uint32_t addr);
void ega128_pstore8(uint32_t addr, uint8_t value);
void ega128_pstore16(uint32_t addr, uint16_t value);
void ega128_pstore32(uint32_t addr, uint32_t value);
uint8_t *ega128_page_ptr(uint32_t addr, uint32_t *span, bool write_access);
/* The page at addr is about to be overwritten as a whole: if it is not in the
 * cache, it gets a slot, but nobody reads in what is lost anyway. */
void ega128_page_overwritten(uint32_t addr);
/* Copies guest RAM (video memory by bytes) from one linear address to another
 * by blocks. False: nothing done, this is for a loop over the bytes. */
bool ega128_move(uint32_t to, uint32_t from, uint32_t length);
bool ega128_cache_ptr_to_linear(const void *ptr, uint32_t *linear);
#ifdef __cplusplus
}
#endif
#endif

#endif
