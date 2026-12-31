/**
 * murm-286 - i386 PC Emulator for RP2350
 *
 * Main entry point for the RP2350 platform.
 * Initializes hardware, loads configuration, and starts the emulator.
 *
 * Copyright (c) 2026 Mikhail Matveev <xtreme@rh1.tech>
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hang_dump.h"
#include "pico/stdlib.h"
#include "pico/multicore.h"
#include "hardware/clocks.h"
#include "hardware/vreg.h"
#include "hardware/gpio.h"
#include "hardware/flash.h"
#ifndef NO_PAGING
#include "pico/flash.h"
#include "fdos/ez_flash.h"
#endif
#include "hardware/sync.h"
#include "hardware/irq.h"
#include "hardware/timer.h"
#include "core0_periodic.h"
#include "audio_trace.h"
#include "hardware/watchdog.h"
#include "hardware/regs/powman.h"
#include "hardware/structs/powman.h"

#include "hardware/structs/qmi.h"

#ifdef LIB_PICO_STDIO_UART
#include "hardware/uart.h"
#endif

#include "board_config.h"
#ifdef MURM_EXT_HOST
#include "ext_host_client.h"
#include "ext_host_vga.h"
#include "ext_host_osd.h"
#endif
#include "psram_init.h"
#if defined(MIDI_GM_DLS)
#include "midi/gm_bank.h"
#endif
#include "core0_stack.h"
#if !defined(NO_PAGING)
#include "ega128_paging.h"
#endif
#include "ems.h"
#include "vga_hw.h"
#include "vga.h"
#include "ps2.h"
#include "ps2kbd_wrapper.h"
#ifdef USB_HID_ENABLED
#include "usbkbd_wrapper.h"
#include "usbmsc_host.h"
#include "usbmouse_wrapper.h"
#include "usbgamepad.h"
#include "usbmsc_device.h"
#include "usbhid.h"
#endif
#include "usbserial.h"
#include "netdrv.h"
#ifdef NESPAD_GPIO_CLK
#include "nespad.h"
#endif
#include "sdcard.h"
#include "fdos/psram_layout.h"
#include "ff.h"
#include "audio.h"

#include "pc.h"
#include "bios/bios.h"
#include "tsr_callback.h"
#include "compat/frank/pmapp_audio.h"
#include "mem.h"
#include "bulk_bounce.h"
#if !defined(NO_PAGING)
bool ega128_paging_flush(void);
#endif
#include "i8259.h"
#include "ini.h"
#include "debug.h"
#include "diskui.h"
#include "settingsui.h"
#include "video_profile.h"
#include "config_save.h"
#include "vga_osd.h"
#include "profile_subsys.h"
#include "remote_mem.h"
#if XLAT
#include "fdos/xlat/xlat.h"
#endif
#include "codeprofile.h"
#include "pcsample.h"
#include "autotype.h"
#include "bbprofile.h"
#include "diskcache.h"
#include "disk.h"
#include "gameport.h"
#include "boot_watch.h"
#include "sram9.h"
#ifdef DIAG_ENABLED
#include "diag.h"        /* on-device fault/hang catcher, gated by CMake */
#endif

//=============================================================================
// Version Information
//=============================================================================

// Version is defined in CMakeLists.txt from version.txt
#ifndef FRANK_386_VERSION_MAJOR
#define FRANK_386_VERSION_MAJOR 1
#endif
#ifndef FRANK_386_VERSION_MINOR
#define FRANK_386_VERSION_MINOR 0
#endif

//=============================================================================
// Global State
//=============================================================================

PC *pc = NULL;
int psram_cs_override = -1;  // see get_psram_pin()
static PCConfig config;
volatile bool initialized = false;
static volatile bool audio_timer_ready = false;
static volatile bool audio_mixer_core1 = false; /* AUDIO_MIXER_CORE1: core 1 runs it */
static volatile bool early_psram_missing = false;
#ifdef MURM_EXT_HOST
/* Published by core 0 only once no further boot-time clock changes occur. */
static volatile bool ext_host_start_allowed;
static void host_osd_arm(void);
static void ext_host_allow_start(void) {
    __dmb();
    ext_host_start_allowed = true;
}
static void ext_host_service(void) {
    if (ext_host_start_allowed) {
        __dmb();
        ext_host_poll();
    }
}
#endif

volatile uint16_t current_vreg_mv = 1100;

static uint16_t vreg_to_mv(enum vreg_voltage v) {
    switch ((int)v) {
    case 15: return 1300;
    case 16: return 1350;
    case 17: return 1400;
    case 18: return 1500;
    case 19: return 1600;
    case 20: return 1650;
    case 21: return 1700;
    case 22: return 1800;
    default: return 1100;
    }
}

/*
 * True only for a real RP2350 power-on reset.
 *
 * POWMAN reset-cause bits can coexist/stay latched across later reset paths,
 * so HAD_POR alone is not sufficient.  Reject every other explicit reset
 * cause as well as watchdog resets.  This makes the welcome screen a cold
 * power-on feature rather than a "not our SRAM cookie" heuristic.
 */
static bool is_power_on_boot(void)
{
    const uint32_t reset = powman_hw->chip_reset;

    if (watchdog_caused_reboot())
        return false;

    if (!(reset & POWMAN_CHIP_RESET_HAD_POR_BITS))
        return false;

    return !(reset & (
        POWMAN_CHIP_RESET_HAD_RUN_LOW_BITS |
        POWMAN_CHIP_RESET_HAD_BOR_BITS |
        POWMAN_CHIP_RESET_HAD_DP_RESET_REQ_BITS |
        POWMAN_CHIP_RESET_HAD_RESCUE_BITS |
        POWMAN_CHIP_RESET_HAD_HZD_SYS_RESET_REQ_BITS |
        POWMAN_CHIP_RESET_HAD_GLITCH_DETECT_BITS |
        POWMAN_CHIP_RESET_HAD_SWCORE_PD_BITS));
}

#ifdef I386_MODE
/*
 * Interpreter throughput, only available with the i386 core.
 *
 * SUBSYS_PROFILE cannot answer "is this faster?" — it puts two DWT reads
 * inside the 409-iteration AdLib loop and measurably slows the machine,
 * so any absolute number from it is worthless. This counter touches the
 * hot path once per pc_step(), i.e. once per 4096 guest instructions,
 * which is free.
 *
 * g_mips is thousandths of a MIP (1650 == 1.650 MIPS), sampled over the
 * last window. Read it over SWD; it needs no console.
 */
volatile uint32_t g_mips __attribute__((used));
volatile uint32_t g_mips_clk __attribute__((used));
/*
 * Cumulative average since emulation started.
 *
 * The windowed figure swings ~10% as the Wolf3D demo's scene complexity
 * changes, which would drown any single-digit optimisation. The
 * cumulative average over a deterministic boot path (autotype drives the
 * same keys, the demo is recorded playback) is repeatable to well under
 * a percent, so it is the one to A/B against.
 */
volatile uint32_t g_mips_avg __attribute__((used));
static uint32_t tp_steps;
static uint64_t tp_t0;
static uint64_t tp_t_start;
static uint64_t tp_cyc_start, tp_cyc0;

static inline void throughput_tick(void) {
    /*
     * Count instructions actually retired, not pc_step() calls.
     *
     * A pc_step() on a halted guest returns immediately without running
     * its 4096-instruction budget, so estimating from step counts made
     * an idle DOS prompt look like 9 MIPS. cpu->cycle is incremented per
     * decoded instruction in cpu_exec1, which is exact and immune to
     * that. Read once per 2000 steps, so it costs nothing.
     */
    if (++tp_steps < 2000u) return;
    tp_steps = 0;

    const uint64_t now = time_us_64();
    const uint64_t cyc = (uint64_t)(unsigned long)cpui386_get_cycle(pc->cpu);

    if (tp_t_start == 0) { tp_t_start = now; tp_cyc_start = cyc; tp_t0 = now; tp_cyc0 = cyc; return; }

    const uint64_t all_us = now - tp_t_start;
    if (all_us) g_mips_avg = (uint32_t)(((cyc - tp_cyc_start) * 1000ull) / all_us);

    const uint64_t win_us = now - tp_t0;
    if (win_us) g_mips = (uint32_t)(((cyc - tp_cyc0) * 1000ull) / win_us);
    g_mips_clk = clock_get_hz(clk_sys) / 1000000u;

    tp_t0 = now; tp_cyc0 = cyc;
    cp_report((uint32_t)(win_us / 1000ull));
    bb_report();
}
#endif /* I386_MODE */

// Framebuffer for VGA output (in PSRAM)
static uint8_t *framebuffer = NULL;

// FatFS state
static FATFS fatfs;

bool sd_card_remount(void)
{
    return f_mount(&fatfs, "", 1) == FR_OK;
}

/* DOS or the PC wrote these sectors itself: FatFs must not go on with its copy
   of one of them. */
void sd_card_sectors_changed(uint32_t lba, uint32_t count)
{
    if (!fatfs.wflag && (uint32_t)fatfs.winsect - lba < count)
        fatfs.winsect = (LBA_t)0 - 1;
}

// Flag to track if VGA is initialized (for error display)
static volatile bool vga_initialized = false;

/* Timed, non-blocking CPU feature warning. */
static uint64_t cpu_feature_warning_until_us = 0;

/*
 * Native BIOS initializes both PIC IMRs to 00h (all IRQs enabled).  A guest
 * that is forcibly terminated during a protected-mode transition cannot run
 * its own cleanup and may leave both PICs masked.  Restore the native BIOS
 * interrupt-mask state when dismissing this specific warning.
 */
static void cpu_feature_warning_recover_pic(void)
{
    if (!pc || !pc->pic)
        return;

    i8259_ioport_write(pc->pic, 0x21, 0x00);
    i8259_ioport_write(pc->pic, 0xA1, 0x00);
}

void emulator_unsupported_cpu_feature(const char *mnemonic,
                                      uint16_t cs, uint16_t ip)
{
    char where[48];

    printf("WARNING: unsupported 80286 feature at %04X:%04X: %s\n",
           cs, ip, mnemonic ? mnemonic : "unknown");

    if (!vga_initialized)
        return;

    osd_init();
    osd_clear();

    const int box_w = 66;
    const int box_h = 10;
    const int box_x = (OSD_COLS - box_w) / 2;
    const int box_y = (OSD_ROWS - box_h) / 2;
    const uint8_t attr = OSD_ATTR(OSD_BLACK, OSD_YELLOW);

    osd_fill(box_x, box_y, box_w, box_h, ' ', attr);
    osd_draw_box_titled(box_x, box_y, box_w, box_h,
                        " Unsupported 80286 feature ", attr);
    osd_print(box_x + 3, box_y + 2,
              mnemonic ? mnemonic : "Unsupported instruction", attr);
    snprintf(where, sizeof(where), "Guest instruction at %04X:%04X", cs, ip);
    osd_print(box_x + 3, box_y + 4, where, attr);
    osd_print(box_x + 3, box_y + 6,
              "Program terminated.", attr);
    osd_print(box_x + 3, box_y + 7,
              "Emulator continues, if state is not corrupted.", attr);
    osd_show();

    cpu_feature_warning_until_us = time_us_64() + 4000000ull;
}

static void cpu_feature_warning_tick(void)
{
    if (!cpu_feature_warning_until_us)
        return;
    if (time_us_64() < cpu_feature_warning_until_us)
        return;

    cpu_feature_warning_until_us = 0;
    cpu_feature_warning_recover_pic();

    /*
     * Do not hide an OSD subsequently taken over by a normal UI.
     * Otherwise this warning expires independently of emulation.
     */
    if (!diskui_is_open() && !settingsui_is_open())
        osd_hide();
}

/* Notice about a video mode the BIOS refused. Modal like the menus: the OSD
 * borrows guest VRAM, so the guest stays paused until a key or the timeout. */
static uint64_t video_notice_until_us = 0;
static void prepare_modal_osd(void);

static void video_notice_close(void)
{
    video_notice_until_us = 0;
    osd_hide();
    pc->paused = 0;
    audio_set_enabled(true);
}

static void video_notice_tick(void)
{
    if (video_notice_until_us) {
        if (time_us_64() >= video_notice_until_us)
            video_notice_close();
        return;
    }
    if (!pc || pc->paused || osd_is_visible())
        return;
    const uint16_t mode = bios_10h_take_refused_mode();
    if (!mode)
        return;

    prepare_modal_osd();
    osd_init();
    osd_clear();

    const int box_w = 60, box_h = 8;
    const int box_x = (OSD_COLS - box_w) / 2;
    const int box_y = (OSD_ROWS - box_h) / 2;
    const uint8_t attr = OSD_ATTR(OSD_BLACK, OSD_YELLOW);
    char text[56];

    osd_fill(box_x, box_y, box_w, box_h, ' ', attr);
    osd_draw_box_titled(box_x, box_y, box_w, box_h,
                        " Unsupported video mode ", attr);
    const bool no_mode = mode == BIOS_10H_NO_VBE_MODE;
    if (no_mode)
        snprintf(text, sizeof(text), "The program found no VBE mode it can use.");
    else
        snprintf(text, sizeof(text), "The program asked for %s mode %02Xh%s.",
                 mode >= 0x100u ? "VBE" : "video", mode & 0x3fffu,
                 mode & 0x4000u ? " (linear)" : "");
    osd_print(box_x + 3, box_y + 2, text, attr);
    snprintf(text, sizeof(text), "Adapter: %s", video_profile_name());
    osd_print(box_x + 3, box_y + 3, text, attr);
    const int better = video_profile_for_mode(no_mode ? 0x101u : mode);
    if (better >= 0) {
        snprintf(text, sizeof(text), "Win+F11 > Video adapter > %s adds %s.",
                 video_profile_menu_name(better),
                 no_mode ? "640x480x256" : "it");
        osd_print(box_x + 3, box_y + 5, text, attr);
    }
    osd_show();

    video_notice_until_us = time_us_64() + 5000000ull;
}

//=============================================================================
// Error Display
//=============================================================================

void halt_func(void) {
    while (1) { sleep_ms(1000); }
    __unreachable();
}

#ifdef MURM_EXT_HOST
/* A boot error, before any guest: show the same screen on the SLAVE as
 * soon as it is connected (Core 1 keeps discovering it meanwhile). */
static void boot_error_mirror(void) {
    osd_fault_mirror_remote();
}
#endif

/* halt_func() for errors found while booting, before the guest runs. */
static void boot_halt_func(void) {
    while (1) {
#ifdef MURM_EXT_HOST
        boot_error_mirror();
#endif
        sleep_ms(100);
    }
    __unreachable();
}

/**
 * Display a fatal error screen (red box on black background).
 * Halts execution after displaying the message.
 * Can only display errors if VGA is initialized.
 */
static void show_error_screen(const char *title, const char *message, const char *detail, void (*phalt_func)(void)) {
    boot_watch_end();
    if (!vga_initialized) {
        // VGA not ready, just print to serial and halt
        printf("FATAL ERROR: %s\n", title);
        printf("  %s\n", message);
        if (detail) printf("  %s\n", detail);
        while (1) { sleep_ms(1000); }
        __unreachable();
    }

    // Initialize OSD for error display
#ifdef MURM_EXT_HOST
    osd_force_local_fault();
#endif
    osd_init();
    osd_clear();

    // Fill screen with black
    uint8_t black_attr = OSD_ATTR(OSD_WHITE, OSD_BLACK);
    osd_fill(0, 0, OSD_COLS, OSD_ROWS, ' ', black_attr);

    // Draw red error box in center
    int box_w = 60;
    int box_h = 10;
    int box_x = (OSD_COLS - box_w) / 2;
    int box_y = (OSD_ROWS - box_h) / 2;

    uint8_t error_attr = OSD_ATTR(OSD_WHITE, OSD_RED);
    uint8_t text_attr = OSD_ATTR(OSD_YELLOW, OSD_RED);

    // Fill box background
    osd_fill(box_x, box_y, box_w, box_h, ' ', error_attr);

    // Draw box border
    osd_draw_box_titled(box_x, box_y, box_w, box_h, title, error_attr);

    // Print message
    int msg_y = box_y + 3;
    osd_print(box_x + 3, msg_y, message, text_attr);

    // Print detail if provided
    if (detail && detail[0]) {
        osd_print(box_x + 3, msg_y + 2, detail, error_attr);
    }

    if (phalt_func == halt_func || phalt_func == boot_halt_func)
        osd_print(box_x + 3, box_y + box_h - 2, "Please check hardware and restart.", error_attr);

    osd_show();

    // Also print to serial
    printf("FATAL ERROR: %s\n", title);
    printf("  %s\n", message);
    if (detail) printf("  %s\n", detail);

    (*phalt_func)();
}

#ifdef MURM_EXT_HOST
/* No answer from the SLAVE for 10 s: say so on the local adapter and go
 * on waiting (ext_host_client.c); gone again once the RPC has completed.
 * Not over a menu that already owns the OSD. */
void ext_host_link_waiting(bool waiting) {
    static bool shown;
    if (waiting) {
        printf("EXT VGA: no answer from the SLAVE, waiting\n");
        if (shown || !vga_initialized || osd_is_visible()) return;
        osd_init();
        osd_clear();
        uint8_t black_attr = OSD_ATTR(OSD_WHITE, OSD_BLACK);
        osd_fill(0, 0, OSD_COLS, OSD_ROWS, ' ', black_attr);
        int box_w = 60, box_h = 8;
        int box_x = (OSD_COLS - box_w) / 2, box_y = (OSD_ROWS - box_h) / 2;
        uint8_t warn_attr = OSD_ATTR(OSD_BLACK, OSD_YELLOW);
        osd_fill(box_x, box_y, box_w, box_h, ' ', warn_attr);
        osd_draw_box_titled(box_x, box_y, box_w, box_h, " EXT VGA ", warn_attr);
        osd_print(box_x + 3, box_y + 3, "No answer from the SLAVE adapter.", warn_attr);
        osd_print(box_x + 3, box_y + 5, "Waiting; work goes on when it is back.", warn_attr);
        osd_show();
        shown = true;
    } else {
        if (!shown) return;
        printf("EXT VGA: the SLAVE answers again\n");
        osd_hide();
        shown = false;
    }
}

/* A failed guest RPC is not retryable. Keep the local monitor available
 * to distinguish this fail-stop from an x86 software hang. */
void ext_host_guest_fault(uint8_t fn,unsigned reason,unsigned wire_error) {
    char detail[56];
    snprintf(detail,sizeof detail,"RPC %02X, reason %u, wire %u",(unsigned)fn,reason,wire_error);
    show_error_screen(" EXT VGA Error ",
                      reason==EXT_HOST_FAULT_OSD_RESTORE ? "Local OSD backup restore failed" :
                      reason==EXT_HOST_FAULT_TIMEOUT ? "RPC timeout" : "RPC/session failure",
                      detail,halt_func);
    halt_func();
    __unreachable();
}
#endif

/**
 * Display a warning screen (yellow box) but continue execution.
 */
static void show_warning_screen(const char *title, const char *message, int delay_ms) {
    if (!vga_initialized) {
        printf("WARNING: %s - %s\n", title, message);
        return;
    }

    osd_init();
    osd_clear();

    // Fill screen with black
    uint8_t black_attr = OSD_ATTR(OSD_WHITE, OSD_BLACK);
    osd_fill(0, 0, OSD_COLS, OSD_ROWS, ' ', black_attr);

    // Draw yellow warning box
    int box_w = 60;
    int box_h = 8;
    int box_x = (OSD_COLS - box_w) / 2;
    int box_y = (OSD_ROWS - box_h) / 2;

    uint8_t warn_attr = OSD_ATTR(OSD_BLACK, OSD_YELLOW);

    osd_fill(box_x, box_y, box_w, box_h, ' ', warn_attr);
    osd_draw_box_titled(box_x, box_y, box_w, box_h, title, warn_attr);
    osd_print(box_x + 3, box_y + 3, message, warn_attr);

    osd_show();

    printf("WARNING: %s - %s\n", title, message);
    sleep_ms(delay_ms);

    osd_hide();
}

//=============================================================================
// Platform HAL Implementation
//=============================================================================

/**
 * Get microsecond timestamp.
 */
uint32_t __not_in_flash_func(get_uticks)(void) {
    return time_us_32();
}

/**
 * Allocate memory (uses PSRAM for large allocations).
 */
void *pcmalloc(long size) {
    return malloc(size);
}

/**
 * Load ROM file from SD card to memory.
 */
int load_rom(void *phys_mem, const char *file, uword addr, int backward) {
    FIL fp;
    FRESULT res;
    UINT bytes_read;

    char path[FF_LFN_BUF + 1 + sizeof(SD_DATA_DIR_SLASH)];
    if (strchr(file, '/') || strchr(file, '\\') || (file[0] && file[1] == ':'))
        snprintf(path, sizeof(path), "%s", file);
    else
        snprintf(path, sizeof(path), SD_DATA_DIR_SLASH "%s", file);

    res = f_open(&fp, path, FA_READ);
    if (res != FR_OK) {
        printf("Failed to open ROM: %s (error %d)\n", path, res);
        return -1;
    }

    FSIZE_t size = f_size(&fp);

    uint8_t *dest;
    if (backward) {
        // Load so ROM ends at addr (for BIOS - should end at 1MB boundary)
        dest = (uint8_t *)phys_mem + addr - size;
        DBG_PRINT("Loading ROM: %s (%lu bytes) at 0x%08lx-0x%08lx (dest=%p)\n",
               file, (unsigned long)size,
               (unsigned long)(addr - size), (unsigned long)(addr - 1), dest);
    } else {
        dest = (uint8_t *)phys_mem + addr;
        DBG_PRINT("Loading ROM: %s (%lu bytes) at 0x%08lx (dest=%p)\n",
               file, (unsigned long)size, (unsigned long)addr, dest);
    }

#if !defined(NO_PAGING)
    if (ega128_paging_active()) {
        uint32_t guest_addr = backward ? (uint32_t)(addr - size) : (uint32_t)addr;
        FSIZE_t left = size;
        while (left) {
            UINT chunk = left > GUEST_BULK_BUF_SIZE ? GUEST_BULK_BUF_SIZE : (UINT)left;
            bytes_read = 0;
            res = f_read(&fp, guest_bulk_buf, chunk, &bytes_read);
            if (res != FR_OK || bytes_read != chunk) {
                f_close(&fp);
                printf("ERROR: Failed to read ROM: %s (error %d, read %u of %u)\n",
                       file, res, bytes_read, chunk);
                return -1;
            }
            for (UINT i = 0; i < chunk; ++i)
                pstore8(guest_addr + i, guest_bulk_buf[i]);
            guest_addr += chunk;
            left -= chunk;
        }
    } else
#endif
    {
        res = f_read(&fp, dest, size, &bytes_read);
        if (res != FR_OK || bytes_read != size) {
            f_close(&fp);
            printf("ERROR: Failed to read ROM: %s (error %d, read %u of %lu)\n",
                   file, res, bytes_read, (unsigned long)size);
            return -1;
        }
    }

    f_close(&fp);

    // Debug: verify data was written to memory
#if !defined(NO_PAGING)
    if (ega128_paging_active()) {
        uint32_t first = backward ? (uint32_t)(addr - size) : (uint32_t)addr;
        uint32_t last = first + (uint32_t)size - 8u;
        DBG_PRINT("  First bytes: %02x %02x %02x %02x %02x %02x %02x %02x\n",
                  pload8(first + 0), pload8(first + 1), pload8(first + 2), pload8(first + 3),
                  pload8(first + 4), pload8(first + 5), pload8(first + 6), pload8(first + 7));
        DBG_PRINT("  Last bytes:  %02x %02x %02x %02x %02x %02x %02x %02x\n",
                  pload8(last + 0), pload8(last + 1), pload8(last + 2), pload8(last + 3),
                  pload8(last + 4), pload8(last + 5), pload8(last + 6), pload8(last + 7));
    } else
#endif
    {
        DBG_PRINT("  First bytes: %02x %02x %02x %02x %02x %02x %02x %02x\n",
               dest[0], dest[1], dest[2], dest[3],
               dest[4], dest[5], dest[6], dest[7]);
        DBG_PRINT("  Last bytes:  %02x %02x %02x %02x %02x %02x %02x %02x\n",
               dest[size-8], dest[size-7], dest[size-6], dest[size-5],
               dest[size-4], dest[size-3], dest[size-2], dest[size-1]);
    }

    return (int)size;  // Return size on success
}

//=============================================================================
// VGA Redraw Callback - Bridge emulator VGA state to hardware driver
//=============================================================================

static void vga_redraw(void *opaque, int x, int y, int w, int h) {
    (void)opaque;
    (void)x;
    (void)y;
    (void)w;
    (void)h;
    // No action needed - VGA updates are handled in the main loop
}

//=============================================================================
// Keyboard Polling
//=============================================================================

// Host-side modifier state. These hotkeys must remain available even when
// the guest CPU, PIC, 8042, or interrupt state is no longer usable.
static bool win_key_pressed = false;
static bool ctrl_key_pressed = false;
static bool alt_key_pressed = false;

/*
 * process_keycode() receives Linux/evdev keycodes from both keyboard
 * wrappers.  usbkbd_wrapper.c maps these explicitly; ps2kbd_wrapper uses
 * the same keycode space.  Keep the few host-hotkey codes local instead of
 * relying on KEY_* names that are not exported by this build's headers.
 */
enum {
    HOST_KEY_LEFTCTRL  = 29,
    HOST_KEY_LEFTALT   = 56,
    HOST_KEY_RIGHTCTRL = 97,
    HOST_KEY_RIGHTALT  = 100,
    HOST_KEY_DELETE    = 111,
    HOST_KEY_F9        = 67
};

/* Watchdog scratch 3 (scratch 4-7 belong to the SDK's watchdog_reboot)
 * survives the reboot: Win+F10 leaves this when it switches to USB
 * DEVICE, so that boot skips the 2.5-s wait for a USB keyboard. */
#define BOOT_USB_DEVICE_MAGIC 0x55534244u /* 'USBD' */

static __attribute__((noreturn)) void hard_reboot(void)
{
    /* Full RP2350 reboot, not a guest CPU/BIOS reset. */
    watchdog_reboot(0, 0, 0);

    while (true)
        tight_loop_contents();
}

#ifdef USB_HID_ENABLED
/* Win+F10: persist the opposite USB role, release the currently active
 * TinyUSB side cleanly, then perform the same full RP2350 reboot used by
 * the settings UI.  Do not reboot if config.ini could not be updated. */
static void usb_role_toggle_and_reboot(void)
{
    const int old_mode = config_get_usb_mode();
    const int new_mode = (old_mode == USB_MODE_DEVICE)
                       ? USB_MODE_HOST : USB_MODE_DEVICE;

    if (old_mode == USB_MODE_DEVICE)
        usbmsc_device_shutdown();

    config_set_usb_mode(new_mode);
    if (!config_save_all()) {
        config_set_usb_mode(old_mode);
        DBG_PRINT("Win+F10: failed to save USB mode; reboot cancelled\n");
        return;
    }

    if (old_mode == USB_MODE_HOST)
        usbkbd_early_host_deinit();

    watchdog_hw->scratch[3] = new_mode == USB_MODE_DEVICE ? BOOT_USB_DEVICE_MAGIC : 0u;
    hard_reboot();
}
#endif

// Process a single keycode, handling host and UI hotkeys
// Returns true if key should be passed to emulator, false if consumed
/*
 * NumPad mouse: with the setting on, the numeric keypad drives the emulated
 * PS/2 mouse for machines without a real one.  8/2/4/6 (and 5 as down) move
 * the cursor, 7/9/1/3 move diagonally, keypad Enter is the left button and
 * keypad 0 the right one.  It works only while the guest's NumLock is off
 * (BDA 40:17h bit 5, which both BIOSes keep), so NumLock is a quick way to
 * get the digits back without opening the settings.
 *
 * Whether a key belongs to the mouse is decided on its press and remembered,
 * so its release always goes the same way: toggling NumLock or the setting
 * while a key is held can never leave a key stuck in the guest.
 */
enum {
    NUMPAD_KEY_7 = 71, NUMPAD_KEY_8 = 72, NUMPAD_KEY_9 = 73,
    NUMPAD_KEY_4 = 75, NUMPAD_KEY_5 = 76, NUMPAD_KEY_6 = 77,
    NUMPAD_KEY_1 = 79, NUMPAD_KEY_2 = 80, NUMPAD_KEY_3 = 81,
    NUMPAD_KEY_0 = 82, NUMPAD_KEY_ENTER = 96
};
enum {
    NPM_LEFT = 1u << 0, NPM_RIGHT = 1u << 1, NPM_UP = 1u << 2,
    NPM_DOWN = 1u << 3, NPM_BTN_L = 1u << 4, NPM_BTN_R = 1u << 5
};

typedef struct {
    uint8_t held[11];    /* direction/button bits of each held keypad key */
    uint16_t owned;      /* keypad keys whose press went to the mouse */
} NumpadMouseKeys;

static NumpadMouseKeys numpad_mouse_keys;

static int numpad_mouse_index(int keycode, uint8_t *bits)
{
    static const struct { uint8_t keycode, bits; } map[11] = {
        { NUMPAD_KEY_7, NPM_LEFT | NPM_UP },   { NUMPAD_KEY_8, NPM_UP },
        { NUMPAD_KEY_9, NPM_RIGHT | NPM_UP },  { NUMPAD_KEY_4, NPM_LEFT },
        { NUMPAD_KEY_5, NPM_DOWN },            { NUMPAD_KEY_6, NPM_RIGHT },
        { NUMPAD_KEY_1, NPM_LEFT | NPM_DOWN }, { NUMPAD_KEY_2, NPM_DOWN },
        { NUMPAD_KEY_3, NPM_RIGHT | NPM_DOWN },
        { NUMPAD_KEY_0, NPM_BTN_R },           { NUMPAD_KEY_ENTER, NPM_BTN_L }
    };
    for (int i = 0; i < 11; ++i) {
        if (map[i].keycode == keycode) {
            *bits = map[i].bits;
            return i;
        }
    }
    return -1;
}

/* true: the key was taken by the NumPad mouse and must not reach the guest */
static bool numpad_mouse_key(int is_down, int keycode)
{
    uint8_t bits;
    const int i = numpad_mouse_index(keycode, &bits);
    if (i < 0)
        return false;

    const uint16_t mask = (uint16_t)(1u << i);
    if (!is_down) {
        if (!(numpad_mouse_keys.owned & mask))
            return false;
        numpad_mouse_keys.owned &= (uint16_t)~mask;
        numpad_mouse_keys.held[i] = 0;
        return true;
    }

    if (!(numpad_mouse_keys.owned & mask)) {   /* a new press, not a repeat */
        if (!config_get_numpad_mouse() || !pc || !pc->mouse ||
            (pload8(0x417) & 0x20u))
            return false;
        numpad_mouse_keys.owned |= mask;
    }
    numpad_mouse_keys.held[i] = bits;
    return true;
}

static void prepare_modal_osd(void) {
    if (pc) {
        pc->paused = 1;
        audio_set_enabled(false);
    }
#ifdef MURM_EXT_HOST
    host_osd_arm();
#endif
}

static bool process_keycode_impl(int is_down, int keycode, bool hotkey_release) {
    /*
     * Track Ctrl/Alt before any modal OSD handling.  Ctrl+Alt+Del is a
     * host-side emergency reset and must work even while the guest is wedged.
     */
    if (keycode == HOST_KEY_LEFTCTRL || keycode == HOST_KEY_RIGHTCTRL)
        ctrl_key_pressed = is_down;
    if (keycode == HOST_KEY_LEFTALT || keycode == HOST_KEY_RIGHTALT)
        alt_key_pressed = is_down;

    if (is_down && keycode == HOST_KEY_DELETE &&
        ctrl_key_pressed && alt_key_pressed) {
#if FAST16_STATS
        /* first where the program was, to hang.log */
        if (pc && !pc->paused && hang_dump_and_restart()) return false;
#endif
        hard_reboot();
    }

    /*
     * Treat the unsupported-CPU warning as a modal OSD for keyboard input:
     * dismiss it on the first key press and consume that press so it does not
     * leak through to the guest application underneath the OSD.
     *
     * Ignore key releases.  Otherwise release of a key that was already held
     * before the warning appeared could close the dialog immediately.
     */
    if (cpu_feature_warning_until_us && is_down) {
        cpu_feature_warning_until_us = 0;
        cpu_feature_warning_recover_pic();
        if (!diskui_is_open() && !settingsui_is_open())
            osd_hide();
        return false;
    }
    if (video_notice_until_us && is_down) {
        video_notice_close();
        return false;
    }

    // Track Win key state
    if (keycode == KEY_LEFTMETA) {
        win_key_pressed = is_down;
    }

#ifdef USB_HID_ENABLED
    // Win+F10: toggle USB HOST/DEVICE, persist it, release USB and reboot.
    if (hotkey_release && keycode == KEY_F10) {
        usb_role_toggle_and_reboot();
        return false;
    }
#endif

#if FAST16_STATS && !XLAT_LOG
    // Win+F9: where the guest is, to hang.log.
    if (hotkey_release && keycode == HOST_KEY_F9) {
        hang_dump_request();
        return false;
    }
#endif
#if XLAT_LOG
    // Win+F9: open, then close a measurement window in xlat.log.
    if (hotkey_release && keycode == HOST_KEY_F9) {
        xlat_log_mark_request();
        return false;
    }
#endif

    // Win+F12: enter Disk Manager, or switch to it from Settings.
    if (hotkey_release && keycode == KEY_F12) {
        if (settingsui_is_open()) {
            settingsui_close();
            prepare_modal_osd();
            diskui_open();
        } else if (!diskui_is_open()) {
            prepare_modal_osd();
            diskui_open();
        }
        return false;  // Don't pass to emulator
    }

    // Win+F11: enter Settings, or switch to it from Disk Manager.
    if (hotkey_release && keycode == KEY_F11) {
        if (diskui_is_open()) {
            diskui_close();
            prepare_modal_osd();
            settingsui_open();
        } else if (!settingsui_is_open()) {
            prepare_modal_osd();
            settingsui_open();
        }
        return false;  // Don't pass to emulator
    }

    // When disk UI is open, route all keys to it
    if (diskui_is_open()) {
        diskui_handle_key(keycode, is_down);

        // Leaving the OSD session in DEVICE mode always detaches the
        // exported image and reboots. F11/F12 page switches do not exit OSD.
        if (!diskui_is_open() && pc && pc->paused) {
#ifdef USB_HID_ENABLED
            if (config_get_usb_mode() == USB_MODE_DEVICE) {
                usbmsc_device_shutdown();
                hard_reboot();
            }
#endif
            pc->paused = 0;
            audio_set_enabled(true);
        }
        return false;  // Don't pass to emulator
    }

    // When settings UI is open, route all keys to it
    if (settingsui_is_open()) {
        settingsui_handle_key(keycode, is_down);

        // Same OSD-session exit rule regardless of the page used last.
        if (!settingsui_is_open() && pc && pc->paused) {
#ifdef USB_HID_ENABLED
            if (config_get_usb_mode() == USB_MODE_DEVICE) {
                usbmsc_device_shutdown();
                hard_reboot();
            }
#endif
            pc->paused = 0;
            audio_set_enabled(true);
        }
        return false;  // Don't pass to emulator
    }

    if (numpad_mouse_key(is_down, keycode))
        return false;  // Keypad key drives the emulated mouse

    return true;  // Pass to emulator
}

static bool process_keycode(int is_down, int keycode)
{
    /* These keys can cross the OSD boundary while held. Keep make/break
     * ownership until release, and arm a Win shortcut only on its make. */
    enum { KEY_IDLE, KEY_GUEST, KEY_HOST, KEY_HOTKEY };
    static uint8_t owner[6];
    unsigned slot;
    bool shortcut = false;
    switch (keycode) {
    case KEY_LEFTMETA: slot = 0; break;
    case KEY_ESC:      slot = 1; break;
    case KEY_F10:
        slot = 2;
#ifdef USB_HID_ENABLED
        shortcut = true;
#endif
        break;
    case KEY_F11:      slot = 3; shortcut = true; break;
    case KEY_F12:      slot = 4; shortcut = true; break;
#if XLAT_LOG
    case HOST_KEY_F9:  slot = 5; shortcut = true; break;
#endif
    default:
        return process_keycode_impl(is_down, keycode, false);
    }

    if (is_down) {
        if (owner[slot] != KEY_IDLE) {
            /* Do not re-arm a hotkey on typematic repeats. */
            return owner[slot] == KEY_GUEST && !diskui_is_open() &&
                   !settingsui_is_open() && !cpu_feature_warning_until_us &&
                   !video_notice_until_us;
        }
        if (shortcut && win_key_pressed && !cpu_feature_warning_until_us &&
            !video_notice_until_us) {
            owner[slot] = KEY_HOTKEY;
            return false;
        }
        const bool guest = process_keycode_impl(is_down, keycode, false);
        owner[slot] = guest ? KEY_GUEST : KEY_HOST;
        return guest;
    }

    const uint8_t previous = owner[slot];
    owner[slot] = KEY_IDLE;
    if (keycode == KEY_LEFTMETA)
        win_key_pressed = false;

    /* A guest make must receive its break even while the OSD is open.
     * An OSD/hotkey make must never leak its break into the guest. */
    if (previous == KEY_GUEST)
        return true;
    if (previous == KEY_HOST || previous == KEY_HOTKEY)
        (void)process_keycode_impl(0, keycode, previous == KEY_HOTKEY);
    return false;
}

typedef struct {
    int32_t rem_x, rem_y;
    int setting;
} MouseScaleState;

typedef struct {
    int16_t x, y;
    uint8_t buttons;
    uint32_t last_event_us;
    bool was_enabled;
} MouseJoystickState;

static MouseJoystickState mouse_joystick_state;

static int16_t mouse_joystick_axis_from_delta(int16_t delta)
{
    /* Mouse motion is relative. Treat report velocity as stick deflection.
     * A one-mickey sensor jitter is a dead zone; 16 mickeys/report reaches
     * full travel. */
    if (delta >= -1 && delta <= 1)
        return 0;
    int32_t value = (int32_t)delta * 2048;
    if (value < -32768) value = -32768;
    if (value >  32767) value =  32767;
    return (int16_t)value;
}

static uint8_t mouse_joystick_buttons(uint8_t mouse_buttons)
{
    /* Keep the normal mouse buttons untouched, but swap them on the game
     * port: right mouse button is joystick button 1, left is button 2.
     * This prevents an ordinary left-click confirmation from also looking
     * like the primary joystick button. */
    return (uint8_t)(((mouse_buttons & 0x01u) << 1) |
                     ((mouse_buttons & 0x02u) >> 1));
}

static void mouse_joystick_event(int16_t dx, int16_t dy, uint8_t buttons)
{
    /* This function is called for a real mouse report.  Zero deltas are
     * meaningful: they are the report that returns the virtual stick to
     * centre after the physical mouse stops. */
    mouse_joystick_state.x = mouse_joystick_axis_from_delta(dx);
    mouse_joystick_state.y = mouse_joystick_axis_from_delta(dy);
    mouse_joystick_state.buttons = mouse_joystick_buttons(buttons);
    mouse_joystick_state.last_event_us = time_us_32();
}

static void mouse_joystick_set_digital(int x, int y, uint8_t buttons)
{
    mouse_joystick_state.x = x < 0 ? INT16_MIN : (x > 0 ? INT16_MAX : 0);
    mouse_joystick_state.y = y < 0 ? INT16_MIN : (y > 0 ? INT16_MAX : 0);
    mouse_joystick_state.buttons = buttons & 0x03u;
    mouse_joystick_state.last_event_us = time_us_32();
}

static void mouse_scale_delta(MouseScaleState *st, int16_t *dx, int16_t *dy)
{
    static const uint8_t num[9] = { 1, 1, 1, 2, 1, 3, 2, 3, 4 };
    static const uint8_t den[9] = { 4, 3, 2, 3, 1, 2, 1, 1, 1 };
    int setting = config_get_mouse_sensitivity();

    if (setting < 0 || setting > 8)
        setting = 4;
    if (st->setting != setting) {
        st->setting = setting;
        st->rem_x = st->rem_y = 0;
    }

    if (setting == 4)
        return;

    int32_t ax = st->rem_x + (int32_t)*dx * num[setting];
    int32_t ay = st->rem_y + (int32_t)*dy * num[setting];
    int32_t ox = ax / den[setting];
    int32_t oy = ay / den[setting];
    st->rem_x = ax - ox * den[setting];
    st->rem_y = ay - oy * den[setting];
    *dx = (int16_t)ox;
    *dy = (int16_t)oy;
}

/*
 * NumPad mouse motion.  Like a NES pad, a key is level-sensing, so motion is
 * paced by time, not by poll rate: one step every 20 ms.  A short press moves
 * one mickey (fine positioning); a held key speeds up after 100 ms by a
 * quarter mickey per step up to 8 mickeys per step, so the cursor crosses
 * a 640-pixel screen in about a second.  The common Mouse speed scaler is
 * applied afterwards, as for every other mouse source.
 */
#define NUMPAD_MOUSE_PERIOD_US 20000u
#define NUMPAD_MOUSE_HOLD      5
#define NUMPAD_MOUSE_STEP_MIN  4    /* quarter mickeys */
#define NUMPAD_MOUSE_STEP_MAX  32

static void numpad_mouse_tick(void)
{
    static uint64_t next_move_us = 0;
    static int step_q = NUMPAD_MOUSE_STEP_MIN;
    static int held_steps = 0;
    static uint8_t prev_buttons = 0;
    static MouseScaleState mouse_scale = { .setting = -1 };

    if (!pc || !pc->mouse)
        return;
    if (pc->paused) {
        /* Releases made while an OSD menu is open go to the menu, so forget
         * the held keys; a held button is released on the next tick. */
        memset(&numpad_mouse_keys, 0, sizeof(numpad_mouse_keys));
        return;
    }

    uint8_t bits = 0;
    for (int i = 0; i < 11; ++i)
        bits |= numpad_mouse_keys.held[i];
    if (!bits && !prev_buttons)
        return;

    int16_t dx = 0, dy = 0;
    if (bits & (NPM_LEFT | NPM_RIGHT | NPM_UP | NPM_DOWN)) {
        const uint64_t now = time_us_64();
        if (!next_move_us || now >= next_move_us) {
            if (++held_steps > NUMPAD_MOUSE_HOLD && step_q < NUMPAD_MOUSE_STEP_MAX)
                ++step_q;
            const int16_t n = (int16_t)(step_q / 4);
            if (bits & NPM_LEFT)  dx -= n;
            if (bits & NPM_RIGHT) dx += n;
            if (bits & NPM_UP)    dy -= n;
            if (bits & NPM_DOWN)  dy += n;
            next_move_us = now + NUMPAD_MOUSE_PERIOD_US;
        }
    } else {
        next_move_us = 0;
        held_steps = 0;
        step_q = NUMPAD_MOUSE_STEP_MIN;
    }

    pc_input_seen();
    uint8_t buttons = 0;
    if (bits & NPM_BTN_L) buttons |= 0x01;
    if (bits & NPM_BTN_R) buttons |= 0x02;

    if ((dx || dy || buttons != prev_buttons) &&
        config_get_mouse_joystick() != MOUSE_JOYSTICK_ONLY) {
        mouse_scale_delta(&mouse_scale, &dx, &dy);
        ps2_mouse_event(pc->mouse, dx, dy, 0, buttons);
    }
    prev_buttons = buttons;
}

static void poll_keyboard(void) {
    int is_down, keycode;

#ifdef BOARD_HAS_PS2
    // Drain PS/2 events. Raw PS/2 input is serviced by the core0 timer.
    while (ps2kbd_get_key(&is_down, &keycode)) {
        pc_input_seen();
        if (process_keycode(is_down, keycode)) {
            if (pc && pc->kbd) {
                ps2_put_keycode(pc->kbd, is_down, keycode);
            }
        }
    }

#ifndef MURM_EXT_HOST
    // Poll PS/2 mouse when used either as a PC mouse or as a game-port stick.
    if (pc && (config_get_mouse() || config_get_mouse_joystick()) && !pc->paused) {
        int16_t dx, dy;
        int8_t dz;
        uint8_t buttons;
        bool mouse_event = ps2_mouse_get_state(&dx, &dy, &dz, &buttons);
        const int mouse_joy_mode = config_get_mouse_joystick();
        static MouseScaleState mouse_scale = { .setting = -1 };
        if (mouse_event) pc_input_seen();
        int16_t my = config_get_mouse_invert_y() ? -dy : dy;
        if (mouse_event && mouse_joy_mode != MOUSE_JOYSTICK_DISABLED)
            mouse_joystick_event(dx, my, buttons);
        if (mouse_event)
            mouse_scale_delta(&mouse_scale, &dx, &my);
        if (mouse_event && config_get_mouse() && pc->mouse &&
            mouse_joy_mode != MOUSE_JOYSTICK_ONLY)
            ps2_mouse_event(pc->mouse, dx, my, dz, buttons);
    }
#endif // !MURM_EXT_HOST
#endif // BOARD_HAS_PS2

#ifdef USB_HID_ENABLED
    // Poll USB keyboard
    usbkbd_tick();

    while (usbkbd_get_key(&is_down, &keycode)) {
        pc_input_seen();
        if (process_keycode(is_down, keycode)) {
            if (pc && pc->kbd) {
                ps2_put_keycode(pc->kbd, is_down, keycode);
            }
        }
    }

    // Poll USB mouse when used either as a PC mouse or as a game-port stick.
    if (pc && (config_get_mouse() || config_get_mouse_joystick()) && !pc->paused) {
        int16_t dx, dy;
        int8_t dz;
        uint8_t buttons;
        if (usbmouse_get_event(&dx, &dy, &dz, &buttons)) {
            pc_input_seen();
            const int mouse_joy_mode = config_get_mouse_joystick();
            static MouseScaleState mouse_scale = { .setting = -1 };
            if (mouse_joy_mode != MOUSE_JOYSTICK_DISABLED)
                mouse_joystick_event(dx, dy, buttons);
            mouse_scale_delta(&mouse_scale, &dx, &dy);
            if (config_get_mouse() && pc->mouse &&
                mouse_joy_mode != MOUSE_JOYSTICK_ONLY)
                ps2_mouse_event(pc->mouse, dx, dy, dz, buttons);
        }
    }
#endif

    /*
     * NES gamepad -> DOS analog joystick (game port at 0x201).
     *
     * The pad is read every poll rather than only when it moves: the game
     * port is level-sensing, not event-driven, so the emulated stick has
     * to hold its position for as long as the button is held.
     */
#ifdef NESPAD_GPIO_CLK
    if (config_get_nes_joystick() || config_get_nes_mouse()) {
        nespad_poll();
        if (nespad_state | nespad_state2) pc_input_seen();
    }
    if (pc && !pc->paused && config_get_nes_joystick()) {
        const uint32_t pad1 = nespad_state;
        const uint32_t pad2 = nespad_state2;
        int ax = 0, ay = 0, bx = 0, by = 0;
        uint8_t ab = 0, bb = 0;

        if (pad1 & DPAD_LEFT)  ax = -1;
        if (pad1 & DPAD_RIGHT) ax =  1;
        if (pad1 & DPAD_UP)    ay = -1;
        if (pad1 & DPAD_DOWN)  ay =  1;
        if (pad1 & (DPAD_A | DPAD_Y)) ab |= 0x01;
        if (pad1 & (DPAD_B | DPAD_X)) ab |= 0x02;

        if (pad2 & DPAD_LEFT)  bx = -1;
        if (pad2 & DPAD_RIGHT) bx =  1;
        if (pad2 & DPAD_UP)    by = -1;
        if (pad2 & DPAD_DOWN)  by =  1;
        if (pad2 & (DPAD_A | DPAD_Y)) bb |= 0x01;
        if (pad2 & (DPAD_B | DPAD_X)) bb |= 0x02;

        /* The second DATA line is a real second physical port, not an alias
         * of joystick A. With NES joystick mode enabled both hardware ports
         * are exposed as DOS joystick A/B; an idle pad legitimately has a
         * zero state, so state==0 cannot be used as presence detection. */
        gameport_set_pair(ax, ay, ab, 1, bx, by, bb);
    }
#endif

#ifdef USB_HID_ENABLED
    /* USB gamepad -> the same emulated game port. Checked after the NES
     * pad so that on boards with both, whichever is actually moving
     * wins the last word each poll. */
    if (pc && !pc->paused && config_get_usb_joystick() && usbgamepad_connected()) {
        int ax = 0, ay = 0, bx = 0, by = 0;
        uint8_t ab = 0, bb = 0;
        (void)usbgamepad_get(0, &ax, &ay, &ab);
        const int b_present = usbgamepad_get(1, &bx, &by, &bb);
        if (ax | ay | bx | by | ab | bb) pc_input_seen();
        gameport_set_pair(ax, ay, ab, b_present, bx, by, bb);
    }
#endif

    // NES gamepad -> mouse emulation (if enabled and gamepad pins defined)
#ifdef NESPAD_GPIO_CLK
    if (pc && pc->mouse && !pc->paused && config_get_nes_mouse()) {
        static uint8_t prev_buttons = 0;
        static uint64_t next_move_us = 0;
        uint32_t pad = nespad_state;
        int16_t dx = 0, dy = 0;
        uint8_t buttons = 0;

        /*
         * A pad is level-sensing, unlike a real mouse which supplies motion
         * deltas at its own report rate.  Never turn one held D-pad direction
         * into one mickey per emulator poll: platform_poll() frequency follows
         * emulation speed and can be thousands of calls per second.
         *
         * 60 mickeys/s at 1x is deliberately just below the native INT 33h
         * default double-speed threshold (64 mickeys/s).  The common host
         * sensitivity scaler is applied afterwards, so 1/4x..4x still works.
         */
        const uint32_t move_mask = DPAD_LEFT | DPAD_RIGHT | DPAD_UP | DPAD_DOWN;
        if (pad & move_mask) {
            uint64_t now = time_us_64();
            if (!next_move_us || now >= next_move_us) {
                if (pad & DPAD_LEFT)  dx = -1;
                if (pad & DPAD_RIGHT) dx =  1;
                if (pad & DPAD_UP)    dy = -1;
                if (pad & DPAD_DOWN)  dy =  1;
                next_move_us = now + 16667u; /* ~60 Hz */
            }
        } else {
            next_move_us = 0;
        }

        // B = left button, A = right button
        if (pad & DPAD_B) buttons |= 0x01;  // left
        if (pad & DPAD_A) buttons |= 0x02;  // right

        /* When Mouse as Joystick is also enabled, duplicate the NES pad into
         * the game-port channel as a digital stick.  Keep the established
         * direct-joystick convention here: A = joystick button 1,
         * B = joystick button 2.  The mouse channel remains B=left, A=right. */
        const int mouse_joy_mode = config_get_mouse_joystick();
        if (mouse_joy_mode != MOUSE_JOYSTICK_DISABLED) {
            int jx = 0, jy = 0;
            uint8_t joy_buttons = 0;
            if (pad & DPAD_LEFT)  jx = -1;
            if (pad & DPAD_RIGHT) jx =  1;
            if (pad & DPAD_UP)    jy = -1;
            if (pad & DPAD_DOWN)  jy =  1;
            if (pad & DPAD_A)     joy_buttons |= 0x01u;
            if (pad & DPAD_B)     joy_buttons |= 0x02u;
            mouse_joystick_set_digital(jx, jy, joy_buttons);
        }

        // Button transitions stay immediate even between movement ticks.
        if ((dx || dy || buttons != prev_buttons) &&
            mouse_joy_mode != MOUSE_JOYSTICK_ONLY) {
            static MouseScaleState mouse_scale = { .setting = -1 };
            mouse_scale_delta(&mouse_scale, &dx, &dy);
            ps2_mouse_event(pc->mouse, dx, dy, 0, buttons);
        }
        prev_buttons = buttons;
    }
#endif

    /* Host mouse -> analog joystick translator.  A zero report centres it
     * immediately; mice that stop reporting after the last non-zero delta
     * are forced back to centre after 20 ms. */
    if (pc && !pc->paused &&
        config_get_mouse_joystick() != MOUSE_JOYSTICK_DISABLED) {
        if (!mouse_joystick_state.was_enabled) {
            mouse_joystick_state.x = 0;
            mouse_joystick_state.y = 0;
            mouse_joystick_state.buttons = 0;
            mouse_joystick_state.last_event_us = 0;
        }
        mouse_joystick_state.was_enabled = true;
        if (mouse_joystick_state.last_event_us &&
            (uint32_t)(time_us_32() - mouse_joystick_state.last_event_us) > 20000u) {
            mouse_joystick_state.x = 0;
            mouse_joystick_state.y = 0;
        }
        gameport_set_analog(mouse_joystick_state.x,
                            mouse_joystick_state.y,
                            mouse_joystick_state.buttons);
    } else {
        mouse_joystick_state.was_enabled = false;
    }

    numpad_mouse_tick();
}

//=============================================================================
// Platform Poll Callback
//=============================================================================

static void animate_modal_osd(void) {
    if (diskui_is_open()) {
        diskui_animate();
    } else if (settingsui_is_open()) {
        settingsui_animate();
    }
#ifdef MURM_EXT_HOST
    osd_present();
#endif
}

static void platform_poll(void *opaque) {
    (void)opaque;

    /*
     * platform_poll() is called from pc_step(), including the nested pc_step()
     * loops used by native FDOS/FCOM.  A native command processor can own the
     * C stack indefinitely, so main()'s outer loop is not guaranteed to run
     * while an OSD warning is visible.
     */
#ifdef DIAG_ENABLED
    diag_heartbeat();
#endif
    cpu_feature_warning_tick();
    video_notice_tick();
    poll_keyboard();
#if XLAT_LOG
    xlat_log_mark_service();
#endif
#if FAST16_STATS
    hang_dump_poll();
    fast16_stats_cache();
#endif
#ifdef MURM_EXT_HOST
    /* Native ELF/EZ code can yield here without returning to main(). Do
     * not return to the native caller while a modal menu owns VRAM. Also
     * keep pc_service_impl's DMA/device work outside the remote lease. */
    while (pc && pc->paused && !pc->reset_request &&
           !settingsui_restart_requested() &&
           (diskui_is_open() || settingsui_is_open() || video_notice_until_us) &&
           config_get_usb_mode() != USB_MODE_DEVICE) {
        animate_modal_osd();
        sleep_ms(16);
        video_notice_tick();
        poll_keyboard();
    }
#endif
    // VGA update is handled by Core 1, don't call here to avoid contention
    if (pc && pc->reset_request) {
        pc->reset_request = 0;
rst:
        watchdog_reboot(0, 0, 0);
        while (true);
    }
    /* Same reachability problem as above: the settings-UI restart request
       was also only checked in main()'s outer loop. */
    if (settingsui_restart_requested()) {
        settingsui_clear_restart();
        goto rst;
    }
}

#if XLAT
/* Only the built-in input poll and the no-op RP2350 redraw are audited.
 * Unknown callbacks and modal host work retain the old conservative rule. */
bool xlat_platform_callbacks_safe(const PC *p)
{
    return p->poll == platform_poll && p->redraw == vga_redraw &&
           !p->paused && !diskui_is_open() && !settingsui_is_open();
}
#endif

//=============================================================================
// Configuration Loading
//=============================================================================

static void configure_guest_ram(void) {
    // Guest RAM follows the usable PSRAM. The optional
    // Lo-tech EMS board reserves its fixed 2 MiB backing store at the top.
    // The modem's receive ring and the network driver are above both; what
    // they take must not cost a 4 MiB board its EMS.
    size_t modem_memory = 0;
    if (config.enable_serial && psram_usable_size() >= (1u << 20)) {
        modem_memory = USBSERIAL_RX_BUFFER_SIZE + NETDRV_MEMORY_SIZE;
        psram_reserve_top(modem_memory);
        uint8_t *const place = (uint8_t *)((uintptr_t)PSRAM_BASE_ADDR + psram_usable_size());
        usbserial_set_rx_buffer(place, USBSERIAL_RX_BUFFER_SIZE);
        netdrv_set_memory(place + USBSERIAL_RX_BUFFER_SIZE);
    }
    size_t detected_psram = psram_usable_size();
#if !defined(NO_PAGING)
    if (guest_ram_base == ram_pages)
        detected_psram = ega128_paging_active() ? EGA128_VIRTUAL_RAM_SIZE : ram_pages_size;
#endif
#if EMULATE_LTEMS
    if (detected_psram + modem_memory >= (4u << 20)) {
        config.mem_size = detected_psram - (2u << 20);
        ems_backing_linear_base = (uint32_t)config.mem_size;
#if !defined(NO_PAGING)
        if (guest_ram_base == ram_pages && ega128_paging_active())
            ems_select_paged_backend(ems_backing_linear_base);
        else
            ems_select_direct_backend(ems_backing_linear_base);
#else
        ems_select_direct_backend(ems_backing_linear_base);
#endif
    } else {
        config.mem_size = detected_psram;
        ems_backing_linear_base = 0;
    }
#else
    config.mem_size = detected_psram;
#endif
}

static void load_default_config(void) {
    memset(&config, 0, sizeof(config));
    config.vga_mem_size = (long)video_profile_vram_size();

    // CPU configuration
    /* config_save.c owns the user-visible defaults.  pc_new() consumes
       PCConfig before the two copies are synchronized below. */
    config.fpu = config_get_fpu();

    // Display configuration
    config.width = 640;
    config.height = 400;

    // BIOS files (relative to 386 directory on SD card)
    // NULL main BIOS means Native BIOS generated by bios_post().
    config.bios = NULL;
    config.vga_bios = "vgabios.bin";

    // No disks by default (set via INI file)
    for (int i = 0; i < 4; i++) {
        config.ata[i] = NULL;
        config.iscd[i] = 0;
    }
    config.raw_sd_hdd = RAW_SD_HDD_LAST;
    config.fdd[0] = NULL;
    config.fdd[1] = NULL;

    config.enable_serial = 0;
    config.vga_force_8dm = 0;
}

static int load_config_from_sd() {
    FIL fp;
    FRESULT res;
    DIR dir;
    FILINFO fno;

    // Debug: List 386 directory contents
    DBG_PRINT("Checking SD card contents...\n");
    res = f_opendir(&dir, CONFIG_BOARD_DIR);
    if (res == FR_OK) {
        DBG_PRINT("  " CONFIG_BOARD_DIR "/ directory found, contents:\n");
        while (f_readdir(&dir, &fno) == FR_OK && fno.fname[0] != 0) {
            DBG_PRINT("    %s%s (%lu bytes)\n",
                   fno.fname,
                   (fno.fattrib & AM_DIR) ? "/" : "",
                   (unsigned long)fno.fsize);
        }
        f_closedir(&dir);
    } else {
        DBG_PRINT("  " CONFIG_BOARD_DIR "/ directory not found (error %d)\n", res);
        // Try root directory
        res = f_opendir(&dir, "");
        if (res == FR_OK) {
            DBG_PRINT("  Root directory contents:\n");
            while (f_readdir(&dir, &fno) == FR_OK && fno.fname[0] != 0) {
                DBG_PRINT("    %s%s\n", fno.fname, (fno.fattrib & AM_DIR) ? "/" : "");
            }
            f_closedir(&dir);
        }
    }

    char path[256];
    snprintf(path, sizeof(path), "%s", CONFIG_FILE_PATH);

    res = f_open(&fp, path, FA_READ);
    if (res != FR_OK) {
        DBG_PRINT("Config file not found: %s (error %d)\n", path, res);
        return -1;
    }

    DBG_PRINT("Loading config: %s\n", path);

    // Read entire file
    FSIZE_t size = f_size(&fp);
    char *content = malloc(size + 1);
    if (!content) {
        f_close(&fp);
        return -1;
    }

    UINT bytes_read;
    res = f_read(&fp, content, size, &bytes_read);
    f_close(&fp);

    if (res != FR_OK) {
        free(content);
        return -1;
    }

    content[size] = '\0';

    // Parse INI content
    if (ini_parse_string(content, parse_conf_ini, &config) != 0) {
        printf("Failed to parse config\n");
        free(content);
        return -1;
    }

    // Also parse murm-286-specific settings
    ini_parse_string(content, parse_frank_386_ini, NULL);

    free(content);
    return 0;
}

//=============================================================================
// Clock Configuration
//=============================================================================

/*
 * Re-derive the console UART's baud divisors from the current clock.
 *
 * uart_init() computes them once, from whatever clk_peri happened to be
 * at the time — 150 MHz, straight out of the SDK's runtime init. Every
 * later set_sys_clock_khz() drags clk_peri with it and leaves those
 * divisors stale, so the console turns to line noise at exactly the
 * moment the firmware starts overclocking. On C2 the UART is the only
 * debug surface there is, and losing it one line into the boot makes the
 * board very hard to bring up.
 *
 * uart_set_baudrate() recomputes against the live clock, so calling it
 * after each clock change is all it takes. Cheap enough to be
 * unconditional.
 */
void console_reclock(void) {
#ifdef LIB_PICO_STDIO_UART
    uart_set_baudrate(uart_default, PICO_DEFAULT_UART_BAUD_RATE);
#endif
}

/*
 * Make sure the flash chip has its Quad Enable bit set.
 *
 * Winbond parts ship with QE=1. Some boards — Waveshare RP2350-PiZero
 * batches with Puya or XMC flash among them — ship with QE=0, which leaves
 * the flash's IO2/IO3 as WP#/HOLD# rather than data lines. With PSRAM on
 * the same QSPI bus such a board locks up or fails the PSRAM test as soon
 * as it is overclocked (frank-386 #6).
 *
 * QE is non-volatile, so this writes the status register at most once
 * in the chip's life: every later boot reads QE=1 and returns. Only
 * vendors whose QE is bit 1 of SR2, read with 0x35 and written with
 * 0x31, are touched — on e.g. Macronix 0x35 means "enter QPI" instead.
 *
 * The flash is unreadable while it rewrites a status register, so the
 * whole sequence — including the busy poll — runs from RAM with
 * interrupts off. Must run before core 1 is launched.
 *
 * Returns -1 if the vendor is not handled, 0 if QE was already set,
 * 1 if it was set now, and -2 if the write did not take.
 * Ported from rh1tech/frank-386 v1.06 (a1137cb, b786d42).
 */
/* Boot-only: lives in CORE0_STACK_EXT (copied from flash at the top of
 * main()), not in .data, so it costs no heap. */
static int __attribute__((noinline, section(".core0_stack_ext.flash_ensure_qe")))
flash_ensure_qe(uint8_t jedec[3]) {
    uint8_t tx[4], rx[4];

    tx[0] = 0x9F; tx[1] = 0; tx[2] = 0; tx[3] = 0;
    flash_do_cmd(tx, rx, 4);
    jedec[0] = rx[1];
    jedec[1] = rx[2];
    jedec[2] = rx[3];
    switch (rx[1]) {
    case 0xEF:  // Winbond
    case 0xC8:  // GigaDevice
    case 0x85:  // Puya
    case 0x68:  // Boya
    case 0x5E:  // Zbit
        break;
    case 0x20:  // XMC, but Micron uses 20h too and has no SR2 QE bit
        if (rx[2] != 0x40 && rx[2] != 0x70) return -1;  // XM25QH memory types
        break;
    default:
        return -1;
    }

    tx[0] = 0x35; tx[1] = 0;
    flash_do_cmd(tx, rx, 2);
    const uint8_t sr2 = rx[1];
    if (sr2 & 0x02) return 0;

    tx[0] = 0x06;                       // Write Enable
    flash_do_cmd(tx, rx, 1);
    tx[0] = 0x31; tx[1] = sr2 | 0x02;   // Write SR2, keep the other bits
    flash_do_cmd(tx, rx, 2);

    // Poll WIP. tW is 15 ms worst case; each poll is tens of us.
    for (int i = 0; i < 100000; i++) {
        tx[0] = 0x05; tx[1] = 0;
        flash_do_cmd(tx, rx, 2);
        if (!(rx[1] & 0x01)) break;
    }

    tx[0] = 0x35; tx[1] = 0;
    flash_do_cmd(tx, rx, 2);
    return (rx[1] & 0x02) ? 1 : -2;
}

static bool flash_known;        /* a vendor whose chips read on after EBh with mode A0h, and QE is set */
static void flash_qe_fixup(void) {
    uint8_t jedec[3];
    uint32_t irq = save_and_disable_interrupts();
    int r = flash_ensure_qe(jedec);
    restore_interrupts(irq);
    const uint8_t mfr = jedec[0];
    flash_known = r >= 0;
#ifndef NO_PAGING
    if (mfr != 0 && mfr != 0xffu)
        ez_flash_set_jedec_capacity(jedec[2]);
#endif

    if (r == 1)
        printf("Flash (JEDEC %02X): Quad Enable bit was off, now set\n", mfr);
    else if (r == -2)
        printf("WARNING: flash (JEDEC %02X) did not accept the Quad Enable bit\n", mfr);
    else
        DBG_PRINT("Flash JEDEC %02X: QE %s\n", mfr, r == 0 ? "set" : "not checked");
}

static uint32_t boot_flash_rxdelay;
static uint32_t boot_flash_mhz;

// Flash timing configuration for overclocking
void __no_inline_not_in_flash_func(set_flash_timings)(int cpu_mhz, int cfg_flash) {
    if (cfg_flash <= 0 || cfg_flash > cpu_mhz)
        cfg_flash = FLASH_MAX_FREQ_MHZ;

    const uint32_t clock_hz = (uint32_t)cpu_mhz * 1000000u;
    const uint32_t max_flash_freq = (uint32_t)cfg_flash * 1000000u;
    uint32_t divisor = (clock_hz + max_flash_freq - (max_flash_freq >> 4) - 1) / max_flash_freq;
    if (divisor <= 1u)
        divisor = cpu_mhz >= 166 ? 2u : 1u;

    /* CLKDIV encodes 256 with zero. */
    const uint32_t clkdiv_mask = QMI_M0_TIMING_CLKDIV_BITS >> QMI_M0_TIMING_CLKDIV_LSB;
    if (divisor > clkdiv_mask)
        divisor = clkdiv_mask + 1u;

    uint32_t rxdelay = divisor;
    if (clock_hz / divisor > 100000000u && cpu_mhz >= 166)
        ++rxdelay;

    /* FRANK DOS 15dc29b: scale the ROM delay when the legacy value
     * exceeds the three-bit field (e.g. divider 8 at 504/66 MHz). */
    const uint32_t max_rxdelay = QMI_M0_TIMING_RXDELAY_BITS >> QMI_M0_TIMING_RXDELAY_LSB;
    if (rxdelay > max_rxdelay) {
        rxdelay = boot_flash_mhz && boot_flash_rxdelay
                ? (boot_flash_rxdelay * (uint32_t)cpu_mhz + boot_flash_mhz - 1u) / boot_flash_mhz
                : max_rxdelay;
        if (rxdelay > max_rxdelay)
            rxdelay = max_rxdelay;
    }

    qmi_hw->m[0].timing = 0x60007000u |
                        (rxdelay << QMI_M0_TIMING_RXDELAY_LSB) |
                        ((divisor & clkdiv_mask) << QMI_M0_TIMING_CLKDIV_LSB);
}

static void configure_clocks(void) {
#if CPU_CLOCK_MHZ > 252
    // Overclock: disable voltage limit and set higher voltage
    DBG_PRINT("Configuring overclock: %d MHz @ %s\n", CPU_CLOCK_MHZ,
           CPU_CLOCK_MHZ >= 504 ? "1.65V" :
           CPU_CLOCK_MHZ >= 378 ? "1.60V" : "1.50V");

    vreg_disable_voltage_limit();
    vreg_set_voltage(CPU_VOLTAGE);
    current_vreg_mv = vreg_to_mv(CPU_VOLTAGE);
    sleep_ms(100);  // Stabilization delay

    // Configure flash timing BEFORE changing clock
    set_flash_timings(CPU_CLOCK_MHZ, FLASH_MAX_FREQ_MHZ);
#endif

    // Set system clock
    set_sys_clock_khz(CPU_CLOCK_MHZ * 1000, false);
    console_reclock();

    DBG_PRINT("System clock: %lu MHz\n", clock_get_hz(clk_sys) / 1000000);
}

/**
 * Get voltage for CPU frequency
 */
static enum vreg_voltage get_voltage_for_freq(int mhz) {
    int v = config_get_voltage();
    if (v >= 0) return (enum vreg_voltage)v;  /* user override */
    /* auto: safe defaults per frequency */
    if (mhz > 504) return VREG_VOLTAGE_1_65;
    if (mhz >= 378) return VREG_VOLTAGE_1_60;
    return VREG_VOLTAGE_1_50;
}

/**
 * Reconfigure clocks at runtime based on INI settings.
 * This function MUST run from RAM, not flash. Core 1 waits in core1_entry()
 * and is held there where flash cannot be read or changes its timing.
 */
static void __no_inline_not_in_flash_func(reconfigure_clocks)(int cpu_mhz, int psram_mhz, uint psram_pin, int cfg_flash) {
    int current_mhz = clock_get_hz(clk_sys) / 1000000;

    DBG_PRINT("Reconfiguring clocks: %d MHz -> %d MHz, PSRAM: %d MHz, FLASH: %d\n",
              current_mhz, cpu_mhz, psram_mhz, cfg_flash);

    enum vreg_voltage new_voltage = get_voltage_for_freq(cpu_mhz);
    uint16_t new_vreg_mv = vreg_to_mv(new_voltage);

    // Only change system clock if CPU frequency actually differs.
    // Unnecessary PLL reconfiguration disrupts PIO timing (HDMI, audio).
    if (cpu_mhz != current_mhz) {
        bool lowering = (cpu_mhz < current_mhz);

        if (lowering) {
            // LOWERING: clock first, then voltage (safe order)
            qspi_hold();
            set_flash_timings(cpu_mhz, cfg_flash);
            qspi_release();
            set_sys_clock_khz(cpu_mhz * 1000, false);
            sleep_ms(10);
            vreg_set_voltage(new_voltage);
            current_vreg_mv = vreg_to_mv(new_voltage);
        } else {
            // RAISING: voltage first, then clock (safe order)
            vreg_disable_voltage_limit();
            vreg_set_voltage(new_voltage);
            current_vreg_mv = vreg_to_mv(new_voltage);
            sleep_ms(50);  // Stabilization delay
            qspi_hold();
            set_flash_timings(cpu_mhz, cfg_flash);
            qspi_release();
            set_sys_clock_khz(cpu_mhz * 1000, false);
        }
        console_reclock();
#ifdef BOARD_HAS_PS2
        ps2_reclock();
#endif
#ifdef NESPAD_GPIO_CLK
        nespad_reclock(clock_get_hz(clk_sys) / 1000);
#endif
    } else if (current_vreg_mv != new_vreg_mv) {
        // Frequency may be pinned by HDMI at 504 MHz while voltage is still
        // user-selectable. Apply a voltage-only change without touching PLLs.
        vreg_disable_voltage_limit();
        vreg_set_voltage(new_voltage);
        current_vreg_mv = new_vreg_mv;
        sleep_ms(50);
    }

    // Re-initialize PSRAM with the new frequency
    qspi_hold();
    psram_init_with_freq(psram_pin, psram_mhz);
    qspi_release();

    // Recalculate VGA PIO clock divider (vga_hw_init ran before this call)
    vga_hw_reclock();

    DBG_PRINT("Clock reconfiguration complete: %lu MHz\n", clock_get_hz(clk_sys) / 1000000);
}

//=============================================================================
// Hardware Initialization
//=============================================================================
static void core1_entry(void);

/*
 * Boot-time physical video override.  Input is already initialized here but
 * video is not: held V / SELECT+B selects VGA, held H / SELECT+A selects HDMI.
 * Wait for USB enumeration and the initial keyboard report, including
 * keyboards behind a hub. Keep the original PS/2-only boot window.
 * VGA wins if conflicting commands are held at the same time.
 */
static void detect_boot_video_override(void)
{
    enum {
        HOST_KEY_H = 35, HOST_KEY_V = 47,
        USB_HID_KEY_H = 0x0B, USB_HID_KEY_V = 0x19, USB_HID_KEY_DELETE = 0x4C
    };
    bool force_vga = false;
    bool force_hdmi = false;
#ifdef USB_HID_ENABLED
    const uint32_t started_ms = time_us_32() / 1000u;
    bool usb_report_seen = false;
    /* After Win+F10 to USB DEVICE no keyboard can enumerate on that port
     * (config.ini is not read yet): only the PS/2 window. */
    const bool usb_device_boot = watchdog_caused_reboot() &&
                                 watchdog_hw->scratch[3] == BOOT_USB_DEVICE_MAGIC;
    watchdog_hw->scratch[3] = 0u;
    absolute_time_t deadline = make_timeout_time_ms(usb_device_boot ? 500 : 2500);
#else
    absolute_time_t deadline = make_timeout_time_ms(500);
#endif

    while (!time_reached(deadline)) {
        int is_down, keycode;

#ifdef BOARD_HAS_PS2
        ps2kbd_tick();
        while (ps2kbd_get_key(&is_down, &keycode)) {
            if (!is_down)
                continue;
            if (keycode == HOST_KEY_V)
                force_vga = true;
            else if (keycode == HOST_KEY_H)
                force_hdmi = true;
            else if (keycode == HOST_KEY_DELETE)
                config_safe_setup = true;
        }
#endif

#ifdef USB_HID_ENABLED
        usbhid_task();
        uint8_t hid_keycode;
        int down;
        while (usbhid_get_key_action(&hid_keycode, &down)) {
            if (!down)
                continue;
            if (hid_keycode == USB_HID_KEY_V)
                force_vga = true;
            else if (hid_keycode == USB_HID_KEY_H)
                force_hdmi = true;
            else if (hid_keycode == USB_HID_KEY_DELETE)
                config_safe_setup = true;
        }
        /* The queue contains transitions; also inspect the actual state in
         * the latest keyboard report (e.g. DEL held before enumeration). */
        if (usbhid_keyboard_report_seen()) {
            if (!usb_report_seen) {
                usb_report_seen = true;
                DBG_PRINT("Boot USB: first keyboard report at %lu ms, DEL=%d\n",
                          (unsigned long)(time_us_32() / 1000u - started_ms),
                          usbhid_key_held(USB_HID_KEY_DELETE));
            }
            if (usbhid_key_held(USB_HID_KEY_V)) force_vga = true;
            if (usbhid_key_held(USB_HID_KEY_H)) force_hdmi = true;
            if (usbhid_key_held(USB_HID_KEY_DELETE)) config_safe_setup = true;
        }
#endif

#ifdef NESPAD_GPIO_CLK
        nespad_read();
        {
            const uint32_t pad = nespad_state | nespad_state2;
            if (pad == (DPAD_SELECT | DPAD_B))
                force_vga = true;
            if (pad == (DPAD_SELECT | DPAD_A))
                force_hdmi = true;
        }
#endif
        sleep_ms(1);
    }

#ifdef USB_HID_ENABLED
    DBG_PRINT("Boot USB: keyboard=%d report=%d safe_setup=%d\n",
              usbhid_keyboard_connected(), usb_report_seen, config_safe_setup);
    (void)started_ms;
#endif
    if (force_vga)
        vga_hw_set_boot_output(true);
    else if (force_hdmi)
        vga_hw_set_boot_output(false);
}

static void wait_for_sd_card_func(void) {
    while (true) {
#ifdef MURM_EXT_HOST
        boot_error_mirror();
#endif
        sleep_ms(100);
        FRESULT res = f_mount(&fatfs, "", 1);
        if (res == FR_OK)
            hard_reboot();
    }
    __unreachable();
}

/* No guest or saved hardware parameters are applied on this path. */
static void __attribute__((noreturn)) run_safe_setup(void) {
    boot_watch_end();
    if (!config_ensure_data_dir() || !config_safe_load()) {
        show_error_screen(" Safe Setup ", "Could not read configuration.",
                          "Check SD card and restart.", boot_halt_func);
        hard_reboot();
    }
    osd_init();
    settingsui_init();
    settingsui_open();

    while (settingsui_is_open()) {
        int down, key;
#ifdef BOARD_HAS_PS2
        ps2kbd_tick();
        while (settingsui_is_open() && ps2kbd_get_key(&down, &key))
            settingsui_handle_key(key, down);
#endif
#ifdef USB_HID_ENABLED
        usbkbd_tick();
        while (settingsui_is_open() && usbkbd_get_key(&down, &key))
            settingsui_handle_key(key, down);
#endif
        if (settingsui_is_open())
            settingsui_animate();
        sleep_ms(10);
    }
    hard_reboot();
}

/* The clocks of flash and PSRAM from config.ini, which is read later: flash
 * cannot change its clock once core 1 runs, unless that of the CPU does. */
static int memory_clocks_ini(void *user, const char *section, const char *name, const char *value) {
    int *const mhz = user;
    if (strcmp(section, "murm-286") != 0 && strcmp(section, "murm386") != 0) return 1;
    if (strcmp(name, "flash_max_freq") == 0) mhz[0] = atoi(value);
    else if (strcmp(name, "psram_max_freq") == 0) mhz[1] = atoi(value);
    return 1;
}
static void tune_memory_clocks(void) {
#ifndef PIN_CLOCKS
    int mhz[2] = { 0, 0 };              /* the highest; 0: automatic */
    FIL fp;
    if (f_open(&fp, CONFIG_FILE_PATH, FA_READ) == FR_OK) {
        const FSIZE_t size = f_size(&fp);
        char *const content = malloc(size + 1);
        UINT bytes_read;
        if (content && f_read(&fp, content, size, &bytes_read) == FR_OK) {
            content[bytes_read] = '\0';
            ini_parse_string(content, memory_clocks_ini, mhz);
        }
        free(content);
        f_close(&fp);
    }
    config_clock_trial(mhz);
    qspi_tune(mhz[0], mhz[1]);
#endif
}

#if BOOT_WATCH
/* After a start that stopped: no more of the hardware than the picture needs */
static void show_stopped_start(void) {
    char what[56], how[56];
    if (!boot_watch_failed(what, how)) return;
    boot_watch_step(BOOT_REPORT);
    configure_clocks();
    multicore_launch_core1(core1_entry);
    while (!vga_initialized)
        qspi_yield();
    show_error_screen(" Start Error ", what, how, boot_halt_func);
}
#endif

/* VGA512 needs QSPI guest RAM. The SRAM layout of VGA256 is the same;
 * config.ini keeps the choice. */
static void video_profile_without_vga512(void)
{
    if (video_profile_is_vga512() && !video_profile_vga512_available())
        video_profile_set(VIDEO_ADAPTER_VGA256);
}

static bool init_hardware(void) {
#if BOOT_WATCH
    show_stopped_start();
#endif
    boot_watch_step(BOOT_FLASH);

    // Before the overclock and before PSRAM: on flash shipped with QE=0
    // both fail (see flash_ensure_qe)
    flash_qe_fixup();

    // Configure clocks (including overclock if enabled)
    boot_watch_step(BOOT_CLOCKS);
    configure_clocks();

    // Initialize PSRAM first
    boot_watch_step(BOOT_PSRAM);
    DBG_PRINT("Initializing PSRAM...\n");
    uint psram_pin = get_psram_pin();
    DBG_PRINT("  PSRAM CS pin: GPIO%d\n", psram_pin);
    psram_init(psram_pin);
    size_t early_psram = psram_detect_size();
    uint8_t psram_mfid = 0, psram_kgd = 0;

    /* The plain init above is the sequence every board booted with before.
     * Only when it found nothing: bring the part to a known state (leave
     * QPI, software reset), read its ID and try again (frank-386 #6). */
    if (early_psram < (1u << 20)) {
        printf("PSRAM not detected (read back %08lX), resetting the part\n",
               (unsigned long)psram_probe_readback());
        psram_reset_init(psram_pin);
        psram_get_id(&psram_mfid, &psram_kgd);
        DBG_PRINT("  PSRAM ID: MF %02X KGD %02X%s\n", psram_mfid, psram_kgd,
                  psram_kgd == 0x5D ? "" : " (expected 5D: no PSRAM on this CS?)");
        early_psram = psram_detect_size();
    }

    /* Some boards' PSRAM does not hold the configured clock with the
     * default sampling delay (frank-386 #6). Rather than fall back to SRAM,
     * step down until the part answers, and keep that as a cap for every
     * later re-init (config.ini clocks, HDMI boost). */
    static const int psram_fallback_mhz[] = { 84, 66, 33 };
    for (unsigned i = 0; early_psram < (1u << 20) && i < count_of(psram_fallback_mhz); i++) {
        if (psram_fallback_mhz[i] >= PSRAM_MAX_FREQ_MHZ) continue;
        printf("PSRAM not detected (read back %08lX), retrying at %d MHz\n",
               (unsigned long)psram_probe_readback(), psram_fallback_mhz[i]);
        psram_init_with_freq(psram_pin, psram_fallback_mhz[i]);
        early_psram = psram_detect_size();
        if (early_psram >= (1u << 20)) {
            psram_set_freq_cap(psram_fallback_mhz[i]);
            printf("WARNING: PSRAM only works at %d MHz or below on this board\n",
                   psram_fallback_mhz[i]);
        }
    }
#ifdef BOARD_PC
    /* The PC layout covers two boards: a Pico 2 in the PICO-PC carrier and
     * the Olimex RP2350pc (RP2350B). Should the PSRAM not be on the pin
     * chosen above, try the other candidate before giving up. GPIO47 only
     * exists on the RP2350B, so the carrier's Pico 2 has nothing to try. */
    if (early_psram < (1u << 20) && board_is_rp2350pc()) {
        uint alt = (psram_pin == 8) ? 47 : 8;
        printf("PSRAM not found on GPIO%u, trying GPIO%u\n", psram_pin, alt);
        gpio_set_function(psram_pin, GPIO_FUNC_NULL);
        psram_set_freq_cap(0);
        psram_reset_init(alt);
        psram_get_id(&psram_mfid, &psram_kgd);
        DBG_PRINT("  PSRAM ID on GPIO%u: MF %02X KGD %02X\n", alt, psram_mfid, psram_kgd);
        early_psram = psram_detect_size();
        if (early_psram >= (1u << 20)) {
            psram_pin = alt;
            psram_cs_override = (int)alt;
            printf("PSRAM found on GPIO%u\n", alt);
        } else {
            // Leave the original CS selected, as before this probe
            gpio_set_function(alt, GPIO_FUNC_NULL);
            psram_init_with_freq(psram_pin, PSRAM_MAX_FREQ_MHZ);
        }
    }
#endif
    if (early_psram < (1u << 20))
        printf("QSPI PSRAM not detected (ID %02X/%02X, read back %08lX)\n",
               psram_mfid, psram_kgd, (unsigned long)psram_probe_readback());

    /* Probe PSRAM before video as before, but do not stop here: the error OSD
     * can only be shown after the video core has completed initialization.
     * Full/cached capacity handling remains below, after clock configuration. */
    bool psram_missing = early_psram < (1u << 20);
    early_psram_missing = psram_missing;
    __dmb();

#if !defined(NO_PAGING)
    if (psram_missing) {
        guest_ram_base = ram_pages;
        printf("PSRAM not detected; using %u KiB SRAM guest-RAM fallback\n", (unsigned)(ram_pages_size >> 10));
    } else {
        guest_ram_base = (uint8_t *)PSRAM_BASE_ADDR;
        ega128_select_direct_backend();
    }
#else
    if (psram_missing)
        printf("ERROR: PSRAM not detected or smaller than 1 MiB!\n");
#endif

#ifdef BOARD_HAS_PS2
    // Initialize physical input before video so boot-time video override can use it.
    boot_watch_step(BOOT_PS2);
    DBG_PRINT("Initializing PS/2 (unified driver)...\n");
    if (board_is_rp2350pc()) {
        DBG_PRINT("Olimex RP2350pc: no PS/2 port, skipping PS/2\n");
    } else {
        DBG_PRINT("  Keyboard CLK: GPIO%d, DATA: GPIO%d\n", PS2_PIN_CLK, PS2_PIN_DATA);
#ifdef MURM_EXT_HOST
        if (!ps2_kbd_pio_init(PIO_PS2KBD, PS2_PIN_CLK)) {
            printf("WARNING: PS/2 keyboard PIO init failed\n");
        }
        ps2kbd_init();
#else
        DBG_PRINT("  Mouse    CLK: GPIO%d, DATA: GPIO%d\n", PS2_MOUSE_CLK, PS2_MOUSE_DATA);
        if (!ps2_init(PIO_PS2KBD, PS2_PIN_CLK, PS2_MOUSE_CLK)) {
            printf("WARNING: PS/2 PIO init failed\n");
        }
        ps2kbd_init();
        ps2_mouse_init_device();
#endif
    }
#else
    DBG_PRINT("PS/2 not present on this board; USB HID is the only input\n");
#endif

#ifdef USB_HID_ENABLED
    // config.ini is not available yet: start HOST unconditionally for early keyboard input.
    boot_watch_step(BOOT_USB);
    DBG_PRINT("Initializing early USB HID host...\n");
    usbkbd_early_host_init();
#endif

#ifdef NESPAD_GPIO_CLK
    if (board_is_rp2350pc()) {
        // GPIO9, the pad's latch on the PICO-PC, is the SD chip select here
        DBG_PRINT("Olimex RP2350pc: skipping NES gamepad (pins in use)\n");
    } else {
        boot_watch_step(BOOT_GAMEPAD);
        DBG_PRINT("Initializing NES gamepad...\n");
        DBG_PRINT("  CLK: GPIO%d, DATA: GPIO%d, LATCH: GPIO%d\n",
                  NESPAD_GPIO_CLK, NESPAD_GPIO_DATA, NESPAD_GPIO_LATCH);
        if (nespad_begin(clock_get_hz(clk_sys) / 1000,
                         NESPAD_GPIO_CLK, NESPAD_GPIO_DATA, NESPAD_GPIO_LATCH)) {
            DBG_PRINT("  NES gamepad initialized\n");
        } else {
            DBG_PRINT("  NES gamepad init failed (PIO unavailable)\n");
        }
    }
#endif

    boot_watch_step(BOOT_KEYS);
    detect_boot_video_override();

    // Initialize SD card
    DBG_PRINT("Initializing SD card...\n");
    DBG_PRINT("  SCK GPIO%d, MOSI GPIO%d, MISO GPIO%d, CS GPIO%d%s\n",
              SDCARD_PIN_SPI0_SCK, SDCARD_PIN_SPI0_MOSI, SDCARD_PIN_SPI0_MISO,
              SDCARD_PIN_SPI0_CS, board_is_rp2350pc() ? " (Olimex RP2350pc)" : "");
    boot_watch_step(BOOT_SD);
    FRESULT res = f_mount(&fatfs, "", 1);
    boot_watch_step(BOOT_FILES);
    if (res == FR_OK) {
        f_mkdir("tmp"); // to avoid it on any action
        config_safe_recover();
    }
    if (res == FR_OK && !config_safe_setup) {
        FIL fp;
        // just early stiky mark:
        if (f_open(&fp, CONFIG_BOARD_DIR "/force_vga", FA_READ) == FR_OK) {
            vga_hw_set_boot_output(true);
            f_close(&fp);
        }
        else if (f_open(&fp, CONFIG_BOARD_DIR "/force_dvi", FA_READ) == FR_OK) {
            vga_hw_set_boot_output(false);
            f_close(&fp);
        }
#if defined(M2P2_HSTX_AUDIO)
        if (f_open(&fp, CONFIG_BOARD_DIR "/force_hdmi_audio", FA_READ) == FR_OK) {
            audio_set_boot_output(AUDIO_OUTPUT_HDMI);
            f_close(&fp);
        }
        else
#endif
#if HAS_AUDIO_HWAY
        if (f_open(&fp, CONFIG_BOARD_DIR "/force_hway8930", FA_READ) == FR_OK) {
            audio_set_boot_output(AUDIO_OUTPUT_HWAY8930);
            f_close(&fp);
        }
        else if (f_open(&fp, CONFIG_BOARD_DIR "/force_hway", FA_READ) == FR_OK) {
            audio_set_boot_output(AUDIO_OUTPUT_HWAY);
            f_close(&fp);
        }
        else
#endif
#if HAS_AUDIO_I2S && HAS_AUDIO_PWM
        if (f_open(&fp, CONFIG_BOARD_DIR "/force_i2s", FA_READ) == FR_OK) {
            audio_set_boot_output(AUDIO_OUTPUT_I2S);
            f_close(&fp);
        }
        else if (f_open(&fp, CONFIG_BOARD_DIR "/force_pwm", FA_READ) == FR_OK) {
            audio_set_boot_output(AUDIO_OUTPUT_PWM);
            f_close(&fp);
        }
#elif HAS_AUDIO_I2S
        if (f_open(&fp, CONFIG_BOARD_DIR "/force_i2s", FA_READ) == FR_OK)
            f_close(&fp);
#elif HAS_AUDIO_PWM
        if (f_open(&fp, CONFIG_BOARD_DIR "/force_pwm", FA_READ) == FR_OK)
            f_close(&fp);
#endif
    }

    boot_watch_step(BOOT_TUNE);
    if (!config_safe_setup) {   // core 1 does not run yet
        if (res == FR_OK)
            tune_memory_clocks();
        if (flash_known && !qspi_short_reads())
            printf("Flash takes a command for each read\n");
    }

    // Initialize VGA early so we can show errors on screen
    boot_watch_step(BOOT_VIDEO);
    multicore_launch_core1(core1_entry);

    while (!vga_initialized)
        qspi_yield();   // core 1 may raise the clock for HDMI
    __dmb();

    if (config_safe_setup && res == FR_OK)
        run_safe_setup();

#if defined(NO_PAGING)
    if (psram_missing) {
#ifdef MURM_EXT_HOST
        ext_host_allow_start();
#endif
        show_error_screen(" PSRAM Error ",
                          "QSPI PSRAM not detected (>= 4 MB is required).",
                          "Try another build, with swap-file support.", boot_halt_func);
        __unreachable();
    }
#endif

    if (res != FR_OK) { // show sd-card error
#ifdef MURM_EXT_HOST
        ext_host_allow_start();
#endif
        char detail[32];
        if (res == FR_NOT_READY) {
            show_error_screen(" SD Card Error ",
                              "SD card not found or not ready.",
                              "Insert a card for automatic restart.", wait_for_sd_card_func);
            __unreachable();
        }
        if (res == FR_NO_FILESYSTEM) {
            show_error_screen(" SD Card Error ",
                              "SD card has no supported filesystem.",
                              "Format it as FAT and restart.", boot_halt_func);
            __unreachable();
        }

        snprintf(detail, sizeof(detail), "FatFS error code: %d", res);
        show_error_screen(" SD Card Error ", "Failed to mount SD card.", detail, boot_halt_func);
        __unreachable();
    }
    DBG_PRINT("  SD card mounted\n");

    // A fresh card is valid: create the per-CPU data directory on demand.
    if (!config_ensure_data_dir()) {
#ifdef MURM_EXT_HOST
        ext_host_allow_start();
#endif
        show_error_screen(" Directory Error ",
                          "Failed to create directory '" SD_DATA_DIR_SLASH "'.",
                          "Check SD card write protection/filesystem.", boot_halt_func);
        __unreachable();
    }
    DBG_PRINT("  " SD_DATA_DIR_SLASH " directory ready\n");

    // Load murm-286-specific hardware settings from INI
    boot_watch_step(BOOT_CONFIG);
    // This allows cpu_freq and psram_freq to be configured
    {
        FIL fp;
        char *content = NULL;

        if (f_open(&fp, CONFIG_FILE_PATH, FA_READ) == FR_OK) {
            FSIZE_t size = f_size(&fp);
            content = malloc(size + 1);
            if (content) {
                UINT bytes_read;
                if (f_read(&fp, content, size, &bytes_read) == FR_OK) {
                    content[bytes_read] = '\0';
                    // Parse just the [murm-286] section
                    ini_parse_string(content, parse_frank_386_ini, NULL);
                }
                free(content);
            }
            f_close(&fp);
            DBG_PRINT("  Loaded config.ini\n");
        } else {
//            show_warning_screen(" Warning ", "config.ini not found, using defaults.", 2000);
        }

        // Check if clock reconfiguration is needed
#if defined(M2P2_HSTX_AUDIO) || defined(MURM_EXT_HOST)
        // HSTX and the qualified EXT host use the fixed 504 MHz clk_sys.
        int cfg_cpu = CPU_CLOCK_MHZ;
#else
        int cfg_cpu = config_get_cpu_freq();
#endif
        int cfg_psram = config_get_psram_max_freq(), cfg_flash = FLASH_MAX_FREQ_MHZ;
        if (cfg_psram <= 0 || cfg_psram > PSRAM_MAX_FREQ_MHZ) cfg_psram = PSRAM_MAX_FREQ_MHZ;
        // If HDMI boosted the clock (to 504 MHz for jitter-free TMDS),
        // keep it — only reconfigure PSRAM frequency.
        extern bool SELECT_VGA;
        int cur_mhz = clock_get_hz(clk_sys) / 1000000;
        if (!SELECT_VGA && cur_mhz > cfg_cpu) {
            cfg_cpu = cur_mhz;  // preserve HDMI-boosted clock
        }
        /* With the clock of now psram_use_tuned() sets what qspi_tune() found.
         * For another one its delays are wrong: the frequencies are kept. */
        if (cfg_cpu != cur_mhz && !config_safe_setup) {
            if (psram_tuned_mhz()) cfg_psram = psram_tuned_mhz();
            if (qmi_clock_mhz(0) > cfg_flash) cfg_flash = qmi_clock_mhz(0);
        }
#ifdef PIN_CLOCKS
        /* Ignore the SD card's cpu_freq/psram_freq so a clock-scaling
         * A/B actually varies the clock. config.ini raises this board to
         * 504 MHz, which would silently flatten every arm of the test. */
        (void)cfg_cpu; (void)cfg_flash;
        reconfigure_clocks(CPU_CLOCK_MHZ, PSRAM_MAX_FREQ_MHZ, psram_pin, FLASH_MAX_FREQ_MHZ);
        DBG_PRINT("  Clocks pinned to build settings: CPU %d, PSRAM %d\n",
                  CPU_CLOCK_MHZ, PSRAM_MAX_FREQ_MHZ);
#else
        if (cfg_cpu != CPU_CLOCK_MHZ || cfg_psram != PSRAM_MAX_FREQ_MHZ ||
            cfg_flash != FLASH_MAX_FREQ_MHZ ||
            current_vreg_mv != vreg_to_mv(get_voltage_for_freq(cfg_cpu))) {
            boot_watch_step(BOOT_RECLOCK);
            reconfigure_clocks(cfg_cpu, cfg_psram, psram_pin, cfg_flash);
        }
        if (!config_safe_setup) psram_use_tuned();
#endif
    }

#ifdef MURM_EXT_HOST
    ext_host_allow_start();
#endif
#ifdef USB_HID_ENABLED
    // HOST was started before config.ini for early keyboard input. Release the
    // controller now if the configured role is DEVICE; device init stays late.
    if (config_get_usb_mode() == USB_MODE_DEVICE)
        usbkbd_early_host_deinit();
#endif

    /* video= has now been parsed. Derive the selected VRAM/page-cache
     * partition before any guest paging backend is initialized. */
    video_profile_configure_memory();

    /* A real power-on follows the same reset-cause test as the welcome screen:
     * always redetect and fully POST-test PSRAM.  Warm/watchdog reboots may
     * reuse the previously tested capacity. */
    if (is_power_on_boot())
        config_invalidate_psram_test_cache_runtime();

    /* PSRAM capacity is stable hardware configuration.  Reuse the capacity
     * saved after a successful full POST test when it was tested at the
     * current PSRAM clock; otherwise detect it through the uncached XIP alias. */
    {
        int cached_mb = config_get_psram_size_mb();
        int cfg_psram = qmi_clock_mhz(1);
        int test_freq = config_get_psram_test_freq();
        size_t detected_psram;

        if (!psram_missing &&
            (cached_mb == 1 || cached_mb == 2 || cached_mb == 4 ||
             cached_mb == 8 || cached_mb == 16) &&
            test_freq == cfg_psram) {
            detected_psram = (size_t)cached_mb << 20;
            psram_set_detected_size(detected_psram);
            DBG_PRINT("  PSRAM cached: %d MiB (tested at %d MHz)\n",
                      cached_mb, test_freq);
        } else {
            detected_psram = psram_missing ? 0 : psram_detect_size();
            if (detected_psram < (1u << 20)) {
#if !defined(NO_PAGING)
                if (!ega128_paging_init()) {
                    printf("ERROR: guest-RAM paging backing store initialization failed!\n");
                    return false;
                }
                guest_ram_base = ram_pages;
                detected_psram = 0;
#else
                printf("ERROR: PSRAM not detected or smaller than 1 MiB!\n");
                return false;
#endif
            }
            DBG_PRINT("  PSRAM detected: %lu MiB\n",
                      (unsigned long)(detected_psram >> 20));
        }
    }

    video_profile_without_vga512();

    return true;
}

//=============================================================================
// Emulator Initialization
//=============================================================================

static bool init_emulator(void) {
    // Load configuration
    load_default_config();

    // Try to load config from SD card
    if (load_config_from_sd() != 0) {
        DBG_PRINT("Using default configuration\n");
    }
    video_profile_without_vga512();     /* (the profile was read again) */

#if defined(MIDI_GM_DLS)
    if (config_get_mpu401())
        gm_midi_load_sd();
#endif

    /* USB modem is an optional COM1 mapping and is meaningful only while
     * TinyUSB owns the connector in HOST mode. Resolve it before pc_new() so
     * native POST/BDA/equipment data describe the same hardware the guest sees. */
    config.enable_serial = config_get_usb_modem() &&
                           config_get_usb_mode() == USB_MODE_HOST;
    configure_guest_ram();

    /* init_hardware() already invalidates the PSRAM test cache on a real
     * power-on, but load_config_from_sd() above parses [murm-286] again and
     * restores psram_size/psram_test_freq from disk.  Drop only the runtime
     * copy again so the upcoming BIOS POST performs the full memory test.
     * Warm/watchdog reboots keep the saved cache and skip the test. */
    if (is_power_on_boot())
        config_invalidate_psram_test_cache_runtime();

    DBG_PRINT("\nEmulator configuration:\n");
    DBG_PRINT("  Memory: %ld MB\n", config.mem_size / (1024 * 1024));
    DBG_PRINT("  VGA Memory: %ld KB\n", config.vga_mem_size / 1024);
    DBG_PRINT("  CPU: 80386 (XRIP)\n");
    DBG_PRINT("  BIOS: %s\n", config.bios ? config.bios : "(none)");
    DBG_PRINT("  VGA BIOS: %s\n", config.vga_bios ? config.vga_bios : "(none)");
    DBG_PRINT("  Floppy A: %s\n", config.fdd[0] ? config.fdd[0] : "(none)");
    DBG_PRINT("  Floppy B: %s\n", config.fdd[1] ? config.fdd[1] : "(none)");

    size_t detected_psram = psram_detected_size();
    const size_t usable_psram = psram_usable_size();
    DBG_PRINT("  PSRAM detected: %lu KB; guest RAM: %lu KB\n",
              (unsigned long)(detected_psram / 1024),
              (unsigned long)(config.mem_size / 1024));

    /*
     * Direct-QSPI builds can use the currently unowned extended-memory tail as
     * an L2 FatFs cache.  config.mem_size already excludes the fixed LTEMS
     * backing store when EMM is enabled.  Keep the cache below both that guest
     * boundary and the fixed native-stack arena; XMS/native owners will raise
     * the reclaim floor dynamically as they consume PSRAM.
     */
#if defined(NO_PAGING)
    const bool direct_qspi_guest = true;
#else
    const bool direct_qspi_guest = !ega128_paging_active();
#endif
    size_t native_stack_top = fdos_native_stack_top(usable_psram, config.mem_size);
    if (direct_qspi_guest &&
        native_stack_top > FDOS_XMS_EMB_BASE_PHYS + ARM_ELF_NATIVE_STACK_ARENA_SIZE) {
        uintptr_t low = (uintptr_t)PSRAM_BASE_ADDR + FDOS_XMS_EMB_BASE_PHYS;
        uintptr_t high = (uintptr_t)PSRAM_BASE_ADDR + native_stack_top -
                         ARM_ELF_NATIVE_STACK_ARENA_SIZE;
        sdcard_enable_ff_qspi_cache((void *)low, (void *)high);
    }

#if REMOTE_MEM
    /* Claim a window of the slave's SRAM immediately above local RAM.
     * Measured at 89 cycles per access against 182 for the master's own
     * PSRAM, so this region is twice as fast as the memory below it.
     *
     * Done before pc_new() because it extends phys_mem_size, and that is
     * what lets load/store pass these addresses through to the
     * dispatch in pload/pstore. */
    {
        uint32_t rbytes = remote_mem_init((uint32_t)config.mem_size,
                                          REMOTE_MEM_BYTES);
        if (rbytes) {
            g_bench[5] = remote_mem_selftest();
            g_bench[4] = remote_mem_rtt();
            config.mem_size += rbytes;
            DBG_PRINT("  Remote tier: +%lu KB (total %ld MB)\n",
                      (unsigned long)(rbytes / 1024u),
                      config.mem_size / (1024 * 1024));
        } else {
            DBG_PRINT("  Remote tier unavailable; PSRAM only\n");
        }
    }
#endif

    /*
     * Bring up the slave's sector cache.
     *
     * Placed here, not in init_hardware(): the link's PIO divider is
     * derived from clk_sys when the state machines are configured, and
     * config.ini raises this board from 378 to 504 MHz during hardware
     * init. This is also the call site where the remote-memory tier was
     * known to work, which matters because an earlier placement inside
     * init_hardware() hung the boot.
     *
     * Harmless with no slave attached: the cache stays disabled and
     * every access goes to the card as before.
     */
    dc_init();

#ifdef USB_HID_ENABLED
    /* Freeze USB MSC presence at boot. The early HOST window above already
       pumps enumeration; allow a short final window for sticks behind hubs.
       A later hot-plug is deliberately not added to the BIOS HDD list, so DOS
       drive numbering cannot change underneath a running guest. */
    if (config_get_usb_mode() == USB_MODE_HOST) {
        usbmsc_host_wait_ready(500u);
        disk_set_raw_usb_hdd(usbmsc_host_sector_count());
        if (disk_raw_usb_hdd_enabled())
            DBG_PRINT("  USB BIOS disk: %lu sectors (appended)\n",
                      (unsigned long)usbmsc_host_sector_count());
    } else {
        disk_set_raw_usb_hdd(0);
    }
#endif

    // Create PC instance
    DBG_PRINT("\nCreating PC instance...\n");
    pc = pc_new(vga_redraw, platform_poll, NULL, NULL, &config);
    if (!pc) {
        printf("ERROR: Failed to create PC instance\n");
        return false;
    }

    // Give ISR direct access to VGA register state.
    // From this point the ISR reads cr[], ar[] at the right moment.
    vga_hw_set_vga_state(pc->vga);

    // Ensure emulator starts unpaused
    pc->paused = 0;

    // Initialize disk UI
    DBG_PRINT("Initializing Disk UI...\n");
    diskui_init();

    // Initialize settings UI
    DBG_PRINT("Initializing Settings UI...\n");
    settingsui_init();

    // Initialize config save module with current values from PCConfig
    // (these override INI values if not present in [murm-286] section)
    config_set_fpu(config.fpu);
    config_set_bios_file(config.bios);
    config_set_raw_sd_hdd(config.raw_sd_hdd);
    // Hardware settings are loaded from [murm-286] section via parse_frank_386_ini.
    // Re-apply Covox once so a saved Sound Master selection establishes its
    // I/O base and removes stale AdLib/SB conflicts from older configs.
    config_set_covox(config_get_covox());
    config_clear_changes();

    // Apply audio/mouse enable settings from config to PC instance
    // This allows disabling devices for performance improvement
    pc->pcspk_enabled = config_get_pcspeaker();
    pc->adlib_enabled = config_get_adlib();
    pc->sb16_enabled = config_get_soundblaster();
    pc->tandy_enabled = config_get_tandy() || video_profile_is_tga();
    pc->covox_enabled = config_get_covox();
    pc->mpu401_enabled = config_get_mpu401();
    pc->dss_enabled = config_get_dss();
    pc->mouse_enabled = config_get_mouse() || config_get_nes_mouse() ||
                        config_get_numpad_mouse();
    pc->joystick_enabled = config_get_nes_joystick() || config_get_usb_joystick() || config_get_mouse_joystick();
    gameport_set_button_swap(config_get_joystick_swap_buttons());
    DBG_PRINT("  Audio: PC Speaker=%d, Adlib=%d, SB16=%d, MPU401=%d, Tandy=%d, Covox=%d, DSS=%d, Mouse=%d\n",
              pc->pcspk_enabled, pc->adlib_enabled, pc->sb16_enabled, pc->mpu401_enabled,
              pc->tandy_enabled, pc->covox_enabled, pc->dss_enabled, pc->mouse_enabled);

    // Check external BIOS file exists before loading.
    // NULL/empty BIOS is the Native mode and is handled by bios_post().
    DBG_PRINT("Loading BIOS...\n");
    if (config.bios && config.bios[0]) {
        char bios_path[FF_LFN_BUF + 1 + sizeof(SD_DATA_DIR_SLASH)];
        FIL fp;
        if (strchr(config.bios, '/') || strchr(config.bios, '\\') ||
            (config.bios[0] && config.bios[1] == ':'))
            snprintf(bios_path, sizeof(bios_path), "%s", config.bios);
        else
            snprintf(bios_path, sizeof(bios_path), SD_DATA_DIR_SLASH "%s", config.bios);
        if (f_open(&fp, bios_path, FA_READ) != FR_OK) {
            char detail[64];
            snprintf(detail, sizeof(detail), "File: %s", bios_path);
            show_error_screen(" Missing BIOS ", "BIOS file not found.", detail, halt_func);
            __unreachable();
        }
        f_close(&fp);
    }

    // Select cold/warm native POST from the actual RP2350 reset cause.
    // bios_post() consumes the cold state after the first native POST.
    pc_set_cold_post_pending(is_power_on_boot());

    // Load BIOS and reset CPU
    load_bios_and_reset(pc);

    return true;
}

bool timer_callback(repeating_timer_t *rt);
void vga_hw_process_deferred(void);

static void __not_in_flash_func(default_tsr0)(void)
{
    i8254_update_irq(pc->pit);
    cmos_update_irq(pc->cmos);
}

static void __not_in_flash_func(default_tsr1)(void)
{
}

static tsr_callback_t tsr0_callback = default_tsr0;
static tsr_callback_t tsr1_callback = default_tsr1;

#ifdef MURM_EXT_HOST
static bool host_osd_callbacks_idle(void) {
    return __atomic_load_n(&tsr0_callback, __ATOMIC_ACQUIRE) == default_tsr0 &&
           __atomic_load_n(&tsr1_callback, __ATOMIC_ACQUIRE) == default_tsr1;
}

static void host_osd_arm(void) {
    /* Do not borrow the mirror with native IRQ callbacks installed, or
     * while USB MSC may own the SD card containing the local backup. */
    if (config_get_usb_mode() == USB_MODE_DEVICE ||
        !ext_host_osd_available() || !host_osd_callbacks_idle()) return;
    /* A synchronous read is also a Core 1 thread-context barrier: any
     * previously captured TSR1 callback must have returned by its ACK.
     * Recheck the callback pointers before borrowing any local bytes. */
    uint8_t unused;
    if (ext_host_vram_read(0, &unused, 1) && host_osd_callbacks_idle())
        osd_remote_arm();
}
#endif

#if XLAT
/* Once a native ISR has been installed, keep conservative validation for
 * the rest of the boot, even if that ISR unregisters itself. */
static bool xlat_native_isr_seen;
bool xlat_host_async_writers(void)
{
    return __atomic_load_n(&xlat_native_isr_seen, __ATOMIC_ACQUIRE);
}
#endif

tsr_callback_t __not_in_flash_func(set_tsr0_callback)(tsr_callback_t cb)
{
#if XLAT
    if (cb != default_tsr0)
        __atomic_store_n(&xlat_native_isr_seen, true, __ATOMIC_RELEASE);
#endif
    return __atomic_exchange_n(&tsr0_callback, cb, __ATOMIC_ACQ_REL);
}

tsr_callback_t __not_in_flash_func(set_tsr1_callback)(tsr_callback_t cb)
{
#if XLAT
    if (cb != default_tsr1)
        __atomic_store_n(&xlat_native_isr_seen, true, __ATOMIC_RELEASE);
#endif
    return __atomic_exchange_n(&tsr1_callback, cb, __ATOMIC_ACQ_REL);
}

#ifdef BOARD_HAS_PS2
#define PS2_TIMER_POLL_DIV (SOUND_FREQUENCY / 1000u)
static uint8_t ps2_timer_poll_div;
#endif

static bool __not_in_flash_func(timer_callback_core0)(repeating_timer_t *rt)
{
    (void)rt;
    tsr_callback_t cb = __atomic_load_n(&tsr0_callback, __ATOMIC_ACQUIRE);
    if (cb)
        cb();
#if defined(PICO_RP2350) && PICO_RP2350
    frank_pcm_app_tick();
#endif
    pc_audio_pump(pc);
    return true;
}

static bool __attribute__((noinline, noclone)) __not_in_flash_func(timer_callback0)(repeating_timer_t *rt) {
    timer_callback(rt);
#ifdef BOARD_HAS_PS2
    if (++ps2_timer_poll_div >= PS2_TIMER_POLL_DIV) {
        ps2_timer_poll_div = 0;
        if (ps2_kbd_has_data()) /* the decoder is in flash */
            ps2kbd_tick();
    }
#endif
    vga_hw_process_deferred();
    return true;
}

#if CORE0_DIRECT_PERIODIC
/* Both callbacks formerly used the default SDK alarm pool (core 0), even
 * though audio registered from core 1. Keep that execution context: device
 * state and native IRQ callbacks must not silently migrate to another core.
 * Claim one otherwise unused hardware alarm; the SDK keeps its own pool. */
#define TSR0_PERIOD_US (1000000u / 44100u)
#define TSR0_IDLE_US   1000u    /* the longest pause */
extern volatile unsigned char arm_native_app_depth;     /* fdos/task.c */
static volatile bool core0_periodic_direct;
static unsigned core0_periodic_alarm, core0_periodic_irq;
static uint32_t core0_periodic_mask;
static uint32_t core0_tsr_deadline, core0_audio_deadline;
static bool core0_audio_active;
static repeating_timer_t core0_audio_rt;

/* Writing a compare value already in the past would wait a full 32-bit
 * wrap. Re-read the raw clock after arming; on that race, disarm and pend
 * the IRQ in NVIC. The handler always tests deadlines, including on a
 * spurious pending IRQ, so neither race duplicates a callback. */
static inline __attribute__((always_inline)) void core0_periodic_arm(uint32_t deadline)
{
    timer_hw->alarm[core0_periodic_alarm] = deadline;
    if (periodic_due(timer_hw->timerawl, deadline)) {
        timer_hw->armed = core0_periodic_mask;
        irq_set_pending(core0_periodic_irq);
    }
}

/* Most of 45000 interrupts a second only looked at the clock. Without a
 * native program (its audio) and without other callbacks the next one comes
 * with the next IRQ 0. */
static inline __attribute__((always_inline)) uint32_t core0_tsr_next(uint32_t deadline)
{
    if (arm_native_app_depth || tsr0_callback != default_tsr0 || cmos_periodic(pc->cmos))
        return deadline + TSR0_PERIOD_US;
    const uint32_t idle = i8254_idle_us(pc->pit, TSR0_IDLE_US);
    return timer_hw->timerawl + (idle > 8u ? idle : 8u);
}

static void __not_in_flash_func(core0_periodic_isr)(void)
{
    timer_hw->intr = core0_periodic_mask;
#if AUDIO_TRACE
    uint32_t catchup = 0;
#endif
    for (;;) {
        const bool audio = periodic_audio_first(core0_tsr_deadline,
                                                core0_audio_deadline,
                                                core0_audio_active);
        const uint32_t deadline = audio ? core0_audio_deadline : core0_tsr_deadline;
        if (!periodic_due(timer_hw->timerawl, deadline)) {
            core0_periodic_arm(deadline);
#if AUDIO_TRACE
            audio_trace_catchup(catchup);
#endif
            return;
        }
        if (audio) {
#if AUDIO_TRACE
            /* Lateness of this 44.1-kHz callback. A late burst is caught
             * up at once: the output holds one level while late, then
             * skips through the missed samples. */
            audio_trace_mix(timer_hw->timerawl - core0_audio_deadline, !catchup++);
#endif
            timer_callback0(&core0_audio_rt);
            /* The mixer returns a negative delay of 22 or 23 us at
             * 44.1 kHz. Like the SDK, advance from the old deadline. */
            core0_audio_deadline += 0u - (uint32_t)core0_audio_rt.delay_us;
        } else {
            timer_callback_core0(NULL);
            core0_tsr_deadline = core0_tsr_next(deadline);
        }
        /* Catch up in deadline order; no tick is discarded on IRQ latency.
         * As with the SDK negative-delay timer, callbacks must keep up. */
    }
}

static bool core0_periodic_claim(void)
{
    const int alarm = hardware_alarm_claim_unused(false);
    if (alarm < 0)
        return false;
    core0_periodic_alarm = (unsigned)alarm;
    core0_periodic_mask = 1u << core0_periodic_alarm;
    core0_periodic_irq = hardware_alarm_get_irq_num(core0_periodic_alarm);
    irq_set_enabled(core0_periodic_irq, false);
    timer_hw->armed = core0_periodic_mask;
    timer_hw->intr = core0_periodic_mask;
    hw_clear_bits(&timer_hw->intf, core0_periodic_mask);
    irq_set_exclusive_handler(core0_periodic_irq, core0_periodic_isr);
    return true;
}

static void core0_periodic_start(void)
{
    const uint32_t save = save_and_disable_interrupts();
    core0_tsr_deadline = timer_hw->timerawl + TSR0_PERIOD_US;
    hw_set_bits(&timer_hw->inte, core0_periodic_mask);
    irq_set_enabled(core0_periodic_irq, true);
    core0_periodic_arm(core0_tsr_deadline);
    restore_interrupts(save);
}

static void core0_periodic_start_audio(void)
{
    const uint32_t save = save_and_disable_interrupts();
    core0_audio_rt.user_data = pc;
    core0_audio_rt.delay_us = -(1000000 / SOUND_FREQUENCY);
    core0_audio_deadline = timer_hw->timerawl + 1000000u / SOUND_FREQUENCY;
    core0_audio_active = true;
    if (periodic_audio_first(core0_tsr_deadline, core0_audio_deadline, true))
        core0_periodic_arm(core0_audio_deadline);
    restore_interrupts(save);
}
#endif

#if AUDIO_MIXER_CORE1
/* The mixer's own alarm on core 1. The SDK's pool gives the same deadlines,
 * but its handler is some 100 cache lines of flash, 44100 times a second, and
 * the XIP cache is the guest's too: core 1 took it from core 0. */
static struct {
    repeating_timer_t rt;
    volatile uint32_t *alarm;
    uint32_t mask, deadline;
} core1_mixer;

static void __not_in_flash_func(core1_mixer_isr)(void)
{
    do {
        timer_hw->armed = core1_mixer.mask;
        timer_hw->intr = core1_mixer.mask;
        while (periodic_due(timer_hw->timerawl, core1_mixer.deadline)) {
            timer_callback0(&core1_mixer.rt);
            core1_mixer.deadline += 0u - (uint32_t)core1_mixer.rt.delay_us;
        }
        /* A deadline that passed while it was written is never compared
         * again (see core0_periodic_arm): take it here. */
        *core1_mixer.alarm = core1_mixer.deadline;
    } while (periodic_due(timer_hw->timerawl, core1_mixer.deadline));
}

/* On core 1: the interrupt is taken where it is enabled. */
static bool __noinline core1_mixer_start(void)
{
    const int alarm = hardware_alarm_claim_unused(false);
    if (alarm < 0)
        return false;
    const unsigned irq = hardware_alarm_get_irq_num((unsigned)alarm);
    core1_mixer.rt.user_data = pc;
    core1_mixer.rt.delay_us = -(1000000 / SOUND_FREQUENCY);     /* (the callback sets the next one) */
    core1_mixer.alarm = &timer_hw->alarm[alarm];
    core1_mixer.mask = 1u << alarm;
    hw_clear_bits(&timer_hw->intf, core1_mixer.mask);
    irq_set_exclusive_handler(irq, core1_mixer_isr);
    hw_set_bits(&timer_hw->inte, core1_mixer.mask);
    core1_mixer.deadline = timer_hw->timerawl + 1000000u / SOUND_FREQUENCY;
    irq_set_enabled(irq, true);
    irq_set_pending(irq); /* arms the first deadline */
    return true;
}
#endif

/* The guest has written to the PIT or to the RTC: the next IRQ may be nearer
 * than core0_tsr_next() thought. On core 0. */
void core0_tick_soon(void)
{
#if CORE0_DIRECT_PERIODIC
    if (!core0_periodic_direct)
        return;
    const uint32_t save = save_and_disable_interrupts();
    core0_tsr_deadline = timer_hw->timerawl;
    irq_set_pending(core0_periodic_irq);
    restore_interrupts(save);
#endif
}

void __not_in_flash_func(tsr1_dispatch)(void)
{
    tsr_callback_t cb = __atomic_load_n(&tsr1_callback, __ATOMIC_ACQUIRE);
    if (cb)
        cb();
}
// to call DMA wait not from ISR for timer
void repeat_me_often(void);
/* To the next microsecond. sleep_us() lies in flash, and its lines would stay
 * in the cache that the guest's memory needs. In the striped SRAM this loop,
 * which is most of what core 1 does, takes clocks from the interpreters. */
#if defined(NO_PAGING) && defined(M2P2_HSTX_AUDIO)
static void SRAM9_FN(core1_rest)(const volatile uint32_t *clock)
#else
static __attribute__((noinline)) void __not_in_flash_func(core1_rest)(const volatile uint32_t *clock)
#endif
{
    const uint32_t since = *clock;
    while (*clock == since)
        tight_loop_contents();
}
static void __not_in_flash_func(core1_entry)(void) {
#ifndef NO_PAGING
    flash_safe_execute_core_init();
#endif

    // Audio comes first so fatal PSRAM errors can signal before video starts.
    DBG_PRINT("Initializing runtime audio output...\n");
    if (!config_safe_setup) {
        audio_set_enabled(false);
        audio_init();
        audio_set_volume(config_get_volume());
        audio_set_enabled(true);
    }
    vga_hw_set_stretch_350(config_get_stretch_350());
    vga_hw_set_svga_refresh(config_get_svga_refresh());
    config_clear_changes();

    __dmb();
#if defined(NO_PAGING) && !defined(M2P2_HSTX_AUDIO)
    if (!config_safe_setup && early_psram_missing)
        audio_play_tone(300u, 500u);
#endif
    DBG_PRINT("[Core 1] Initializing video...\n");
    DBG_PRINT("  Base pin: GPIO%d\n", VGA_BASE_PIN);
    vga_hw_init();
#if defined(NO_PAGING) && defined(M2P2_HSTX_AUDIO)
    if (!config_safe_setup && early_psram_missing)
        audio_play_tone(300u, 500u);
#endif
    sleep_ms(100);
    vga_initialized = true;

    while (!initialized) {
#ifdef MURM_EXT_HOST
        ext_host_service();
#endif
        qspi_yield();   /* core 0 sets the clocks of config.ini */
    }
    __dmb();  /* observe the periodic-source choice published by core 0 */
#if AUDIO_MIXER_CORE1
    {
        /* The default pool and core0_periodic_isr run the mixer in core 0's
         * interrupts. The HSTX line IRQ (DMA_IRQ_1, priority 0) preempts this
         * alarm (default priority). Without a free hardware alarm, fall back
         * below. */
        audio_mixer_core1 = core1_mixer_start();
    }
#endif
#if CORE0_DIRECT_PERIODIC
    if (!core0_periodic_direct && !audio_mixer_core1)
#else
    if (!audio_mixer_core1)
#endif
    {
        static repeating_timer_t m_timer = { 0 };
        add_repeating_timer_us(-1000000 / SOUND_FREQUENCY, timer_callback0, pc, &m_timer);
    }

    __dmb();
    audio_timer_ready = true;
    while(1) {
        repeat_me_often();
#if ADLIB_CORE1
        if (pc)
            adlib_core1_poll(pc->adlib);
#endif
#ifdef MURM_EXT_HOST
        ext_host_service();
#elif defined(PICO_RP2350) && PICO_RP2350
        extern void frank_bios_gfx_prefetch(void);
        extern volatile uint32_t frank_scanout_format;
        if (__atomic_load_n(&frank_scanout_format,__ATOMIC_ACQUIRE)==8u)
            frank_bios_gfx_prefetch();
#endif
#ifdef DIAG_ENABLED
        diag_core1_poll();  /* reports if core0's heartbeat stopped */
#endif
        core1_rest(&timer_hw->timerawl);
    }
    __unreachable();
}

//=============================================================================
// Welcome Screen
//=============================================================================

static void show_welcome_screen(void) {
    // Welcome screen dimensions
    int wx = 14, wy = 6, ww = 51, wh = 14;

#ifdef MURM_EXT_HOST
    host_osd_arm(); /* boot: no guest execution yet */
#endif
    osd_clear();

    // Draw the window content once (static, won't flicker)
    osd_draw_box(wx, wy, ww, wh, OSD_ATTR_BORDER);
    osd_fill(wx + 1, wy + 1, ww - 2, wh - 2, ' ', OSD_ATTR_NORMAL);

    // Title
#ifndef I386_MODE
    osd_print_center(wy + 3, "FRANK 286", OSD_ATTR(OSD_YELLOW, OSD_BLUE));
#else
    osd_print_center(wy + 3, "FRANK 386", OSD_ATTR(OSD_YELLOW, OSD_BLUE));
#endif

    // Version
    char version_str[32];
    snprintf(version_str, sizeof(version_str), "Version %d.%02d",
             FRANK_386_VERSION_MAJOR, FRANK_386_VERSION_MINOR);
    osd_print_center(wy + 5, version_str, OSD_ATTR_NORMAL);

    // Author
    osd_print_center(wy + 6, "Port by Mikhail Matveev & DnCraptor", OSD_ATTR_NORMAL);
    osd_print_center(wy + 7, "https://github.com/rh1tech/murm-286", OSD_ATTR_NORMAL);

    // Hardware info
    char hw_str[50];
    snprintf(hw_str, sizeof(hw_str), "RP: %d, PSRAM: %d, Flash: %d",
             config_get_cpu_freq(), qmi_clock_mhz(1), qmi_clock_mhz(0));
    osd_print_center(wy + 9, hw_str, OSD_ATTR(OSD_LIGHTCYAN, OSD_BLUE));

    // Platform (green text)
#ifdef BOARD_M1
    osd_print_center(wy + 10, "Platform: M1", OSD_ATTR(OSD_LIGHTGREEN, OSD_BLUE));
#elif defined(BOARD_M2)
    osd_print_center(wy + 10, "Platform: M2", OSD_ATTR(OSD_LIGHTGREEN, OSD_BLUE));
#elif defined(BOARD_PC)
    osd_print_center(wy + 10, "Platform: Olimex PICO-PC", OSD_ATTR(OSD_LIGHTGREEN, OSD_BLUE));
#elif defined(BOARD_Z2)
    osd_print_center(wy + 10, "Platform: RP2350-PiZero", OSD_ATTR(OSD_LIGHTGREEN, OSD_BLUE));
#elif defined(BOARD_C2)
    osd_print_center(wy + 10, "Platform: FRANK Core 2", OSD_ATTR(OSD_LIGHTGREEN, OSD_BLUE));
#else
    osd_print_center(wy + 10, "Platform: Unknown", OSD_ATTR(OSD_LIGHTGREEN, OSD_BLUE));
#endif

    osd_show();
#ifdef MURM_EXT_HOST
    osd_present();
    absolute_time_t osd_deadline = make_timeout_time_ms(7000);
#endif

    // Animate plasma background for 7 seconds (700 frames at ~10ms each)
    // Window area is skipped by osd_draw_plasma_background, so it won't flicker
    for (int frame = 0; frame < 700; frame++) {
#ifdef MURM_EXT_HOST
        if (time_reached(osd_deadline)) break;
#endif
        int is_down = 0, keycode = 0;
#ifdef BOARD_HAS_PS2
        ps2kbd_get_key(&is_down, &keycode);
#endif
#ifdef USB_HID_ENABLED
        if (!is_down) {
            usbkbd_tick();
            usbkbd_get_key(&is_down, &keycode);
        }
#endif
        if (is_down) break;
        osd_draw_plasma_background(frame * 3, wx, wy, ww, wh);
#ifdef MURM_EXT_HOST
        osd_present();
#endif
        sleep_ms(10);
    }

    osd_hide();
}

//=============================================================================
// Main Entry Point
//=============================================================================

uintptr_t core0_stack_floor_runtime;
uintptr_t core0_stack_top_runtime;
bool core0_stack_uses_gfx_buffer;

static void __attribute__((noinline, noreturn)) main_after_hardware(void);

#if !defined(NO_PAGING) && !defined(MURM_EXT_HOST)
static void __attribute__((noinline, used)) core0_enable_relocated_stack_services(void)
{
    extern uint8_t __Core0StackRegionStart;
    extern uint8_t __Core0StackRegionEnd;
    uintptr_t bottom = (uintptr_t)&__Core0StackRegionStart;
    uintptr_t top = (uintptr_t)&__Core0StackRegionEnd;

    /* SP has already moved into GFX_BUFFER. CORE0_STACK is now permanently
       free and becomes FatFs cache arena 1. */
    sdcard_enable_ff_stack_cache((void *)bottom, (size_t)(top - bottom));
}

static void __attribute__((naked, noreturn)) core0_stack_switch_and_continue(uintptr_t new_sp)
{
    __asm volatile (
        "mov sp, r0\n"
        "ldr r1, =core0_stack_floor_runtime\n"
        "ldr r1, [r1]\n"
        "msr msplim, r1\n"
        /* CORE0_STACK becomes reusable only after SP has changed. */
        "bl core0_enable_relocated_stack_services\n"
        "ldr r0, =main_after_hardware\n"
        "bx r0\n"
    );
}
#endif

int main(void) {
    extern uint8_t __Core0StackExtRegionStart;
    extern uint8_t __StackTop;
    core0_stack_floor_runtime = (uintptr_t)&__Core0StackExtRegionStart;
    core0_stack_top_runtime = (uintptr_t)&__StackTop;
    core0_stack_uses_gfx_buffer = false;
#ifdef MURM_EXT_HOST
    extern uint8_t __ext_host_code_start__[], __ext_host_code_end__[];
    extern uint8_t __ext_host_code_source__[];
    memcpy(__ext_host_code_start__, __ext_host_code_source__,
           (size_t)(__ext_host_code_end__ - __ext_host_code_start__));
    extern uint8_t __ext_host_bss_start__[], __ext_host_bss_end__[];
    memset(__ext_host_bss_start__, 0,
           (size_t)(__ext_host_bss_end__ - __ext_host_bss_start__));
#endif

    /* Initialize .core0_stack_ext (CORE0_STACK_EXT) from its FLASH image before
       anything uses it. Nothing in the SDK crt0 copies this region (unlike
       .data / scratch), so without this any `= {0}` or initialized variable
       parked there would power up as garbage. Must run before init_hardware()
       (video/text buffer) and FDOS. Stack is shallow here, so copying into the
       stack-extension area is safe. */
    {
        extern uint8_t __stack_ext_area__[], __stack_ext_area_end__[];
        extern uint8_t __stack_ext_area_source__[];
        memcpy(__stack_ext_area__, __stack_ext_area_source__,
               (size_t)(__stack_ext_area_end__ - __stack_ext_area__));
#ifdef I386_MODE
        extern uint8_t __ram_4_ext_code_start__[], __ram_4_ext_code_end__[];
        extern uint8_t __ram_4_ext_code_source__[];
        memcpy(__ram_4_ext_code_start__, __ram_4_ext_code_source__,
               (size_t)(__ram_4_ext_code_end__ - __ram_4_ext_code_start__));
#endif
    }

    boot_watch_begin();
#if QSPI_PSRAM_ALLOWED
    /* Until here the pad's pull-down selects the PSRAM while the CPU reads
     * flash over the same lines, and after a reset (not a power-on) it is
     * still in quad mode and takes them for commands. CS# goes high now. */
    gpio_set_function(get_psram_pin(), GPIO_FUNC_XIP_CS1);
#endif
    boot_flash_rxdelay = (qmi_hw->m[0].timing & QMI_M0_TIMING_RXDELAY_BITS) >>
                         QMI_M0_TIMING_RXDELAY_LSB;
    boot_flash_mhz = clock_get_hz(clk_sys) / 1000000u;

    // Initialize stdio (USB Serial or UART depending on USB HID mode)
    stdio_init_all();
    #if defined(PICO_DEFAULT_LED_PIN) && !BOOT_WATCH
    gpio_init(PICO_DEFAULT_LED_PIN);
    gpio_set_dir(PICO_DEFAULT_LED_PIN, GPIO_OUT);
    #endif
    DBG_PRINT("\n\n");
    DBG_PRINT("============================================\n");
    DBG_PRINT("  murm-286 - 386 Emulator for RP2350\n");
    DBG_PRINT("  Version %d.%02d\n", FRANK_386_VERSION_MAJOR, FRANK_386_VERSION_MINOR);
    DBG_PRINT("============================================\n\n");

#ifndef USB_HID_ENABLED
    // Wait for USB Serial connection (with timeout)
    // Only when USB CDC is enabled (USB HID disabled)
    DBG_PRINT("Waiting for USB Serial connection...\n");
    DBG_PRINT("(Press any key or wait %d seconds)\n\n", USB_CONSOLE_DELAY_MS / 1000);

    absolute_time_t deadline = make_timeout_time_ms(USB_CONSOLE_DELAY_MS);
    while (!stdio_usb_connected() && !time_reached(deadline)) {
        sleep_ms(100);
    }

    if (stdio_usb_connected()) {
        DBG_PRINT("USB Serial connected!\n\n");
    } else {
        DBG_PRINT("Timeout - continuing without USB Serial\n\n");
    }
#else
    // USB HID mode: using UART for debug output
    DBG_PRINT("USB HID mode: USB port used for keyboard input\n");
    DBG_PRINT("Debug output via UART\n\n");
#endif

    // Print board configuration
    DBG_PRINT("Board Configuration:\n");
#ifdef BOARD_M1
    DBG_PRINT("  Board: M1\n");
#elif defined(BOARD_M2)
    DBG_PRINT("  Board: M2\n");
#elif defined(BOARD_PC)
    DBG_PRINT("  Board: PC (%s)\n", board_is_rp2350pc() ? "Olimex RP2350pc" : "Olimex PICO-PC");
#elif defined(BOARD_Z2)
    DBG_PRINT("  Board: Z2 (Waveshare RP2350-PiZero)\n");
#elif defined(BOARD_C2)
    DBG_PRINT("  Board: C2 (FRANK Core 2 master)\n");
#else
    DBG_PRINT("  Board: Unknown\n");
#endif
    DBG_PRINT("  CPU Speed: %d MHz\n", CPU_CLOCK_MHZ);
    DBG_PRINT("  PSRAM Speed: %d MHz\n", PSRAM_MAX_FREQ_MHZ);
    DBG_PRINT("\n");

    // Initialize hardware
    const bool hardware_ok = init_hardware();
    boot_watch_go_on();
    if (!hardware_ok) {
        boot_watch_end();
        printf("\nHardware initialization failed!\n");
        while (true) {
            sleep_ms(1000);
        }
    }

    /* 256 KiB paged video profiles use RAM_4_EXT for their 40 KiB guest
       page cache. Otherwise the 286 build keeps the existing FatFs arena 0
       there. The 386 build deliberately leaves arena 0 disabled and uses
       the free tail of RAM_4_EXT as emergency core0 stack instead.

       Use __ram_4_ext_end__, not the region start, as the floor: this keeps
       any code/data explicitly linked into RAM_4_EXT protected if such a
       section is added again later. */
#ifdef I386_MODE
#if defined(NO_PAGING)
    if (true)
#else
    if (!video_profile_has_256k_vram())
#endif
    {
        extern uint8_t __ram_4_ext_end__;
        core0_stack_floor_runtime = (uintptr_t)&__ram_4_ext_end__;
    }
#if FAST16 && !defined(NO_PAGING)
    /* fast16 has its place there too, below the stack, unless the page
     * cache does. (With PSRAM the stack moves away, or does not reach it.) */
    if (!video_profile_has_256k_vram())
        core0_stack_floor_runtime = fast16_load(ega128_paging_active());
    else if (!ega128_paging_active())
        (void)fast16_load(false);
#endif
#else
#if defined(NO_PAGING)
    if (true)
#else
    if (!video_profile_has_256k_vram() && !ega128_paging_active())
#endif
    {
        extern uint8_t __ram_4_ext_region_start__;
        extern uint8_t __ram_4_ext_region_end__;
        uintptr_t bottom = (uintptr_t)&__ram_4_ext_region_start__;
        uintptr_t top = (uintptr_t)&__ram_4_ext_region_end__;
        sdcard_enable_ff_cache_arena(0u, (void *)bottom, (size_t)(top - bottom));
    }
#endif

#if !defined(NO_PAGING) && !defined(MURM_EXT_HOST)
    /* With direct QSPI guest RAM the ram_pages tail of GFX_BUFFER is unused.
       Reuse that SRAM as a large core0 stack without adding checks to the
       guest-memory hot paths. Once SP has moved, the old CORE0_STACK becomes
       FatFs cache arena 1. Paging/fallback builds keep the original stack;
       on 286, arena 0 in RAM_4_EXT remains active whenever paging does not
       reserve it. On 386 the same free RAM_4_EXT space extends the stack. */
    if (!video_profile_has_256k_vram() &&
        guest_ram_base == (uint8_t *)PSRAM_BASE_ADDR && !ega128_paging_active()) {
        extern uint8_t gfx_buffer[];
        extern uint8_t __gfx_buffer_end__;
        core0_stack_floor_runtime = (uintptr_t)gfx_buffer + video_profile_tail_offset();
        core0_stack_top_runtime = (uintptr_t)&__gfx_buffer_end__;
        core0_stack_uses_gfx_buffer = true;
        core0_stack_switch_and_continue(core0_stack_top_runtime);
    }
#endif

    main_after_hardware();
}

void core0_expand_relocated_stack_services(void)
{
#if !defined(NO_PAGING) && !defined(MURM_EXT_HOST)
    if (core0_stack_uses_gfx_buffer) {
        extern uint8_t __Core0StackExtRegionStart;
        extern uint8_t __Core0StackRegionEnd;
        uintptr_t bottom = (uintptr_t)&__Core0StackExtRegionStart;
        uintptr_t top = (uintptr_t)&__Core0StackRegionEnd;

        /* init_kernel() has returned: MenuStruct is dead, while the runtime
           INSTALL= queue lives in ordinary SRAM. Rebuild the same cache over
           the full contiguous 8 KiB old-stack range (16 sectors). */
        sdcard_enable_ff_stack_cache((void *)bottom, (size_t)(top - bottom));
    }
#endif
}

#if XLAT_LOG
/* xlat.log "STK" line: how much of the core0 SRAM stack was never used.
 * Painted once, with IRQs off, from the runtime floor to below SP. */
#define CORE0_STACK_PAINT 0x5AC0FFEEu
static uintptr_t core0_stack_paint_lo;
static void core0_stack_paint(void)
{
    const uint32_t irq = save_and_disable_interrupts();
    uintptr_t sp;
    __asm volatile ("mov %0, sp" : "=r"(sp));
    uint32_t *p = (uint32_t *)((core0_stack_floor_runtime + 3u) & ~3u);
    uint32_t *const end = (uint32_t *)((sp - 256u) & ~3u);
    core0_stack_paint_lo = (uintptr_t)p;
    while (p < end)
        *p++ = CORE0_STACK_PAINT;
    restore_interrupts(irq);
}

/* Bytes from the floor up that still hold the paint (never reached). */
uint32_t core0_stack_unused(uint32_t *floor, uint32_t *top)
{
    *floor = (uint32_t)core0_stack_floor_runtime;
    *top = (uint32_t)core0_stack_top_runtime;
    if (!core0_stack_paint_lo)
        return 0;
    const uint32_t *p = (const uint32_t *)core0_stack_paint_lo;
    while ((uintptr_t)p < core0_stack_top_runtime && *p == CORE0_STACK_PAINT)
        ++p;
    return (uint32_t)((uintptr_t)p - core0_stack_floor_runtime);
}
#endif

#if BOOT_WATCH
uint32_t boot_watch_detail(enum boot_step step)
{
#if AUDIO_MIXER_CORE1
    if (step == BOOT_SOUND)     /* how late core 1's mixer is, in us; 0: it was not started */
        return core1_mixer.mask ? timer_hw->timerawl - core1_mixer.deadline : 0;
#endif
    if (step == BOOT_TICKS)     /* the BIOS's ticks (2 digits), and the first PIC: IRR, IMR, ISR */
        return (uint32_t)pload8(0x46C) << 24 | i8259_state(pc->pic);
    return 0;
}
#endif

static void __attribute__((noinline, noreturn)) main_after_hardware(void)
{
#if XLAT_LOG
    core0_stack_paint();
#endif
#ifdef DIAG_ENABLED
    /* Arm MSPLIM, fault handlers and the stall alarm on core0. Must be after
       init_hardware() (it needs the clocks/timer up) and before the pc_step
       loop below (whose heartbeat it watches). */
    diag_init();
#endif

    // Initialize emulator
    boot_watch_step(BOOT_EMULATOR);
    if (!init_emulator()) {
        boot_watch_end();
        printf("\nEmulator initialization failed!\n");
        while (true) {
            sleep_ms(1000);
        }
    }

    // Start the core-0 cycle counter before emulation begins.
    prof_init();
    prof_mem_bench();
#if defined(SUBSYS_PROFILE) && defined(BOARD_C2) && !REMOTE_MEM
    /* Skipped when REMOTE_MEM is on: init_emulator() has already brought
     * the link up, and a second linkf_init() would re-claim the PIO. */
    prof_link_bench();
#endif

#if PC_SAMPLE
    /* Same ELF for A/B: the marker is checked once, not during emulation.
     * No SysTick interrupts in the control run. */
    const bool sample_off = f_stat(SD_DATA_DIR_SLASH "pcsample.off", NULL) == FR_OK;
    ps_init(clock_get_hz(clk_sys), sample_off ? 0u : 503u);
#endif
    boot_watch_step(BOOT_MARKERS);
#if CORE0_DIRECT_PERIODIC
    /* Runtime A/B on the same ELF, without an extra hot-path test. */
    core0_periodic_direct = f_stat(SD_DATA_DIR_SLASH "periodic-sdk.on", NULL) != FR_OK
                            && core0_periodic_claim();
    __dmb();
#endif
    initialized = true;

    /* TSR0 must stay on core 0 with its legacy 22-us period while anybody but
     * the PIT needs it (core0_tsr_next()). The audio
     * clock has its own independent deadlines, including fractional ticks. */
#if CORE0_DIRECT_PERIODIC
    if (core0_periodic_direct)
        core0_periodic_start();
    else
#endif
    {
        static repeating_timer_t tsr0_timer = { 0 };
        add_repeating_timer_us(-1000000 / 44100, timer_callback_core0, pc, &tsr0_timer);
    }

    boot_watch_step(BOOT_SOUND);
    /* Wait for core1's audio initialization before enabling the mixer. */
    while (!audio_timer_ready)
        tight_loop_contents();
#if CORE0_DIRECT_PERIODIC
    __dmb();  /* observe audio_mixer_core1, published before audio_timer_ready */
    if (core0_periodic_direct && !audio_mixer_core1)
        core0_periodic_start_audio();
    DBG_PRINT("Core0 periodic sources: %s\n", core0_periodic_direct ? "direct alarm" : "SDK pool");
#endif
    boot_watch_step(BOOT_BEEP);
    pc_play_pending_post_beep(pc);
    if (pc->bios && pc->bios[0])
        boot_watch_end();       /* a BIOS from the card has no steps */

    // HDMI DMA starts at normal priority to avoid starving SD/PSRAM during
    // BIOS loading.  Now that all ROMs are in PSRAM, raise DMA priority for
    // glitch-free video output.
    {
        extern bool SELECT_VGA;
        if (!SELECT_VGA) {
            extern void hdmi_set_dma_high_priority(void);
            hdmi_set_dma_high_priority();
            DBG_PRINT("HDMI DMA priority raised\n");
        }
    }
#if WELCOME_SCREEN
    boot_watch_end();
    // Show welcome screen only after a real power-on reset.
    DBG_PRINT("\nAbout to show welcome screen...\n");
    if (is_power_on_boot())
        show_welcome_screen();
    DBG_PRINT("Welcome screen done.\n");

    DBG_PRINT("\nStarting emulation...\n");
#endif
#ifdef USB_HID_ENABLED
    /* Start the device stack only when we are ready to service it continuously.
     * TinyUSB enumeration requires tud_task() to run promptly after tud_init();
     * starting it before the profiler/welcome screen leaves EP0 requests
     * unattended for seconds and the host can reject enumeration. */
    if (config_get_usb_mode() == USB_MODE_DEVICE) {
        boot_watch_end();
        /*
         * USB DEVICE bring-up diagnostic mode: prepare the normal Win+F12
         * Disk Manager before starting TinyUSB. diskui_open() may touch/scan
         * the SD card, so it must not run in the interval after tud_init()
         * and before the first tud_task().
         */
        pc->paused = 1;
        audio_set_enabled(false);
        diskui_open();

        DBG_PRINT("Initializing USB MSC device...\n");
        usbmsc_device_init();
        usbmsc_device_task();
    }
#endif

#if THROTTLING
    // Frame rate throttling for audio sync
    // Target ~60fps to match audio processing rate (16666us per frame)
    uint64_t frame_start_time = time_us_64();
    const uint64_t target_frame_time_us = 16666; // 60Hz = 16.666ms per frame
    int frame_step_count = 0;
    const int steps_per_frame = 100; // Number of outer loop iterations per frame
#endif
    // Retrace-based frame submission state
    static int last_vga_mode = -1;
    // Main emulation loop (Core 0)
    while (true) {
        // Skip CPU execution when paused (disk UI or settings UI active)
        if (pc->paused) {
            // Still poll keyboard to handle UI input
            poll_keyboard();
            video_notice_tick();

            // Animate and publish a completed OSD frame.
            animate_modal_osd();

#ifdef USB_HID_ENABLED
            if (config_get_usb_mode() == USB_MODE_DEVICE) {
                /*
                 * With the guest paused there is no pc_step() and therefore no
                 * platform_poll() heartbeat.  Keep TinyUSB responsive while
                 * retaining the ~60 Hz OSD cadence.
                 */
                for (int i = 0; i < 16; ++i) {
                    usbmsc_device_task();
                    sleep_ms(1);
                }
                /*
                 * Host closed the USB link (eject / bus reset / cable pull).
                 * Run the same cleanup as Esc in the Win+F12 Disk Manager,
                 * unconditionally: save config back to HOST mode, shut down
                 * TinyUSB, reboot. (No-op if we somehow are not in DEVICE mode.)
                 */
                if (usbmsc_device_host_disconnected()) {
                    diskui_usb_device_disconnected();
                }
            } else
#endif
            {
                sleep_ms(16);  // ~60Hz polling/animation rate
            }
            continue;
        }

        autotype_tick();

        // Run CPU steps - batch multiple steps for efficiency
        for (int i = 0; i < 10; i++) {
            pc_step(pc, PC_STEP_OPS);
#ifdef I386_MODE
            throughput_tick();
#endif
        }
#ifdef DIAG_ENABLED
        diag_heartbeat();   /* core0 alive; the stall alarm checks this */
#endif

        // Poll keyboard less frequently (every 20 iterations ~5ms)
        // Keyboard events are buffered, so missing a few cycles is fine
        static int poll_counter = 0;
        if (++poll_counter >= 20) {
            poll_counter = 0;
            poll_keyboard();
        }

        // Check for reset request
        if (pc->reset_request) {
            pc->reset_request = 0;
                watchdog_reboot(0, 0, 0);
            while (true);
            __unreachable();
        }

        // Check for settings UI restart request (requires full RP reset)
        if (settingsui_restart_requested()) {
            settingsui_clear_restart();
            DBG_PRINT("Settings changed - triggering RP reset...\n");
#ifdef I386_PROFILE
            i386_profile_dump_sd_and_reset("watchdog_reboot_settings");
#endif
            // Full hardware reset via watchdog
                watchdog_reboot(0, 0, 0);
        }

        // Check for shutdown
        if (pc->shutdown_state) {
            break;
        }
#if THROTTLING
        // Frame rate throttling for audio synchronization
        frame_step_count++;
        if (frame_step_count >= steps_per_frame) {
            frame_step_count = 0;
            uint64_t now = time_us_64();
            uint64_t elapsed = now - frame_start_time;

            // If we finished the frame early, wait for the remaining time
            if (elapsed < target_frame_time_us) {
                uint64_t sleep_time = target_frame_time_us - elapsed;
                sleep_us(sleep_time);
            }
            // Reset frame timer for next frame
            frame_start_time = time_us_64();
        }
#endif
    }

    DBG_PRINT("\nEmulation stopped.\n");
#ifdef I386_PROFILE
    i386_profile_dump_sd_and_reset("watchdog_reboot_shutdown");
#endif
    watchdog_reboot(0, 0, 0);
    while (true);
    __unreachable();
}
