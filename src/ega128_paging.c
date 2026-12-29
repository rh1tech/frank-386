#include "ega128_paging.h"

#if !defined(NO_PAGING)
#include <string.h>
#include <stdio.h>
#include "ff.h"
#include "diskio.h"
#include "board_config.h"
#include "video_profile.h"
#include "mem.h"
#include "pico/platform.h"

#ifdef PICO_DEFAULT_LED_PIN
#include <hardware/gpio.h>
#endif

#ifdef BOARD_M1
#include "psram_spi.h"
#endif

#define PAGE_COUNT       (EGA128_VIRTUAL_RAM_SIZE / EGA128_PAGE_SIZE)
#define CACHE_PAGE_COUNT_MAX (RAM_PAGES_MAX_SIZE / EGA128_PAGE_SIZE)
#define INVALID_PAGE     0xffffu

static uint16_t cache_page[CACHE_PAGE_COUNT_MAX];
#define cache_dirty (ega128_map.dirty + 1)
static uint8_t cache_state[CACHE_PAGE_COUNT_MAX];
#define SLOT_PINNED 1u
#define SLOT_COLD   2u      /* its page was not used since the hand passed: in no table, so that a use shows */
#define SLOT_PASSED 4u      /* cold, and passed because it would have to be written */
static uint8_t backing_valid[PAGE_COUNT / 8u];

/* Page -> slot (ega128_paging.h). Exact for the low pages, a hint for the
 * others: a full reverse map would take PAGE_COUNT bytes of scarce SRAM. */
ega128_map_t ega128_map;
_Static_assert(CACHE_PAGE_COUNT_MAX == EGA128_CACHE_PAGES_MAX &&
               CACHE_PAGE_COUNT_MAX < 256u, "an entry is a byte");

extern volatile unsigned char arm_native_app_depth;     /* fdos/task.c */

static ega128_fast_t *fast;     /* NULL: fast16 is not there */

/* These slots at least are never pinned: guest code, stack and data. */
#define UNPINNED_SLOTS (8192u / EGA128_PAGE_SIZE)

static uint16_t victim;         /* the hand: next slot to look at for a page to replace */
/* So many cold pages that would have to be written are passed for one that
 * would not. A program that goes through more memory than there is here, and
 * writes the same pages every time, gains from many: they are used again
 * before they are ever written. One that nearly fits loses the pages that go
 * in their place. Which it is shows in what comes back: a page that was passed
 * and is used again allows more, a page that is read in though it went a
 * moment ago allows less. */
#define PASSED_MIN  (2u * 32u)  /* [1/32 page] */
#define PASSED_MAX  (12u * 32u)
#define GONE_PAGES  16u         /* a moment: this many pages went since */
static uint16_t dirty_passed;   /* [1/32 page] */
static uint16_t gone[GONE_PAGES];       /* a ring */
static uint8_t gone_next;
static uint8_t spare;           /* slot + 1 of a page that is not needed any more, 0: none */
static uint32_t cache_page_count;
static bool active;
#ifdef BOARD_M1
static bool use_spi_psram;
#endif
/* The page file is in one piece (pagefile_make()) and is used by sectors, not
 * through FatFs: DOS writes the same card by sectors, so the directory and the
 * FAT that FatFs still holds may be old ones. */
#define PAGE_SECTORS     (EGA128_PAGE_SIZE / 512u)
#define PAGEFILE_SECTORS (EGA128_VIRTUAL_RAM_SIZE / 512u)
static uint32_t pagefile_lba;   /* 0: there is none */

static inline bool backing_page_valid(uint32_t page)
{
    return (backing_valid[page >> 3] >> (page & 7)) & 1u;
}

static inline void backing_page_set_valid(uint32_t page)
{
    backing_valid[page >> 3] |= (uint8_t)(1u << (page & 7));
}

bool ega128_pagefile_overlaps(uint32_t lba, uint32_t count)
{
    return pagefile_lba && lba < pagefile_lba + PAGEFILE_SECTORS && lba + count > pagefile_lba;
}

static bool pagefile_make(void)
{
    FIL file;
    if (f_open(&file, "tmp/pagefile.sys", FA_READ | FA_WRITE | FA_CREATE_ALWAYS) != FR_OK)
        return false;
    /* f_expand() takes free clusters in a row or fails. The chain is read
     * back all the same: a map of 4 has room for one fragment only. */
    DWORD map[4] = { 4 };
    bool ok = f_expand(&file, EGA128_VIRTUAL_RAM_SIZE, 1) == FR_OK;
    if (ok) {
        file.cltbl = map;
        ok = f_lseek(&file, CREATE_LINKMAP) == FR_OK;
    }
    const FATFS *const fs = file.obj.fs;
    ok &= f_close(&file) == FR_OK;      /* from here on its directory entry stays as it is */
    ok = ok && map[1] * fs->csize >= PAGEFILE_SECTORS;
    if (ok)
        pagefile_lba = (uint32_t)(fs->database + (LBA_t)(map[2] - 2u) * fs->csize);
    return ok;
}

extern bool disk_host_wrote;    /* disk.h (whose FIL is not that of tools/fast16_test) */

/* A page on its way from or to the card, with the LED on as in f_read() and f_write() */
static bool pagefile_transfer(uint32_t page, uint8_t *data, bool write)
{
    if (!pagefile_lba)
        return false;
    const LBA_t lba = pagefile_lba + page * PAGE_SECTORS;
#ifdef PICO_DEFAULT_LED_PIN
    gpio_put(PICO_DEFAULT_LED_PIN, 1);
#endif
    const bool others = disk_host_wrote;
    const DRESULT result = write ? disk_write(0, data, lba, PAGE_SECTORS)
                                 : disk_read(0, data, lba, PAGE_SECTORS);
    disk_host_wrote = others;       /* DOS never looks into the page file */
#ifdef PICO_DEFAULT_LED_PIN
    gpio_put(PICO_DEFAULT_LED_PIN, 0);
#endif
    return result == RES_OK;
}

static bool backing_read(uint32_t page, uint8_t *dst)
{
    if (!backing_page_valid(page)) {
        nf_memset(dst, 0, EGA128_PAGE_SIZE);
        return true;
    }
#ifdef BOARD_M1
    if (use_spi_psram) {
        /*
         * psram_read() encodes the requested read length in one byte as a
         * bit count (PIO: out y, 8), so a single transaction is limited to
         * 255 bits.  Keep each transfer at <= 31 bytes.
         */
        uint32_t addr = page * EGA128_PAGE_SIZE;
        size_t left = EGA128_PAGE_SIZE;
        while (left) {
            size_t chunk = left > 31u ? 31u : left;
            psram_read(&psram_spi, addr, dst, chunk);
            addr += (uint32_t)chunk;
            dst += chunk;
            left -= chunk;
        }
        return true;
    }
#endif
    return pagefile_transfer(page, dst, false);
}

static bool backing_write(uint32_t page, uint8_t *src)
{
#ifdef BOARD_M1
    if (use_spi_psram) {
        /*
         * psram_write() encodes (4 + payload_bytes) * 8 in one byte
         * (PIO: out x, 8), so the payload is limited to 27 bytes.
         */
        uint32_t addr = page * EGA128_PAGE_SIZE;
        size_t left = EGA128_PAGE_SIZE;
        while (left) {
            size_t chunk = left > 27u ? 27u : left;
            psram_write(&psram_spi, addr, src, chunk);
            addr += (uint32_t)chunk;
            src += chunk;
            left -= chunk;
        }
        backing_page_set_valid(page);
        return true;
    }
#endif
    if (!pagefile_transfer(page, src, true))
        return false;
    backing_page_set_valid(page);
    return true;
}

/* A page whose entry of ega128_map.slot[] is its own */
static inline bool page_is_low(uint32_t page)
{
    const uint32_t addr = page * EGA128_PAGE_SIZE;
#if EMULATE_LTEMS
    if (EMS_WINDOW(addr))
        return false;
#endif
    return page < EGA128_LOW_PAGES && !VGA_WINDOW(addr);
}

static inline uint8_t *page_entry(uint32_t page)
{
    return &ega128_map.slot[page_is_low(page) ? page : EGA128_LOW_PAGES + page % EGA128_PAGE_HINTS];
}

static inline void enter_page(uint32_t page, uint32_t slot)
{
    *page_entry(page) = (uint8_t)(slot + 1u);
    if (fast && page_is_low(page)) {
        fast->delta[page] = (uint32_t)(uintptr_t)(ram_pages + slot * EGA128_PAGE_SIZE) - page * EGA128_PAGE_SIZE;
        fast->dirty[page] = 0;
    }
}

static inline bool slot_dirty(uint32_t slot)
{
    const uint32_t page = cache_page[slot];
    return cache_dirty[slot] || (fast && page < EGA128_LOW_PAGES && fast->dirty[page]);
}

/* The next use of the page in this slot goes through map_page(). */
static void slot_unmap(uint32_t slot)
{
    const uint32_t page = cache_page[slot];
    uint8_t *const entry = page_entry(page);
    cache_dirty[slot] = slot_dirty(slot);
    if (*entry == slot + 1u)
        *entry = 0;
    if (fast && page < EGA128_LOW_PAGES) {
        fast->delta[page] = 0;
        fast->dirty[page] = 0;
    }
}

/* The slot no longer holds its page. */
static void leave_page(uint32_t slot)
{
    if (cache_page[slot] == INVALID_PAGE)
        return;
    slot_unmap(slot);
    cache_page[slot] = INVALID_PAGE;
    cache_state[slot] &= (uint8_t)~(SLOT_COLD | SLOT_PASSED);
}

/* The hand makes pages cold that were used since it last passed, and takes
 * the first that is still cold. A page that was just used stays: the hand
 * would have to go all the way round. */
static uint32_t slot_to_replace(void)
{
    if (spare) {
        const uint32_t slot = spare - 1u;
        spare = 0;
        if (cache_state[slot] == SLOT_COLD && !cache_dirty[slot])
            return slot;
    }
    uint32_t dirty = cache_page_count, passed = 0;
    for (;;) {
        const uint32_t slot = victim++;
        if (victim == cache_page_count) victim = 0;
        if ((cache_state[slot] & SLOT_PINNED) ||
            (fast && fast->code == (uint32_t)(uintptr_t)(ram_pages + slot * EGA128_PAGE_SIZE)))
            continue;
        if (cache_page[slot] == INVALID_PAGE)
            return slot;
        if (!(cache_state[slot] & SLOT_COLD)) {
            slot_unmap(slot);
            cache_state[slot] |= SLOT_COLD;
        } else if (!cache_dirty[slot]) {
            return slot;
        } else {
            if (dirty == cache_page_count) dirty = slot;
            if (passed++ == dirty_passed / 32u) return dirty;
            cache_state[slot] |= SLOT_PASSED;
        }
    }
}

/* A page is read in: did it go only a moment ago? */
static void page_wanted_back(uint32_t page)
{
    for (uint32_t i = 0; i < GONE_PAGES; ++i) {
        if (gone[i] != page)
            continue;
        gone[i] = INVALID_PAGE;
        dirty_passed = dirty_passed > PASSED_MIN + 2u ? dirty_passed - 2u : PASSED_MIN;
        return;
    }
}

/* whole: all of the page is about to be overwritten */
static __attribute__((noinline)) uint32_t load_page(uint32_t page, bool write_access, bool whole)
{
    const uint32_t slot = slot_to_replace();
    uint8_t *const at = ram_pages + slot * EGA128_PAGE_SIZE;
    if (cache_page[slot] != INVALID_PAGE && cache_dirty[slot]) {
        if (!backing_write(cache_page[slot], at)) {
            printf("guest-RAM paging: backing write failed for page %u\n", cache_page[slot]);
        }
    }
    if (cache_page[slot] != INVALID_PAGE)
        gone[gone_next++ % GONE_PAGES] = cache_page[slot];
    leave_page(slot);
    if (!whole)
        page_wanted_back(page);
    if (!whole && !backing_read(page, at)) {
        nf_memset(at, 0, EGA128_PAGE_SIZE);
        printf("guest-RAM paging: backing read failed for page %u\n", (unsigned)page);
    }
    cache_page[slot] = (uint16_t)page;
    cache_dirty[slot] = write_access ? 1 : 0;
    enter_page(page, slot);
    return slot;
}

/* The slot of a page, cold or not in its entry; cache_page_count: none */
static uint32_t __not_in_flash_func(find_page)(uint32_t page)
{
    uint32_t slot = 0;
    while (slot < cache_page_count && cache_page[slot] != page) ++slot;
    return slot;
}

static uint32_t __not_in_flash_func(map_page)(uint32_t page, bool write_access)
{
    const uint32_t entry = *page_entry(page);
    uint32_t slot = entry - 1u;
    if (!entry || cache_page[slot] != page) {
        slot = find_page(page);
        if (slot == cache_page_count)
            return load_page(page, write_access, false);
        if ((cache_state[slot] & SLOT_PASSED) && dirty_passed < PASSED_MAX)
            ++dirty_passed;
        cache_state[slot] &= (uint8_t)~(SLOT_COLD | SLOT_PASSED);
        enter_page(page, slot);
    }
    if (write_access) cache_dirty[slot] = 1;
    return slot;
}

uint8_t *__not_in_flash_func(ega128_page_ptr)(uint32_t addr, uint32_t *span, bool write_access)
{
    uint32_t off = addr & (EGA128_PAGE_SIZE - 1u);
    if (span) *span = EGA128_PAGE_SIZE - off;
    uint8_t *cached;
    if (addr < EGA128_LOW_SIZE && ega128_cached(addr, 1u, write_access, &cached))
        return cached;
    uint32_t slot = map_page(addr / EGA128_PAGE_SIZE, write_access);
    return ram_pages + slot * EGA128_PAGE_SIZE + off;
}

void ega128_page_overwritten(uint32_t addr)
{
    if (!active || addr >= EGA128_VIRTUAL_RAM_SIZE || VGA_WINDOW(addr)) return;
#if EMULATE_LTEMS
    if (EMS_WINDOW(addr)) return;
#endif
    const uint32_t page = addr / EGA128_PAGE_SIZE;
    if (find_page(page) == cache_page_count)
        (void)load_page(page, true, true);
}

bool ega128_move(uint32_t to, uint32_t from, uint32_t length)
{
    /* (A native program: its audio may take a page out of the cache in an IRQ.) */
    if ((active && arm_native_app_depth) || to - from < length || from - to < length)
        return false;
    uint32_t here = INVALID_PAGE;       /* the page that was read in for this move alone */
    while (length) {
        if (VGA_WINDOW(to) || VGA_WINDOW(from)) {
            pstore8(to++, pload8(from++));
            --length;
            continue;
        }
        if (!(to % EGA128_PAGE_SIZE) && length >= EGA128_PAGE_SIZE)
            ega128_page_overwritten(to);
        const uint32_t page = from / EGA128_PAGE_SIZE;
        if (active && from >= EGA128_LOW_SIZE && page != here && find_page(page) == cache_page_count)
            here = page;
        uint32_t bytes, span;
        (void)guest_span_ptr_read(from, &bytes);
        uint8_t *const d = guest_span_ptr(to, &span);
        if (bytes > span) bytes = span;
        if (bytes > length) bytes = length;
        dos_api_memcpy(d, guest_span_ptr_read(from, &span), bytes);     /* (d stays: slot_to_replace()) */
        to += bytes;
        from += bytes;
        length -= bytes;
        if (page == here && !(from % EGA128_PAGE_SIZE)) {
            const uint32_t slot = find_page(page);
            slot_unmap(slot);
            cache_state[slot] |= SLOT_COLD;
            spare = (uint8_t)(slot + 1u);
        }
    }
    return true;
}

bool ega128_cache_ptr_to_linear(const void *ptr, uint32_t *linear)
{
    uintptr_t p = (uintptr_t)ptr;
    uintptr_t base = (uintptr_t)ram_pages;
    if (p < base || p >= base + ram_pages_size)
        return false;

    uint32_t cache_off = (uint32_t)(p - base);
    uint32_t slot = cache_off / EGA128_PAGE_SIZE;
    uint32_t off = cache_off & (EGA128_PAGE_SIZE - 1u);
    if (cache_page[slot] == INVALID_PAGE)
        return false;

    if (linear)
        *linear = (uint32_t)cache_page[slot] * EGA128_PAGE_SIZE + off;
    return true;
}

/* Shared ARM/DOS buffers occupy whole guest pages in consecutive SRAM slots.
   Keep some slots available for the guest code, stack and DOS data. */
void *ega128_pin_pages(uint32_t addr, uint32_t bytes)
{
    const uint32_t first_page = addr / EGA128_PAGE_SIZE;
    const uint32_t count = bytes / EGA128_PAGE_SIZE;
    if (!active || !count || (addr | bytes) % EGA128_PAGE_SIZE ||
        first_page >= PAGE_COUNT || count > PAGE_COUNT - first_page)
        return NULL;

    uint32_t pinned = 0, run = 0, start = cache_page_count;
    for (uint32_t i = 0; i < cache_page_count; ++i) {
        if (cache_state[i] & SLOT_PINNED) {
            if ((uint32_t)cache_page[i] - first_page < count)
                return NULL;
            ++pinned;
            run = 0;
        } else if (++run == count && start == cache_page_count) {
            start = i + 1 - count;
        }
    }
    if (start == cache_page_count || pinned + count + UNPINNED_SLOTS > cache_page_count)
        return NULL;

    /* Flush displaced pages before changing any mapping. Also remove other
       cached copies of pages which are about to get a stable address. */
    for (uint32_t i = 0; i < cache_page_count; ++i) {
        if ((i - start < count || (uint32_t)cache_page[i] - first_page < count) &&
            cache_page[i] != INVALID_PAGE && slot_dirty(i) &&
            !backing_write(cache_page[i], ram_pages + i * EGA128_PAGE_SIZE))
            return NULL;
    }
    for (uint32_t i = 0; i < cache_page_count; ++i)
        if (i - start < count || (uint32_t)cache_page[i] - first_page < count)
            leave_page(i);

    uint8_t *base = ram_pages + start * EGA128_PAGE_SIZE;
    for (uint32_t i = 0; i < count; ++i)
        if (!backing_read(first_page + i, base + i * EGA128_PAGE_SIZE))
            return NULL;
    for (uint32_t i = 0; i < count; ++i) {
        cache_page[start + i] = (uint16_t)(first_page + i);
        enter_page(first_page + i, start + i);
        cache_state[start + i] = SLOT_PINNED;
        cache_dirty[start + i] = 1;
    }
    return base;
}

void ega128_unpin_pages(const void *ptr, uint32_t bytes)
{
    const uint32_t slot = ((const uint8_t *)ptr - ram_pages) / EGA128_PAGE_SIZE;
    const uint32_t count = bytes / EGA128_PAGE_SIZE;
    for (uint32_t i = slot; i < slot + count; ++i) {
        cache_state[i] = 0;
        cache_dirty[i] = 1;  /* ARM writes bypass the guest dirty-bit path. */
    }
}

uint8_t __not_in_flash_func(ega128_pload8)(uint32_t addr)
{
    return *ega128_page_ptr(addr, NULL, false);
}

uint16_t __not_in_flash_func(ega128_pload16)(uint32_t addr)
{
    if ((addr & (EGA128_PAGE_SIZE - 1u)) <= EGA128_PAGE_SIZE - 2u) {
        uint8_t *p = ega128_page_ptr(addr, NULL, false);
        return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
    }
    return (uint16_t)ega128_pload8(addr) | ((uint16_t)ega128_pload8(addr + 1) << 8);
}

uint32_t __not_in_flash_func(ega128_pload32)(uint32_t addr)
{
    if ((addr & (EGA128_PAGE_SIZE - 1u)) <= EGA128_PAGE_SIZE - 4u) {
        uint8_t *p = ega128_page_ptr(addr, NULL, false);
        return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
               ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    }
    return (uint32_t)ega128_pload8(addr) |
           ((uint32_t)ega128_pload8(addr + 1) << 8) |
           ((uint32_t)ega128_pload8(addr + 2) << 16) |
           ((uint32_t)ega128_pload8(addr + 3) << 24);
}

void __not_in_flash_func(ega128_pstore8)(uint32_t addr, uint8_t value)
{
    *ega128_page_ptr(addr, NULL, true) = value;
}

void __not_in_flash_func(ega128_pstore16)(uint32_t addr, uint16_t value)
{
    if ((addr & (EGA128_PAGE_SIZE - 1u)) <= EGA128_PAGE_SIZE - 2u) {
        uint8_t *p = ega128_page_ptr(addr, NULL, true);
        p[0] = (uint8_t)value; p[1] = (uint8_t)(value >> 8);
        return;
    }
    ega128_pstore8(addr, (uint8_t)value);
    ega128_pstore8(addr + 1, (uint8_t)(value >> 8));
}

void __not_in_flash_func(ega128_pstore32)(uint32_t addr, uint32_t value)
{
    if ((addr & (EGA128_PAGE_SIZE - 1u)) <= EGA128_PAGE_SIZE - 4u) {
        uint8_t *p = ega128_page_ptr(addr, NULL, true);
        p[0] = (uint8_t)value; p[1] = (uint8_t)(value >> 8);
        p[2] = (uint8_t)(value >> 16); p[3] = (uint8_t)(value >> 24);
        return;
    }
    ega128_pstore8(addr, (uint8_t)value);
    ega128_pstore8(addr + 1, (uint8_t)(value >> 8));
    ega128_pstore8(addr + 2, (uint8_t)(value >> 16));
    ega128_pstore8(addr + 3, (uint8_t)(value >> 24));
}


static uint8_t __not_in_flash_func(ega128_direct_read8)(uint32_t addr)
{
    return guest_ram_base[addr];
}

static uint16_t __not_in_flash_func(ega128_direct_read16)(uint32_t addr)
{
    return *(uint16_t *)(guest_ram_base + addr);
}

static uint32_t __not_in_flash_func(ega128_direct_read32)(uint32_t addr)
{
    return *(uint32_t *)(guest_ram_base + addr);
}

static void __not_in_flash_func(ega128_direct_write8)(uint32_t addr, uint8_t value)
{
    guest_ram_base[addr] = value;
}

static void __not_in_flash_func(ega128_direct_write16)(uint32_t addr, uint16_t value)
{
    *(uint16_t *)(guest_ram_base + addr) = value;
}

static void __not_in_flash_func(ega128_direct_write32)(uint32_t addr, uint32_t value)
{
    *(uint32_t *)(guest_ram_base + addr) = value;
}

static uint8_t *__not_in_flash_func(ega128_direct_guest_ptr)(uint32_t addr, bool write_access)
{
    (void)write_access;
    return guest_ram_base + addr;
}

static uint8_t *__not_in_flash_func(ega128_paged_guest_ptr)(uint32_t addr, bool write_access)
{
    return ega128_page_ptr(addr, NULL, write_access);
}

static uint8_t *__not_in_flash_func(ega128_direct_span_ptr)(uint32_t addr, uint32_t *span, bool write_access)
{
    (void)write_access;
    if (span) *span = 0x4000u - (addr & 0x3fffu);
    return guest_ram_base + addr;
}

ega128_read8_fn ega128_mem_read8 = ega128_direct_read8;
ega128_read16_fn ega128_mem_read16 = ega128_direct_read16;
ega128_read32_fn ega128_mem_read32 = ega128_direct_read32;
ega128_write8_fn ega128_mem_write8 = ega128_direct_write8;
ega128_write16_fn ega128_mem_write16 = ega128_direct_write16;
ega128_write32_fn ega128_mem_write32 = ega128_direct_write32;
ega128_guest_ptr_fn ega128_guest_ptr = ega128_direct_guest_ptr;
ega128_span_ptr_fn ega128_mem_span_ptr = ega128_direct_span_ptr;

void ega128_select_direct_backend(void)
{
    ega128_mem_read8 = ega128_direct_read8;
    ega128_mem_read16 = ega128_direct_read16;
    ega128_mem_read32 = ega128_direct_read32;
    ega128_mem_write8 = ega128_direct_write8;
    ega128_mem_write16 = ega128_direct_write16;
    ega128_mem_write32 = ega128_direct_write32;
    ega128_guest_ptr = ega128_direct_guest_ptr;
    ega128_mem_span_ptr = ega128_direct_span_ptr;
}

static void ega128_select_paged_backend(void)
{
    ega128_mem_read8 = ega128_pload8;
    ega128_mem_read16 = ega128_pload16;
    ega128_mem_read32 = ega128_pload32;
    ega128_mem_write8 = ega128_pstore8;
    ega128_mem_write16 = ega128_pstore16;
    ega128_mem_write32 = ega128_pstore32;
    ega128_guest_ptr = ega128_paged_guest_ptr;
    ega128_mem_span_ptr = ega128_page_ptr;
}

bool ega128_paging_flush(void)
{
    if (!active) return true;

    for (uint32_t slot = 0; slot < cache_page_count; ++slot) {
        if (cache_page[slot] == INVALID_PAGE || (!slot_dirty(slot) && !(cache_state[slot] & SLOT_PINNED)))
            continue;
        if (!backing_write(cache_page[slot],
                           ram_pages + slot * EGA128_PAGE_SIZE))
            return false;
        cache_dirty[slot] = 0;
        if (fast && cache_page[slot] < EGA128_LOW_PAGES)
            fast->dirty[cache_page[slot]] = 0;
    }

    return !pagefile_lba || disk_ioctl(0, CTRL_SYNC, NULL) == RES_OK;
}

void ega128_fast_start(ega128_fast_t *map)
{
    fast = map;
    nf_memset(map, 0, sizeof(*map));
    for (uint32_t slot = 0; slot < cache_page_count; ++slot)
        if (cache_page[slot] != INVALID_PAGE && !(cache_state[slot] & SLOT_COLD))
            enter_page(cache_page[slot], slot);
}

bool ega128_paging_active(void)
{
    return active;
}

const char *ega128_paging_post_label(void)
{
    static char label[48];
#ifdef BOARD_M1
    const char *kind = (active && use_spi_psram) ? "SPI PSRAM" : "SWAP @ SD";
#else
    const char *kind = "SWAP @ SD";
#endif
    snprintf(label, sizeof(label), "%s: 8 MB [%u KB / %u pages]",
             kind, (unsigned)(ram_pages_size >> 10),
             (unsigned)cache_page_count);
    return label;
}

bool ega128_paging_init(void)
{
    cache_page_count = video_profile_page_cache_count();
    if (!cache_page_count || cache_page_count > CACHE_PAGE_COUNT_MAX)
        return false;
    nf_memset(cache_page, 0xff, sizeof(cache_page));
    nf_memset(&ega128_map, 0, sizeof(ega128_map));
    ega128_map.cache = ram_pages - EGA128_PAGE_SIZE;
    if (fast) nf_memset(fast, 0, sizeof(*fast));
    nf_memset(cache_state, 0, sizeof(cache_state));
    nf_memset(backing_valid, 0, sizeof(backing_valid));
    nf_memset(ram_pages, 0, ram_pages_size);
    victim = 0;
    spare = 0;
    dirty_passed = PASSED_MIN;
    nf_memset(gone, 0xff, sizeof(gone));

#ifdef BOARD_M1
    psram_spi = psram_spi_init_clkdiv(pio1, -1, 2.4f, false);
    psram_write32(&psram_spi, 0x313373u, 0xDEADBEEFu);
    use_spi_psram = psram_read32(&psram_spi, 0x313373u) == 0xDEADBEEFu;
    PSRAM_AVAILABLE = use_spi_psram;
    if (use_spi_psram) {
        ega128_select_paged_backend();
        active = true;
        printf("guest-RAM paging: %u KiB cache -> SPI PSRAM\n", (unsigned)(ram_pages_size >> 10));
        return true;
    }
#endif

    if (!pagefile_make())
        return false;
    ega128_select_paged_backend();
    active = true;
    printf("guest-RAM paging: %u KiB cache -> tmp/pagefile.sys\n", (unsigned)(ram_pages_size >> 10));
    return true;
}
#endif
