/**
 * murm-286 - i386 PC Emulator for RP2350
 *
 * Settings UI - on-screen settings manager for changing emulator
 * configuration at runtime. Triggered by Win+F11 hotkey.
 *
 * Copyright (c) 2026 Mikhail Matveev <xtreme@rh1.tech>
 * SPDX-License-Identifier: MIT
 */

#include "settingsui.h"
#include "diskui.h"
#include "config_save.h"
#include "../drivers/vga/vga_osd.h"
#include <string.h>
#include <stdio.h>
#include "audio.h"
#include "video_profile.h"
#include "board_config.h"
#include "psram_init.h"
#include "ff.h"
#ifdef MURM_EXT_HOST
#include "ext_host_client.h"
#include "svga_rpc.h"
#endif

extern bool SELECT_VGA;

// Menu states
typedef enum {
    SETTINGS_CLOSED,
    SETTINGS_MAIN,
    SETTINGS_CPU_SPEED,
    SETTINGS_CONFIRM_SAVE_RESTART,
    SETTINGS_CONFIRM_SAVE
} SettingsState;

// Setting items
typedef enum {
    SETTING_VOL= 0,
    SETTING_VIDEO,
    SETTING_STRETCH_350,
    SETTING_SVGA_REFRESH,
    SETTING_FPU,
    SETTING_PCSPEAKER,
    SETTING_ADLIB,
    SETTING_SOUNDBLASTER,
    SETTING_MPU401,
    SETTING_TANDY,
    SETTING_COVOX,
    SETTING_DSS,
    SETTING_MOUSE,
    SETTING_MOUSE_SENSITIVITY,
    SETTING_NES_MOUSE,
    SETTING_NUMPAD_MOUSE,
    SETTING_NES_JOYSTICK,
    SETTING_USB_JOYSTICK,
    SETTING_MOUSE_JOYSTICK,
    SETTING_JOYSTICK_BUTTONS,
    SETTING_USB_MODEM,
    SETTING_MOUSE_INVERT_Y,
    SETTING_CPU_SPEED,
    SETTING_CPU_FREQ,
    SETTING_VOLTAGE,
    SETTING_PSRAM_FREQ,
    SETTING_FLASH_FREQ,
    SETTING_AUDIO_OUTPUT,
    SETTING_VIDEO_OUTPUT,
    SETTING_USB_ROLE, /* Safe Setup only; keep ordinary menu unchanged. */
    SETTING_COUNT
} SettingItem;

static int settings_item_count(void) {
#ifdef USB_HID_ENABLED
    if (config_safe_setup) return SETTING_COUNT;
#endif
    return SETTING_COUNT - 1;
}

#ifdef MURM_EXT_HOST
/* The low byte is the qualified SLAVE capability set, not the local
 * diagnostic VGA/HDMI selection. In r23 the 800x600 bit distinguishes
 * digital output from analog (which is limited to 640 pixels). A zero
 * ready snapshot is deliberately not interpreted as analog. */
static const char *host_fixed_value(int item, uint8_t ready_caps) {
    const bool ready = (ready_caps & EXT_CAP_SVGA) != 0;
    const bool digital = (ready_caps & EXT_CAP_800X600) != 0;
    switch (item) {
        case SETTING_VIDEO:         return "SVGA 512K (EXT)";
        case SETTING_STRETCH_350:   return "1:1 (fixed)";
        case SETTING_SVGA_REFRESH:  return !ready ? "SLAVE unavailable" :
                                          digital ? "60 Hz (fixed)" : "N/A (VGA)";
        case SETTING_VIDEO_OUTPUT:  return !ready ? "SLAVE unavailable" :
                                          digital ? "DVI (SLAVE)" : "VGA (SLAVE)";
        case SETTING_CPU_FREQ:      return "504 MHz (fixed)";
        case SETTING_AUDIO_OUTPUT:  return "None (EXT)";
        case SETTING_VOL:           return "No audio output";
        case SETTING_NES_MOUSE:
        case SETTING_NES_JOYSTICK:  return "No HOST pins";
        default:                   return NULL;
    }
}
#endif

// Option values
static const int vol_options[] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
static const int vol_option_count = 17;

/* Guest-speed calibration targets, not cycle-accurate CPU models. */
static const struct {
    const char *name, *cpu;
    int milli; // KIPS (MIPS * 1000)
} cpu_speed_modes[] = {
    {"XT",       "8088 4.77 MHz",    330}, // 0.33 MIPS
    {"TURBO8",   "8088 8 MHz",       750}, // 0.75 MIPS (было 550)
    {"AT",       "80286 6 MHz",      900}, // 0.90 MIPS
    {"TURBO10",  "8088 10 MHz",      950}, // ~0.95 MIPS (оценка по масштабированию 8088)
    {"MODEL 50", "80286 10 MHz",    1500}, // 1.50 MIPS
    {"386SX",    "80386SX 16 MHz",  2500}, // 2.50 MIPS (было 3000)
//    {"AT 16",    "80286 16 MHz",    3400}, // ~3.40 MIPS (от 2.66 MIPS на 12.5 МГц)
    {"386SX25",  "80386SX 25 MHz",  3900}, // 3.90 MIPS
//    {"386DX16",  "80386DX 16 MHz",  5000}, // 5.00 MIPS
    {"386DX25",  "80386DX 25 MHz",  7500}, // 7.50 MIPS
    {"386DX",    "80386DX 33 MHz",  9900}, // 9.90 MIPS (было 6000)
    {"386DX40",  "Am386DX 40 MHz", 12000}, // ~12.0 MIPS (масштабирование с 33 МГц)
//    {"486SX16",  "80486SX 16 MHz", 13000}, // 13.0 MIPS
    {"486DX25",  "80486DX 25 MHz", 20000}, // 20.0 MIPS (также 486SX 25 MHz)
//    {"486DX33",  "80486DX 33 MHz", 27000}, // 27.0 MIPS (также 486SX 33 MHz)
    {"486DX50",  "80486DX 50 MHz", 41000}, // 41.0 MIPS (также 486DX2 50 MHz)
    {"486DX2",   "80486DX2 66 MHz",54000}, // 54.0 MIPS
//    {"DX4-75",   "IntelDX4 75 MHz",53000}, // 53.0 MIPS (чуть ниже DX2-66 из-за шины 25 МГц)
    {"DX4-100",  "IntelDX4 100 MHz",70700},// 70.7 MIPS
    {"UNLIM",    "Unlimited",         -1},
};
#define CPU_SPEED_COUNT ((int)(sizeof(cpu_speed_modes) / sizeof(cpu_speed_modes[0])))
static int cpu_speed_selected, cpu_speed_custom;
static int orig_mips_limit;

static const int cpu_freq_options[] = { 252, 378, 504, 524, 564 };
static const int cpu_freq_option_count = 5;

static const int psram_freq_options[] = { 0, 66, 84, 100, 133, 166 };
static const int psram_freq_option_count = 6;

static const int flash_freq_options[] = { 0, 66, 84, 100, 133, 166 };
static const int flash_freq_option_count = 6;

/* Voltage options: -1 = Auto, then vreg_voltage enum values.
 * Only values meaningful for RP2350 overclocking are listed.
 * Mapping: enum value -> mV label shown in UI.
 *   -1           -> "Auto"
 *   0b01111 = 15 -> 1.30V
 *   0b10000 = 16 -> 1.35V
 *   0b10001 = 17 -> 1.40V
 *   0b10010 = 18 -> 1.50V
 *   0b10011 = 19 -> 1.60V
 *   0b10100 = 20 -> 1.65V
 *   0b10101 = 21 -> 1.70V
 *   0b10110 = 22 -> 1.80V
 */
static const int voltage_options[]      = { -1,     15,       16,       17,       18,       19,       20,       21,       22 };
static const char *voltage_labels[]     = { "Auto", "1.30V",  "1.35V",  "1.40V",  "1.50V",  "1.60V",  "1.65V",  "1.70V",  "1.80V" };
static const int voltage_option_count   = 9;

// State
static SettingsState settings_state = SETTINGS_CLOSED;
static int selected_item = 0;
static int scroll_offset = 0;
static bool restart_requested = false;
static int plasma_frame = 0;  // Animation frame counter

typedef enum {
    VIDEO_OUTPUT_AUTO = 0,
    VIDEO_OUTPUT_VGA,
    VIDEO_OUTPUT_HDMI
} VideoOutputSetting;

static VideoOutputSetting video_output_setting = VIDEO_OUTPUT_AUTO;
static VideoOutputSetting orig_video_output;
static int audio_output_setting = AUDIO_OUTPUT_AUTO;

#define VIDEO_MARKER_VGA  CONFIG_BOARD_DIR "/force_vga"
#define VIDEO_MARKER_HDMI CONFIG_BOARD_DIR "/force_dvi"
#define AUDIO_MARKER_PWM  CONFIG_BOARD_DIR "/force_pwm"
#define AUDIO_MARKER_I2S  CONFIG_BOARD_DIR "/force_i2s"
#define AUDIO_MARKER_HDMI CONFIG_BOARD_DIR "/force_hdmi_audio"
#define AUDIO_MARKER_HWAY     CONFIG_BOARD_DIR "/force_hway"
#define AUDIO_MARKER_HWAY8930 CONFIG_BOARD_DIR "/force_hway8930"

static void ensure_marker_dirs(void) {
    (void)f_mkdir(CONFIG_ROOT_DIR);
    (void)f_mkdir(CONFIG_CPU_DIR);
    (void)f_mkdir(CONFIG_BOARD_DIR);
}

// Original values (to detect changes)
static int orig_fpu, orig_video_adapter;
static int orig_pcspeaker, orig_adlib, orig_soundblaster, orig_tandy, orig_covox, orig_dss, orig_mouse, orig_nes_mouse, orig_nes_joystick, orig_mpu401;
static int orig_cpu_freq, orig_psram_max_freq, orig_flash_max_freq, orig_volume, orig_voltage, orig_mouse_invert_y, orig_mouse_sensitivity, orig_usb_modem;
static int orig_audio_output;
static int orig_stretch_350;
static int orig_svga_refresh;

// UI dimensions
#define MENU_X      10
#define MENU_Y      1
#define MENU_W      60
#define MENU_H      24
#define VISIBLE_ITEMS 18

// Forward declarations
static void draw_settings_menu(void);
static void draw_cpu_speed_menu(void);
static void draw_confirm_dialog(void);
static void draw_confirm_dialog2(void);
static int find_option_index(const int *options, int count, int value);
static void cycle_option(int direction);

static VideoOutputSetting load_video_output_setting(void) {
    FILINFO fno;
    if (f_stat(VIDEO_MARKER_VGA, &fno) == FR_OK)
        return VIDEO_OUTPUT_VGA;
    if (f_stat(VIDEO_MARKER_HDMI, &fno) == FR_OK)
        return VIDEO_OUTPUT_HDMI;
    return VIDEO_OUTPUT_AUTO;
}

static int load_audio_output_setting(void) {
    FILINFO fno;
#if defined(M2P2_HSTX_AUDIO)
    if (f_stat(AUDIO_MARKER_HDMI, &fno) == FR_OK)
        return AUDIO_OUTPUT_HDMI;
#endif
#if HAS_AUDIO_HWAY
    if (f_stat(AUDIO_MARKER_HWAY8930, &fno) == FR_OK)
        return AUDIO_OUTPUT_HWAY8930;
    if (f_stat(AUDIO_MARKER_HWAY, &fno) == FR_OK)
        return AUDIO_OUTPUT_HWAY;
#endif
#if HAS_AUDIO_I2S
    if (f_stat(AUDIO_MARKER_I2S, &fno) == FR_OK)
        return AUDIO_OUTPUT_I2S;
#endif
#if HAS_AUDIO_PWM
    if (f_stat(AUDIO_MARKER_PWM, &fno) == FR_OK)
        return AUDIO_OUTPUT_PWM;
#endif
#if HAS_AUDIO_I2S && HAS_AUDIO_PWM
    return AUDIO_OUTPUT_AUTO;
#elif HAS_AUDIO_I2S
    return AUDIO_OUTPUT_I2S;
#else
    return AUDIO_OUTPUT_PWM;
#endif
}

#if HAS_AUDIO_HWAY || defined(M2P2_HSTX_AUDIO)
static void save_audio_output_setting(int setting) {
    FIL fp;

    audio_output_setting = setting;
    if (config_safe_setup) return; /* commit only on Save & Reset */
    (void)f_unlink(AUDIO_MARKER_PWM);
    (void)f_unlink(AUDIO_MARKER_I2S);
    (void)f_unlink(AUDIO_MARKER_HWAY);
    (void)f_unlink(AUDIO_MARKER_HWAY8930);
#if defined(M2P2_HSTX_AUDIO)
    (void)f_unlink(AUDIO_MARKER_HDMI);
#endif
    if (setting == AUDIO_OUTPUT_AUTO)
        return;

    ensure_marker_dirs();

    const char *create_path = NULL;
    if (setting == AUDIO_OUTPUT_PWM)
        create_path = AUDIO_MARKER_PWM;
    else if (setting == AUDIO_OUTPUT_I2S)
        create_path = AUDIO_MARKER_I2S;
    else if (setting == AUDIO_OUTPUT_HWAY)
        create_path = AUDIO_MARKER_HWAY;
    else if (setting == AUDIO_OUTPUT_HWAY8930)
        create_path = AUDIO_MARKER_HWAY8930;
#if defined(M2P2_HSTX_AUDIO)
    else if (setting == AUDIO_OUTPUT_HDMI)
        create_path = AUDIO_MARKER_HDMI;
#endif

    if (create_path && f_open(&fp, create_path, FA_CREATE_ALWAYS | FA_WRITE) == FR_OK)
        f_close(&fp);
}
#endif

static bool settingsui_has_changes(void) {
    return config_has_changes() || audio_output_setting != orig_audio_output ||
           (config_safe_setup && video_output_setting != orig_video_output);
}

static bool audio_output_requires_restart(void) {
    return audio_output_setting != orig_audio_output;
}

static void save_video_output_setting(VideoOutputSetting setting) {
    FIL fp;

    video_output_setting = setting;
    if (config_safe_setup) return; /* commit only on Save & Reset */
    if (setting == VIDEO_OUTPUT_AUTO) {
        (void)f_unlink(VIDEO_MARKER_VGA);
        (void)f_unlink(VIDEO_MARKER_HDMI);
        return;
    }

    ensure_marker_dirs();

    const char *create_path;
    if (setting == VIDEO_OUTPUT_VGA) {
        (void)f_unlink(VIDEO_MARKER_HDMI);
        create_path = VIDEO_MARKER_VGA;
    } else {
        (void)f_unlink(VIDEO_MARKER_VGA);
        create_path = VIDEO_MARKER_HDMI;
    }

    if (f_open(&fp, create_path, FA_CREATE_ALWAYS | FA_WRITE) == FR_OK)
        f_close(&fp);
}

/* The marker files are boot parameters too. Snapshot the actual original
 * set, not just the selected output (old cards may contain several markers).
 * On a failed save, attempt to restore it before letting the user retry. */
static bool safe_marker_set(const char *path, bool enabled) {
    FRESULT res = f_stat(path, NULL);
    if (res != FR_OK && res != FR_NO_FILE && res != FR_NO_PATH)
        return false;
    if (!enabled)
        return res != FR_OK || f_unlink(path) == FR_OK;
    if (res == FR_OK) return true;
    FIL fp;
    if (f_open(&fp, path, FA_WRITE | FA_CREATE_NEW) != FR_OK) return false;
    return f_close(&fp) == FR_OK;
}

static bool safe_save_settings(void) {
    const struct {
        const char *path;
        bool changed, wanted;
    } markers[] = {
        { VIDEO_MARKER_VGA, video_output_setting != orig_video_output,
          video_output_setting == VIDEO_OUTPUT_VGA },
        { VIDEO_MARKER_HDMI, video_output_setting != orig_video_output,
          video_output_setting == VIDEO_OUTPUT_HDMI },
        { AUDIO_MARKER_PWM, audio_output_setting != orig_audio_output,
          audio_output_setting == AUDIO_OUTPUT_PWM },
        { AUDIO_MARKER_I2S, audio_output_setting != orig_audio_output,
          audio_output_setting == AUDIO_OUTPUT_I2S },
        { AUDIO_MARKER_HWAY, audio_output_setting != orig_audio_output,
          audio_output_setting == AUDIO_OUTPUT_HWAY },
        { AUDIO_MARKER_HWAY8930, audio_output_setting != orig_audio_output,
          audio_output_setting == AUDIO_OUTPUT_HWAY8930 },
#if defined(M2P2_HSTX_AUDIO)
        { AUDIO_MARKER_HDMI, audio_output_setting != orig_audio_output,
          audio_output_setting == AUDIO_OUTPUT_HDMI },
#endif
    };
    enum { N = sizeof(markers) / sizeof(markers[0]) };
    bool existed[N];
    for (unsigned i = 0; i < N; ++i) {
        if (!markers[i].changed) continue;
        FRESULT res = f_stat(markers[i].path, NULL);
        if (res != FR_OK && res != FR_NO_FILE && res != FR_NO_PATH)
            return false;
        existed[i] = res == FR_OK;
    }
    for (unsigned i = 0; i < N; ++i)
        if (markers[i].changed && !safe_marker_set(markers[i].path, markers[i].wanted))
            goto rollback;
    if (config_has_changes() && !config_safe_save())
        goto rollback;
    return true;

rollback:
    for (unsigned i = 0; i < N; ++i)
        if (markers[i].changed)
            (void)safe_marker_set(markers[i].path, existed[i]);
    return false;
}

void settingsui_init(void) {
    settings_state = SETTINGS_CLOSED;
    restart_requested = false;
}

void settingsui_open(void) {
    if (settings_state != SETTINGS_CLOSED) return;

    // Store original values
    orig_video_adapter = config_get_video_adapter();
    orig_fpu = config_get_fpu();
    orig_pcspeaker = config_get_pcspeaker();
    orig_adlib = config_get_adlib();
    orig_soundblaster = config_get_soundblaster();
    orig_tandy = config_get_tandy();
    orig_mpu401 = config_get_mpu401();
    orig_covox = config_get_covox();
    orig_dss = config_get_dss();
    orig_mouse = config_get_mouse();
    orig_nes_mouse = config_get_nes_mouse();
    orig_nes_joystick = config_get_nes_joystick();
    orig_cpu_freq = config_get_cpu_freq();
    orig_mips_limit = config_get_mips_limit();
    orig_psram_max_freq = config_get_psram_max_freq();
    orig_flash_max_freq = config_get_flash_max_freq();
    orig_volume = config_safe_setup ? config_get_volume() : audio_get_volume();
    orig_voltage = config_get_voltage();
    orig_mouse_invert_y = config_get_mouse_invert_y();
    orig_mouse_sensitivity = config_get_mouse_sensitivity();
    orig_usb_modem = config_get_usb_modem();
    orig_stretch_350 = config_get_stretch_350();
    orig_svga_refresh = config_get_svga_refresh();
    audio_output_setting = load_audio_output_setting();
    orig_audio_output = audio_output_setting;
    video_output_setting = load_video_output_setting();
    orig_video_output = video_output_setting;

    settings_state = SETTINGS_MAIN;
    selected_item = 0;
    scroll_offset = 0;
    osd_clear();
    osd_show();
    draw_settings_menu();
#ifdef MURM_EXT_HOST
    osd_present();
#endif
}

void settingsui_close(void) {
    if (config_safe_setup) {
        settings_state = SETTINGS_CLOSED; /* caller always reboots */
        return;
    }
    // Restore original values if not confirmed
    if ((settings_state == SETTINGS_MAIN || settings_state == SETTINGS_CPU_SPEED) && settingsui_has_changes()) {
#ifndef MURM_EXT_HOST
        config_set_video_adapter(orig_video_adapter);
#endif
        config_set_fpu(orig_fpu);
#ifndef MURM_EXT_HOST
        config_set_cpu_freq(orig_cpu_freq);
#endif
        config_set_mips_limit(orig_mips_limit);
        config_set_psram_max_freq(orig_psram_max_freq);
        config_set_flash_max_freq(orig_flash_max_freq);
        config_set_voltage(orig_voltage);
        config_set_mouse_invert_y(orig_mouse_invert_y);
        config_set_mouse_sensitivity(orig_mouse_sensitivity);
        config_set_usb_modem(orig_usb_modem);
#ifndef MURM_EXT_HOST
        config_set_stretch_350(orig_stretch_350);
        config_set_svga_refresh(orig_svga_refresh);
        audio_set_volume(orig_volume);
#endif
#if HAS_AUDIO_HWAY || defined(M2P2_HSTX_AUDIO)
        if (audio_output_setting != orig_audio_output)
            save_audio_output_setting(orig_audio_output);
#endif
        config_clear_changes();
    }
    settings_state = SETTINGS_CLOSED;
    osd_hide();
}

bool settingsui_is_open(void) {
    return settings_state != SETTINGS_CLOSED;
}

bool settingsui_restart_requested(void) {
    return restart_requested;
}

void settingsui_clear_restart(void) {
    restart_requested = false;
}

static int find_option_index(const int *options, int count, int value) {
    for (int i = 0; i < count; i++) {
        if (options[i] == value) return i;
    }
    return 0;
}

/* 0 is automatic: with the clock as it is, if that was the setting at the start, too */
static void format_memory_clock(char *value, size_t size, int mhz, unsigned window) {
    if (mhz > 0) snprintf(value, size, "< %d MHz >", mhz);
    else if (config_safe_setup || (window ? orig_psram_max_freq : orig_flash_max_freq) > 0) snprintf(value, size, "< Auto >");
    else snprintf(value, size, "< Auto: %d MHz >", qmi_clock_mhz(window));
}

static void cycle_option(int direction) {
#ifdef MURM_EXT_HOST
    /* Read-only rows are not merely cosmetic. Never run their setters,
     * including the local video marker-file writer. */
    if (host_fixed_value(selected_item, 0)) return;
#endif
    int idx, count;
    const int *options;

    switch (selected_item) {
        case SETTING_VIDEO: {
            /* VGA 512K is last. Safe setup has not looked at PSRAM: the
             * boot falls back to VGA 256K without it. */
            const int n = config_safe_setup || video_profile_vga512_available()
                ? VIDEO_ADAPTER_COUNT : VIDEO_ADAPTER_VGA512;
            config_set_video_adapter((config_get_video_adapter() + direction + n) % n);
            break;
        }

        case SETTING_STRETCH_350:
            config_set_stretch_350(!config_get_stretch_350());
            break;

        case SETTING_SVGA_REFRESH:
            config_set_svga_refresh(config_get_svga_refresh() == 60 ? 72 : 60);
            break;

        case SETTING_VOL:
            options = vol_options;
            count = vol_option_count;
            idx = find_option_index(options, count, config_safe_setup ? config_get_volume() : audio_get_volume());
            idx = (idx + direction + count) % count;
            if (!config_safe_setup) audio_set_volume(options[idx]);
            config_set_volume(options[idx]);
            break;

        case SETTING_FPU:
            config_set_fpu(config_get_fpu() ? 0 : 1);
            break;

        case SETTING_PCSPEAKER:
            config_set_pcspeaker(config_get_pcspeaker() ? 0 : 1);
            break;

        case SETTING_ADLIB:
            config_set_adlib(config_get_adlib() ? 0 : 1);
            break;

        case SETTING_SOUNDBLASTER:
            config_set_soundblaster(config_get_soundblaster() ? 0 : 1);
            break;

        case SETTING_TANDY:
            if (!video_profile_is_tga())
                config_set_tandy(config_get_tandy() ? 0 : 1);
            break;

        case SETTING_MPU401:
            config_set_mpu401(config_get_mpu401() ? 0 : 1);
            break;

        case SETTING_COVOX: {
            /* Keep legacy numeric value 2 == Sound Master 240h in the INI,
             * but present the more useful 220h variant first in the menu. */
            static const int modes[] = {
                COVOX_DISABLED, COVOX_ENABLED,
                COVOX_SOUND_MASTER_220, COVOX_SOUND_MASTER_240
            };
            int current = config_get_covox();
            int idx = 0;
            for (int i = 0; i < 4; ++i)
                if (modes[i] == current) { idx = i; break; }
            idx = (idx + direction + 4) % 4;
            config_set_covox(modes[idx]);
            break;
        }

        case SETTING_DSS:
            config_set_dss(config_get_dss() ? 0 : 1);
            break;

        case SETTING_MOUSE:
            config_set_mouse(config_get_mouse() ? 0 : 1);
            if (config_get_mouse()) config_set_nes_mouse(0);
            break;

        case SETTING_MOUSE_SENSITIVITY: {
            int value = config_get_mouse_sensitivity();
            value = (value + direction + 9) % 9;
            config_set_mouse_sensitivity(value);
            break;
        }

        case SETTING_NES_MOUSE:
            config_set_nes_mouse(config_get_nes_mouse() ? 0 : 1);
            /* One pad, one role: mouse emulation and the game port cannot
             * both be driven from it. */
            if (config_get_nes_mouse()) {
                config_set_mouse(0);
                config_set_nes_joystick(0);
            }
            break;

        case SETTING_NUMPAD_MOUSE:
            /* Not exclusive: it feeds the same emulated mouse as a real
             * PS/2 or USB mouse and the NES pad. */
            config_set_numpad_mouse(config_get_numpad_mouse() ? 0 : 1);
            break;

        case SETTING_NES_JOYSTICK:
            config_set_nes_joystick(config_get_nes_joystick() ? 0 : 1);
            if (config_get_nes_joystick()) config_set_nes_mouse(0);
            break;

        case SETTING_USB_JOYSTICK:
            /* Not exclusive with the NES pad: both feed the same
             * emulated stick, so either can drive it. */
            config_set_usb_joystick(config_get_usb_joystick() ? 0 : 1);
            break;

        case SETTING_MOUSE_JOYSTICK: {
            int mode = config_get_mouse_joystick();
            mode = (mode + direction + 3) % 3;
            config_set_mouse_joystick(mode);
            break;
        }

        case SETTING_JOYSTICK_BUTTONS:
            config_set_joystick_swap_buttons(config_get_joystick_swap_buttons() ? 0 : 1);
            break;

        case SETTING_USB_MODEM:
            config_set_usb_modem(config_get_usb_modem() ? 0 : 1);
            break;

        case SETTING_MOUSE_INVERT_Y:
            config_set_mouse_invert_y(config_get_mouse_invert_y() ? 0 : 1);
            break;

        case SETTING_CPU_FREQ: {
            int first = (config_safe_setup || SELECT_VGA) ? 0 : find_option_index(cpu_freq_options, cpu_freq_option_count, 504);
            int value = config_get_cpu_freq();
            if (!config_safe_setup && !SELECT_VGA && value < 504) value = 504;
            idx = find_option_index(cpu_freq_options + first, cpu_freq_option_count - first, value);
            count = cpu_freq_option_count - first;
            idx = (idx + direction + count) % count;
            config_set_cpu_freq(cpu_freq_options[first + idx]);
            break;
        }

        case SETTING_VOLTAGE:
            options = voltage_options;
            count = voltage_option_count;
            idx = find_option_index(options, count, config_get_voltage());
            idx = (idx + direction + count) % count;
            config_set_voltage(options[idx]);
            break;

        case SETTING_PSRAM_FREQ:
            options = psram_freq_options;
            count = psram_freq_option_count;
            idx = find_option_index(options, count, config_get_psram_max_freq());
            idx = (idx + direction + count) % count;
            config_set_psram_max_freq(options[idx]);
            break;

        case SETTING_FLASH_FREQ:
            options = flash_freq_options;
            count = flash_freq_option_count;
            idx = find_option_index(options, count, config_get_flash_max_freq());
            idx = (idx + direction + count) % count;
            config_set_flash_max_freq(options[idx]);
            break;

        case SETTING_AUDIO_OUTPUT: {
#if HAS_AUDIO_HWAY || defined(M2P2_HSTX_AUDIO)
            static const int outputs[] = {
#if HAS_AUDIO_I2S && HAS_AUDIO_PWM
                AUDIO_OUTPUT_AUTO,
#endif
#if HAS_AUDIO_PWM || !HAS_AUDIO_I2S
                AUDIO_OUTPUT_PWM,
#endif
#if HAS_AUDIO_I2S
                AUDIO_OUTPUT_I2S,
#endif
#if HAS_AUDIO_HWAY
                AUDIO_OUTPUT_HWAY, AUDIO_OUTPUT_HWAY8930,
#endif
#if defined(M2P2_HSTX_AUDIO)
                AUDIO_OUTPUT_HDMI,
#endif
            };
            const int output_count = (int)(sizeof(outputs) / sizeof(outputs[0]));
            int pos = find_option_index(outputs, output_count, audio_output_setting);
            pos = (pos + direction + output_count) % output_count;
            save_audio_output_setting(outputs[pos]);
#endif
            break;
        }

        case SETTING_VIDEO_OUTPUT: {
            int value = (int)video_output_setting;
            value = (value + direction + 3) % 3;
            save_video_output_setting((VideoOutputSetting)value);
            break;
        }
        case SETTING_USB_ROLE:
            if (config_safe_setup)
                config_set_usb_mode(config_get_usb_mode() == USB_MODE_HOST ? USB_MODE_DEVICE : USB_MODE_HOST);
            break;
    }
}

/* On the right border: which part of the items is in the window */
static void draw_scrollbar(int count) {
    enum { TRACK = VISIBLE_ITEMS - 2 };
    if (count <= VISIBLE_ITEMS) return;
    const int thumb = TRACK * VISIBLE_ITEMS / count;
    const int from = ((TRACK - thumb) * scroll_offset + (count - VISIBLE_ITEMS) / 2) / (count - VISIBLE_ITEMS);
    const int x = MENU_X + MENU_W - 1, y = MENU_Y + 2;
    osd_putchar(x, y, '\x1e', OSD_ATTR_BORDER);
    for (int i = 0; i < TRACK; ++i)
        osd_putchar(x, y + 1 + i, i >= from && i < from + thumb ? '\xdb' : '\xb0', OSD_ATTR_BORDER);
    osd_putchar(x, y + 1 + TRACK, '\x1f', OSD_ATTR_BORDER);
}

static void draw_settings_menu(void) {
    // Draw plasma background (animated) - covers everything outside window
    osd_draw_plasma_background(plasma_frame * 3, MENU_X, MENU_Y, MENU_W, MENU_H);

    // Draw box with title on border
    osd_draw_box(MENU_X, MENU_Y, MENU_W, MENU_H, OSD_ATTR_BORDER);
    osd_fill(MENU_X + 1, MENU_Y + 1, MENU_W - 2, MENU_H - 2, ' ', OSD_ATTR_NORMAL);
    osd_print_center(MENU_Y,
#ifdef MURM_EXT_HOST
                     config_safe_setup ? " Safe Setup - EXT HOST " : " Settings - EXT HOST ",
#else
                     config_safe_setup ? " Safe Setup " : " Settings ",
#endif
                     OSD_ATTR(OSD_YELLOW, OSD_BLUE));

    // Settings items
    const char *labels[] = {
        "Volume:",
        "Video adapter:",
        "Stretch 350-line modes:",
        "800x600 refresh:",
        "FPU (387):",
        "PC Speaker:",
        "AdLib:",
        "SoundBlaster:",
        "Roland MPU-401:",
        "Tandy Sound:",
        "Covox:",
        "Disney Sound Source (LPT1):",
#ifdef MURM_EXT_HOST
        "USB Mouse:",
#else
        "PS/2 or USB Mouse:",
#endif
        "Mouse speed:",
        "NES Mouse:",
        "NumPad Mouse (NumLock off):",
        "NES Joystick:",
        "USB Joystick:",
        "Mouse as Joystick:",
        "Joystick buttons:",
        "USB modem:",
        "Invert Mouse Y:",
        "CPU:",
#ifdef MURM_EXT_HOST
        "RP2350 Freq (HOST):",
#else
        "RP2350 Freq:",
#endif
        "CPU Voltage:",
        "PSRAM Max Freq:",
        "Flash Max Freq:",
        "Audio output:",
#ifdef MURM_EXT_HOST
        "VGA/HDMI (SLAVE):",
#else
        "VGA/HDMI:",
#endif
        "USB role on next boot:"
    };
    char value[24];
#ifdef MURM_EXT_HOST
    const uint8_t ready_caps = ext_host_ready_capabilities();
#endif

    for (int i = 0; i < settings_item_count() && i < VISIBLE_ITEMS; i++) {
        int setting_idx = i + scroll_offset;
        if (setting_idx >= settings_item_count()) break;

        int y = MENU_Y + 2 + i;
        uint8_t attr = (setting_idx == selected_item) ? OSD_ATTR_SELECTED : OSD_ATTR_NORMAL;
#ifdef MURM_EXT_HOST
        const char *fixed = host_fixed_value(setting_idx, ready_caps);
        if (fixed && setting_idx != selected_item)
            attr = OSD_ATTR(OSD_LIGHTGRAY, OSD_BLUE);
#endif

        osd_fill(MENU_X + 2, y, MENU_W - 4, 1, ' ', attr);
        osd_print(MENU_X + 3, y, labels[setting_idx], attr);

        // Format value
#ifdef MURM_EXT_HOST
        if (fixed)
            snprintf(value, sizeof(value), "%s", fixed);
        else
#endif
        switch (setting_idx) {
            case SETTING_VIDEO: {
                snprintf(value, sizeof(value), "< %s >",
                         video_profile_menu_name(config_get_video_adapter()));
                break;
            }
            case SETTING_STRETCH_350:
                snprintf(value, sizeof(value), "< %s >", config_get_stretch_350() ? "Yes" : "No");
                break;
            case SETTING_SVGA_REFRESH:
                snprintf(value, sizeof(value), "< %d Hz >", config_get_svga_refresh());
                break;
            case SETTING_VOL:
                snprintf(value, sizeof(value), "< %d >", config_safe_setup ? config_get_volume() : audio_get_volume());
                break;
            case SETTING_FPU:
                snprintf(value, sizeof(value), "< %s >", config_get_fpu() ? "Enabled" : "Disabled");
                break;
            case SETTING_PCSPEAKER:
                snprintf(value, sizeof(value), "< %s >", config_get_pcspeaker() ? "Enabled" : "Disabled");
                break;
            case SETTING_ADLIB:
                snprintf(value, sizeof(value), "< %s >", config_get_adlib() ? "Enabled" : "Disabled");
                break;
            case SETTING_SOUNDBLASTER:
                snprintf(value, sizeof(value), "< %s >", config_get_soundblaster() ? "Enabled" : "Disabled");
                break;
            case SETTING_TANDY:
                /* The sound chip of the Tandy 1000 comes with its adapter. */
                snprintf(value, sizeof(value), "< %s >",
                         video_profile_is_tga() ? "With TGA" :
                         config_get_tandy() ? "Enabled" : "Disabled");
                break;
            case SETTING_MPU401:
                snprintf(value, sizeof(value), "< %s >", config_get_mpu401() ? "Enabled" : "Disabled");
                break;
            case SETTING_COVOX: {
                const char *name = "Disabled";
                switch (config_get_covox()) {
                case COVOX_ENABLED:          name = "Speech Thing (LPT2)"; break;
                case COVOX_SOUND_MASTER_220: name = "Sound Master (220h)"; break;
                case COVOX_SOUND_MASTER_240: name = "Sound Master (240h)"; break;
                default: break;
                }
                snprintf(value, sizeof(value), "< %s >", name);
                break;
            }
            case SETTING_DSS:
                snprintf(value, sizeof(value), "< %s >", config_get_dss() ? "Enabled" : "Disabled");
                break;
            case SETTING_MOUSE:
                snprintf(value, sizeof(value), "< %s >", config_get_mouse() ? "Enabled" : "Disabled");
                break;
            case SETTING_MOUSE_SENSITIVITY: {
                static const char *names[] = {
                    "1/4x", "1/3x", "1/2x", "2/3x", "1x",
                    "1.5x", "2x", "3x", "4x"
                };
                snprintf(value, sizeof(value), "< %s >", names[config_get_mouse_sensitivity()]);
                break;
            }
            case SETTING_NES_MOUSE:
                snprintf(value, sizeof(value), "< %s >", config_get_nes_mouse() ? "Enabled" : "Disabled");
                break;
            case SETTING_NUMPAD_MOUSE:
                snprintf(value, sizeof(value), "< %s >", config_get_numpad_mouse() ? "Enabled" : "Disabled");
                break;
            case SETTING_NES_JOYSTICK:
                snprintf(value, sizeof(value), "< %s >", config_get_nes_joystick() ? "Enabled" : "Disabled");
                break;
            case SETTING_USB_JOYSTICK:
                snprintf(value, sizeof(value), "< %s >", config_get_usb_joystick() ? "Enabled" : "Disabled");
                break;
            case SETTING_MOUSE_JOYSTICK: {
                static const char *names[] = { "Disabled", "Only", "Both" };
                int mode = config_get_mouse_joystick();
                if (mode < MOUSE_JOYSTICK_DISABLED || mode > MOUSE_JOYSTICK_BOTH)
                    mode = MOUSE_JOYSTICK_DISABLED;
                snprintf(value, sizeof(value), "< %s >", names[mode]);
                break;
            }
            case SETTING_JOYSTICK_BUTTONS:
                snprintf(value, sizeof(value), "< %s >", config_get_joystick_swap_buttons() ? "Swapped" : "Normal");
                break;
            case SETTING_USB_MODEM:
                snprintf(value, sizeof(value), "< %s >", config_get_usb_modem() ? "COM1" : "None");
                break;
            case SETTING_MOUSE_INVERT_Y:
                snprintf(value, sizeof(value), "< %s >", config_get_mouse_invert_y() ? "Yes" : "No");
                break;
            case SETTING_CPU_SPEED: {
                int milli = config_get_mips_limit();
                if (milli < 0)
                    snprintf(value, sizeof(value), "UNLIMITED >");
                else
                    snprintf(value, sizeof(value), "%d.%03d MIPS >", milli / 1000, milli % 1000);
                break;
            }
            case SETTING_CPU_FREQ: {
                int mhz = config_get_cpu_freq();
                if (!config_safe_setup && !SELECT_VGA && mhz < 504) mhz = 504;
                snprintf(value, sizeof(value), "< %d MHz >", mhz);
                break;
            }
            case SETTING_VOLTAGE: {
                int idx = find_option_index(voltage_options, voltage_option_count, config_get_voltage());
                snprintf(value, sizeof(value), "< %s >", voltage_labels[idx]);
                break;
            }
            case SETTING_PSRAM_FREQ:
                format_memory_clock(value, sizeof(value), config_get_psram_max_freq(), 1);
                break;
            case SETTING_FLASH_FREQ:
                format_memory_clock(value, sizeof(value), config_get_flash_max_freq(), 0);
                break;
            case SETTING_AUDIO_OUTPUT: {
#if HAS_AUDIO_HWAY || defined(M2P2_HSTX_AUDIO)
                const char *name = "?";
                switch (audio_output_setting) {
                    case AUDIO_OUTPUT_AUTO: name = "Autodetect"; break;
                    case AUDIO_OUTPUT_PWM:  name = "PWM"; break;
                    case AUDIO_OUTPUT_I2S:  name = "I2S"; break;
                    case AUDIO_OUTPUT_HWAY:     name = "HW AY-3-8910"; break;
                    case AUDIO_OUTPUT_HWAY8930: name = "HW AY8930"; break;
                    case AUDIO_OUTPUT_HDMI: name = "HDMI"; break;
                }
                snprintf(value, sizeof(value), "< %s >", name);
#elif HAS_AUDIO_I2S
                snprintf(value, sizeof(value), "  I2S");
#else
                snprintf(value, sizeof(value), "  PWM");
#endif
                break;
            }
            case SETTING_VIDEO_OUTPUT: {
                static const char *names[] = { "Autodetect", "VGA", "HDMI" };
                snprintf(value, sizeof(value), "< %s >", names[video_output_setting]);
                break;
            }
            case SETTING_USB_ROLE:
                snprintf(value, sizeof(value), "< %s >", config_get_usb_mode() == USB_MODE_HOST ? "HOST" : "DEVICE");
                break;
        }
        // Right-align value
        int val_len = strlen(value);
        osd_print(MENU_X + MENU_W - 4 - val_len, y, value, attr);
    }

    draw_scrollbar(settings_item_count());

    // Show if changes pending
    if (settingsui_has_changes()) {
        osd_print_center(MENU_Y + MENU_H - 4, config_safe_setup ? "* Changes pending - reboot required" : "* Changes pending - Enter to apply", OSD_ATTR_HIGHLIGHT);
    }

    // Help (centered)
    osd_print_center(MENU_Y + MENU_H - 2, config_safe_setup ?
        "\x18\x19\x1b\x1a: Edit  Enter: Save+Reset  Esc: Discard+Reset" :
        "\x18\x19: Select  \x1b\x1a: Change  Enter: Apply  Esc: Cancel", OSD_ATTR_HIGHLIGHT);
}

static int cpu_speed_rows(void) {
    return CPU_SPEED_COUNT + (cpu_speed_custom > 0);
}

static void open_cpu_speed_menu(void) {
    const int milli = config_get_mips_limit();
    cpu_speed_custom = 0;
    cpu_speed_selected = CPU_SPEED_COUNT - 1;
    if (milli > 0) {
        for (int i = 0; i < CPU_SPEED_COUNT; ++i) {
            if (cpu_speed_modes[i].milli == milli) {
                cpu_speed_selected = i;
                goto opened;
            }
        }
        cpu_speed_custom = milli;
        cpu_speed_selected = CPU_SPEED_COUNT;
    }
opened:
    settings_state = SETTINGS_CPU_SPEED;
    draw_cpu_speed_menu();
}

static void draw_cpu_speed_menu(void) {
    osd_draw_plasma_background(plasma_frame * 3, MENU_X, MENU_Y, MENU_W, MENU_H);
    osd_draw_box(MENU_X, MENU_Y, MENU_W, MENU_H, OSD_ATTR_BORDER);
    osd_fill(MENU_X + 1, MENU_Y + 1, MENU_W - 2, MENU_H - 2, ' ', OSD_ATTR_NORMAL);
    osd_print_center(MENU_Y, " CPU speed ", OSD_ATTR(OSD_YELLOW, OSD_BLUE));
    osd_print(MENU_X + 3, MENU_Y + 2, "Mode        Reference CPU                 MIPS", OSD_ATTR_HIGHLIGHT);
    for (int i = 0; i < cpu_speed_rows(); ++i) {
        const bool custom = i == CPU_SPEED_COUNT;
        const int milli = custom ? cpu_speed_custom : cpu_speed_modes[i].milli;
        const char *name = custom ? "CUSTOM" : cpu_speed_modes[i].name;
        const char *cpu = custom ? "INI value" : cpu_speed_modes[i].cpu;
        const uint8_t attr = i == cpu_speed_selected ? OSD_ATTR_SELECTED : OSD_ATTR_NORMAL;
        const int y = MENU_Y + 4 + i;
        char line[54], speed[16];
        if (milli < 0) snprintf(speed, sizeof(speed), "-");
        else snprintf(speed, sizeof(speed), "%d.%03d", milli / 1000, milli % 1000);
        snprintf(line, sizeof(line), "%-11s %-26s %9s", name, cpu, speed);
        osd_fill(MENU_X + 2, y, MENU_W - 4, 1, ' ', attr);
        osd_print(MENU_X + 3, y, line, attr);
    }
    osd_print_center(MENU_Y + MENU_H - 4, "Approximate speed classes (not cycle-accurate)", OSD_ATTR_NORMAL);
    osd_print_center(MENU_Y + MENU_H - 2, "\x18\x19: Select   Enter: Apply   Esc: Back", OSD_ATTR_HIGHLIGHT);
}

static void draw_confirm_dialog(void) {
    int dx = 20, dy = 10, dw = 40, dh = 5;
    // Draw dialog box with red background (no shadow)
    uint8_t dialog_attr = OSD_ATTR(OSD_WHITE, OSD_RED);
    osd_draw_box(dx, dy, dw, dh, dialog_attr);
    osd_fill(dx + 1, dy + 1, dw - 2, dh - 2, ' ', dialog_attr);
    osd_print(dx + 3, dy + 2, config_safe_setup ? "Y: Save+Reset  N: Discard+Reset" :
              "Save settings and restart? (Y/N)", dialog_attr);
}

static void draw_confirm_dialog2(void) {
    int dx = 20, dy = 10, dw = 40, dh = 5;
    // Draw dialog box with red background (no shadow)
    uint8_t dialog_attr = OSD_ATTR(OSD_WHITE, OSD_RED);
    osd_draw_box(dx, dy, dw, dh, dialog_attr);
    osd_fill(dx + 1, dy + 1, dw - 2, dh - 2, ' ', dialog_attr);
    osd_print(dx + 3, dy + 2, "Save settings no-restart? (Y/N)", dialog_attr);
}

bool settingsui_handle_key(int keycode, bool is_down) {
    // Escape takes effect on break; navigation keeps make/typematic.
    if (keycode == KEY_ESC ? is_down : !is_down) return true;

    switch (settings_state) {
        case SETTINGS_MAIN:
            switch (keycode) {
                case KEY_UP:
                    if (selected_item > 0) {
                        selected_item--;
                    } else {
                        // Wrap to last item
                        selected_item = settings_item_count() - 1;
                        scroll_offset = settings_item_count() - VISIBLE_ITEMS;
                        if (scroll_offset < 0) scroll_offset = 0;
                    }
                    // Adjust scroll if needed
                    if (selected_item < scroll_offset) {
                        scroll_offset = selected_item;
                    }
                    draw_settings_menu();
                    break;

                case KEY_DOWN:
                    if (selected_item < settings_item_count() - 1) {
                        selected_item++;
                    } else {
                        // Wrap to first item
                        selected_item = 0;
                        scroll_offset = 0;
                    }
                    // Adjust scroll if needed
                    if (selected_item >= scroll_offset + VISIBLE_ITEMS) {
                        scroll_offset = selected_item - VISIBLE_ITEMS + 1;
                    }
                    draw_settings_menu();
                    break;

                case KEY_LEFT:
                    if (selected_item == SETTING_CPU_SPEED) open_cpu_speed_menu();
                    else { cycle_option(-1); draw_settings_menu(); }
                    break;

                case KEY_RIGHT:
                    if (selected_item == SETTING_CPU_SPEED) open_cpu_speed_menu();
                    else { cycle_option(1); draw_settings_menu(); }
                    break;

                case KEY_ENTER:
                    if (selected_item == SETTING_CPU_SPEED) {
                        open_cpu_speed_menu();
                    } else if (config_safe_setup) {
                        if (settingsui_has_changes()) {
                            settings_state = SETTINGS_CONFIRM_SAVE_RESTART;
                            draw_confirm_dialog();
                        } else settingsui_close();
                    } else if (settingsui_has_changes()) {
                        if (config_get_mips_limit() != orig_mips_limit &&
                            !config_hw_changed() && !audio_output_requires_restart()) {
                            settings_state = SETTINGS_CONFIRM_SAVE;
                            draw_confirm_dialog2();
                        } else {
                            settings_state = SETTINGS_CONFIRM_SAVE_RESTART;
                            draw_confirm_dialog();
                        }
                    } else {
                        settingsui_close();
                    }
                    break;

                case KEY_ESC:
                    if (config_safe_setup) {
                        settingsui_close();
                    } else if (audio_output_requires_restart()) {
                        settings_state = SETTINGS_CONFIRM_SAVE_RESTART;
                        draw_confirm_dialog();
                    } else if (config_has_changes()) {
                        settings_state = SETTINGS_CONFIRM_SAVE;
                        draw_confirm_dialog2();
                    } else {
                        settingsui_close();
                    }
                    break;
            }
            break;

        case SETTINGS_CPU_SPEED:
            switch (keycode) {
                case KEY_UP:
                    cpu_speed_selected = (cpu_speed_selected + cpu_speed_rows() - 1) % cpu_speed_rows();
                    draw_cpu_speed_menu();
                    break;
                case KEY_DOWN:
                    cpu_speed_selected = (cpu_speed_selected + 1) % cpu_speed_rows();
                    draw_cpu_speed_menu();
                    break;
                case KEY_ENTER:
                    config_set_mips_limit(cpu_speed_selected == CPU_SPEED_COUNT ?
                                          cpu_speed_custom : cpu_speed_modes[cpu_speed_selected].milli);
                    /* Return to Settings; normal save/cancel rules apply. */
                    settings_state = SETTINGS_MAIN;
                    draw_settings_menu();
                    break;
                case KEY_ESC:
                    settings_state = SETTINGS_MAIN;
                    draw_settings_menu();
                    break;
            }
            break;

        case SETTINGS_CONFIRM_SAVE_RESTART:
            // Y = 21, N = 49
            if (keycode == 21) {  // Y
                if (!(config_safe_setup ? safe_save_settings() : config_save_all())) {
                    settings_state = SETTINGS_MAIN;
                    draw_settings_menu();
                    osd_print_center(MENU_Y + MENU_H - 4, "Could not save settings", OSD_ATTR_HIGHLIGHT);
                    break;
                }
                restart_requested = true;
                settings_state = SETTINGS_CLOSED;
                if (!config_safe_setup) osd_hide();
            } else if (config_safe_setup && keycode == 49) {
                settingsui_close();
            } else if (keycode == 49 || keycode == KEY_ESC) {  // N or Escape
                settings_state = SETTINGS_MAIN;
                draw_settings_menu();
            }
            break;

        case SETTINGS_CONFIRM_SAVE:
            // Y = 21, N = 49
            if (keycode == 21) {  // Y
                config_save_all();
                settings_state = SETTINGS_CLOSED;
                osd_hide();
            } else if (keycode == 49 || keycode == KEY_ESC) {  // N or Escape
                /* Runtime speed must be rolled back when saving is refused. */
                config_set_mips_limit(orig_mips_limit);
                settingsui_close();
            }
            break;

        default:
            break;
    }

    return true;
}

void settingsui_animate(void) {
    if (settings_state == SETTINGS_CLOSED) return;
    plasma_frame++;

    // Only update plasma background, not the window content
    osd_draw_plasma_background(plasma_frame * 3, MENU_X, MENU_Y, MENU_W, MENU_H);
}
