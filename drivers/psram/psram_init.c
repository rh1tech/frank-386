/**
 * PSRAM Driver for RP2350
 *
 * Initializes APS6404L-3SQR QSPI PSRAM (8MB) on CS1.
 * Memory is mapped at 0x11000000 (XIP_SRAM_BASE).
 */

#include "board_config.h"
#include "psram_init.h"
#include "hardware/structs/qmi.h"
#include "hardware/structs/xip_ctrl.h"
#include "hardware/xip_cache.h"
#include "hardware/clocks.h"
#include "hardware/gpio.h"
#include "hardware/sync.h"
#include "pico/stdlib.h"
#include <string.h>

// PSRAM max frequency from build config (default 133 MHz)
#ifndef PSRAM_MAX_FREQ_MHZ
#define PSRAM_MAX_FREQ_MHZ 133
#endif

/**
 * Initialize PSRAM hardware with specified frequency.
 * This function MUST run from RAM, not flash, as it reconfigures the XIP controller.
 */
/*
 * Highest PSRAM clock this part has been seen to work at. Lowered by
 * main.c when detection only succeeds at a slower clock, and applied to
 * every later re-init (clock changes, HDMI boost, config.ini) so they do
 * not push the part back to the speed that failed.
 */
static int psram_freq_cap_mhz = 0;

void psram_set_freq_cap(int mhz) { psram_freq_cap_mhz = mhz; }
int psram_get_freq_cap(void) { return psram_freq_cap_mhz; }

void __no_inline_not_in_flash_func(psram_init_with_freq)(uint cs_pin, int freq_mhz) {
#if QSPI_PSRAM_ALLOWED
    const int clock_hz = clock_get_hz(clk_sys);
    if (psram_freq_cap_mhz > 0 && freq_mhz > psram_freq_cap_mhz)
        freq_mhz = psram_freq_cap_mhz;

    // Configure GPIO for XIP CS1 function
    gpio_set_function(cs_pin, GPIO_FUNC_XIP_CS1);

    // Flash is unreadable while QMI direct mode is on: no interrupt may run
    // flash code in the meantime (the USB stdio IRQ did, and locked core 0)
    uint32_t irq = save_and_disable_interrupts();

    // Enter direct mode with slow clock for initialization
    qmi_hw->direct_csr = 10 << QMI_DIRECT_CSR_CLKDIV_LSB |
                        QMI_DIRECT_CSR_EN_BITS |
                        QMI_DIRECT_CSR_AUTO_CS1N_BITS;
    while (qmi_hw->direct_csr & QMI_DIRECT_CSR_BUSY_BITS);

    // Send QPI enable command (0x35) to PSRAM
    const uint CMD_QPI_EN = 0x35;
    qmi_hw->direct_tx = QMI_DIRECT_TX_NOPUSH_BITS | CMD_QPI_EN;
    while (qmi_hw->direct_csr & QMI_DIRECT_CSR_BUSY_BITS);

    // Calculate optimal clock divisor for target PSRAM frequency
    const int max_psram_freq = freq_mhz * 1000000;

    int divisor = (clock_hz + max_psram_freq - 1) / max_psram_freq;
    if (divisor == 1 && clock_hz > 100000000) {
        divisor = 2;  // Minimum divisor of 2 at high system clocks
    }

    // RX delay compensation for high-speed operation
    int rxdelay = divisor;
    if (clock_hz / divisor > 100000000) {
        rxdelay += 1;
    }

    // Calculate timing parameters
    const int clock_period_fs = 1000000000000000ll / clock_hz;
    const int max_select_val = (125 * 1000000) / clock_period_fs;
    const int min_deselect = (18 * 1000000 + (clock_period_fs - 1)) / clock_period_fs - (divisor + 1) / 2;

    // Configure M1 (PSRAM) timing
    qmi_hw->m[1].timing =
        1 << QMI_M1_TIMING_COOLDOWN_LSB |
        QMI_M1_TIMING_PAGEBREAK_VALUE_1024 << QMI_M1_TIMING_PAGEBREAK_LSB |
        max_select_val << QMI_M1_TIMING_MAX_SELECT_LSB |
        min_deselect << QMI_M1_TIMING_MIN_DESELECT_LSB |
        /* RXDELAY is 3 bits: keep what it held before (the low bits) and
         * stop larger values (slow fallback clocks) spilling into
         * MIN_DESELECT */
        (rxdelay & 7) << QMI_M1_TIMING_RXDELAY_LSB |
        divisor << QMI_M1_TIMING_CLKDIV_LSB;

    // Configure read format: Quad mode, 0xEB fast read command, 6 dummy cycles
    qmi_hw->m[1].rfmt =
        QMI_M0_RFMT_PREFIX_WIDTH_VALUE_Q << QMI_M0_RFMT_PREFIX_WIDTH_LSB |
        QMI_M0_RFMT_ADDR_WIDTH_VALUE_Q << QMI_M0_RFMT_ADDR_WIDTH_LSB |
        QMI_M0_RFMT_SUFFIX_WIDTH_VALUE_Q << QMI_M0_RFMT_SUFFIX_WIDTH_LSB |
        QMI_M0_RFMT_DUMMY_WIDTH_VALUE_Q << QMI_M0_RFMT_DUMMY_WIDTH_LSB |
        QMI_M0_RFMT_DATA_WIDTH_VALUE_Q << QMI_M0_RFMT_DATA_WIDTH_LSB |
        QMI_M0_RFMT_PREFIX_LEN_VALUE_8 << QMI_M0_RFMT_PREFIX_LEN_LSB |
        6 << QMI_M0_RFMT_DUMMY_LEN_LSB;

    qmi_hw->m[1].rcmd = 0xEB;  // Fast Read Quad I/O

    // Configure write format: Quad mode, 0x38 write command
    qmi_hw->m[1].wfmt =
        QMI_M0_WFMT_PREFIX_WIDTH_VALUE_Q << QMI_M0_WFMT_PREFIX_WIDTH_LSB |
        QMI_M0_WFMT_ADDR_WIDTH_VALUE_Q << QMI_M0_WFMT_ADDR_WIDTH_LSB |
        QMI_M0_WFMT_SUFFIX_WIDTH_VALUE_Q << QMI_M0_WFMT_SUFFIX_WIDTH_LSB |
        QMI_M0_WFMT_DUMMY_WIDTH_VALUE_Q << QMI_M0_WFMT_DUMMY_WIDTH_LSB |
        QMI_M0_WFMT_DATA_WIDTH_VALUE_Q << QMI_M0_WFMT_DATA_WIDTH_LSB |
        QMI_M0_WFMT_PREFIX_LEN_VALUE_8 << QMI_M0_WFMT_PREFIX_LEN_LSB;

    qmi_hw->m[1].wcmd = 0x38;  // Quad Write

    // Exit direct mode
    qmi_hw->direct_csr = 0;
    restore_interrupts(irq);

    // Enable writes to M1 (PSRAM) region
    hw_set_bits(&xip_ctrl_hw->ctrl, XIP_CTRL_WRITABLE_M1_BITS);
#endif
}

/**
 * Initialize PSRAM hardware with default frequency.
 * This function MUST run from RAM, not flash, as it reconfigures the XIP controller.
 */
static uint8_t psram_id[2];
static size_t detected_psram_size;

/* RP2350 XIP M1 (PSRAM) uncached/no-allocate alias.
 * Cached M1 starts at 0x11000000; the equivalent uncached XIP window is
 * 0x15000000. POST diagnostics use this alias so every access reaches the
 * external PSRAM instead of being satisfied from the XIP cache. */
#define PSRAM_UNCACHED_BASE_ADDR 0x15000000u

#if QSPI_PSRAM_ALLOWED
/* One direct-mode transfer with CS1 held for its whole length. In quad
 * mode only the command byte is sent (to leave QPI mode). */
/* Boot-only code below lives in CORE0_STACK_EXT (copied from flash at the
 * top of main()), not in .data: SRAM there is free during boot, while every
 * byte of .data comes out of the heap pc_new() needs. */
#ifdef PSRAM_BOOT_IN_STACK_EXT
#define PSRAM_BOOT_FUNC(name) __attribute__((noinline, section(".core0_stack_ext." #name))) name
#else
/* Other link scripts (the C2 slave) have no such section: plain RAM code */
#define PSRAM_BOOT_FUNC(name) __no_inline_not_in_flash_func(name)
#endif

static void PSRAM_BOOT_FUNC(psram_direct_xfer)(const uint8_t *tx, uint8_t *rx,
                                               int n, bool quad) {
    hw_set_bits(&qmi_hw->direct_csr, QMI_DIRECT_CSR_ASSERT_CS1N_BITS);
    for (int i = 0; i < n; i++) {
        uint32_t w = tx[i];
        if (quad)
            w |= QMI_DIRECT_TX_OE_BITS |
                 QMI_DIRECT_TX_IWIDTH_VALUE_Q << QMI_DIRECT_TX_IWIDTH_LSB;
        qmi_hw->direct_tx = w;
        while (qmi_hw->direct_csr & QMI_DIRECT_CSR_BUSY_BITS);
        uint8_t b = (uint8_t)qmi_hw->direct_rx;
        if (rx) rx[i] = b;
    }
    hw_clear_bits(&qmi_hw->direct_csr, QMI_DIRECT_CSR_ASSERT_CS1N_BITS);
    // CS# high time between commands (tCPH, up to 50 ns on some parts):
    // at 504 MHz the next hw_set_bits() comes only a few cycles later
    for (volatile int i = 0; i < 64; i++);
}

/*
 * Bring the part to a known state before the first init: leave QPI mode
 * (it survives a warm reset of the RP2350, the PSRAM keeps its power),
 * software reset, then read the ID. Same order as the Adafruit/Sparkfun
 * RP2350 PSRAM setup. Only done once, at boot: a reset does not promise
 * to keep the contents, and later re-inits run with data in PSRAM.
 * Ported from rh1tech/frank-386 v1.06 (b786d42).
 */
static void PSRAM_BOOT_FUNC(psram_reset_and_read_id)(uint cs_pin) {
    gpio_set_function(cs_pin, GPIO_FUNC_XIP_CS1);
    uint32_t irq = save_and_disable_interrupts();
    qmi_hw->direct_csr = 30 << QMI_DIRECT_CSR_CLKDIV_LSB | QMI_DIRECT_CSR_EN_BITS;
    while (qmi_hw->direct_csr & QMI_DIRECT_CSR_BUSY_BITS);

    const uint8_t exit_qpi = 0xF5;
    psram_direct_xfer(&exit_qpi, NULL, 1, true);
    const uint8_t rst_en = 0x66, rst = 0x99;
    psram_direct_xfer(&rst_en, NULL, 1, false);
    psram_direct_xfer(&rst, NULL, 1, false);
    // tRST is 50 ns; a few hundred cycles of the loop below is plenty
    for (volatile int i = 0; i < 2000; i++);

    // Read ID: 9Fh, 24-bit address, then MF ID (0Dh on APS6404) and KGD (5Dh = good die).
    // Filled byte by byte: an initialiser would be copied from .rodata in
    // flash, and flash cannot be read while direct mode is on.
    uint8_t tx[6], rx[6];
    tx[0] = 0x9F; tx[1] = 0; tx[2] = 0; tx[3] = 0; tx[4] = 0xFF; tx[5] = 0xFF;
    psram_direct_xfer(tx, rx, 6, false);
    psram_id[0] = rx[4];
    psram_id[1] = rx[5];

    qmi_hw->direct_csr = 0;
    restore_interrupts(irq);
}
#endif

void psram_get_id(uint8_t *mfid, uint8_t *kgd) {
    *mfid = psram_id[0];
    *kgd = psram_id[1];
}

/* ---- faster clocks of flash and PSRAM, tried out at boot ----
 * How late the data of a read are taken (RXDELAY) has to fit the board, more
 * so the faster the clock is. qspi_tune() finds the delays at which all comes
 * back and takes the middle of them; a clock that works with none is not used. */
#ifdef PSRAM_BOOT_IN_STACK_EXT
#define PSRAM_BOOT_DATA(name) __attribute__((section(".core0_stack_ext." #name))) name
#else
#define PSRAM_BOOT_DATA(name) name
#endif
static uint32_t PSRAM_BOOT_DATA(tuned_hz) = 0;          /* clk_sys then */
static uint32_t PSRAM_BOOT_DATA(tuned_psram) = 0;       /* the divisor << 8 | the delay; 0: none */
#define FLASH_TUNE_MAX_HZ 135000000u
#define PSRAM_TUNE_MAX_HZ 170000000u

/* No access is under way when the register changes, nor is CS still low */
static void PSRAM_BOOT_FUNC(qmi_timing)(unsigned window, uint32_t timing) {
    const uint32_t irq = save_and_disable_interrupts();
    __dsb();
    for (volatile int i = 0; i < 64; i++);
    qmi_hw->m[window].timing = timing;
    (void)qmi_hw->m[window].timing;
    __dsb();
    for (volatile int i = 0; i < 8; i++);
    restore_interrupts(irq);
}

static uint32_t qmi_with(uint32_t timing, uint32_t divisor, uint32_t delay) {
    return (timing & ~(QMI_M1_TIMING_CLKDIV_BITS | QMI_M1_TIMING_RXDELAY_BITS)) |
           delay << QMI_M1_TIMING_RXDELAY_LSB | divisor << QMI_M1_TIMING_CLKDIV_LSB;
}

#if QSPI_PSRAM_ALLOWED
/* CS is high for as long as it was: MIN_DESELECT comes on top of half a clock of PSRAM */
static uint32_t psram_with(uint32_t timing, uint32_t divisor, uint32_t delay) {
    const uint32_t was = timing & QMI_M1_TIMING_CLKDIV_BITS;
    return qmi_with(timing + (((was + 1u) / 2u - (divisor + 1u) / 2u) << QMI_M1_TIMING_MIN_DESELECT_LSB), divisor, delay);
}
#endif

/* How many of the words that are read at each delay (past the cache, `rounds`
 * times n <= 64 of them) are not what they are with the clock of now */
static void PSRAM_BOOT_FUNC(flash_misreads)(uint32_t timing, const volatile uint32_t *at, uint32_t step,
                                            unsigned n, unsigned rounds, uint16_t wrong[8]) {
    uint32_t kept[64];
    const uint32_t irq = save_and_disable_interrupts();
    const uint32_t was = qmi_hw->m[0].timing;
    for (unsigned k = 0; k < n; ++k) kept[k] = at[k * step];
    for (unsigned delay = 0; delay < 8u; ++delay) {
        uint32_t bad = 0;
        qmi_timing(0, timing | delay << QMI_M0_TIMING_RXDELAY_LSB);
        for (unsigned round = 0; round < rounds; ++round)
            for (unsigned k = 0; k < n; ++k) bad += at[k * step] != kept[k];
        wrong[delay] = (uint16_t)(wrong[delay] + bad);
    }
    qmi_timing(0, was);
    restore_interrupts(irq);
}

#if QSPI_PSRAM_ALLOWED
/* The delays, a bit each, at which 64 words of PSRAM past the cache read as
 * they were written, also with the clock of now */
static uint32_t PSRAM_BOOT_FUNC(psram_passes)(uint32_t timing, volatile uint32_t *at, uint32_t step) {
    uint32_t kept[64], passes = 0;
    const uint32_t irq = save_and_disable_interrupts();
    const uint32_t was = qmi_hw->m[1].timing;
    for (unsigned k = 0; k < 64u; ++k) kept[k] = at[k * step];
    for (unsigned delay = 0; delay < 8u; ++delay) {
        uint32_t wrong = 0;
        for (unsigned round = 0; !wrong && round < 16u; ++round) {
            const uint32_t change = 0x9E3779B9u * (round * 8u + delay + 1u);
            qmi_timing(1, timing | delay << QMI_M1_TIMING_RXDELAY_LSB);
            for (unsigned k = 0; k < 64u; ++k) at[k * step] = kept[k] ^ (change + k * 0x01000193u);
            __dsb();
            for (unsigned k = 0; k < 64u; ++k) wrong |= at[k * step] ^ kept[k] ^ (change + k * 0x01000193u);
            qmi_timing(1, was);
            for (unsigned k = 0; k < 64u; ++k) wrong |= at[k * step] ^ kept[k] ^ (change + k * 0x01000193u);
        }
        if (!wrong) passes |= 1u << delay;
    }
    qmi_timing(1, was);
    for (unsigned k = 0; k < 64u; ++k) at[k * step] = kept[k];
    __dsb();
    restore_interrupts(irq);
    return passes;
}
#endif

/* The middle of the longest run of delays, the later one of two: the data come
 * later when the board is warm. -1: there are no two in a row. The field ends
 * at 7, what works may not: the data stay for a clock of 2 * divisor steps, of
 * which some 4 are gone to when they come and go. */
static int middle_delay(uint32_t passes, uint32_t divisor) {
    unsigned best = 0, first = 0;
    for (unsigned from = 0; from < 8u; ++from) {
        unsigned n = 0;
        while (from + n < 8u && passes >> (from + n) & 1u) ++n;
        if (n > best) best = n, first = from;
    }
    if (best < 2u) return -1;
    unsigned delay = first + best / 2u;
    if (first + best == 8u && first + divisor - 2u > delay) delay = first + divisor - 2u;
    return delay < 7u ? (int)delay : 7;
}

/* What is hard to read: all lines change at once, or for one half byte only */
static const uint32_t flash_pattern[16] = {
    0x0F0F0F0Fu, 0xF0F0F0F0u, 0x5A5A5A5Au, 0xA5A5A5A5u, 0xFFFFF0FFu, 0x00000F00u, 0xFF0FFFFFu, 0x00F00000u,
    0x55AA55AAu, 0x3C3C3C3Cu, 0xC3C3C3C3u, 0x0FF00FF0u, 0xF00FF00Fu, 0x96969696u, 0x69696969u, 0x5AA55AA5u
};
#if FAST16_STATS
uint16_t qspi_flash_wrong[8];           /* for JITMODE */
#endif

/* The delays, a bit each, at which flash reads without a fault: those words,
 * and 4096 from all over the first MB. It takes some 20 ms. The program is
 * different in each build, so a few of its words would not do: a delay that
 * is wrong once in thousands of reads passed or not as they happened to be. */
static uint32_t flash_passes(uint32_t timing) {
    const volatile uint32_t *const flash = (const volatile uint32_t *)XIP_NOCACHE_NOALLOC_BASE;
    uint16_t wrong[8] = { 0 };
    uint32_t passes = 0;
    flash_misreads(timing, flash + ((uintptr_t)flash_pattern - XIP_BASE) / 4u, 1, 16, 32, wrong);
    for (unsigned part = 0; part < 64u; ++part)
        flash_misreads(timing, flash + 1024u + part * 64u * 61u, 61, 64, 2, wrong);
    for (unsigned delay = 0; delay < 8u; ++delay) {
        if (!wrong[delay]) passes |= 1u << delay;
#if FAST16_STATS
        qspi_flash_wrong[delay] = wrong[delay];
#endif
    }
    return passes;
}

/* At boot, before core 1 runs and before anything is in PSRAM: what the
 * settings ask for. Flash has its clock from here on, as set_flash_timings()
 * rounds it but never above 135 MHz; psram_use_tuned() is for PSRAM. */
void qspi_tune(int flash_mhz, int psram_mhz) {
    const uint32_t hz = tuned_hz = clock_get_hz(clk_sys);
    const uint32_t flash = qmi_hw->m[0].timing, flash_now = flash & QMI_M0_TIMING_CLKDIV_BITS;
    if (flash_mhz <= 0) flash_mhz = FLASH_AUTO_MHZ;
    {
        const uint32_t flash_hz = (uint32_t)flash_mhz * 1000000u;
        uint32_t divisor = (hz + flash_hz - (flash_hz >> 4) - 1u) / flash_hz;
        while (divisor < 2u || hz / divisor > FLASH_TUNE_MAX_HZ) ++divisor;
        for (; divisor < (flash_now ? flash_now : 256u); ++divisor) {
            const int delay = middle_delay(flash_passes(qmi_with(flash, divisor, 0)), divisor);
            if (delay < 0) continue;
            qmi_timing(0, qmi_with(flash, divisor, (uint32_t)delay));
            break;
        }
    }
#if QSPI_PSRAM_ALLOWED
    /* psram_init_with_freq() never passes the setting; one above 133 MHz may be by 2 % (504 MHz: 168 for 166) */
    const bool automatic = psram_mhz <= 0;
    if ((!automatic && psram_mhz <= 133) || psram_freq_cap_mhz > 0 || detected_psram_size < (1u << 20)) return;
    const uint32_t psram = qmi_hw->m[1].timing, now = psram & QMI_M1_TIMING_CLKDIV_BITS;
    const uint32_t most = automatic ? PSRAM_AUTO_MHZ * 1000000u : (uint32_t)psram_mhz * 1020000u;
    uint32_t divisor = (hz + most - 1u) / most;
    if (divisor < 2u || hz / divisor > PSRAM_TUNE_MAX_HZ || (!automatic && hz / divisor <= 133500000u)) return;
    for (; divisor < now; ++divisor) {
        const int delay = middle_delay(psram_passes(psram_with(psram, divisor, 0), (volatile uint32_t *)PSRAM_UNCACHED_BASE_ADDR,
                                                    (detected_psram_size / 256u - 4u) / 4u), divisor);
        if (delay >= 0) {
            tuned_psram = divisor << 8 | (uint32_t)delay;
            break;
        }
        if (!automatic) break;
    }
#endif
}

/* After psram_init_with_freq() with the setting that qspi_tune() had */
void psram_use_tuned(void) {
#if QSPI_PSRAM_ALLOWED
    const uint32_t psram = qmi_hw->m[1].timing;
    if (tuned_psram && clock_get_hz(clk_sys) == tuned_hz && tuned_psram >> 8 < (psram & QMI_M1_TIMING_CLKDIV_BITS))
        qmi_timing(1, psram_with(psram, tuned_psram >> 8, tuned_psram & 7u));
#endif
}

int qmi_clock_mhz(unsigned window) {
    const uint32_t divisor = qmi_hw->m[window].timing & QMI_M0_TIMING_CLKDIV_BITS;
    return (int)(clock_get_hz(clk_sys) / 1000000u / (divisor ? divisor : 256u));
}

/* ---- flash without a command for each read ----
 * A read that does not go on where the last one ended sends EBh on one line,
 * the address and a byte "mode" on four: 8 clocks of flash of some 38 until a
 * line of the cache is there. After A0h for the mode the chip takes the next
 * read without a command. The boot ROM has 00h there, and ends that mode of
 * the chip before it looks for a program, and before it erases or writes. */
#define FLASH_READ_QUAD 0xEBu
#define FLASH_MODE_STAYS (0xA0u << QMI_M0_RCMD_SUFFIX_LSB)

void __no_inline_not_in_flash_func(qspi_flash_reads)(uint32_t timing, uint32_t rcmd, uint32_t rfmt) {
    qmi_hw->m[0].timing = timing;
    qmi_hw->m[0].rcmd = rcmd;
    qmi_hw->m[0].rfmt = rfmt | QMI_M0_RFMT_PREFIX_LEN_BITS;
    __dsb();
    if (!(rfmt & QMI_M0_RFMT_PREFIX_LEN_BITS)) {        /* one with the command first */
        (void)*(const volatile uint32_t *)XIP_NOCACHE_NOALLOC_BASE;
        __dsb();
        qmi_hw->m[0].rfmt = rfmt;
        __dsb();
    }
    __isb();
}

/* Do 64 words from all over the first MB come as before? */
static bool PSRAM_BOOT_FUNC(flash_reads_short)(uint32_t rcmd, uint32_t rfmt) {
    const volatile uint32_t *const flash = (const volatile uint32_t *)XIP_NOCACHE_NOALLOC_BASE;
    uint32_t kept[64], wrong;
    const uint32_t irq = save_and_disable_interrupts();
    const uint32_t timing = qmi_hw->m[0].timing, rcmd_was = qmi_hw->m[0].rcmd, rfmt_was = qmi_hw->m[0].rfmt;
    for (unsigned k = 0; k < 64u; ++k) kept[k] = flash[k * 4093u];
    qspi_flash_reads(timing, rcmd, rfmt);
    /* (a chip that still waits for a command gets 00h with this address: none) */
    wrong = flash[0] ^ kept[0];
    for (unsigned round = 0; !wrong && round < 32u; ++round)
        for (unsigned k = 0; k < 64u; ++k) wrong |= flash[k * 4093u] ^ kept[k];
    if (wrong) {                        /* with mode 00h it takes commands again */
        qmi_hw->m[0].rcmd = rcmd_was;
        __dsb();
        (void)flash[0];
        __dsb();
        qmi_hw->m[0].rfmt = rfmt_was;
        __dsb();
    }
    restore_interrupts(irq);
    return !wrong;
}

bool qspi_short_reads(void) {
    const uint32_t rcmd = qmi_hw->m[0].rcmd, rfmt = qmi_hw->m[0].rfmt;
    /* as the boot ROM sets it: EBh, all else on four lines, two clocks for the mode and four to wait */
    const uint32_t quad = QMI_M0_RFMT_ADDR_WIDTH_VALUE_Q << QMI_M0_RFMT_ADDR_WIDTH_LSB |
                          QMI_M0_RFMT_SUFFIX_WIDTH_VALUE_Q << QMI_M0_RFMT_SUFFIX_WIDTH_LSB |
                          QMI_M0_RFMT_DUMMY_WIDTH_VALUE_Q << QMI_M0_RFMT_DUMMY_WIDTH_LSB |
                          QMI_M0_RFMT_DATA_WIDTH_VALUE_Q << QMI_M0_RFMT_DATA_WIDTH_LSB |
                          QMI_M0_RFMT_SUFFIX_LEN_VALUE_8 << QMI_M0_RFMT_SUFFIX_LEN_LSB |
                          4u << QMI_M0_RFMT_DUMMY_LEN_LSB;
    return rcmd == FLASH_READ_QUAD && rfmt == (quad | QMI_M0_RFMT_PREFIX_LEN_BITS) &&
           flash_reads_short(rcmd | FLASH_MODE_STAYS, quad);
}

static volatile bool qspi_held, qspi_yielded;

void __no_inline_not_in_flash_func(qspi_yield)(void) {
    if (!qspi_held) return;
    const uint32_t irq = save_and_disable_interrupts();
    qspi_yielded = true;
    while (qspi_held) tight_loop_contents();
    __dmb();
    qspi_yielded = false;
    restore_interrupts(irq);
}

void qspi_hold(void) {
    qspi_held = true;
    while (!qspi_yielded) tight_loop_contents();
    __dmb();
}

void qspi_release(void) {
    __dmb();
    qspi_held = false;
    while (qspi_yielded) tight_loop_contents();
}

/* The plain init, exactly as before the frank-386 v1.06 port: boards on
 * which PSRAM came up this way keep the same bring-up sequence. */
void __no_inline_not_in_flash_func(psram_init)(uint cs_pin) {
    psram_init_with_freq(cs_pin, PSRAM_MAX_FREQ_MHZ);
}

/* Recovery path, only used when the plain init found nothing: leave QPI,
 * software-reset the part, read its ID, then init again. */
void PSRAM_BOOT_FUNC(psram_reset_init)(uint cs_pin) {
#if QSPI_PSRAM_ALLOWED
    psram_reset_and_read_id(cs_pin);
#endif
    psram_init_with_freq(cs_pin, PSRAM_MAX_FREQ_MHZ);
}

static size_t psram_reserved_top;

size_t psram_detected_size(void) {
    return detected_psram_size;
}

void psram_set_detected_size(size_t size) {
    detected_psram_size = size;
}

size_t psram_usable_size(void) {
    return detected_psram_size >= psram_reserved_top
        ? detected_psram_size - psram_reserved_top : 0;
}

void psram_reserve_top(size_t size) {
    psram_reserved_top += size;
}

static uint32_t probe_readback;
uint32_t psram_probe_readback(void) { return probe_readback; }

size_t psram_detect_size(void) {
    volatile uint32_t *base = (volatile uint32_t *)PSRAM_UNCACHED_BASE_ADDR;
    static const size_t boundaries[] = {
        1u << 20, 2u << 20, 4u << 20, 8u << 20
    };
    const uint32_t mark0 = 0x13579BDFu;
    const uint32_t mark1 = 0x2468ACE0u;
    uint32_t old0 = base[0];

    base[0] = mark0;
    __dmb();
    probe_readback = base[0];
    if (probe_readback != mark0) {
        base[0] = old0;
        __dmb();
        detected_psram_size = 0;
        return 0;
    }
    base[0] = old0;
    __dmb();

    /* A smaller serial PSRAM aliases at its capacity boundary.  No access
     * beyond +8 MiB is required: absence of aliases at 1/2/4/8 identifies
     * the largest addressable 16 MiB device. */
    for (unsigned i = 0; i < sizeof(boundaries) / sizeof(boundaries[0]); ++i) {
        size_t bytes = boundaries[i];
        volatile uint32_t *probe =
            (volatile uint32_t *)((uintptr_t)PSRAM_UNCACHED_BASE_ADDR + bytes);
        old0 = base[0];
        uint32_t oldp = probe[0];

        base[0] = mark0;
        __dmb();
        probe[0] = mark1;
        __dmb();

        if (base[0] == mark1) {
            base[0] = old0;
            __dmb();
            detected_psram_size = bytes;
            return bytes;
        }

        probe[0] = oldp;
        base[0] = old0;
        __dmb();
    }

    detected_psram_size = 16u << 20;
    return detected_psram_size;
}

void psram_prepare_nondestructive_test(void) {
    /* Guest/BIOS state has already been written through the cached M1 alias.
     * Commit only the PSRAM portion of XIP before taking the physical uncached
     * view as the source of truth for save/restore.  clean_range() also avoids
     * the RP2350-E11 clean_all() side effect of invalidating the whole cache. */
    if (detected_psram_size)
        xip_cache_clean_range((uintptr_t)PSRAM_BASE_ADDR - XIP_BASE,
                              detected_psram_size);
    __dmb();
}

bool psram_test_nondestructive(size_t offset, size_t length) {
    volatile uint32_t *p =
        (volatile uint32_t *)((uintptr_t)PSRAM_UNCACHED_BASE_ADDR + offset);
    size_t words = length >> 2;

    for (size_t i = 0; i < words; ++i) {
        uint32_t old = p[i];
        uint32_t pat0 = 0xA5A55A5Au ^ (uint32_t)(offset + (i << 2));
        uint32_t pat1 = ~pat0;

        p[i] = pat0;
        if (p[i] != pat0) {
            p[i] = old;
            __dmb();
            xip_cache_invalidate_range((uintptr_t)PSRAM_BASE_ADDR - XIP_BASE + offset,
                                       length);
            return false;
        }

        p[i] = pat1;
        if (p[i] != pat1) {
            p[i] = old;
            __dmb();
            xip_cache_invalidate_range((uintptr_t)PSRAM_BASE_ADDR - XIP_BASE + offset,
                                       length);
            return false;
        }

        p[i] = old;
    }
    __dmb();

    /* The video renderer can read guest VRAM through the cached M1 alias while
     * this routine temporarily writes test patterns through the uncached alias.
     * Drop any cache lines which may have captured those transient patterns, so
     * subsequent cached reads see the restored physical PSRAM contents. */
    xip_cache_invalidate_range((uintptr_t)PSRAM_BASE_ADDR - XIP_BASE + offset,
                               length);
    return true;
}

/**
 * Test PSRAM by writing and reading back test patterns.
 */
bool psram_test(void) {
    volatile uint32_t *psram = (volatile uint32_t *)PSRAM_BASE_ADDR;

    // Test pattern at various locations
    const uint32_t test_offsets[] = {
        0,                      // Start
        1024,                   // 4KB
        256 * 1024,             // 1MB
        1024 * 1024,            // 4MB
        2 * 1024 * 1024 - 4,    // Near end of 8MB
    };

    const uint32_t test_pattern = 0xDEADBEEF;
    const uint32_t test_pattern2 = 0x12345678;

    for (int i = 0; i < (int)(sizeof(test_offsets) / sizeof(test_offsets[0])); i++) {
        uint32_t offset = test_offsets[i] / 4;  // Convert to word offset

        // Write pattern
        psram[offset] = test_pattern;

        // Read back and verify
        if (psram[offset] != test_pattern) {
            return false;
        }

        // Write second pattern
        psram[offset] = test_pattern2;

        // Read back and verify
        if (psram[offset] != test_pattern2) {
            return false;
        }

        // Clear
        psram[offset] = 0;
    }

    return true;
}
