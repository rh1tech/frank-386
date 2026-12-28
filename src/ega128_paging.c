#include "ega128_paging.h"

#if !defined(NO_PAGING)
#include <string.h>
#include <stdio.h>
#include "ff.h"
#include "board_config.h"
#include "video_profile.h"
#include "mem.h"
#include "pico/platform.h"

#ifdef BOARD_M1
#include "psram_spi.h"
#endif

#define PAGE_COUNT       (EGA128_VIRTUAL_RAM_SIZE / EGA128_PAGE_SIZE)
#define CACHE_PAGE_COUNT_MAX (RAM_PAGES_MAX_SIZE / EGA128_PAGE_SIZE)
#define INVALID_PAGE     0xffffu

static uint16_t cache_page[CACHE_PAGE_COUNT_MAX];
#define cache_dirty (ega128_map.dirty + 1)
static bool cache_pinned[CACHE_PAGE_COUNT_MAX];
static uint8_t backing_valid[PAGE_COUNT / 8u];

/* Page -> slot (ega128_paging.h). Exact for the low pages, a hint for the
 * others: a full reverse map would take PAGE_COUNT bytes of scarce SRAM. */
ega128_map_t ega128_map;
_Static_assert(CACHE_PAGE_COUNT_MAX == EGA128_CACHE_PAGES_MAX &&
               CACHE_PAGE_COUNT_MAX < 256u, "an entry is a byte");

static ega128_fast_t *fast;     /* NULL: fast16 is not there */

/* These slots at least are never pinned: guest code, stack and data. */
#define UNPINNED_SLOTS (8192u / EGA128_PAGE_SIZE)

static uint16_t victim;
static uint32_t cache_page_count;
static bool active;
#ifdef BOARD_M1
static bool use_spi_psram;
#endif
static FIL pagefile;
static bool pagefile_open;

static inline bool backing_page_valid(uint32_t page)
{
    return (backing_valid[page >> 3] >> (page & 7)) & 1u;
}

static inline void backing_page_set_valid(uint32_t page)
{
    backing_valid[page >> 3] |= (uint8_t)(1u << (page & 7));
}

static bool pagefile_seek(uint32_t offset)
{
    return pagefile_open && f_lseek(&pagefile, offset) == FR_OK;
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
    UINT got = 0;
    return pagefile_seek(page * EGA128_PAGE_SIZE) &&
           f_read(&pagefile, dst, EGA128_PAGE_SIZE, &got) == FR_OK &&
           got == EGA128_PAGE_SIZE;
}

static bool backing_write(uint32_t page, const uint8_t *src)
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
    UINT put = 0;
    if (!pagefile_seek(page * EGA128_PAGE_SIZE) ||
        f_write(&pagefile, src, EGA128_PAGE_SIZE, &put) != FR_OK ||
        put != EGA128_PAGE_SIZE)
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

/* The slot no longer holds its page. */
static inline void __not_in_flash_func(leave_page)(uint32_t slot)
{
    const uint32_t page = cache_page[slot];
    if (page == INVALID_PAGE)
        return;
    uint8_t *const entry = page_entry(page);
    if (*entry == slot + 1u)
        *entry = 0;
    if (fast && page < EGA128_LOW_PAGES)
        fast->delta[page] = 0;
    cache_page[slot] = INVALID_PAGE;
}

static uint32_t __not_in_flash_func(map_page)(uint32_t page, bool write_access)
{
    const uint32_t entry = *page_entry(page);
    uint32_t slot = entry - 1u;
    if (entry && cache_page[slot] == page) {
        if (write_access) cache_dirty[slot] = 1;
        return slot;
    }

    if (!page_is_low(page)) {
        for (slot = 0; slot < cache_page_count; ++slot) {
            if (cache_page[slot] == page) {
                if (write_access) cache_dirty[slot] = 1;
                enter_page(page, slot);
                return slot;
            }
        }
    }

    do {
        slot = victim++;
        if (victim == cache_page_count) victim = 0;
    } while (cache_pinned[slot] ||
             (fast && fast->code == (uint32_t)(uintptr_t)(ram_pages + slot * EGA128_PAGE_SIZE)));

    if (cache_page[slot] != INVALID_PAGE && slot_dirty(slot)) {
        if (!backing_write(cache_page[slot], ram_pages + slot * EGA128_PAGE_SIZE)) {
            printf("guest-RAM paging: backing write failed for page %u\n", cache_page[slot]);
        }
    }
    leave_page(slot);
    if (!backing_read(page, ram_pages + slot * EGA128_PAGE_SIZE)) {
        nf_memset(ram_pages + slot * EGA128_PAGE_SIZE, 0, EGA128_PAGE_SIZE);
        printf("guest-RAM paging: backing read failed for page %u\n", (unsigned)page);
    }
    cache_page[slot] = (uint16_t)page;
    cache_dirty[slot] = write_access ? 1 : 0;
    enter_page(page, slot);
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
        if (cache_pinned[i]) {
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
        cache_pinned[start + i] = true;
        cache_dirty[start + i] = 1;
    }
    return base;
}

void ega128_unpin_pages(const void *ptr, uint32_t bytes)
{
    const uint32_t slot = ((const uint8_t *)ptr - ram_pages) / EGA128_PAGE_SIZE;
    const uint32_t count = bytes / EGA128_PAGE_SIZE;
    for (uint32_t i = slot; i < slot + count; ++i) {
        cache_pinned[i] = false;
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
        if (cache_page[slot] == INVALID_PAGE || (!slot_dirty(slot) && !cache_pinned[slot]))
            continue;
        if (!backing_write(cache_page[slot],
                           ram_pages + slot * EGA128_PAGE_SIZE))
            return false;
        cache_dirty[slot] = 0;
        if (fast && cache_page[slot] < EGA128_LOW_PAGES)
            fast->dirty[cache_page[slot]] = 0;
    }

    if (pagefile_open && f_sync(&pagefile) != FR_OK)
        return false;
    return true;
}

void ega128_fast_start(ega128_fast_t *map)
{
    fast = map;
    nf_memset(map, 0, sizeof(*map));
    for (uint32_t slot = 0; slot < cache_page_count; ++slot)
        if (cache_page[slot] != INVALID_PAGE)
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
    nf_memset(cache_pinned, 0, sizeof(cache_pinned));
    nf_memset(backing_valid, 0, sizeof(backing_valid));
    nf_memset(ram_pages, 0, ram_pages_size);
    victim = 0;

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

    FRESULT fr = f_open(&pagefile, "tmp/pagefile.sys",
                FA_READ | FA_WRITE | FA_CREATE_ALWAYS);
    if (fr != FR_OK)
        return false;
    fr = f_expand(&pagefile, EGA128_VIRTUAL_RAM_SIZE, 1);
    if (fr != FR_OK) {
        f_close(&pagefile);
        return false;
    }
    pagefile_open = true;
    ega128_select_paged_backend();
    active = true;
    printf("guest-RAM paging: %u KiB cache -> tmp/pagefile.sys\n", (unsigned)(ram_pages_size >> 10));
    return true;
}
#endif
