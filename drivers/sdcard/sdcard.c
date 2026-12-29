#include "sdcard.h"

#include "pico.h"
#include "pico/stdlib.h"
#include "hardware/clocks.h"
//#define SDCARD_PIO 1
#ifndef SDCARD_PIO
#include "hardware/spi.h"
#else
#include "pio_spi.h"
#endif
#include "hardware/gpio.h"
#include "hardware/dma.h"
//#include "hardware/gpio_ex.h"

#include "ff.h"
#include "diskio.h"
#include "profile_subsys.h"
#include "diskcache.h"
#include "mem.h"
#if FAST16_STATS
#include "fdos/xlat/xlat.h"
#define CARD_COMMAND() ((void)fast16_stats.card_commands++)
#else
#define CARD_COMMAND() ((void)0)
#endif


/*--------------------------------------------------------------------------

   Module Private Functions

---------------------------------------------------------------------------*/

/* MMC/SD command */
#define CMD6	(6)			/* SWITCH_FUNC (SDC) */
#define CMD0	(0)			/* GO_IDLE_STATE */
#define CMD1	(1)			/* SEND_OP_COND (MMC) */
#define	ACMD41	(0x80+41)	/* SEND_OP_COND (SDC) */
#define CMD8	(8)			/* SEND_IF_COND */
#define CMD9	(9)			/* SEND_CSD */
#define CMD10	(10)		/* SEND_CID */
#define CMD12	(12)		/* STOP_TRANSMISSION */
#define ACMD13	(0x80+13)	/* SD_STATUS (SDC) */
#define CMD16	(16)		/* SET_BLOCKLEN */
#define CMD17	(17)		/* READ_SINGLE_BLOCK */
#define CMD18	(18)		/* READ_MULTIPLE_BLOCK */
#define CMD23	(23)		/* SET_BLOCK_COUNT (MMC) */
#define	ACMD23	(0x80+23)	/* SET_WR_BLK_ERASE_COUNT (SDC) */
#define CMD24	(24)		/* WRITE_BLOCK */
#define CMD25	(25)		/* WRITE_MULTIPLE_BLOCK */
#define CMD32	(32)		/* ERASE_ER_BLK_START */
#define CMD33	(33)		/* ERASE_ER_BLK_END */
#define CMD38	(38)		/* ERASE */
#define CMD55	(55)		/* APP_CMD */
#define CMD58	(58)		/* READ_OCR */
#define CMD59	(59)		/* CRC_ON_OFF */

/* MMC card type flags (MMC_GET_TYPE) */
#define CT_MMC         0x01            /* MMC ver 3 */
#define CT_SD1         0x02            /* SD ver 1 */
#define CT_SD2         0x04            /* SD ver 2 */
#define CT_SDC         (CT_SD1|CT_SD2) /* SD */
#define CT_BLOCK       0x08            /* Block addressing */

#define CLK_SLOW	(100 * KHZ)
#define CLK_FAST	(30 * MHZ)

static volatile
DSTATUS Stat = STA_NOINIT;	/* Physical drive status */

static
BYTE CardType;			/* Card type flags */

volatile bool sdcard_reading;	/* CMD18 goes on, CS# is low: next_sector comes next */
static LBA_t next_sector = (LBA_t)-1;	/* behind the last one read */
static uint32_t last_read;	/* [ms] */

uint16_t sdcard_to_come;	/* see sdcard.h */

/* While a read goes on, the DMA fetches the sector behind the last one that was
 * asked for: the bus takes 82 us for it at 50 MHz, and whoever got the last one
 * has something to do with it meanwhile. Nothing else goes over the bus before
 * ahead_end() or ahead_take(). */
static struct {
	BYTE data[512 + 2];	/* with its CRC */
	BYTE ones;		/* what the card gets */
	BYTE token;		/* 0: none is on its way; 0xFE: it is; else why the card does not send one */
	bool claimed;
	int8_t rx, tx;		/* the DMA channels, or -1 */
} ahead;

static bool bus_error;		/* the last command or block did not come over the bus as it was sent */
static bool crc_on;		/* both sides check the CRCs */
#ifdef SDCARD_PIO
/* A card in High Speed (CMD6) takes a clock of up to 50 MHz, others 25. What
 * the card, the socket and the wires really take shows only in errors, so the
 * card checks the CRC of what it gets (CMD59) and the driver of what it reads.
 * After a few errors the next speed is taken. The last one is for cards without
 * all this: clk_sys / 16, and that is 31.5 MHz at 504. */
static const uint8_t speeds[] = { 51, 43, 33, 0 };	/* [MHz], at most: 50.4, 42 and 31.5 at 504 */
#define SPEED_PLAIN	(sizeof(speeds) - 1u)
#define ERRORS_MAX	3u		/* at one speed */
#define HALF_PLAIN	8u
static uint8_t speed = SPEED_PLAIN;	/* in speeds[] */
static uint8_t half_bit = HALF_PLAIN;	/* [clk_sys] */
static uint32_t sys_hz;		/* clk_sys that this is for */
static uint8_t bus_errors;	/* since this speed was set */
static bool high_speed;		/* the card is in that mode */
static bool plain_only;		/* it did not get over the try */
#endif
sdcard_speed_t sdcard_speed;

/*
 * Small direct-mapped FatFs disk-I/O cache backed by direct-addressable arenas.
 *
 * Arena 0 is the persistent RAM_4_EXT region in 286 builds when video paging
 * does not reserve it. The 386 build keeps arena 0 disabled and can use that
 * free RAM as additional core0 stack. Arena 1 is the old core0 stack region
 * after SP has moved into GFX_BUFFER. Arena 2
 * borrows the payload of the largest free conventional-DOS MCB while guest
 * RAM has a stable native mapping. Keeping
 * the tag/epoch next to each 512-byte payload means growing the cache does not
 * consume scarce ordinary SRAM for a parallel tag table.
 *
 * Writes are true write-through: the physical SD write completes first, then
 * the resident cache line is updated. No disk data exists only in this SRAM.
 */
#define FF_STACK_CACHE_SECTOR_SIZE 512u
#define FF_STACK_CACHE_MAX_ARENAS  3u
#define FF_STACK_CACHE_INVALID_EPOCH 0u

typedef struct __attribute__((aligned(4))) {
    LBA_t tag;
    uint32_t epoch;
    BYTE data[FF_STACK_CACHE_SECTOR_SIZE];
} ff_stack_cache_line_t;

typedef struct {
    ff_stack_cache_line_t *lines;
    uint16_t line_count;
    uint16_t first_slot;
} ff_stack_cache_arena_t;

typedef bool (*ff_stack_cache_read_hook_t)(LBA_t sector, UINT count, BYTE *dst);
typedef void (*ff_stack_cache_store_hook_t)(LBA_t sector, UINT count, const BYTE *src);

static ff_stack_cache_arena_t ff_stack_cache_arena[FF_STACK_CACHE_MAX_ARENAS];
static uint16_t ff_stack_cache_total_lines;
static uint32_t ff_stack_cache_epoch = 1u;

/*
 * Reclaimable L2 cache in memory-mapped QSPI PSRAM. Lines are anchored from
 * the fixed ceiling downward, so shrinking the free tail never moves the
 * surviving lines. A direct mapping keeps all tags out of scarce SRAM; each
 * QSPI line carries its own LBA tag and epoch next to the 512-byte payload.
 *
 * owner_floor[] is deliberately small and generic. XMS may move its floor
 * both ways as EMBs are allocated/freed. The native allocator currently only
 * raises its floor (see task.c), which is conservative but cannot resurrect a
 * line over in-band heap metadata that may still be live.
 */
typedef struct __attribute__((aligned(4))) {
    uint32_t tag;
    uint32_t epoch;
    BYTE data[FF_STACK_CACHE_SECTOR_SIZE];
} ff_qspi_cache_line_t;

#define FF_QSPI_CACHE_INVALID_EPOCH 0u

static uintptr_t ff_qspi_cache_minimum;
static uintptr_t ff_qspi_cache_ceiling;
static uintptr_t ff_qspi_cache_owner_floor[SDCARD_FF_QSPI_OWNER_COUNT];
static uint32_t ff_qspi_cache_max_lines;
static uint32_t ff_qspi_cache_active_lines;
static uint32_t ff_qspi_cache_epoch = 1u;
static bool ff_qspi_cache_enabled;

static inline uintptr_t ff_qspi_cache_effective_floor(void)
{
    uintptr_t floor = ff_qspi_cache_minimum;
    for (uint32_t i = 0; i < SDCARD_FF_QSPI_OWNER_COUNT; ++i)
        if (ff_qspi_cache_owner_floor[i] > floor)
            floor = ff_qspi_cache_owner_floor[i];
    if (floor > ff_qspi_cache_ceiling)
        floor = ff_qspi_cache_ceiling;
    return floor;
}

static inline ff_qspi_cache_line_t *ff_qspi_cache_line(uint32_t slot)
{
    return (ff_qspi_cache_line_t *)(ff_qspi_cache_ceiling -
        (uintptr_t)(slot + 1u) * sizeof(ff_qspi_cache_line_t));
}

static void ff_qspi_cache_resize(void)
{
    uint32_t old_active = ff_qspi_cache_active_lines;
    uintptr_t floor;
    uint32_t active;

    if (!ff_qspi_cache_enabled || ff_qspi_cache_max_lines == 0) {
        ff_qspi_cache_active_lines = 0;
        return;
    }

    floor = ff_qspi_cache_effective_floor();
    active = (uint32_t)((ff_qspi_cache_ceiling - floor) /
                        sizeof(ff_qspi_cache_line_t));
    if (active > ff_qspi_cache_max_lines)
        active = ff_qspi_cache_max_lines;

    if (active > old_active) {
        for (uint32_t slot = old_active; slot < active; ++slot)
            ff_qspi_cache_line(slot)->epoch = FF_QSPI_CACHE_INVALID_EPOCH;
    }
    ff_qspi_cache_active_lines = active;
}

static inline uint32_t ff_qspi_cache_slot(LBA_t sector)
{
    if (!ff_qspi_cache_max_lines)
        return 0;
    return (uint32_t)(sector % ff_qspi_cache_max_lines);
}

static ff_qspi_cache_line_t *ff_qspi_cache_find(LBA_t sector)
{
    uint32_t slot;
    ff_qspi_cache_line_t *line;

    if (!ff_qspi_cache_enabled || !ff_qspi_cache_active_lines)
        return NULL;
    slot = ff_qspi_cache_slot(sector);
    if (slot >= ff_qspi_cache_active_lines)
        return NULL;
    line = ff_qspi_cache_line(slot);
    if (line->epoch != ff_qspi_cache_epoch || line->tag != sector)
        return NULL;
    return line;
}

static void ff_qspi_cache_store(LBA_t sector,
                                                      UINT count,
                                                      const BYTE *src)
{
    if (!ff_qspi_cache_enabled || !ff_qspi_cache_active_lines)
        return;
    for (UINT i = 0; i < count; ++i) {
        LBA_t tag = sector + i;
        uint32_t slot = ff_qspi_cache_slot(tag);
        ff_qspi_cache_line_t *line;
        if (slot >= ff_qspi_cache_active_lines)
            continue;
        line = ff_qspi_cache_line(slot);
        line->epoch = FF_QSPI_CACHE_INVALID_EPOCH;
        dos_api_memcpy_block(line->data,
                             src + (size_t)i * FF_STACK_CACHE_SECTOR_SIZE,
                             FF_STACK_CACHE_SECTOR_SIZE);
        line->tag = tag;
        line->epoch = ff_qspi_cache_epoch;
    }
}

static void ff_qspi_cache_invalidate_range(LBA_t sector,
                                                                 UINT count)
{
    if (!ff_qspi_cache_enabled || !count)
        return;
    for (UINT i = 0; i < count; ++i) {
        LBA_t tag = sector + i;
        uint32_t slot = ff_qspi_cache_slot(tag);
        ff_qspi_cache_line_t *line;
        if (slot >= ff_qspi_cache_active_lines)
            continue;
        line = ff_qspi_cache_line(slot);
        if (line->epoch == ff_qspi_cache_epoch && line->tag == tag)
            line->epoch = FF_QSPI_CACHE_INVALID_EPOCH;
    }
}

static void ff_qspi_cache_invalidate_all(void)
{
    if (!ff_qspi_cache_enabled)
        return;
    ++ff_qspi_cache_epoch;
    if (ff_qspi_cache_epoch == FF_QSPI_CACHE_INVALID_EPOCH) {
        ff_qspi_cache_epoch = 1u;
        for (uint32_t slot = 0; slot < ff_qspi_cache_active_lines; ++slot)
            ff_qspi_cache_line(slot)->epoch = FF_QSPI_CACHE_INVALID_EPOCH;
    }
}

static bool ff_stack_cache_read_disabled(LBA_t sector,
                                                               UINT count,
                                                               BYTE *dst)
{
    (void)sector;
    (void)count;
    (void)dst;
    return false;
}

static void ff_stack_cache_store_disabled(LBA_t sector,
                                                                UINT count,
                                                                const BYTE *src)
{
    (void)sector;
    (void)count;
    (void)src;
}

static ff_stack_cache_read_hook_t ff_stack_cache_read_hook = ff_stack_cache_read_disabled;
static ff_stack_cache_store_hook_t ff_stack_cache_store_hook = ff_stack_cache_store_disabled;

static ff_stack_cache_line_t *ff_stack_cache_slot(LBA_t sector)
{
    uint32_t slot;

    if (!ff_stack_cache_total_lines)
        return NULL;
    slot = (uint32_t)(sector % ff_stack_cache_total_lines);
    for (uint32_t i = 0; i < FF_STACK_CACHE_MAX_ARENAS; ++i) {
        ff_stack_cache_arena_t *a = &ff_stack_cache_arena[i];
        if (slot >= a->first_slot &&
            slot < (uint32_t)a->first_slot + a->line_count)
            return &a->lines[slot - a->first_slot];
    }
    return NULL;
}

/* The free memory of DOS is in PSRAM as well: it is no faster than the second
 * level, and has only what that does not. */
static inline bool ff_stack_cache_in_psram(const ff_stack_cache_line_t *line)
{
    return (uintptr_t)line >> 24 == (uintptr_t)PSRAM_BASE_ADDR >> 24;
}

static ff_stack_cache_line_t *ff_stack_cache_find(LBA_t sector)
{
    ff_stack_cache_line_t *line = ff_stack_cache_slot(sector);
    if (!line || line->epoch != ff_stack_cache_epoch || line->tag != sector)
        return NULL;
    return line;
}

static void ff_stack_cache_store_line(LBA_t sector,
                                                            const BYTE *src)
{
    ff_stack_cache_line_t *line = ff_stack_cache_slot(sector);
    if (!line)
        return;
    line->epoch = FF_STACK_CACHE_INVALID_EPOCH;
    dos_api_memcpy_block(line->data, src, FF_STACK_CACHE_SECTOR_SIZE);
    line->tag = sector;
    line->epoch = ff_stack_cache_epoch;
}

static void ff_stack_cache_invalidate_all(void)
{
    if (ff_stack_cache_total_lines) {
        ++ff_stack_cache_epoch;
        if (ff_stack_cache_epoch == FF_STACK_CACHE_INVALID_EPOCH) {
            ff_stack_cache_epoch = 1u;
            for (uint32_t i = 0; i < FF_STACK_CACHE_MAX_ARENAS; ++i) {
                ff_stack_cache_arena_t *a = &ff_stack_cache_arena[i];
                for (uint32_t n = 0; n < a->line_count; ++n)
                    a->lines[n].epoch = FF_STACK_CACHE_INVALID_EPOCH;
            }
        }
    }
    ff_qspi_cache_invalidate_all();
}

static void ff_stack_cache_invalidate_range(LBA_t sector, UINT count)
{
    ff_qspi_cache_invalidate_range(sector, count);
    if (!ff_stack_cache_total_lines || !count)
        return;
    for (UINT i = 0; i < count; ++i) {
        LBA_t tag = sector + i;
        ff_stack_cache_line_t *line = ff_stack_cache_slot(tag);
        if (line && line->epoch == ff_stack_cache_epoch && line->tag == tag)
            line->epoch = FF_STACK_CACHE_INVALID_EPOCH;
    }
}

static bool ff_stack_cache_read_active(LBA_t sector,
                                                             UINT count,
                                                             BYTE *dst)
{
    if (!count)
        return false;

    /* Keep multi-sector reads atomic: prove the complete request is present
     * across SRAM L1 and QSPI L2 before modifying the destination buffer. */
    for (UINT i = 0; i < count; ++i) {
        if (ff_stack_cache_find(sector + i))
            continue;
        if (ff_qspi_cache_find(sector + i) == NULL)
            return false;
    }

    for (UINT i = 0; i < count; ++i) {
        LBA_t tag = sector + i;
        BYTE *out = dst + (size_t)i * FF_STACK_CACHE_SECTOR_SIZE;
        ff_stack_cache_line_t *l1 = ff_stack_cache_find(tag);
        if (l1) {
            dos_api_memcpy(out, l1->data, FF_STACK_CACHE_SECTOR_SIZE);
        } else {
            ff_qspi_cache_line_t *l2 = ff_qspi_cache_find(tag);
            dos_api_memcpy(out, l2->data, FF_STACK_CACHE_SECTOR_SIZE);
            /* Promote an L2 hit into whichever SRAM arena maps this LBA. */
            l1 = ff_stack_cache_slot(tag);
            if (l1 && !ff_stack_cache_in_psram(l1))
                ff_stack_cache_store_line(tag, out);
        }
    }
    return true;
}

static void ff_stack_cache_store_active(LBA_t sector,
                                                              UINT count,
                                                              const BYTE *src)
{
    ff_qspi_cache_store(sector, count, src);
    for (UINT i = 0; i < count; ++i) {
        ff_stack_cache_line_t *l1 = ff_stack_cache_slot(sector + i);
        if (l1 && ff_stack_cache_in_psram(l1) && ff_qspi_cache_find(sector + i)) {
            if (l1->tag == sector + i)
                l1->epoch = FF_STACK_CACHE_INVALID_EPOCH;
            continue;
        }
        ff_stack_cache_store_line(sector + i,
            src + (size_t)i * FF_STACK_CACHE_SECTOR_SIZE);
    }
}

void sdcard_enable_ff_cache_arena(unsigned arena, void *storage, size_t bytes)
{
    uintptr_t lo;
    size_t line_count;
    ff_stack_cache_line_t *new_lines = NULL;
    uint16_t new_line_count = 0;
    uint32_t first = 0;

    if (arena >= FF_STACK_CACHE_MAX_ARENAS)
        return;

    lo = ((uintptr_t)storage + 3u) & ~(uintptr_t)3u;
    if (storage && bytes > lo - (uintptr_t)storage) {
        bytes -= lo - (uintptr_t)storage;
        line_count = bytes / sizeof(ff_stack_cache_line_t);
        if (line_count > UINT16_MAX)
            line_count = UINT16_MAX;
        new_lines = (ff_stack_cache_line_t *)lo;
        new_line_count = (uint16_t)line_count;
    }

    /* Paragraph-sized DOS changes often leave the usable line geometry
     * unchanged. Do not throw away every arena unless the mapping really
     * changes. */
    if (ff_stack_cache_arena[arena].lines == new_lines &&
        ff_stack_cache_arena[arena].line_count == new_line_count)
        return;

    ff_stack_cache_arena[arena].lines = new_lines;
    ff_stack_cache_arena[arena].line_count = new_line_count;

    for (uint32_t i = 0; i < FF_STACK_CACHE_MAX_ARENAS; ++i) {
        ff_stack_cache_arena[i].first_slot = (uint16_t)first;
        first += ff_stack_cache_arena[i].line_count;
    }
    ff_stack_cache_total_lines = (uint16_t)first;

    /* Geometry changes the global sector->slot mapping, so old lines are
     * invalid even in an arena whose address did not change. */
    ff_stack_cache_epoch = 1u;
    for (uint32_t i = 0; i < FF_STACK_CACHE_MAX_ARENAS; ++i) {
        ff_stack_cache_arena_t *a = &ff_stack_cache_arena[i];
        for (uint32_t n = 0; n < a->line_count; ++n)
            a->lines[n].epoch = FF_STACK_CACHE_INVALID_EPOCH;
    }

    if (ff_stack_cache_total_lines || ff_qspi_cache_enabled) {
        ff_stack_cache_store_hook = ff_stack_cache_store_active;
        ff_stack_cache_read_hook = ff_stack_cache_read_active;
    } else {
        ff_stack_cache_store_hook = ff_stack_cache_store_disabled;
        ff_stack_cache_read_hook = ff_stack_cache_read_disabled;
    }
}

static int ff_stack_cache_borrowed_arena = -1;
static void *ff_stack_cache_borrowed_storage;
static size_t ff_stack_cache_borrowed_bytes;

void *sdcard_borrow_ff_cache_arena(size_t min_bytes, size_t *bytes)
{
    int best = -1;
    size_t best_bytes = (size_t)-1;

    if (bytes)
        *bytes = 0;
    if (ff_stack_cache_borrowed_arena >= 0 || min_bytes == 0)
        return NULL;

    for (unsigned i = 0; i < FF_STACK_CACHE_MAX_ARENAS; ++i) {
        ff_stack_cache_arena_t *a = &ff_stack_cache_arena[i];
        size_t arena_bytes = (size_t)a->line_count * sizeof(*a->lines);
        if (a->lines && arena_bytes >= min_bytes && arena_bytes < best_bytes) {
            best = (int)i;
            best_bytes = arena_bytes;
        }
    }

    if (best < 0)
        return NULL;

    ff_stack_cache_borrowed_arena = best;
    ff_stack_cache_borrowed_storage = ff_stack_cache_arena[best].lines;
    ff_stack_cache_borrowed_bytes = best_bytes;

    /* Removing an arena rebuilds the sector-to-slot mapping and invalidates
       the surviving cache lines. The detached bytes are then private scratch. */
    sdcard_enable_ff_cache_arena((unsigned)best, NULL, 0);

    if (bytes)
        *bytes = best_bytes;
    return ff_stack_cache_borrowed_storage;
}

void sdcard_release_ff_cache_arena(void *storage)
{
    if (ff_stack_cache_borrowed_arena < 0 ||
        storage != ff_stack_cache_borrowed_storage)
        return;

    int arena = ff_stack_cache_borrowed_arena;
    void *saved_storage = ff_stack_cache_borrowed_storage;
    size_t saved_bytes = ff_stack_cache_borrowed_bytes;

    ff_stack_cache_borrowed_arena = -1;
    ff_stack_cache_borrowed_storage = NULL;
    ff_stack_cache_borrowed_bytes = 0;

    /* Reattach empty: enable_ff_cache_arena() invalidates the rebuilt mapping,
       so scratch contents cannot be mistaken for cached disk sectors. */
    sdcard_enable_ff_cache_arena((unsigned)arena, saved_storage, saved_bytes);
}

void sdcard_enable_ff_stack_cache(void *storage, size_t bytes)
{
    sdcard_enable_ff_cache_arena(1u, storage, bytes);
}

void sdcard_enable_ff_dos_cache(void *storage, size_t bytes)
{
    sdcard_enable_ff_cache_arena(2u, storage, bytes);
}

void sdcard_enable_ff_qspi_cache(void *minimum, void *ceiling)
{
    uintptr_t lo = ((uintptr_t)minimum + 7u) & ~(uintptr_t)7u;     /* (whole lines of the XIP cache) */
    uintptr_t hi = (uintptr_t)ceiling & ~(uintptr_t)7u;

    ff_qspi_cache_enabled = false;
    ff_qspi_cache_active_lines = 0;
    ff_qspi_cache_max_lines = 0;
    if (!minimum || !ceiling || hi <= lo + sizeof(ff_qspi_cache_line_t))
        return;

    ff_qspi_cache_minimum = lo;
    ff_qspi_cache_ceiling = hi;
    for (uint32_t i = 0; i < SDCARD_FF_QSPI_OWNER_COUNT; ++i) {
        if (ff_qspi_cache_owner_floor[i] < lo)
            ff_qspi_cache_owner_floor[i] = lo;
        else if (ff_qspi_cache_owner_floor[i] > hi)
            ff_qspi_cache_owner_floor[i] = hi;
    }
    ff_qspi_cache_max_lines =
        (uint32_t)((hi - lo) / sizeof(ff_qspi_cache_line_t));
    ff_qspi_cache_epoch = 1u;
    ff_qspi_cache_enabled = ff_qspi_cache_max_lines != 0;
    ff_qspi_cache_resize();
    if (ff_qspi_cache_enabled) {
        ff_stack_cache_store_hook = ff_stack_cache_store_active;
        ff_stack_cache_read_hook = ff_stack_cache_read_active;
    }
}

void sdcard_ff_qspi_cache_set_floor(sdcard_ff_qspi_owner_t owner, void *floor)
{
    uintptr_t p;
    if ((unsigned)owner >= SDCARD_FF_QSPI_OWNER_COUNT)
        return;
    p = (uintptr_t)floor;
    ff_qspi_cache_owner_floor[owner] = p;
    ff_qspi_cache_resize();
}

#ifdef SDCARD_PIO
pio_spi_inst_t pio_spi = {
		.pio = pio1,
		.sm = NUM_PIO_STATE_MACHINES
};
#endif

static inline uint32_t _millis(void)
{
	return to_ms_since_boot(get_absolute_time());
}

/*-----------------------------------------------------------------------*/
/* SPI controls (Platform dependent)                                     */
/*-----------------------------------------------------------------------*/

static inline void cs_select(uint cs_pin) {
    asm volatile("nop \n nop \n nop"); // FIXME
    gpio_put(cs_pin, 0);
    asm volatile("nop \n nop \n nop"); // FIXME
}

static inline void cs_deselect(uint cs_pin) {
    asm volatile("nop \n nop \n nop"); // FIXME
    gpio_put(cs_pin, 1);
    asm volatile("nop \n nop \n nop"); // FIXME
}

static void FCLK_SLOW(void)
{
#ifndef SDCARD_PIO
    spi_set_baudrate(SDCARD_SPI_BUS, CLK_SLOW);
#endif
}

static void FCLK_FAST(void)
{
#ifndef SDCARD_PIO
    spi_set_baudrate(SDCARD_SPI_BUS, CLK_FAST);
#endif
}

static void CS_HIGH(void)
{
    cs_deselect(SDCARD_PIN_SPI0_CS);
}

static void CS_LOW(void)
{
    cs_select(SDCARD_PIN_SPI0_CS);
}

/* Initialize MMC interface */
static
void init_spi(void)
{
#ifdef SDCARD_PIO
	/* A mount retry reuses the SPI bus, including its pin mux and PIO SM. */
	if (pio_spi.sm < NUM_PIO_STATE_MACHINES) return;
#endif

	/* GPIO pin configuration */
	/* pull up of MISO is MUST (10Kohm external pull up is recommended) */
	/* Set drive strength and slew rate if needed to meet wire condition */
	gpio_init(SDCARD_PIN_SPI0_SCK);
	//gpio_pull_up(SDCARD_PIN_SPI0_SCK);
	//gpio_set_drive_strength(SDCARD_PIN_SPI0_SCK, PADS_BANK0_GPIO0_DRIVE_VALUE_4MA); // 2mA, 4mA (default), 8mA, 12mA
	//gpio_set_slew_rate(SDCARD_PIN_SPI0_SCK, 0); // 0: SLOW (default), 1: FAST

	gpio_init(SDCARD_PIN_SPI0_MISO);
	gpio_pull_up(SDCARD_PIN_SPI0_MISO);
	//gpio_set_schmitt(SDCARD_PIN_SPI0_MISO, 1); // 0: Off, 1: On (default)

	gpio_init(SDCARD_PIN_SPI0_MOSI);
	gpio_pull_up(SDCARD_PIN_SPI0_MOSI);
	//gpio_set_drive_strength(SDCARD_PIN_SPI0_MOSI, PADS_BANK0_GPIO0_DRIVE_VALUE_4MA); // 2mA, 4mA (default), 8mA, 12mA
	//gpio_set_slew_rate(SDCARD_PIN_SPI0_MOSI, 0); // 0: SLOW (default), 1: FAST

	gpio_init(SDCARD_PIN_SPI0_CS);
	//gpio_pull_up(SDCARD_PIN_SPI0_CS);
	//gpio_set_drive_strength(SDCARD_PIN_SPI0_CS, PADS_BANK0_GPIO0_DRIVE_VALUE_4MA); // 2mA, 4mA (default), 8mA, 12mA
	//gpio_set_slew_rate(SDCARD_PIN_SPI0_CS, 0); // 0: SLOW (default), 1: FAST
	gpio_set_dir(SDCARD_PIN_SPI0_CS, GPIO_OUT);

	/* chip _select invalid*/
	CS_HIGH();

#ifndef SDCARD_PIO
	gpio_set_function(SDCARD_PIN_SPI0_SCK, GPIO_FUNC_SPI);
	gpio_set_function(SDCARD_PIN_SPI0_MISO, GPIO_FUNC_SPI);
	gpio_set_function(SDCARD_PIN_SPI0_MOSI, GPIO_FUNC_SPI);

	spi_init(SDCARD_SPI_BUS, CLK_SLOW);

	/* SPI0 parameter config */
	spi_set_format(SDCARD_SPI_BUS,
		8, /* data_bits */
		SPI_CPOL_0, /* cpol */
		SPI_CPHA_0, /* cpha */
		SPI_MSB_FIRST /* order */
	);
#else
    gpio_set_dir(SDCARD_PIN_SPI0_SCK, GPIO_OUT);
    gpio_set_dir(SDCARD_PIN_SPI0_MISO, GPIO_OUT);
    gpio_set_dir(SDCARD_PIN_SPI0_MOSI, GPIO_OUT);

	float clkdiv = 4.0f;
	int cpol = 0;
	int cpha = 0;
	uint cpha0_prog_offs = pio_add_program(pio_spi.pio, &spi_cpha0_program);
	pio_spi.sm = pio_claim_unused_sm(pio_spi.pio, true);
	pio_spi_init(pio_spi.pio, pio_spi.sm,
				cpha0_prog_offs,
				8,       // 8 bits per SPI frame
				clkdiv,
				cpha,
				cpol,
				SDCARD_PIN_SPI0_SCK,
				SDCARD_PIN_SPI0_MOSI,
				SDCARD_PIN_SPI0_MISO
	);
#endif
}

#ifdef SDCARD_PIO
/* CRC16-CCITT, of a data block */
static inline
uint16_t crc16_add (
	uint16_t crc,
	BYTE dat
)
{
	uint32_t x = (uint32_t)(crc >> 8) ^ dat;
	x ^= x >> 4;
	return (uint16_t)((uint32_t)crc << 8 ^ x << 12 ^ x << 5 ^ x);
}
#endif

/* CRC7 of a command packet, and its stop bit */
static
BYTE crc7 (
	const BYTE *buff,
	UINT n
)
{
	BYTE crc = 0;
	while (n--) {
		crc ^= *buff++;
		for (UINT k = 0; k < 8; k++)
			crc = (BYTE)(crc & 0x80 ? crc << 1 ^ 0x12 : crc << 1);
	}
	return crc | 1;
}

/* Exchange a byte */
static
BYTE xchg_spi (
	BYTE dat	/* Data to send */
)
{
	uint8_t *buff = (uint8_t *) &dat;
#ifndef SDCARD_PIO
	spi_write_read_blocking(SDCARD_SPI_BUS, buff, buff, 1);
#else
	pio_spi_write8_read8_blocking(&pio_spi, buff, buff, 1);
#endif
	return (BYTE) *buff;
}


#ifdef SDCARD_PIO
/* Send or receive many bytes. (If the answers are not taken, the PIO waits.) */
static
uint16_t pio_block (	/* CRC16 of them */
	const BYTE *out,	/* NULL: receive */
	BYTE *in,			/* NULL: they are not wanted */
	UINT n
)
{
	const PIO pio = pio_spi.pio;
	const uint sm = pio_spi.sm;
	io_rw_8 *const tx = (io_rw_8 *)&pio->txf[sm], *const rx = (io_rw_8 *)&pio->rxf[sm];
	uint16_t crc = 0;
	UINT ask = n;
	while (n) {
		if (ask && !pio_sm_is_tx_fifo_full(pio, sm)) {
			const BYTE d = out ? *out++ : 0xFF;
			*tx = d;
			if (out) crc = crc16_add(crc, d);
			ask--;
		}
		if (!pio_sm_is_rx_fifo_empty(pio, sm)) {
			const BYTE d = *rx;
			if (!out) crc = crc16_add(crc, d);
			if (in) *in++ = d;
			n--;
		}
	}
	return crc;
}
#endif

/* Receive multiple byte */
static
uint16_t rcvr_spi_multi (	/* CRC16, if there is one */
	BYTE *buff,		/* Pointer to data buffer */
	UINT btr		/* Number of bytes to receive (even number) */
)
{
#ifndef SDCARD_PIO
	spi_read_blocking(SDCARD_SPI_BUS, 0xff, buff, btr);
	return 0;
#else
	return pio_block(NULL, buff, btr);
#endif
}


/* The next sector of a read that goes on. Its token mostly comes at once; a
 * card that takes longer is asked again when the sector is wanted. */
#define AHEAD_BYTES (sizeof(ahead.data))
static
void ahead_begin (void)
{
	if (!ahead.claimed) {		/* the last ones: a program may count on the first */
		ahead.claimed = true;
		ahead.rx = ahead.tx = -1;
		for (int ch = NUM_DMA_CHANNELS - 1; ch >= 0 && ahead.tx < 0; ch--) {
			if (dma_channel_is_claimed(ch)) continue;
			if (ahead.rx < 0) ahead.rx = (int8_t)ch; else ahead.tx = (int8_t)ch;
		}
		if (ahead.tx >= 0) {
			dma_channel_claim(ahead.rx);
			dma_channel_claim(ahead.tx);
		}
	}
	if (ahead.tx < 0) return;

	for (UINT k = 0; ahead.token == 0 && k < 48; k++) {
		const BYTE token = xchg_spi(0xFF);
		if (token != 0xFF) ahead.token = token ? token : 1;
	}
	if (ahead.token != 0xFE) return;

#ifdef SDCARD_PIO
	const PIO pio = pio_spi.pio;
	const uint sm = pio_spi.sm;
	volatile void *const to = &pio->txf[sm];
	const volatile void *const from = &pio->rxf[sm];
	const uint to_dreq = pio_get_dreq(pio, sm, true), from_dreq = pio_get_dreq(pio, sm, false);
#else
	volatile void *const to = &spi_get_hw(SDCARD_SPI_BUS)->dr;
	const volatile void *const from = to;
	const uint to_dreq = spi_get_dreq(SDCARD_SPI_BUS, true), from_dreq = spi_get_dreq(SDCARD_SPI_BUS, false);
#endif
	ahead.ones = 0xFF;
	dma_channel_config c = dma_channel_get_default_config((uint)ahead.rx);
	channel_config_set_transfer_data_size(&c, DMA_SIZE_8);
	channel_config_set_read_increment(&c, false);
	channel_config_set_write_increment(&c, true);
	channel_config_set_dreq(&c, from_dreq);
	dma_channel_configure((uint)ahead.rx, &c, ahead.data, from, AHEAD_BYTES, true);
	c = dma_channel_get_default_config((uint)ahead.tx);
	channel_config_set_transfer_data_size(&c, DMA_SIZE_8);
	channel_config_set_read_increment(&c, false);
	channel_config_set_write_increment(&c, false);
	channel_config_set_dreq(&c, to_dreq);
	dma_channel_configure((uint)ahead.tx, &c, to, &ahead.ones, AHEAD_BYTES, true);
}

/* It is there. (The bus needs no answer of the card for that. False: somebody
 * else has taken the PIO or the DMA.) */
static
bool ahead_wait (void)
{
	const uint32_t t0 = time_us_32();
	while (dma_channel_is_busy((uint)ahead.rx)) {
		if (time_us_32() - t0 < 20000u) continue;
		dma_channel_abort((uint)ahead.tx);
		dma_channel_abort((uint)ahead.rx);
		return false;
	}
	return true;
}

/* Nobody wants it, and the bus is needed */
static
void ahead_end (void)
{
	if (ahead.token == 0xFE) ahead_wait();
	ahead.token = 0;
}

static
int ahead_take (		/* 1:OK, 0:Error */
	BYTE *buff
)
{
	const BYTE token = ahead.token;
	if (token != 0xFE) {
		ahead.token = 0;
		bus_error |= (token & 0xF0) != 0;
		return 0;
	}
	bool right;
#ifdef SDCARD_PIO
	if (crc_on) {
		uint16_t crc = 0;	/* of the bytes and their CRC: 0 */
		UINT n = 0;
		for (UINT end = 64; end < AHEAD_BYTES; end += 64) {	/* what is there already, meanwhile */
			const uint32_t t0 = time_us_32();
			while (dma_channel_is_busy((uint)ahead.rx) && time_us_32() - t0 < 2000u
				&& (dma_channel_hw_addr((uint)ahead.rx)->transfer_count & 0xFFFu) + end + 4u > AHEAD_BYTES) tight_loop_contents();
			if (dma_channel_is_busy((uint)ahead.rx) && time_us_32() - t0 >= 2000u) break;
			while (n < end) crc = crc16_add(crc, ahead.data[n++]);
		}
		right = ahead_wait();
		for (; n < AHEAD_BYTES; n++) crc = crc16_add(crc, ahead.data[n]);
		right = right && !crc;
	} else
#endif
	right = ahead_wait();
	ahead.token = 0;
	if (!right) {
		bus_error = true;
		return 0;
	}
	if (buff) dos_api_memcpy(buff, ahead.data, 512);
	return 1;
}

/*-----------------------------------------------------------------------*/
/* Wait for card ready                                                   */
/*-----------------------------------------------------------------------*/

static
int wait_ready (	/* 1:Ready, 0:Timeout */
	UINT wt			/* Timeout [ms] */
)
{
	BYTE d;

	uint32_t t = _millis();
	do {
		d = xchg_spi(0xFF);
		/* This loop takes a time. Insert rot_rdq() here for multitask envilonment. */
	} while (d != 0xFF && _millis() < t + wt);	/* Wait for card goes ready or timeout */

	return (d == 0xFF) ? 1 : 0;
}



/*-----------------------------------------------------------------------*/
/* Deselect card and release SPI                                         */
/*-----------------------------------------------------------------------*/

static
void deselect (void)
{
	CS_HIGH();		/* Set CS# high */
	xchg_spi(0xFF);	/* Dummy clock (force DO hi-z for multiple slave SPI) */
}



/*-----------------------------------------------------------------------*/
/* Select card and wait for ready                                        */
/*-----------------------------------------------------------------------*/

static
int _select (void)	/* 1:OK, 0:Timeout */
{
	CS_LOW();		/* Set CS# low */
	xchg_spi(0xFF);	/* Dummy clock (force DO enabled) */
	if (wait_ready(500)) return 1;	/* Wait for card ready */

	deselect();
	return 0;	/* Timeout */
}



/*-----------------------------------------------------------------------*/
/* Receive a data packet from the MMC                                    */
/*-----------------------------------------------------------------------*/

static
int rcvr_datablock (	/* 1:OK, 0:Error */
	BYTE *buff,			/* Data buffer, NULL: only see if it is right */
	UINT btr			/* Data block length (byte) */
)
{
	BYTE token;

	if (ahead.token) return ahead_take(buff);	/* (a sector: only while a read goes on) */

	const uint32_t timeout = 200;
	uint32_t t = _millis();
	do {							/* Wait for DataStart token in timeout of 200ms */
		token = xchg_spi(0xFF);
		/* This loop will take a time. Insert rot_rdq() here for multitask envilonment. */
	} while (token == 0xFF && _millis() < t + timeout);
	if (token != 0xFE) {			/* Function fails if invalid DataStart token or timeout */
		bus_error |= (token & 0xF0) != 0;	/* (else the card says why it does not) */
		return 0;
	}

	const uint16_t crc = rcvr_spi_multi(buff, btr);		/* Store trailing data to the buffer */
	const BYTE crc_hi = xchg_spi(0xFF);
	const BYTE crc_lo = xchg_spi(0xFF);
	if (crc_on && crc != (uint16_t)(crc_hi << 8 | crc_lo)) {
		bus_error = true;
		return 0;
	}

	return 1;						/* Function succeeded */
}


/*-----------------------------------------------------------------------*/
/* Send a command packet to the MMC                                      */
/*-----------------------------------------------------------------------*/

static
BYTE send_cmd (		/* Return value: R1 resp (bit7==1:Failed to send) */
	BYTE cmd,		/* Command index */
	DWORD arg		/* Argument */
)
{
	BYTE n, res;


	if (cmd & 0x80) {	/* Send a CMD55 prior to ACMD<n> */
		cmd &= 0x7F;
		res = send_cmd(CMD55, 0);
		if (res > 1) return res;
	}

	/* Select the card and wait for ready except to stop multiple block read */
	if (cmd != CMD12) {
		deselect();
		if (!_select()) return 0xFF;
	}

	/* Send command packet: start + command index, argument, CRC + stop */
	BYTE packet[6] = { 0x40 | cmd, (BYTE)(arg >> 24), (BYTE)(arg >> 16), (BYTE)(arg >> 8), (BYTE)arg };
	packet[5] = crc7(packet, 5);
	for (n = 0; n < sizeof(packet); n++) xchg_spi(packet[n]);

	/* Receive command resp */
	if (cmd == CMD12) xchg_spi(0xFF);	/* Diacard following one byte when CMD12 */
	n = 10;								/* Wait for response (10 bytes max) */
	do {
		res = xchg_spi(0xFF);
	} while ((res & 0x80) && --n);
	bus_error |= (res & 0x8C) != 0;		/* no response, or the card got another CRC or is in a transfer */

	return res;							/* Return received response */
}

/*-----------------------------------------------------------------------*/
/* The speed of the bus                                                  */
/*-----------------------------------------------------------------------*/

#ifdef SDCARD_PIO
/* The program has 4 cycles for a bit, 2 for each half of it: these stay alike
 * with a divider of n / 2. */
static
void set_speed (void)
{
	const uint32_t most = 2u * speeds[speed] * MHZ;

	bus_errors = 0;
	sys_hz = clock_get_hz(clk_sys);
	half_bit = HALF_PLAIN;
	if (speed != SPEED_PLAIN) {
		half_bit = (uint8_t)((sys_hz + most - 1u) / most);
		if (half_bit < 2) half_bit = 2;
	}
	pio_sm_set_clkdiv(pio_spi.pio, pio_spi.sm, half_bit * 0.5f);
	if (speed == SPEED_PLAIN && high_speed) {	/* and the card as it was, too: its data comes at another edge */
		high_speed = false;
		deselect();
		if (send_cmd(CMD6, 0x80FFFFF0) == 0) rcvr_datablock(NULL, 64);
		deselect();
		bus_error = false;
	}
}
#endif

/* Before anything goes over the bus after a pause: clk_sys can be another. */
static
void keep_speed (void)
{
#ifdef SDCARD_PIO
	if (speed != SPEED_PLAIN && clock_get_hz(clk_sys) != sys_hz) {
		if (ahead.token == 0xFE) ahead_wait();
		set_speed();
	}
#endif
}

/* Ends a read that goes on, see disk_read_impl() */
static
void stop_read (void)
{
	if (!sdcard_reading) return;
	sdcard_reading = false;
	ahead_end();
	keep_speed();
	send_cmd(CMD12, 0);				/* STOP_TRANSMISSION */
	deselect();
}

/* After an error the card may wait for a block, or send one. */
static
void end_transfer (void)
{
	sdcard_reading = false;
	ahead_end();
	deselect();
	if (_select()) send_cmd(CMD12, 0);
	deselect();
	bus_error = false;
}

/* Something went wrong. If it was the bus, and this speed has seen too much of
 * that, take the next one. */
static
bool slower (void)		/* true: it did */
{
	if (!bus_error || !crc_on) return false;
	end_transfer();
#ifdef SDCARD_PIO
	if (speed != SPEED_PLAIN && ++bus_errors >= ERRORS_MAX) {
		speed++;
		set_speed();
		return true;
	}
#endif
	return false;
}

#ifdef SDCARD_PIO
static
uint16_t bus_mhz (void)
{
	return (uint16_t)((clock_get_hz(clk_sys) / (2u * half_bit) + MHZ / 2) / MHZ);
}

/* One after the other from sector 8192 on, where most cards have their first partition */
static
uint16_t time_sectors (	/* [us] for one, 0: error */
	DWORD sectors
)
{
	uint32_t t = 0;
	UINT n = 0;
	if (send_cmd(CMD18, 8192u % sectors * (CardType & CT_BLOCK ? 1u : 512u)) == 0) {
		sdcard_reading = true;
		while (n <= 32 && rcvr_datablock(NULL, 512))
			if (!n++) t = time_us_32();
		t = time_us_32() - t;
	}
	stop_read();
	deselect();
	return n > 32 ? (uint16_t)((t + 16u) / 32u) : 0;
}

/* Commands to all addresses, and what is there */
static
bool reads_well (
	DWORD sectors
)
{
	const DWORD unit = CardType & CT_BLOCK ? 1 : 512;
	for (UINT k = 0; k < 64; k++)
		if (send_cmd(CMD17, (k < 32 ? (DWORD)1 << k : k * 0x9E3779B1u) % sectors * unit) != 0
			|| !rcvr_datablock(NULL, 512)) return false;
	return time_sectors(sectors) != 0;
}

/* The card is ready, at the plain speed. */
static
bool find_speed (void)		/* false: it has to start again, and stay as it is then */
{
	BYTE status[64];
	DWORD sectors;

	if (disk_ioctl(0, GET_SECTOR_COUNT, &sectors) != RES_OK || !sectors) return true;
	if (plain_only) {
		plain_only = false;
		return true;
	}
	crc_on = send_cmd(CMD59, 1) == 0;
	speed = SPEED_PLAIN;
	if (crc_on && (CardType & CT_SDC) && send_cmd(CMD6, 0x80FFFFF1) == 0) {
		high_speed = true;		/* or it may be */
		if (rcvr_datablock(status, sizeof(status))
			&& (status[13] & 2) && (status[16] & 15) == 1)	/* function 1 of group 1: supported, and taken */
			speed = 0;
	}
	deselect();

	for (; crc_on; speed++) {
		set_speed();
		if (reads_well(sectors)) break;
		end_transfer();
		if (speed == SPEED_PLAIN) {		/* its CRCs are not what they should be, or it hangs */
			plain_only = true;
			return false;
		}
	}
	deselect();
	return true;
}
#endif

/*--------------------------------------------------------------------------

   Public Functions

---------------------------------------------------------------------------*/


/*-----------------------------------------------------------------------*/
/* Initialize disk drive                                                 */
/*-----------------------------------------------------------------------*/

DSTATUS disk_initialize (
	BYTE drv		/* Physical drive number (0) */
)
{
	BYTE n, cmd, ty, ocr[4];
	const uint32_t timeout = 1000; /* Initialization timeout = 1 sec */
	uint32_t t;


	if (drv) return STA_NOINIT;			/* Supports only drive 0 */
	ff_stack_cache_invalidate_all();		/* Media/re-init invalidates cached sectors */
	sdcard_reading = false;
	ahead_end();
	next_sector = (LBA_t)-1;
	init_spi();							/* Initialize SPI */
	crc_on = false;						/* CMD0 */
#ifdef SDCARD_PIO
	high_speed = false;
	speed = SPEED_PLAIN;
	set_speed();
#endif
    sleep_ms(10);

	if (Stat & STA_NODISK) return Stat;	/* Is card existing in the soket? */

	FCLK_SLOW();
	CS_LOW();
	for (n = 10; n; n--) xchg_spi(0xFF);	/* Send 80 dummy clocks */
	/* If the device was reset and the card was not, that can still be sending
	 * the sectors of a read, and any answer could be a byte of them. There is
	 * a token in so many bytes, whatever the data. */
	for (UINT k = 0; k < 600; k++) {
		if (xchg_spi(0xFF) == 0xFF) continue;
		send_cmd(CMD12, 0);
		for (UINT m = 0; m < 1024; m++) xchg_spi(0xFF);
		break;
	}

	ty = 0;
	if (send_cmd(CMD0, 0) == 1) {			/* Put the card SPI/Idle state */
		t = _millis();
		if (send_cmd(CMD8, 0x1AA) == 1) {	/* SDv2? */
			for (n = 0; n < 4; n++) ocr[n] = xchg_spi(0xFF);	/* Get 32 bit return value of R7 resp */
			if (ocr[2] == 0x01 && ocr[3] == 0xAA) {				/* Is the card supports vcc of 2.7-3.6V? */
				while (_millis() < t + timeout && send_cmd(ACMD41, 1UL << 30)) ;	/* Wait for end of initialization with ACMD41(HCS) */
				if (_millis() < t + timeout && send_cmd(CMD58, 0) == 0) {		/* Check CCS bit in the OCR */
					for (n = 0; n < 4; n++) ocr[n] = xchg_spi(0xFF);
					ty = (ocr[0] & 0x40) ? CT_SD2 | CT_BLOCK : CT_SD2;	/* Card id SDv2 */
				}
			}
		} else {	/* Not SDv2 card */
			if (send_cmd(ACMD41, 0) <= 1) 	{	/* SDv1 or MMC? */
				ty = CT_SD1; cmd = ACMD41;	/* SDv1 (ACMD41(0)) */
			} else {
				ty = CT_MMC; cmd = CMD1;	/* MMCv3 (CMD1(0)) */
			}
			while (_millis() < t + timeout && send_cmd(cmd, 0)) ;		/* Wait for end of initialization */
			if (_millis() >= t + timeout || send_cmd(CMD16, 512) != 0)	/* Set block length: 512 */
				ty = 0;
		}
	}
	CardType = ty;	/* Card type */
	deselect();

	if (ty) {			/* OK */
		FCLK_FAST();			/* Set fast clock */
		Stat &= ~STA_NOINIT;	/* Clear STA_NOINIT flag */
#ifdef SDCARD_PIO
		if (!find_speed()) return disk_initialize(drv);
#endif
	} else {			/* Failed */
		Stat = STA_NOINIT;
	}

	return Stat;
}



/*-----------------------------------------------------------------------*/
/* Get disk status                                                       */
/*-----------------------------------------------------------------------*/

DSTATUS disk_status (
	BYTE drv		/* Physical drive number (0) */
)
{
	if (drv) return STA_NOINIT;		/* Supports only drive 0 */

	return Stat;	/* Return disk status */
}



/*-----------------------------------------------------------------------*/
/* Read sector(s)                                                        */
/*-----------------------------------------------------------------------*/

/* A read of several sectors, or of the one behind the last read, is not
 * stopped at its end: the card waits with the next sector, and the next read
 * mostly asks for that. DOS, FatFs and INT 13h ask for a file in many small
 * pieces, and each command costs a card more time than a sector takes on the
 * bus. Every other command stops the read first (stop_read()), and
 * sdcard_idle() after a pause. */
#define READING_MS 50u

void sdcard_idle (void)
{
	if (sdcard_reading && _millis() - last_read >= READING_MS) stop_read();
}

/* Sectors of the read that goes on: how many came */
static
UINT rcvr_sectors (
	BYTE *buff,
	UINT count
)
{
	UINT n = 0;
	while (n < count && rcvr_datablock(buff + n * 512u, 512)) n++;
	return n;
}

static __attribute__((noinline)) DRESULT disk_read_impl (
	BYTE drv,		/* Physical drive number (0) */
	BYTE *buff,		/* Pointer to the data buffer to store read data */
	LBA_t sector,	/* Start sector number (LBA) */
	UINT count		/* Number of sectors to read (1..128) */
)
{
	if (drv || !count) return RES_PARERR;		/* Check parameter */
	if (Stat & STA_NOINIT) return RES_NOTRDY;	/* Check if drive is ready */

	const bool follows = sector == next_sector, goes_on = sdcard_to_come != 0;
	/* Behind the last sector of a request the DMA goes on if this request goes
	 * on where another one ended: the next one probably does, too. */
	static bool part, in_a_row;
	if (!part) in_a_row = follows;
	part = goes_on;
	const DWORD unit = CardType & CT_BLOCK ? 1 : 512;	/* LBA ot BA conversion (byte addressing cards) */
	UINT n;

	bus_error = false;
	keep_speed();
	next_sector = sector + count;
	last_read = _millis();
	if (sdcard_reading && follows) {
		n = rcvr_sectors(buff, count);
		if (n == count) {
			if (goes_on || in_a_row) ahead_begin();
			return RES_OK;
		}
		buff += n * 512u; sector += n; count -= n;
		stop_read();
		slower();
	} else {
		stop_read();
		if (follows || count > 1 || goes_on) {
			CARD_COMMAND();
			if (send_cmd(CMD18, sector * unit) == 0) {	/* READ_MULTIPLE_BLOCK */
				sdcard_reading = true;
				n = rcvr_sectors(buff, count);
				if (n == count) {
					if (goes_on || in_a_row) ahead_begin();
					return RES_OK;
				}
				buff += n * 512u; sector += n; count -= n;
				stop_read();
			}
			slower();
		}
	}

	/* One, or what is left after an error: each with a command of its own */
	for (; count; count--, sector++, buff += 512) {
		int tries = 5;	/* retry on CRC/token failure */
		do {
			CARD_COMMAND();
			if (send_cmd(CMD17, sector * unit) == 0	/* READ_SINGLE_BLOCK */
				&& rcvr_datablock(buff, 512)) break;
			if (slower()) tries = 6;
		} while (--tries);
		if (!tries) break;
	}
	deselect();
	if (count) next_sector = (LBA_t)-1;

	return count ? RES_ERROR : RES_OK;	/* Return result */
}



void sdcard_measure (void)
{
#ifdef SDCARD_PIO
	DWORD sectors;
	if (Stat & STA_NOINIT || disk_ioctl(0, GET_SECTOR_COUNT, &sectors) != RES_OK || !sectors) return;
	sdcard_speed.us = time_sectors(sectors);
	sdcard_speed.mhz = bus_mhz();
#endif
}

#if !FF_FS_READONLY && !FF_FS_NORTC
/* get the current time */
DWORD get_fattime (void)
{
	return 0;
}
#endif

#if FF_FS_READONLY == 0
/* Transmit multiple byte */
static
uint16_t xmit_spi_multi (	/* CRC16, or a dummy */
	const BYTE *buff,		/* Pointer to data buffer */
	UINT btx		/* Number of bytes to transmit (even number) */
)
{
#ifndef SDCARD_PIO
	spi_write_blocking(SDCARD_SPI_BUS, buff, btx);
	return 0xFFFF;
#else
	return pio_block(buff, NULL, btx);
#endif
}

/*-----------------------------------------------------------------------*/
/* Transmit a data packet to the MMC                                     */
/*-----------------------------------------------------------------------*/

static
int xmit_datablock (	/* 1:OK, 0:Error */
	const BYTE *buff, /* 512 byte data block to be transmitted */
	BYTE token /* Data/Stop token */
)
{
	BYTE resp;
	if (!wait_ready(500)) {
		bus_error = true;
		return 0;
	}
	xchg_spi(token); /* Xmit data token */
	if (token != 0xFD) { /* Is data token */
		const uint16_t crc = xmit_spi_multi(buff, 512); /* Xmit the data block to the MMC */
		xchg_spi((BYTE)(crc >> 8));
		xchg_spi((BYTE)crc);
		resp = xchg_spi(0xFF); /* Reveive data response */
		if ((resp & 0x1F) != 0x05) { /* If not accepted, return with error */
			bus_error |= (resp & 0x1F) != 0x0D;	/* (0x0D: a write error of the card) */
			return 0;
		}
	}
	return 1;
}

/*-----------------------------------------------------------------------*/
/* Write sector(s)                                                       */
/*-----------------------------------------------------------------------*/

static __attribute__((noinline)) DRESULT disk_write_impl (
	BYTE drv,			/* Physical drive number (0) */
	const BYTE *buff,	/* Ponter to the data to write */
	LBA_t sector,		/* Start sector number (LBA) */
	UINT count			/* Number of sectors to write (1..128) */
)
{
	if (drv || !count) return RES_PARERR;		/* Check parameter */
	if (Stat & STA_NOINIT) return RES_NOTRDY;	/* Check drive status */
	if (Stat & STA_PROTECT) return RES_WRPRT;	/* Check write protect */
	stop_read();
	keep_speed();
	bus_error = false;

	const DWORD unit = CardType & CT_BLOCK ? 1 : 512;	/* LBA ot BA conversion (byte addressing cards) */
	UINT tries = crc_on ? 5 : 1;	/* without a CRC an error is not one of the bus */

	if (!_select()) return RES_NOTRDY;

	do {
		UINT n = 0;		/* sectors that the card took */
		if (count == 1) {	/* Single sector write */
			if (send_cmd(CMD24, sector * unit) == 0	/* WRITE_BLOCK */
				&& xmit_datablock(buff, 0xFE)) n = 1;
		} else {			/* Multiple sector write */
			if (CardType & CT_SDC) send_cmd(ACMD23, count);	/* Predefine number of sectors */
			if (send_cmd(CMD25, sector * unit) == 0) {	/* WRITE_MULTIPLE_BLOCK */
				while (n < count && xmit_datablock(buff + n * 512u, 0xFC)) n++;
				if (n < count)
					send_cmd(CMD12, 0);			/* a block that was not taken: not the token */
				else if (!xmit_datablock(0, 0xFD))	/* STOP_TRAN token */
					n--;
			}
		}
		buff += n * 512u; sector += n; count -= n;
		if (count && slower()) tries = crc_on ? 6 : 1;
	} while (count && --tries);
	deselect();

	return count ? RES_ERROR : RES_OK;	/* Return result */
}
#endif


/*-----------------------------------------------------------------------*/
/* Miscellaneous drive controls other than data read/write               */
/*-----------------------------------------------------------------------*/

DRESULT disk_ioctl (
	BYTE drv,		/* Physical drive number (0) */
	BYTE cmd,		/* Control command code */
	void *buff		/* Pointer to the conrtol data */
)
{
	DRESULT res;
	BYTE n, csd[16];
	DWORD *dp, st, ed, csize;


	if (drv) return RES_PARERR;					/* Check parameter */
	if (Stat & STA_NOINIT) return RES_NOTRDY;	/* Check if drive is ready */

	UINT tries = crc_on ? 5 : 1;
again:
	stop_read();
	keep_speed();
	bus_error = false;
	res = RES_ERROR;

	switch (cmd) {
	case CTRL_SYNC :		/* Wait for end of internal write process of the drive */
		if (_select()) res = RES_OK;
		break;

	case GET_SECTOR_COUNT :	/* Get drive capacity in unit of sector (DWORD) */
		if ((send_cmd(CMD9, 0) == 0) && rcvr_datablock(csd, 16)) {
			if ((csd[0] >> 6) == 1) {	/* SDC ver 2.00 */
				csize = csd[9] + ((WORD)csd[8] << 8) + ((DWORD)(csd[7] & 63) << 16) + 1;
				*(DWORD*)buff = csize << 10;
			} else {					/* SDC ver 1.XX or MMC ver 3 */
				n = (csd[5] & 15) + ((csd[10] & 128) >> 7) + ((csd[9] & 3) << 1) + 2;
				csize = (csd[8] >> 6) + ((WORD)csd[7] << 2) + ((WORD)(csd[6] & 3) << 10) + 1;
				*(DWORD*)buff = csize << (n - 9);
			}
			res = RES_OK;
		}
		break;

	case GET_BLOCK_SIZE :	/* Get erase block size in unit of sector (DWORD) */
		if (CardType & CT_SD2) {	/* SDC ver 2.00 */
			if (send_cmd(ACMD13, 0) == 0) {	/* Read SD status */
				xchg_spi(0xFF);
				if (rcvr_datablock(csd, 16)) {				/* Read partial block */
					for (n = 64 - 16; n; n--) xchg_spi(0xFF);	/* Purge trailing data */
					*(DWORD*)buff = 16UL << (csd[10] >> 4);
					res = RES_OK;
				}
			}
		} else {					/* SDC ver 1.XX or MMC */
			if ((send_cmd(CMD9, 0) == 0) && rcvr_datablock(csd, 16)) {	/* Read CSD */
				if (CardType & CT_SD1) {	/* SDC ver 1.XX */
					*(DWORD*)buff = (((csd[10] & 63) << 1) + ((WORD)(csd[11] & 128) >> 7) + 1) << ((csd[13] >> 6) - 1);
				} else {					/* MMC */
					*(DWORD*)buff = ((WORD)((csd[10] & 124) >> 2) + 1) * (((csd[11] & 3) << 3) + ((csd[11] & 224) >> 5) + 1);
				}
				res = RES_OK;
			}
		}
		break;

	case CTRL_TRIM :	/* Erase a block of sectors (used when _USE_ERASE == 1) */
		if (!(CardType & CT_SDC)) break;				/* Check if the card is SDC */
		if (disk_ioctl(drv, MMC_GET_CSD, csd)) break;	/* Get CSD */
		if (!(csd[0] >> 6) && !(csd[10] & 0x40)) break;	/* Check if sector erase can be applied to the card */
		dp = buff; st = dp[0]; ed = dp[1];				/* Load sector block */
		if (!(CardType & CT_BLOCK)) {
			st *= 512; ed *= 512;
		}
		if (send_cmd(CMD32, st) == 0 && send_cmd(CMD33, ed) == 0 && send_cmd(CMD38, 0) == 0 && wait_ready(30000)) {	/* Erase sector block */
			res = RES_OK;	/* FatFs does not check result of this command */
			ff_stack_cache_invalidate_range((LBA_t)dp[0], (UINT)(dp[1] - dp[0] + 1u));
		}
		break;

	default:
		res = RES_PARERR;
	}
	if (res == RES_ERROR && --tries && bus_error) {
		if (slower()) tries = 6;
		goto again;
	}

	deselect();

	return res;
}
/*
 * Timed wrappers around the two FatFS entry points.
 *
 * Every byte the emulator reads from a disk image passes through here,
 * so this is the one place that can answer "how much of core 0 goes to
 * blocking SD I/O?" without instrumenting each f_read site in ide.c,
 * fdd.c and disk.c. It measures the card transfer, not FatFS's own
 * bookkeeping on top of it, so treat the figure as a lower bound.
 */
DRESULT disk_read (BYTE drv, BYTE *buff, LBA_t sector, UINT count)
{
	if (!drv && count && !(Stat & STA_NOINIT) &&
	    ff_stack_cache_read_hook(sector, count, buff))
		return RES_OK;

	/* Served from the slave's PSRAM when the whole request is resident;
	 * roughly 30x faster than the same blocks over SPI. */
	if (dc_read((uint32_t)sector, (uint32_t)count, (uint8_t *)buff)) {
		ff_stack_cache_store_hook(sector, count, buff);
		return RES_OK;
	}

	PROF_T(t_disk);
#if FAST16_STATS
	const uint32_t t0 = time_us_32();
#endif
	DRESULT r = disk_read_impl(drv, buff, sector, count);
#if FAST16_STATS
	fast16_stats.card_us += time_us_32() - t0;
	fast16_stats.card_sectors += count;
#endif
#if SUBSYS_PROFILE
	PROF_ADD(t_disk, disk);
	g_prof.disk_ops++;
#endif
	if (r == RES_OK) {
		ff_stack_cache_store_hook(sector, count, buff);
		dc_fill((uint32_t)sector, (uint32_t)count, (const uint8_t *)buff);
	}
	return r;
}

bool disk_host_wrote;	/* see disk.h; who writes for DOS puts the old value back */

DRESULT disk_write (BYTE drv, const BYTE *buff, LBA_t sector, UINT count)
{
	disk_host_wrote = true;
	PROF_T(t_disk);
	DRESULT r = disk_write_impl(drv, buff, sector, count);
#if SUBSYS_PROFILE
	PROF_ADD(t_disk, disk);
	g_prof.disk_ops++;
#endif
	if (r == RES_OK)
		ff_stack_cache_store_hook(sector, count, buff);
	else
		/* A failed multi-sector write may have reached only part of the card. */
		ff_stack_cache_invalidate_range(sector, count);

	/* The optional slave-PSRAM cache keeps its existing invalidate-on-write
	 * contract.  The local SRAM cache above is write-through and stays hot. */
	dc_invalidate((uint32_t)sector, (uint32_t)count);
	return r;
}
