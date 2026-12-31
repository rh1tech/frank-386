/**
 * PSRAM Driver for RP2350
 *
 * Initializes QSPI PSRAM on CS1 for use as external memory.
 * PSRAM is memory-mapped at XIP_SRAM_BASE (0x11000000).
 */

#ifndef PSRAM_INIT_H
#define PSRAM_INIT_H

#include "pico/stdlib.h"
#include <stdbool.h>

// PSRAM memory map (may be defined by board_config.h)
#ifndef PSRAM_BASE_ADDR
#define PSRAM_BASE_ADDR   0x11000000
#endif
#ifndef PSRAM_SIZE_BYTES
#define PSRAM_SIZE_BYTES  (4 * 1024 * 1024)  // 4 MB
#endif

/**
 * Initialize PSRAM on the specified CS pin.
 * This function must be called from RAM (not flash) as it reconfigures XIP.
 *
 * @param cs_pin GPIO pin connected to PSRAM CS (auto-detected via get_psram_pin())
 */
void psram_init(uint cs_pin);

/**
 * Initialize PSRAM with a specific frequency.
 * This function must be called from RAM (not flash) as it reconfigures XIP.
 *
 * @param cs_pin GPIO pin connected to PSRAM CS
 * @param freq_mhz Target PSRAM frequency in MHz (e.g., 133, 166)
 */
void psram_init_with_freq(uint cs_pin, int freq_mhz);

/**
 * Test PSRAM functionality.
 * Performs a simple read/write test.
 *
 * @return true if PSRAM is working correctly
 */
bool psram_test(void);

/**
 * Recovery init: leave QPI mode, software-reset the part, read its ID, then
 * init at PSRAM_MAX_FREQ_MHZ. Boot only (a reset may drop the contents).
 */
void psram_reset_init(uint cs_pin);

/**
 * Boot only, before core 1 runs: find the fastest clocks up to these limits at
 * which flash and PSRAM read without a fault; 0: FLASH_AUTO_MHZ, PSRAM_AUTO_MHZ.
 * Flash has its clock then, PSRAM gets it from psram_use_tuned(), after
 * psram_init_with_freq().
 */
#define FLASH_AUTO_MHZ 100
#define PSRAM_AUTO_MHZ 133
void qspi_tune(int flash_mhz, int psram_mhz);
void psram_use_tuned(void);
/** What was found for PSRAM, in MHz; 0: nothing faster than it has. */
int psram_tuned_mhz(void);
/** The clock of flash (window 0) or PSRAM (1) as it is, in MHz. */
int qmi_clock_mhz(unsigned window);

/**
 * Boot only, before core 1 runs: flash reads without a command each time from
 * here on, if the chip does that. Not for one of a vendor that is not known.
 */
bool qspi_short_reads(void);
/**
 * Flash reads with these registers again after what left the chip waiting for
 * a command (the SDK's flash functions). IRQs off, core 1 held.
 */
void qspi_flash_reads(uint32_t timing, uint32_t rcmd, uint32_t rfmt);
#if FAST16_STATS
extern uint16_t qspi_flash_wrong[8];    /* by delay: words of 8704 that flash read wrong then */
#endif

/*
 * While one core changes the timing of flash or PSRAM the other must not read
 * them: in the QMI's direct mode that is a bus error, for an instruction, too.
 * The other core only waits then (at boot, for a flag), and calls qspi_yield()
 * all the time. Between qspi_hold(), which waits for that, and qspi_release()
 * it stays in RAM with its interrupts off: a few us, no more.
 */
void qspi_yield(void);
void qspi_hold(void);
void qspi_release(void);

/** MF ID and KGD read by psram_reset_init() (0x0D, 0x5D on APS6404). */
void psram_get_id(uint8_t *mfid, uint8_t *kgd);

/** Cap every later psram_init_with_freq() at mhz (0 = no cap). */
void psram_set_freq_cap(int mhz);
int psram_get_freq_cap(void);

/** What the first detection write read back (0x13579BDF when it worked). */
uint32_t psram_probe_readback(void);

/** Detect physical capacity: 1, 2, 4, 8 or 16 MiB; 0 means unusable. */
size_t psram_detect_size(void);

/** Physical capacity found by the most recent detection. */
size_t psram_detected_size(void);
void psram_set_detected_size(size_t size);

/** Physical capacity available to the emulator. */
size_t psram_usable_size(void);
void psram_reserve_top(size_t size);

/** Commit cached PSRAM writes before starting an uncached non-destructive test. */
void psram_prepare_nondestructive_test(void);

/** Test a PSRAM byte range with two patterns and restore every original word. */
bool psram_test_nondestructive(size_t offset, size_t length);

/**
 * Get pointer to PSRAM memory region.
 *
 * @return Pointer to start of PSRAM memory
 */
static inline void *psram_get_ptr(void) {
    return (void *)PSRAM_BASE_ADDR;
}

/**
 * Get PSRAM size in bytes.
 *
 * @return Size of PSRAM in bytes
 */
static inline size_t psram_get_size(void) {
    return psram_usable_size();
}

#endif // PSRAM_INIT_H
