/**
 * SD Card Driver for RP2350
 *
 * Supports SPI mode via hardware SPI or PIO.
 * Pin configuration is set via board_config.h (M1 or M2 layout).
 */

#ifndef _SDCARD_H_
#define _SDCARD_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Include board configuration for pin definitions
#ifdef RP2350_BUILD
#include "board_config.h"
#endif

/* SPI pin assignment - defaults if not set by board_config.h */

#ifndef SDCARD_SPI_BUS
#define SDCARD_SPI_BUS spi0
#endif

/* Default pin assignments for Pico Wireless (if not using M1/M2 board) */
#ifndef SDCARD_PIN_SPI0_CS
#define SDCARD_PIN_SPI0_CS     22
#endif

#ifndef SDCARD_PIN_SPI0_SCK
#define SDCARD_PIN_SPI0_SCK    18
#endif

#ifndef SDCARD_PIN_SPI0_MOSI
#define SDCARD_PIN_SPI0_MOSI   19
#endif

#ifndef SDCARD_PIN_SPI0_MISO
#define SDCARD_PIN_SPI0_MISO   16
#endif

/* A read of the card stays open for the sectors that follow (disk_read_impl()).
 * Call this now and then: it ends the read after a pause. */
extern volatile bool sdcard_reading;
void sdcard_idle(void);

/* So many sectors will be asked for behind those of the next disk_read(), by
 * calls of their own: without it, the card gets one command for the first and
 * another one, that is some 1 ms, for the rest. The caller sets it to 0 again. */
extern uint16_t sdcard_to_come;

/* The clock of the bus, and the time that the card takes for one of many sectors
 * in a row, from the last sdcard_measure(). 0: not known. */
typedef struct {
    uint16_t mhz, us;
} sdcard_speed_t;
extern sdcard_speed_t sdcard_speed;
void sdcard_measure(void);

/* Enable or resize the FatFs write-through cache in SRAM that is no longer
 * used by core0 stack/config scratch. The caller owns the region and must
 * guarantee that it is no longer live for its previous purpose. */
/* Configure one direct-addressable cache arena. Arena 0 is RAM_4_EXT on 286
 * when not reserved by video paging; 386 leaves arena 0 disabled for stack
 * headroom. Arena 1 is the reclaimable old core0 stack region, and arena 2
 * is the largest currently-free conventional-DOS MCB payload. */
void sdcard_enable_ff_cache_arena(unsigned arena, void *storage, size_t bytes);
void sdcard_enable_ff_stack_cache(void *storage, size_t bytes);
void sdcard_enable_ff_dos_cache(void *storage, size_t bytes);

/* Temporarily detach the smallest active write-through SRAM cache arena that
 * can satisfy min_bytes and return its storage as scratch RAM. No dirty data
 * is lost because this cache is write-through. The arena is reattached
 * invalid on release. Only one borrower may be active at a time. */
void *sdcard_borrow_ff_cache_arena(size_t min_bytes, size_t *bytes);
void sdcard_release_ff_cache_arena(void *storage);

/*
 * Optional second-level FatFs cache in direct-mapped QSPI PSRAM.  The data
 * arena is reclaimable: callers publish the lowest address still available
 * to the cache for each owner.  The cache itself occupies only the free tail
 * below the fixed ceiling supplied at enable time.
 */
typedef enum {
    SDCARD_FF_QSPI_OWNER_XMS = 0,
    SDCARD_FF_QSPI_OWNER_NATIVE = 1,
    SDCARD_FF_QSPI_OWNER_COUNT
} sdcard_ff_qspi_owner_t;

void sdcard_enable_ff_qspi_cache(void *minimum, void *ceiling);
void sdcard_ff_qspi_cache_set_floor(sdcard_ff_qspi_owner_t owner, void *floor);

#ifdef __cplusplus
}
#endif

#endif // _SDCARD_H_
