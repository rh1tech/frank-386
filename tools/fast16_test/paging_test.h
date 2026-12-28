/*
 * The firmware with guest-RAM paging (NO_PAGING=OFF) for fast16_test.c:
 * run_instructions(1) on direct memory, where REP has no blocks, against
 * bursts on the page cache of src/ega128_paging.c (a board without PSRAM)
 * and on direct memory (with PSRAM). See run.sh --paging.
 */
#define BOARD_CONFIG_H          /* not src/board_config.h: SDK headers */
#define printf(...) ((void)0)   /* (a line at each start) */
#include "../../src/ega128_paging.c"
#undef printf

uint8_t *guest_ram_base = (uint8_t *)0x11000000, *ram_pages;
uint32_t ram_pages_size;
volatile unsigned char arm_native_app_depth;
static uint8_t *paging_file;        /* EGA128_VIRTUAL_RAM_SIZE */
static uint32_t cache_pages;
static unsigned long page_reads, page_writes;
uint32_t video_profile_page_cache_count(void) { return cache_pages; }
FRESULT f_open(FIL *f, const char *name, int how) { (void)name; (void)how; f->at = 0; return FR_OK; }
FRESULT f_expand(FIL *f, unsigned long size, int now) { (void)f; (void)now; return size == EGA128_VIRTUAL_RAM_SIZE ? FR_OK : FR_INVALID_PARAMETER; }
FRESULT f_close(FIL *f) { (void)f; return FR_OK; }
FRESULT f_lseek(FIL *f, unsigned long to) { f->at = to; return FR_OK; }
FRESULT f_read(FIL *f, void *to, UINT n, UINT *got) { memcpy(to, paging_file + f->at, n); *got = n; ++page_reads; return FR_OK; }
FRESULT f_write(FIL *f, const void *from, UINT n, UINT *put) { memcpy(paging_file + f->at, from, n); *put = n; ++page_writes; return FR_OK; }
FRESULT f_sync(FIL *f) { (void)f; return FR_OK; }

/* The table against the cache: exact for the low pages, no window in it */
static bool paging_table_right(void)
{
    static uint8_t want[EGA128_LOW_PAGES];
    memset(want, 0, sizeof(want));
    for (uint32_t slot = 0; slot < cache_page_count; ++slot) {
        const uint32_t page = cache_page[slot], at = page * EGA128_PAGE_SIZE;
        for (uint32_t k = 0; k < slot; ++k)
            if (page != INVALID_PAGE && cache_page[k] == page) return false;
        bool low = page < EGA128_LOW_PAGES && !VGA_WINDOW(at);
#if EMULATE_LTEMS
        low = low && !EMS_WINDOW(at);
#endif
        if (low) want[page] = (uint8_t)(slot + 1u);
        /* what differs from the file is to be written */
        if (page != INVALID_PAGE && !slot_dirty(slot) && !cache_pinned[slot] &&
            memcmp(ram_pages + slot * EGA128_PAGE_SIZE, paging_file + at, EGA128_PAGE_SIZE)) return false;
    }
    for (uint32_t page = 0; fast && page < EGA128_LOW_PAGES; ++page)
        if (fast->delta[page] != (want[page] ? (uint32_t)(uintptr_t)ega128_map.cache + (want[page] - page) * EGA128_PAGE_SIZE : 0)) return false;
    return !memcmp(want, ega128_map.slot, sizeof(want));
}

static void paging_start(uint32_t pages)
{
    cache_pages = pages;
    ram_pages_size = pages * EGA128_PAGE_SIZE;
    if (!ram_pages) ram_pages = aligned_alloc(EGA128_PAGE_SIZE, RAM_PAGES_MAX_SIZE);
    if (!paging_file) paging_file = calloc(1, EGA128_VIRTUAL_RAM_SIZE);
    if (!ega128_paging_init()) panic("paging init");
    memset(backing_valid, 0xFF, sizeof(backing_valid));
}

/* Any access to 8 MiB, pages pinned and released, against plain memory */
static int paging_pages(unsigned steps, uint32_t (*rnd)(void))
{
    uint8_t *const plain = malloc(EGA128_VIRTUAL_RAM_SIZE);
    if (!paging_file) paging_file = malloc(EGA128_VIRTUAL_RAM_SIZE);
    for (uint32_t i = 0; i < EGA128_VIRTUAL_RAM_SIZE; ++i) plain[i] = paging_file[i] = (uint8_t)(i * 167u >> 7);
    paging_start(20);
    uint32_t pin_at = 0, pin_size = 0;
    uint8_t *pin = NULL;
    for (unsigned k = 0; k < steps; ++k) {
        static uint32_t near;
        if (!(rnd() % 6u)) near = rnd() % (rnd() & 1 ? EGA128_LOW_SIZE : EGA128_VIRTUAL_RAM_SIZE);
        const uint32_t at = (near + (rnd() % 0x1800u)) % (EGA128_VIRTUAL_RAM_SIZE - 4u), v = rnd();
        uint32_t got = 0, want = 0, size = 1u << rnd() % 3u;
        switch (rnd() % 8u) {
            case 0: case 1: case 2:
                got = size == 1u ? ega128_mem_read8(at) : size == 2u ? ega128_mem_read16(at) : ega128_mem_read32(at);
                memcpy(&want, plain + at, size);
                break;
            case 3: case 4: case 5:
                if (size == 1u) ega128_mem_write8(at, (uint8_t)v);
                else if (size == 2u) ega128_mem_write16(at, (uint16_t)v);
                else ega128_mem_write32(at, v);
                memcpy(plain + at, &v, size);
                break;
            case 6:
                if (rnd() % 40u) break;
                if (pin) {
                    pin[rnd() % pin_size] ^= 0x55;      /* (the native side writes) */
                    memcpy(plain + pin_at, pin, pin_size);
                    ega128_unpin_pages(pin, pin_size);
                    pin = NULL;
                } else {
                    pin_at = at & ~(EGA128_PAGE_SIZE - 1u);
                    pin_size = (1u + rnd() % 3u) * EGA128_PAGE_SIZE;
                    pin = ega128_pin_pages(pin_at, pin_size);
                    if (pin && memcmp(pin, plain + pin_at, pin_size)) got = 1;
                }
                break;
            default:
                if (!(rnd() % 200u) && !ega128_paging_flush()) got = 1;
        }
        if (got != want || !paging_table_right()) {
            printf("pages: step %u at %06x differs: %x, not %x%s\n", k, at, got, want, got == want ? " (table)" : "");
            return 1;
        }
    }
    if (pin) ega128_unpin_pages(pin, pin_size);
    const bool same = ega128_paging_flush() && !memcmp(plain, paging_file, EGA128_VIRTUAL_RAM_SIZE);
    printf("pages: %u steps, %lu read, %lu written%s\n", steps, page_reads, page_writes, same ? "" : ", the memory differs");
    free(plain);
    active = false;
    return !same;
}

/* Linear video memory (mode 13h) or a device that is a log of accesses */
static bool video_linear;
static uint8_t a000[0x10000];
static unsigned long video_blocks;
uint32_t pc_guest_video_write(uint32_t src, const uint8_t *data, uint32_t dst, uint32_t len)
{
    if (src >= phys_mem_size || len > phys_mem_size - src || (src < 0xC0000u && src + len > 0xA0000u)) return 0;
    if (!video_linear || dst - 0xA0000u >= 0x10000u || len > 0xB0000u - dst) return 0;
    if (!data) {
        uint32_t span;
        data = guest_span_ptr_read(src, &span);
        if (span < len) len = span & ~3u;
        if (!len) return 0;
    }
    memcpy(a000 + (dst - 0xA0000u), data, len);
    ++video_blocks;
    return len;
}
uint32_t pc_guest_video_copy(uint32_t src, uint32_t dst, uint32_t len) { return pc_guest_video_write(src, NULL, dst, len); }

#if EMULATE_LTEMS       /* four pages of 16 KB, some of them twice in the page frame */
#define EMS_AT 0x1C0000u
uint8_t ems_pages[4];
uint32_t ems_backing_linear_base = EMS_AT;
static uint32_t ems_at(uint32_t a) { return EMS_AT + ems_pages[(a - EMS_START) >> 14 & 3u] * 0x4000u + (a & 0x3FFFu); }
#define EMS_BYTES(bits, type) \
    static type ems_r##bits(uint32_t a) { return ega128_mem_read##bits(ems_at(a)); } \
    static void ems_w##bits(uint32_t a, type v) { ega128_mem_write##bits(ems_at(a), v); } \
    ems_read##bits##_fn ems_mem_read##bits = ems_r##bits; ems_write##bits##_fn ems_mem_write##bits = ems_w##bits;
EMS_BYTES(8, uint8_t) EMS_BYTES(16, uint16_t) EMS_BYTES(32, uint32_t)
static uint8_t *ems_span(uint32_t a, uint32_t *span, bool write)
{
    return active ? ega128_page_ptr(ems_at(a), span, write) : guest_ram_base + ems_at(a);
}
ems_span_ptr_fn ems_mem_span_ptr = ems_span;
#define EMS_GO(name, bits, a, ...) \
    if (VGA_WINDOW(a)) return iomem_##name##bits(g_pc, __VA_ARGS__); \
    if (EMS_WINDOW(a)) return ems_mem_##name##bits(__VA_ARGS__); \
    return ega128_mem_##name##bits(__VA_ARGS__);
uint32_t pload32(uint32_t a) { EMS_GO(read, 32, a, a) }
void pstore8(uint32_t a, uint8_t v) { EMS_GO(write, 8, a, a, v) }
void pstore32(uint32_t a, uint32_t v) { EMS_GO(write, 32, a, a, v) }
#endif
