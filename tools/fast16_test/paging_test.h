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
bool disk_host_wrote;
static uint32_t cache_pages;
static unsigned long page_reads, page_writes;
uint32_t video_profile_page_cache_count(void) { return cache_pages; }
static FATFS card = { 1, 100 };     /* a sector to a cluster; the page file has PAGEFILE_AT on */
#define PAGEFILE_AT 1000u
FRESULT f_open(FIL *f, const char *name, int how) { (void)name; (void)how; f->obj.fs = &card; return FR_OK; }
FRESULT f_expand(FIL *f, unsigned long size, int now) { (void)f; (void)now; return size == EGA128_VIRTUAL_RAM_SIZE ? FR_OK : FR_INVALID_PARAMETER; }
FRESULT f_close(FIL *f) { f->obj.fs = NULL; return FR_OK; }
FRESULT f_lseek(FIL *f, unsigned long to)
{
    if (to != CREATE_LINKMAP || f->cltbl[0] < 4u) return FR_INVALID_PARAMETER;
    f->cltbl[1] = EGA128_VIRTUAL_RAM_SIZE / 512u;
    f->cltbl[2] = PAGEFILE_AT - card.database + 2u;
    return FR_OK;
}
static uint8_t *paging_sectors(LBA_t at, UINT count)
{
    if (at < PAGEFILE_AT || at + count > PAGEFILE_AT + EGA128_VIRTUAL_RAM_SIZE / 512u) {
        fprintf(stderr, "sectors %u + %u are not the page file's\n", at, count);
        exit(1);
    }
    return paging_file + (at - PAGEFILE_AT) * 512u;
}
DRESULT disk_read(BYTE drive, BYTE *to, LBA_t at, UINT count) { (void)drive; memcpy(to, paging_sectors(at, count), count * 512u); ++page_reads; return RES_OK; }
DRESULT disk_write(BYTE drive, const BYTE *from, LBA_t at, UINT count) { (void)drive; memcpy(paging_sectors(at, count), from, count * 512u); ++page_writes; return RES_OK; }
DRESULT disk_ioctl(BYTE drive, BYTE command, void *data) { (void)drive; (void)command; (void)data; return RES_OK; }

/* The table against the cache: exact for the low pages that are not cold, no window in it */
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
        const bool cold = cache_state[slot] & SLOT_COLD;
        if (cold && (page == INVALID_PAGE || (cache_state[slot] & SLOT_PINNED) || *page_entry(page) == slot + 1u)) return false;
        if ((cache_state[slot] & SLOT_PASSED) && !cold) return false;
        if (low && !cold) want[page] = (uint8_t)(slot + 1u);
        /* what differs from the file is to be written */
        if (page != INVALID_PAGE && !slot_dirty(slot) && !(cache_state[slot] & SLOT_PINNED) &&
            memcmp(ram_pages + slot * EGA128_PAGE_SIZE, paging_file + at, EGA128_PAGE_SIZE)) return false;
    }
    for (uint32_t page = 0; fast && page < EGA128_LOW_PAGES; ++page)
        if (fast->delta[page] != (want[page] ? (uint32_t)(uintptr_t)ega128_map.cache + (want[page] - page) * EGA128_PAGE_SIZE : 0)) return false;
    if (dirty_passed < PASSED_MIN || dirty_passed > PASSED_MAX) return false;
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

static unsigned long block_moves;
/* Not RAM, or the page frame of EMS, for the plain memory */
static bool windowed(uint32_t at, uint32_t bytes) { return at < 0x100000u && at + bytes > 0xA0000u; }

/* Any access to 8 MiB, blocks, pages pinned and released, against plain memory */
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
        switch (rnd() % 9u) {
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
                if (rnd() % 10u) break;
                if (pin) {
                    if (memcmp(pin, plain + pin_at, pin_size)) got = 1;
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
            case 7: {   /* blocks */
                if (rnd() % 4u) break;
                const uint32_t bytes = rnd() % (rnd() & 1 ? 0x300u : 0x2800u), to = rnd() & 1 ? at & ~(EGA128_PAGE_SIZE - 1u) : at;
                uint32_t from = rnd() & 1 ? to + rnd() % 0x4000u : rnd();
                from %= EGA128_VIRTUAL_RAM_SIZE - bytes;
                if (to > EGA128_VIRTUAL_RAM_SIZE - bytes - 0x400u || windowed(to, bytes) || windowed(from, bytes)) break;
                if (pin && (to < pin_at + pin_size && pin_at < to + bytes + 0x400u)) break;
                switch (rnd() % 4u) {
                    case 0: {   /* a sector at a time: bios_13h.c */
                        const uint32_t page = to & ~(EGA128_PAGE_SIZE - 1u);
                        if (windowed(page, EGA128_PAGE_SIZE)) break;
                        for (uint32_t i = 0; i < EGA128_PAGE_SIZE; ++i) plain[page + i] = (uint8_t)(v + i * 3u);
                        ega128_page_overwritten(page);
                        guest_write_block(page, plain + page, 512);
                        if (rnd() & 1) (void)ega128_mem_read8(rnd() % EGA128_VIRTUAL_RAM_SIZE);
                        guest_write_block(page + 512, plain + page + 512, 512);
                        break;
                    }
                    case 1:
                        for (uint32_t i = 0; i < bytes; ++i) plain[to + i] = (uint8_t)(v + i * 5u);
                        guest_write_block(to, plain + to, bytes);
                        break;
                    case 2: {   /* rep_ram(): both pages in the cache at once */
                        uint32_t span;
                        (void)guest_span_ptr_read(from, &span);
                        uint8_t *const d = guest_span_ptr(to, &span);
                        if (*guest_span_ptr_read(from, &span) != plain[from]) got = 1;
                        *d ^= 0x33;
                        plain[to] ^= 0x33;
                        break;
                    }
                    default: {
                        const bool overlap = to - from < bytes || from - to < bytes;
                        if (ega128_move(to, from, bytes) == overlap) got = 1;
                        else if (!overlap) memmove(plain + to, plain + from, bytes);
                        ++block_moves;
                    }
                }
                break;
            }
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
    printf("pages: %u steps, %lu moves, %lu read, %lu written%s\n", steps, block_moves, page_reads, page_writes, same ? "" : ", the memory differs");
    free(plain);
    active = false;
    return !same;
}

/* How many dirty pages are passed follows the program (dirty_passed): many
 * for one that writes the same pages in every round through more than the
 * cache holds, few for one that would find most of its pages if they stayed. */
static int paging_replacement(uint32_t (*rnd)(void))
{
    unsigned long reads[2], writes[2];
    uint32_t passed[2];
    for (int fits = 0; fits < 2; ++fits) {
        paging_start(192);
        const uint32_t at = 0x200000u;
        uint32_t top = 0;
        for (unsigned round = 0; round < 400; ++round) {
            if (round == 100) { page_reads = page_writes = 0; top = 0; }
            for (uint32_t k = 0; k < 400; ++k) {
                const uint32_t page = fits ? rnd() % 200u : k;
                const bool write = fits ? !(rnd() % 8u) : k % 5u == 0;
                if (write) ega128_mem_write8(at + page * EGA128_PAGE_SIZE, (uint8_t)round);
                else (void)ega128_mem_read8(at + page * EGA128_PAGE_SIZE);
                if (!fits && k % 5u == 4u)      /* (what is used all the time) */
                    ega128_mem_write8(at + (400u + rnd() % 60u) * EGA128_PAGE_SIZE, (uint8_t)k);
            }
            if (dirty_passed > top) top = dirty_passed;
        }
        reads[fits] = page_reads;
        writes[fits] = page_writes;
        passed[fits] = top;
        if (!paging_table_right() || !ega128_paging_flush()) passed[0] = 0;
        active = false;
    }
    const bool right = passed[0] == PASSED_MAX && passed[1] < PASSED_MIN + 32u;
    printf("replacement: %lu read, %lu written, up to %u passed; one that nearly fits: %lu, %lu, %u%s\n", reads[0], writes[0], passed[0] / 32u,
        reads[1], writes[1], passed[1] / 32u, right ? "" : ", not as it should be");
    return !right;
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
