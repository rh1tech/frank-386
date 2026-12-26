/**
 * murm-286 - i386 PC Emulator for RP2350
 *
 * Disk UI - on-screen disk manager for inserting/ejecting disk images
 * at runtime. Triggered by Win+F12 hotkey.
 *
 * Copyright (c) 2026 Mikhail Matveev <xtreme@rh1.tech>
 * SPDX-License-Identifier: MIT
 */

#include "diskui.h"
#include "vga_osd.h"
#include "disk.h"
#include "pc.h"
#include "config_save.h"
#include "espflash.h"
#ifdef USB_HID_ENABLED
#include "usbmsc_device.h"
#endif
#include "ff.h"
#include <string.h>
#include <strings.h>  // For strcasecmp
#include <stdio.h>
#include <stdlib.h>
#include <hardware/watchdog.h>

// Menu states
typedef enum {
    MENU_CLOSED,
    MENU_MAIN,          // Drive selection
    MENU_FILE_BROWSER,  // File selection for a drive
    MENU_MODEM_FLASH,   // ESP32 programming progress
    MENU_MODEM_RESULT   // ESP32 programming result, waits for a key
} MenuState;

// Drive table — matches DiskUIDrive enum order from diskui.h
// NOTE: update diskui.h (DriveInfo, DiskUIDrive, DRIVE_TOTAL) to match
static const DriveInfo drive_table[DRIVE_TOTAL] = {
    { "FDD-0",  "Floppy"   },  // DRIVE_FDD0
    { "FDD-1",  "Floppy"   },  // DRIVE_FDD1
    { "ATA0-0", "ATA Disk" },  // DRIVE_ATA0_0
    { "ATA0-1", "ATA Disk" },  // DRIVE_ATA0_1
    { "ATA1-0", "ATA Disk" },  // DRIVE_ATA1_0
    { "ATA1-1", "ATA Disk" },  // DRIVE_ATA1_1
    { "SD-CARD", "Via BIOS  [only]" },  // DRIVE_SD_CARD  (On/Off toggle)
    { "  USB",   " mode"         },  // DRIVE_USB_MODE (HOST/DEVICE toggle)
    { "  USB",   " modem"        },  // DRIVE_ESP_FW
    { " BIOS",   "System"   },  // DRIVE_BIOS
    { " BOOT",   "OS"       },  // DRIVE_NATIVE_DOS
};

// Menu state
static MenuState menu_state   = MENU_CLOSED;
static int selected_row       = 0;  // Current row in main menu (0..DRIVE_TOTAL-1)
static int selected_file      = 0;
static int file_scroll_offset = 0;
// selected_row intentionally persists between open/close — preserves position

// Pending changes: track what the user wants for each drive
// NULL = eject/native BIOS, non-NULL = full selected filename
/* Internal selection marker: an ATAPI device with no inserted medium.
 * Unlike NULL ([empty]), it is saved as cdX= in config.ini. */
#define CDROM_EMPTY "[CD-ROM]"
static char *pending_filename[DRIVE_TOTAL];
static bool pending_changed[DRIVE_TOTAL];  // true if user modified this drive
static bool reboot_required;               // derived from pending reboot-only changes
static bool modem_flash_requested = false;

// Pending values for the SD-CARD placement / USB mode. They are
// only written to the config on "Save and Reboot" so config_get_usb_mode()
// keeps reflecting the *running* mode until then. Initialised in diskui_open().
static int pending_raw_sd;                 // RAW_SD_HDD_*
static int pending_usb_mode;               // USB_MODE_HOST / USB_MODE_DEVICE
static int pending_native_dos;              // 1 = native FreeDOS, 0 = guest boot media
typedef struct {
    DIR dir;
    FILINFO fno;
    char *dir_path;
} BrowserState;

static BrowserState *browser;
static int  file_count   = 0;
static int  plasma_frame = 0;  // Animation frame counter

// Bottom row index: either "Save and Exit" or "Save and Reboot"
#define MAIN_MENU_ROWS  (DRIVE_TOTAL + 1)
#define ROW_ACTION       DRIVE_TOTAL

// UI dimensions — height adapts to number of rows
#define MENU_X      10
#define MENU_Y      4
#define MENU_W      60
#define MENU_H      (8 + MAIN_MENU_ROWS)  // border(2) + rows + blank + notification + blank + action + border(2)

#define FILE_X      12
#define FILE_Y      7
#define FILE_W      56
#define FILE_H      14
#define FILE_VISIBLE (FILE_H - 4)

// Forward declarations
static void draw_main_menu(void);
static void draw_file_browser(void);
static void scan_disk_images(int drive_idx);
static void select_file(void);
static void eject_pending(void);
static void apply_and_close(void);
static void reset_pending(void);
static void browser_close(void);
static int usb_export_row(void);
static void usb_device_exit_to_host(void);
static void cycle_sd_card(int direction);
static void toggle_usb_mode(void);
static void esc_apply_temp_and_close(void);
static bool row_is_toggle(int row);
static void modem_flash_progress(uint32_t done, uint32_t total, void *user);
static void modem_flash_stage(const char *status, void *user);
static void draw_modem_flash_screen(const char *status, int percent);
static void draw_modem_result_screen(bool success, const char *detail);
static bool modem_firmware_selected(void);
static void apply_remaining_and_close(void);
static void update_reboot_required(void);
static bool filenames_equal(const char *a, const char *b);
static bool file_is_iso(const char *filename);
static bool file_is_cd_for_slot(int ata_slot, const char *filename);
static void set_pending_filename(int drive_idx, char *name);
static void set_browser_start_dir(int drive_idx);
static char *browser_join_path(const char *name);
static bool browser_get_entry(int index, const char **name, bool *is_dir, bool *is_special);
static void browser_parent_dir(void);

// --------------------------------------------------------------------------
// Helpers
// --------------------------------------------------------------------------

static bool row_is_toggle(int row) {
    return row == DRIVE_SD_CARD || row == DRIVE_USB_MODE || row == DRIVE_NATIVE_DOS;
}

static bool filenames_equal(const char *a, const char *b) {
    if (a == b) return true;
    if (!a || !b) return false;
    return strcmp(a, b) == 0;
}

static const char *get_drive_filename(int drive_idx) {
    if (drive_idx == DRIVE_BIOS) {
        return config_get_bios_file();           // NULL = Native BIOS
    } else if (drive_idx == DRIVE_ESP_FW) {
        return config_get_esp_firmware();        // NULL = no managed firmware
    } else if (drive_idx < 2) {
        return fdd_get_filename(drive_idx);      // FDD-0 / FDD-1
    } else if (drive_idx >= DRIVE_ATA0_0 && drive_idx <= DRIVE_ATA1_1) {
        int slot = drive_idx - DRIVE_ATA0_0;
        const char *name = ata_get_filename(slot);
        return name ? name : (ata_is_cdrom(slot) ? CDROM_EMPTY : NULL);
    }
    return NULL;                                 // SD-CARD / USB toggles: no file
}

static void update_reboot_required(void) {
    reboot_required = (pending_raw_sd != config_get_raw_sd_hdd()) ||
                      (pending_usb_mode != config_get_usb_mode()) ||
                      (pending_native_dos != config_get_native_dos()) ||
                      pending_changed[DRIVE_BIOS];

    for (int i = DRIVE_ATA0_0; i <= DRIVE_ATA1_1; i++) {
        if (!pending_changed[i])
            continue;

        /* The live IDE device type, not the image metadata, determines
         * whether removable media can be changed without rebooting. */
        int ata_slot = i - DRIVE_ATA0_0;
        if (pc_ata_is_cd_device(ata_slot) && pending_filename[i] &&
            (strcmp(pending_filename[i], CDROM_EMPTY) == 0 ||
             file_is_cd_for_slot(ata_slot, pending_filename[i])))
            continue;

        reboot_required = true;
        break;
    }
}

static void set_pending_filename(int drive_idx, char *name) {
    const char *current = get_drive_filename(drive_idx);

    free(pending_filename[drive_idx]);
    pending_filename[drive_idx] = NULL;

    if (filenames_equal(name, current)) {
        free(name);
        pending_changed[drive_idx] = false;
    } else {
        pending_filename[drive_idx] = name;
        pending_changed[drive_idx] = true;
    }

    update_reboot_required();
}

// Get the display filename for a drive (pending or current)
static const char *get_display_filename(int drive_idx) {
    if (pending_changed[drive_idx])
        return pending_filename[drive_idx];  // NULL = pending eject/native BIOS
    return get_drive_filename(drive_idx);
}

static bool file_is_iso(const char *filename) {
    if (!filename) return false;
    char *ext = strrchr(filename, '.');
    if (!ext) return false;
    if (strcasecmp(ext, ".iso") == 0) return true;
    return false;
}

/* The file's content, not the previous device in this slot, determines
 * whether .img/.bin is optical media or an ordinary HDD image. */
static bool file_is_cd_for_slot(int ata_slot, const char *filename) {
    (void)ata_slot;
    return disk_image_is_cd(filename);
}

// Returns true if the extension is valid for the given drive type.
static bool ext_accepted_for_drive(const char *ext, int drive_idx) {
    if (drive_idx == DRIVE_ESP_FW)
        return strcasecmp(ext, ".bin") == 0;

    if (drive_idx == DRIVE_BIOS) {
        if (strcasecmp(ext, ".bin") == 0) return true;
        if (strcasecmp(ext, ".rom") == 0) return true;
        return false;
    }

    if (strcasecmp(ext, ".iso") == 0) return true;
    if (strcasecmp(ext, ".img") == 0) return true;
    if (strcasecmp(ext, ".ima") == 0) return true;
    if (strcasecmp(ext, ".vhd") == 0) return true;
    if (strcasecmp(ext, ".bin") == 0) return true;
    return false;
}

static void reset_pending(void) {
    for (int i = 0; i < DRIVE_TOTAL; i++) {
        free(pending_filename[i]);
        pending_filename[i] = NULL;
        pending_changed[i] = false;
    }
    reboot_required = false;
    modem_flash_requested = false;
}

static void browser_close(void) {
    if (!browser) return;
    free(browser->dir_path);
    free(browser);
    browser = NULL;
    file_count = 0;
}



/* The row of the drive that USB DEVICE mode exports, -1 if there is none.
 * usbmsc_device_init() runs after diskui_open() and asks the same question. */
static int usb_export_row(void) {
    const int drive = disk_usb_export_drive();
    if (drive == DISK_EXPORT_NONE)
        return -1;
    if (drive == DISK_EXPORT_SD)
        return DRIVE_SD_CARD;
    if (drive >= DISK_EXPORT_ATA0)
        return DRIVE_ATA0_0 + (drive - DISK_EXPORT_ATA0);
    return DRIVE_FDD0 + (drive - DISK_EXPORT_FDD0);
}

/*
 * Emergency/convenience exit from USB DEVICE mode.
 *
 * Save HOST to the persistent configuration first.  If saving fails, keep the
 * current DEVICE session alive and leave the menu open instead of rebooting
 * back into DEVICE with the user thinking the change was committed.
 *
 * Once the config is safely on SD, disconnect TinyUSB, sync/close the exported
 * image, then perform the normal full-board reboot.
 */
static void usb_device_exit_to_host(void) {
    if (config_get_usb_mode() != USB_MODE_DEVICE)
        return;

    config_set_usb_mode(USB_MODE_HOST);
    if (!config_save_all()) {
        config_set_usb_mode(USB_MODE_DEVICE);
        draw_main_menu();
        return;
    }

#ifdef USB_HID_ENABLED
    usbmsc_device_shutdown();
#endif

    diskui_close();

    watchdog_reboot(0, 0, 0);
    while (true);
    __unreachable();
}

// --------------------------------------------------------------------------
// Public API
// --------------------------------------------------------------------------

void diskui_usb_device_disconnected(void) {
    /* The USB host dropped the exported MSC device. Perform the same work as
       Esc in the DEVICE-mode Disk Manager, unconditionally and regardless of
       the current menu state: save config back to HOST mode, shut down
       TinyUSB, reboot. Self-guards on USB_MODE_DEVICE, so it is a no-op in
       other modes. */
    usb_device_exit_to_host();
}

void diskui_init(void) {
    osd_init();
    menu_state    = MENU_CLOSED;
    selected_row  = 0;
    selected_file = 0;
    file_count    = 0;
    browser       = NULL;
    reset_pending();
}

void diskui_open(void) {
    if (menu_state != MENU_CLOSED) return;

    reset_pending();

    if (config_get_usb_mode() == USB_MODE_DEVICE) {
        int row = usb_export_row();
        if (row < 0) {
            /* Nothing to export (a CD-ROM does not count): auto-enable the raw
               SD card so USB DEVICE still shows a drive.  Enable it live
               (disk_set_raw_sd_hdd) because usbmsc_device_init() binds the
               exported medium right after this call. */
            if (config_get_raw_sd_hdd() == RAW_SD_HDD_OFF) {
                config_set_raw_sd_hdd(RAW_SD_HDD_LAST);
                disk_set_raw_sd_hdd(RAW_SD_HDD_LAST);
            }
            row = usb_export_row();
        }
        selected_row = row >= 0 ? row : DRIVE_FDD0;
    }

    /* Toggle rows start from the current (running) config. */
    pending_raw_sd     = config_get_raw_sd_hdd();
    pending_usb_mode   = config_get_usb_mode();
    pending_native_dos = config_get_native_dos();

    menu_state = MENU_MAIN;
    osd_clear();
    osd_show();
    draw_main_menu();
#ifdef MURM_EXT_HOST
    osd_present();
#endif
}

void diskui_close(void) {
    menu_state = MENU_CLOSED;
    browser_close();
    reset_pending();
    osd_hide();
}

bool diskui_is_open(void) {
    return menu_state != MENU_CLOSED;
}

const DriveInfo* diskui_get_drive_info(DiskUIDrive drive) {
    if (drive < 0 || drive >= DRIVE_TOTAL) return NULL;
    return &drive_table[drive];
}

static bool modem_firmware_selected(void)
{
    const char *desired = get_display_filename(DRIVE_ESP_FW);
    return desired && desired[0];
}

#define MODEM_X  8
#define MODEM_Y  6
#define MODEM_W  64
#define MODEM_H  13

static bool modem_result_success;

static void draw_modem_flash_screen(const char *status, int percent)
{
    osd_clear();
    osd_draw_box(MODEM_X, MODEM_Y, MODEM_W, MODEM_H, OSD_ATTR_BORDER);
    osd_fill(MODEM_X + 1, MODEM_Y + 1, MODEM_W - 2, MODEM_H - 2, ' ', OSD_ATTR_NORMAL);
    osd_print_center(MODEM_Y, " ESP32 Modem Firmware ", OSD_ATTR(OSD_YELLOW, OSD_BLUE));

    const char *filename = get_display_filename(DRIVE_ESP_FW);
    char shown[MODEM_W - 8];
    if (filename) {
        strncpy(shown, filename, sizeof(shown) - 1);
        shown[sizeof(shown) - 1] = '\0';
    } else {
        strcpy(shown, "[none]");
    }
    osd_print_center(MODEM_Y + 3, shown, OSD_ATTR_NORMAL);

    if (status && status[0])
        osd_print_center(MODEM_Y + 6, status, OSD_ATTR(OSD_YELLOW, OSD_BLUE));

    if (percent >= 0) {
        char line[24];
        snprintf(line, sizeof(line), "Writing: %3d%%", percent);
        osd_print_center(MODEM_Y + 8, line, OSD_ATTR_HIGHLIGHT);
    }
#ifdef MURM_EXT_HOST
    osd_present();
#endif
}

static void modem_flash_progress(uint32_t done, uint32_t total, void *user)
{
    (void)user;
    int percent = total ? (int)(((uint64_t)done * 100u) / total) : 0;
    draw_modem_flash_screen("Programming flash...", percent);
}

static void modem_flash_stage(const char *status, void *user)
{
    (void)user;
    draw_modem_flash_screen(status, -1);
}

static void draw_modem_result_screen(bool success, const char *detail)
{
    modem_result_success = success;
    menu_state = MENU_MODEM_RESULT;

    osd_clear();
    osd_draw_box(MODEM_X, MODEM_Y, MODEM_W, MODEM_H, OSD_ATTR_BORDER);
    osd_fill(MODEM_X + 1, MODEM_Y + 1, MODEM_W - 2, MODEM_H - 2, ' ', OSD_ATTR_NORMAL);
    osd_print_center(MODEM_Y, " ESP32 Modem Firmware ",
                     success ? OSD_ATTR(OSD_LIGHTGREEN, OSD_BLUE)
                             : OSD_ATTR(OSD_WHITE, OSD_RED));

    osd_print_center(MODEM_Y + 4,
                     success ? "Firmware updated successfully."
                             : "Firmware update did not complete.",
                     success ? OSD_ATTR(OSD_LIGHTGREEN, OSD_BLUE)
                             : OSD_ATTR(OSD_WHITE, OSD_RED));

    if (detail && detail[0]) {
        char shown[MODEM_W - 8];
        strncpy(shown, detail, sizeof(shown) - 1);
        shown[sizeof(shown) - 1] = '\0';
        osd_print_center(MODEM_Y + 6, shown, OSD_ATTR_NORMAL);
    }

    if (!success)
        osd_print_center(MODEM_Y + 8, "Firmware was not changed.", OSD_ATTR_HIGHLIGHT);
    osd_print_center(MODEM_Y + 10, "Press any key", OSD_ATTR_HIGHLIGHT);
}

// --------------------------------------------------------------------------
// Drawing
// --------------------------------------------------------------------------

static void draw_main_menu(void) {
    osd_draw_plasma_background(plasma_frame * 3, MENU_X, MENU_Y, MENU_W, MENU_H);

    osd_draw_box(MENU_X, MENU_Y, MENU_W, MENU_H, OSD_ATTR_BORDER);
    osd_fill(MENU_X + 1, MENU_Y + 1, MENU_W - 2, MENU_H - 2, ' ', OSD_ATTR_NORMAL);
    osd_print_center(MENU_Y, " Disk Manager ", OSD_ATTR(OSD_YELLOW, OSD_BLUE));

    // Drive rows
    for (int i = 0; i < DRIVE_TOTAL; i++) {
        int y = MENU_Y + 2 + i;
        uint8_t attr = (i == selected_row) ? OSD_ATTR_SELECTED : OSD_ATTR_NORMAL;

        osd_fill(MENU_X + 2, y, MENU_W - 4, 1, ' ', attr);

        char line[64];
        snprintf(line, sizeof(line), "[%-7s] %-10s", drive_table[i].label, drive_table[i].type_name);
        osd_print(MENU_X + 2, y, line, attr);

        // Config toggle rows: right-aligned < value >, no file/[Select]/[Eject]
        if (row_is_toggle(i)) {
            const char *val;
            if (i == DRIVE_SD_CARD) {
                if (pending_raw_sd == RAW_SD_HDD_FIRST)
                    val = "< First >";
                else if (pending_raw_sd == RAW_SD_HDD_LAST)
                    val = "< Last >";
                else
                    val = "< Off >";
            } else if (i == DRIVE_USB_MODE) {
                val = (pending_usb_mode == USB_MODE_DEVICE) ? "< DEVICE >" : "< HOST >";
            } else {
                val = pending_native_dos ? "< Native >" : "< Guest >";
            }
            osd_print(MENU_X + MENU_W - 4 - (int)strlen(val), y, val, attr);
            continue;
        }

        const char *filename = get_display_filename(i);
        if (filename) {
            char truncated[24];
            strncpy(truncated, filename, 23);
            truncated[23] = '\0';
            osd_print(MENU_X + 22, y, truncated, attr);
        } else if (i == DRIVE_BIOS) {
            osd_print(MENU_X + 22, y, "[native]", OSD_ATTR(OSD_LIGHTGRAY, OSD_BLUE));
        } else if (i == DRIVE_ESP_FW) {
            osd_print(MENU_X + 22, y, "[none]", OSD_ATTR(OSD_LIGHTGRAY, OSD_BLUE));
        } else {
            osd_print(MENU_X + 22, y, "[empty]", OSD_ATTR(OSD_LIGHTGRAY, OSD_BLUE));
        }

        if (i == DRIVE_BIOS || i == DRIVE_ESP_FW) {
            osd_print(MENU_X + MENU_W - 12, y, "[Select]", attr);
        } else if (filename && strcmp(filename, CDROM_EMPTY) != 0) {
            osd_print(MENU_X + MENU_W - 12, y, "[Eject] ", attr);
        } else {
            osd_print(MENU_X + MENU_W - 12, y, "[Select]", attr);
        }
    }

    // Blank line + reboot notification + blank line
    int notify_y = MENU_Y + 3 + DRIVE_TOTAL;
    if (reboot_required) {
        osd_print_center(notify_y, "! Reboot required for HDD/BIOS changes !", OSD_ATTR(OSD_WHITE, OSD_RED));
    }

    // Action row
    int action_y = MENU_Y + 5 + DRIVE_TOTAL;
    {
        uint8_t attr = (selected_row == ROW_ACTION) ? OSD_ATTR_SELECTED : OSD_ATTR_HIGHLIGHT;
        osd_fill(MENU_X + 2, action_y, MENU_W - 4, 1, ' ', attr);
        if (modem_flash_requested && modem_firmware_selected() && pending_usb_mode == USB_MODE_HOST) {
            osd_print_center(action_y, "[ Flash and Exit ]", attr);
        } else if (reboot_required) {
            osd_print_center(action_y, "[ Save and Reboot ]", attr);
        } else {
            osd_print_center(action_y, "[ Save and Exit ]", attr);
        }
    }

    int help_y = MENU_Y + MENU_H - 2;
    if (config_get_usb_mode() == USB_MODE_DEVICE) {
        osd_print_center(help_y - 1,
                         "\x18/\x19: Navigate   Enter: Select/Eject",
                         OSD_ATTR_HIGHLIGHT);
        osd_print_center(help_y,
                         "Esc: USB HOST + Reboot; no USB host: auto-exit in 30s",
                         OSD_ATTR_HIGHLIGHT);
    } else {
        osd_print_center(help_y,
                         "\x18/\x19: Navigate   Enter: Select/Eject   Esc: Cancel",
                         OSD_ATTR_HIGHLIGHT);
    }
}

static void draw_file_browser(void) {
    osd_draw_plasma_background(plasma_frame * 3, FILE_X, FILE_Y, FILE_W, FILE_H);

    osd_draw_box(FILE_X, FILE_Y, FILE_W, FILE_H, OSD_ATTR_BORDER);
    osd_fill(FILE_X + 1, FILE_Y + 1, FILE_W - 2, FILE_H - 2, ' ', OSD_ATTR_NORMAL);

    char title[48];
    snprintf(title, sizeof(title),
             (selected_row == DRIVE_BIOS) ? " Select BIOS " :
             (selected_row == DRIVE_ESP_FW) ? " Select USB Modem Firmware " :
             " Select Image for %s ",
             drive_table[selected_row].label);
    osd_print_center(FILE_Y, title, OSD_ATTR(OSD_YELLOW, OSD_BLUE));

    for (int i = 0; i < FILE_VISIBLE && (file_scroll_offset + i) < file_count; i++) {
        int file_idx = file_scroll_offset + i;
        int y = FILE_Y + 1 + i;
        uint8_t attr = (file_idx == selected_file) ? OSD_ATTR_SELECTED : OSD_ATTR_NORMAL;
        const char *name;
        bool is_dir, is_special;

        osd_fill(FILE_X + 2, y, FILE_W - 4, 1, ' ', attr);
        if (file_idx == selected_file)
            osd_print(FILE_X + 2, y, ">", attr);

        if (browser_get_entry(file_idx, &name, &is_dir, &is_special)) {
            char displayed[FILE_W - 7];
            if (is_dir && !is_special)
                snprintf(displayed, sizeof(displayed), "[%s]", name);
            else {
                strncpy(displayed, name, sizeof(displayed) - 1);
                displayed[sizeof(displayed) - 1] = '\0';
            }
            osd_print(FILE_X + 4, y, displayed, attr);
        }
    }

    if (file_scroll_offset > 0)
        osd_putchar(FILE_X + FILE_W - 3, FILE_Y + 1, '\x1e', OSD_ATTR_HIGHLIGHT);
    if (file_scroll_offset + FILE_VISIBLE < file_count)
        osd_putchar(FILE_X + FILE_W - 3, FILE_Y + FILE_H - 2, '\x1f', OSD_ATTR_HIGHLIGHT);

    if (file_count == 0) {
        osd_print_center(FILE_Y + FILE_H / 2,
                         (selected_row == DRIVE_BIOS) ? "No BIOS files found" :
                         (selected_row == DRIVE_ESP_FW) ? "No modem firmware found" :
                         "No disk images found",
                         OSD_ATTR_DISABLED);
    }

    int help_y = FILE_Y + FILE_H - 2;
    osd_fill(FILE_X + 1, help_y, FILE_W - 2, 1, ' ', OSD_ATTR_NORMAL);
    osd_print(FILE_X + 2, help_y, "\x18/\x19: Navigate  Enter: Open/Select  Esc: Cancel", OSD_ATTR_HIGHLIGHT);

    char path_line[FILE_W - 5];
    const char *dir_path = (browser && browser->dir_path) ? browser->dir_path : "/";
    strncpy(path_line, dir_path, sizeof(path_line) - 1);
    path_line[sizeof(path_line) - 1] = '\0';
    osd_fill(FILE_X + 2, FILE_Y + FILE_H - 3, FILE_W - 4, 1, ' ', OSD_ATTR_NORMAL);
    osd_print(FILE_X + 2, FILE_Y + FILE_H - 3, path_line, OSD_ATTR_DISABLED);
}

// --------------------------------------------------------------------------
// File scanning
// --------------------------------------------------------------------------

static bool path_has_directory(const char *path) {
    if (!path || !path[0]) return false;
    return strchr(path, '/') != NULL || strchr(path, '\\') != NULL ||
           (path[0] && path[1] == ':');
}

static bool browser_set_dir(const char *path) {
    if (!browser) {
        browser = calloc(1, sizeof(*browser));
        if (!browser) return false;
    }

    char *copy = strdup(path);
    if (!copy) return false;
    free(browser->dir_path);
    browser->dir_path = copy;
    return true;
}

static void set_browser_start_dir(int drive_idx) {
    const char *current = get_display_filename(drive_idx);
    char *dir = NULL;

    browser_close();

    if (current && path_has_directory(current)) {
        dir = strdup(current);
        if (dir) {
            char *slash = strrchr(dir, '/');
            char *backslash = strrchr(dir, '\\');
            if (!slash || (backslash && backslash > slash)) slash = backslash;
            if (slash) {
                if (slash == dir)
                    dir[1] = '\0';
                else
                    *slash = '\0';
            } else {
                free(dir);
                dir = NULL;
            }
        }
    }

    if (dir) {
        browser_set_dir(dir);
        free(dir);
    } else {
        char default_dir[sizeof(SD_DATA_DIR) + 1];
        snprintf(default_dir, sizeof(default_dir), "/%s", SD_DATA_DIR);
        browser_set_dir(default_dir);
    }
}

static char *browser_join_path(const char *name) {
    if (!browser || !browser->dir_path || !name) return NULL;
    size_t dir_len = strlen(browser->dir_path);
    size_t name_len = strlen(name);
    bool root = dir_len == 1 && browser->dir_path[0] == '/';
    size_t size = dir_len + (root ? 0 : 1) + name_len + 1;
    char *out = malloc(size);
    if (!out) return NULL;
    if (root)
        snprintf(out, size, "/%s", name);
    else
        snprintf(out, size, "%s/%s", browser->dir_path, name);
    return out;
}

static void browser_parent_dir(void) {
    if (!browser || !browser->dir_path || strcmp(browser->dir_path, "/") == 0) return;
    char *parent = strdup(browser->dir_path);
    if (!parent) return;
    char *slash = strrchr(parent, '/');
    if (!slash || slash == parent)
        strcpy(parent, "/");
    else
        *slash = '\0';
    browser_set_dir(parent);
    free(parent);
}

static int browser_special_count(int drive_idx) {
    int count = 0;
    if (drive_idx >= DRIVE_ATA0_0 && drive_idx <= DRIVE_ATA1_1)
        count += 2; /* [empty] and [CD-ROM] */
    if (drive_idx == DRIVE_BIOS || drive_idx == DRIVE_ESP_FW) count++;
    if (browser && browser->dir_path && strcmp(browser->dir_path, "/") != 0) count++;
    return count;
}

static bool browser_get_entry(int index, const char **name, bool *is_dir, bool *is_special) {
    int pos = 0;
    int drive_idx = selected_row;

    if (!browser || !browser->dir_path || index < 0) return false;

    if (drive_idx >= DRIVE_ATA0_0 && drive_idx <= DRIVE_ATA1_1) {
        if (index == pos) {
            *name = "[empty]"; *is_dir = false; *is_special = true; return true;
        }
        pos++;
        if (index == pos) {
            *name = CDROM_EMPTY; *is_dir = false; *is_special = true; return true;
        }
        pos++;
    }

    if (drive_idx == DRIVE_BIOS) {
        if (index == pos) {
            *name = "[native]"; *is_dir = false; *is_special = true; return true;
        }
        pos++;
    } else if (drive_idx == DRIVE_ESP_FW) {
        if (index == pos) {
            *name = "[none]"; *is_dir = false; *is_special = true; return true;
        }
        pos++;
    }

    if (strcmp(browser->dir_path, "/") != 0) {
        if (index == pos) {
            *name = "[..]"; *is_dir = true; *is_special = true; return true;
        }
        pos++;
    }

    if (f_opendir(&browser->dir, browser->dir_path) != FR_OK) return false;
    while (f_readdir(&browser->dir, &browser->fno) == FR_OK && browser->fno.fname[0]) {
        bool dir = (browser->fno.fattrib & AM_DIR) != 0;
        if (strcmp(browser->fno.fname, ".") == 0 || strcmp(browser->fno.fname, "..") == 0)
            continue;
        if (!dir) {
            char *ext = strrchr(browser->fno.fname, '.');
            if (!ext || !ext_accepted_for_drive(ext, drive_idx)) continue;
        }
        if (pos++ == index) {
            *name = browser->fno.fname;
            *is_dir = dir;
            *is_special = false;
            f_closedir(&browser->dir);
            return true;
        }
    }
    f_closedir(&browser->dir);
    return false;
}

static void scan_disk_images(int drive_idx) {
    int count = browser_special_count(drive_idx);

    if (browser && browser->dir_path && f_opendir(&browser->dir, browser->dir_path) == FR_OK) {
        while (f_readdir(&browser->dir, &browser->fno) == FR_OK && browser->fno.fname[0]) {
            bool is_dir = (browser->fno.fattrib & AM_DIR) != 0;
            if (strcmp(browser->fno.fname, ".") == 0 || strcmp(browser->fno.fname, "..") == 0)
                continue;
            if (is_dir) {
                count++;
                continue;
            }
            char *ext = strrchr(browser->fno.fname, '.');
            if (ext && ext_accepted_for_drive(ext, drive_idx)) count++;
        }
        f_closedir(&browser->dir);
    }

    file_count = count;
    selected_file = 0;
    file_scroll_offset = 0;
}

// --------------------------------------------------------------------------
// Actions
// --------------------------------------------------------------------------

static void select_file(void) {
    if (file_count == 0 || selected_file >= file_count) return;

    int drive_idx = selected_row;
    const char *entry_name;
    bool is_dir, is_special;
    if (!browser_get_entry(selected_file, &entry_name, &is_dir, &is_special)) return;

    if (is_special && is_dir) {
        browser_parent_dir();
        scan_disk_images(drive_idx);
        draw_file_browser();
        return;
    }

    if (is_dir) {
        char *path = browser_join_path(entry_name);
        if (!path) return;
        bool changed = browser_set_dir(path);
        free(path);
        if (!changed) return;
        scan_disk_images(drive_idx);
        draw_file_browser();
        return;
    }

    char *name = NULL;
    if (is_special && strcmp(entry_name, CDROM_EMPTY) == 0) {
        name = strdup(CDROM_EMPTY);
        if (!name) return;
    } else if (!is_special) {
        name = browser_join_path(entry_name);
        if (!name) return;
    }

    set_pending_filename(drive_idx, name);

    if (drive_idx == DRIVE_ESP_FW)
        modem_flash_requested = pending_changed[DRIVE_ESP_FW] &&
                                pending_filename[DRIVE_ESP_FW] != NULL;

    browser_close();
    menu_state = MENU_MAIN;
    draw_main_menu();
}

static void eject_pending(void) {
    int drive_idx = selected_row;
    char *empty_cd = NULL;
    if (drive_idx >= DRIVE_ATA0_0 && drive_idx <= DRIVE_ATA1_1 &&
        pc_ata_is_cd_device(drive_idx - DRIVE_ATA0_0)) {
        empty_cd = strdup(CDROM_EMPTY);
        if (!empty_cd) return;
    }
    set_pending_filename(drive_idx, empty_cd);

    draw_main_menu();
}

// SD-CARD / USB toggles: only change the pending value here. They need a
// reboot to take effect, so mark reboot_required; the config is written in
// apply_and_close(). This keeps config_get_usb_mode() = the running mode.
static void cycle_sd_card(int direction) {
    static const int values[] = {
        RAW_SD_HDD_OFF, RAW_SD_HDD_FIRST, RAW_SD_HDD_LAST
    };
    int index = 0;
    for (int i = 0; i < 3; i++) {
        if (pending_raw_sd == values[i]) {
            index = i;
            break;
        }
    }
    index = (index + (direction < 0 ? 2 : 1)) % 3;
    pending_raw_sd = values[index];
    update_reboot_required();
    draw_main_menu();
}

static void toggle_usb_mode(void) {
    pending_usb_mode = (pending_usb_mode == USB_MODE_DEVICE)
                       ? USB_MODE_HOST : USB_MODE_DEVICE;
    update_reboot_required();
    draw_main_menu();
}

static void toggle_native_dos(void) {
    pending_native_dos = !pending_native_dos;
    update_reboot_required();
    draw_main_menu();
}

// Apply only pending FLOPPY changes to the live system, without persisting to
// config, then close. This is the Esc action in HOST mode: a quick temporary
// floppy insert/eject. Reboot-requiring pending changes (ATA/BIOS and the SD /
// USB toggles) are discarded.
static void esc_apply_temp_and_close(void) {
    for (int i = DRIVE_FDD0; i <= DRIVE_FDD1; i++) {
        if (!pending_changed[i]) continue;
        if (!pending_filename[i])
            ejectdisk(i, true);
        else
            insertdisk(i, true, false, pending_filename[i]);
    }
    diskui_close();
}

static void apply_remaining_and_close(void)
{
    // Apply everything except the modem firmware selection, which is committed
    // before flashing so an interrupted update remains explicitly pending.
    for (int i = 0; i < DRIVE_TOTAL; i++) {
        if (i == DRIVE_ESP_FW || !pending_changed[i])
            continue;

        if (!pending_filename[i]) {
            if (i == DRIVE_BIOS) {
                config_set_bios_file(NULL);
            } else if (i < 2) {
                ejectdisk(i, true);
            } else if (i >= DRIVE_ATA0_0 && i <= DRIVE_ATA1_1) {
                ejectdisk(i - 2, false);
                disk_set_cdrom(i - DRIVE_ATA0_0, 0); /* remove the device */
            }
        } else {
            if (i == DRIVE_BIOS) {
                config_set_bios_file(pending_filename[i]);
            } else if (i < 2) {
                insertdisk(i, true, false, pending_filename[i]);
            } else if (i >= DRIVE_ATA0_0 && i <= DRIVE_ATA1_1) {
                int ata_index = i - DRIVE_ATA0_0;
                if (strcmp(pending_filename[i], CDROM_EMPTY) == 0) {
                    ejectdisk(ata_index, false);
                    disk_set_cdrom(ata_index, 1);
                } else {
                    bool is_cdrom = file_is_cd_for_slot(ata_index, pending_filename[i]);
                    insertdisk(ata_index, false, is_cdrom, pending_filename[i]);
                }
            }
        }
    }

    if (pending_raw_sd != config_get_raw_sd_hdd())
        config_set_raw_sd_hdd(pending_raw_sd);
    if (pending_usb_mode != config_get_usb_mode())
        config_set_usb_mode(pending_usb_mode);
    if (pending_native_dos != config_get_native_dos())
        config_set_native_dos(pending_native_dos);

    if (reboot_required)
        config_save_all();
    else
        config_save_disks();

    if (reboot_required) {
        watchdog_reboot(0, 0, 0);
        while (true);
        __unreachable();
    }

    diskui_close();
}

static void apply_and_close(void)
{
    const bool modem_selection_changed = pending_changed[DRIVE_ESP_FW];
    const char *modem_image = modem_selection_changed
                              ? pending_filename[DRIVE_ESP_FW]
                              : config_get_esp_firmware();

    /* [none] means: stop managing ESP32 firmware. Never erase or otherwise
     * modify the modem merely because management was disabled. */
    if (modem_selection_changed && !modem_image) {
        config_set_esp_firmware(NULL);
        pending_changed[DRIVE_ESP_FW] = false;
        modem_flash_requested = false;
        apply_remaining_and_close();
        return;
    }

    /* A selected image is flashed only as an explicit Disk Manager action and
     * only when it is a real change from the configured filename. Keep the
     * pending selection intact on failure so Flash and Exit can be retried. */
    if (modem_flash_requested && modem_selection_changed && modem_image &&
        config_get_usb_mode() == USB_MODE_HOST) {
        menu_state = MENU_MODEM_FLASH;
        draw_modem_flash_screen("Preparing firmware update...", -1);

        char detail[96];
        espflash_result_t fr = espflash_update_file(modem_image,
                                                     modem_flash_progress,
                                                     modem_flash_stage,
                                                     NULL, detail, sizeof(detail));
        if (fr == ESPFLASH_OK) {
            config_set_esp_firmware(modem_image);
            free(pending_filename[DRIVE_ESP_FW]);
            pending_filename[DRIVE_ESP_FW] = NULL;
            pending_changed[DRIVE_ESP_FW] = false;
            modem_flash_requested = false;
            update_reboot_required();
        }
        draw_modem_result_screen(fr == ESPFLASH_OK,
                                 detail[0] ? detail : espflash_result_string(fr));
        return;
    }

    /* If flashing cannot/should not be performed (for example USB DEVICE
     * mode), keep the filename selection as configuration only. */
    if (modem_selection_changed) {
        config_set_esp_firmware(modem_image);
        free(pending_filename[DRIVE_ESP_FW]);
        pending_filename[DRIVE_ESP_FW] = NULL;
        pending_changed[DRIVE_ESP_FW] = false;
        modem_flash_requested = false;
        update_reboot_required();
    }

    apply_remaining_and_close();
}

// --------------------------------------------------------------------------
// Input handling
// --------------------------------------------------------------------------

bool diskui_handle_key(int keycode, bool is_down) {
    // Escape takes effect on break; navigation keeps make/typematic.
    if (keycode == KEY_ESC ? is_down : !is_down) return true;

    switch (menu_state) {
        case MENU_MAIN:
            switch (keycode) {
                case KEY_UP:
                    selected_row = (selected_row > 0) ? selected_row - 1 : MAIN_MENU_ROWS - 1;
                    draw_main_menu();
                    break;

                case KEY_DOWN:
                    selected_row = (selected_row < MAIN_MENU_ROWS - 1) ? selected_row + 1 : 0;
                    draw_main_menu();
                    break;

                case KEY_ENTER: {
                    if (selected_row == ROW_ACTION) {
                        apply_and_close();
                        break;
                    }
                    if (selected_row == DRIVE_SD_CARD) { cycle_sd_card(1); break; }
                    if (selected_row == DRIVE_USB_MODE) { toggle_usb_mode(); break; }
                    if (selected_row == DRIVE_NATIVE_DOS) { toggle_native_dos(); break; }
                    const char *filename = get_display_filename(selected_row);
                    if (selected_row == DRIVE_BIOS || selected_row == DRIVE_ESP_FW || !filename ||
                        strcmp(filename, CDROM_EMPTY) == 0) {
                        set_browser_start_dir(selected_row);
                        scan_disk_images(selected_row);
                        menu_state = MENU_FILE_BROWSER;
                        draw_file_browser();
                    } else {
                        eject_pending();
                    }
                    break;
                }

                case KEY_LEFT:
                    if (selected_row == DRIVE_SD_CARD) cycle_sd_card(-1);
                    else if (selected_row == DRIVE_USB_MODE) toggle_usb_mode();
                    else if (selected_row == DRIVE_NATIVE_DOS) toggle_native_dos();
                    break;

                case KEY_RIGHT:
                    if (selected_row == DRIVE_SD_CARD) cycle_sd_card(1);
                    else if (selected_row == DRIVE_USB_MODE) toggle_usb_mode();
                    else if (selected_row == DRIVE_NATIVE_DOS) toggle_native_dos();
                    break;

                case KEY_ESC:
                    // In DEVICE mode Esc exits to HOST + reboots. config isn't
                    // changed by the toggles (pending only), so this still
                    // reflects the running mode.
                    if (config_get_usb_mode() == USB_MODE_DEVICE)
                        usb_device_exit_to_host();
                    else
                        esc_apply_temp_and_close();
                    break;

                // Quick selection by drive number
                case KEY_A: selected_row = DRIVE_FDD0;   draw_main_menu(); break;
                case KEY_B: selected_row = DRIVE_FDD1;   draw_main_menu(); break;
                case KEY_C: selected_row = DRIVE_ATA0_0; draw_main_menu(); break;
                case KEY_D: selected_row = DRIVE_ATA0_1; draw_main_menu(); break;
                case KEY_E: selected_row = DRIVE_ATA1_0; draw_main_menu(); break;
                case KEY_F: selected_row = DRIVE_ATA1_1; draw_main_menu(); break;
                case KEY_G: selected_row = DRIVE_BIOS;   draw_main_menu(); break;
                case KEY_H: selected_row = DRIVE_ESP_FW; draw_main_menu(); break;
            }
            break;

        case MENU_FILE_BROWSER:
            switch (keycode) {
                case KEY_UP:
                    if (file_count == 0) break;
                    if (selected_file > 0) {
                        selected_file--;
                    } else {
                        selected_file = file_count - 1;
                        file_scroll_offset = file_count - FILE_VISIBLE;
                        if (file_scroll_offset < 0) file_scroll_offset = 0;
                    }
                    if (selected_file < file_scroll_offset) {
                        file_scroll_offset = selected_file;
                    }
                    draw_file_browser();
                    break;

                case KEY_DOWN:
                    if (file_count == 0) break;
                    if (selected_file < file_count - 1) {
                        selected_file++;
                    } else {
                        selected_file = 0;
                        file_scroll_offset = 0;
                    }
                    if (selected_file >= file_scroll_offset + FILE_VISIBLE) {
                        file_scroll_offset = selected_file - FILE_VISIBLE + 1;
                    }
                    draw_file_browser();
                    break;

                case KEY_ENTER:
                    select_file();
                    break;

                case KEY_ESC:
                    browser_close();
                    menu_state = MENU_MAIN;
                    draw_main_menu();
                    break;
            }
            break;


        case MENU_MODEM_FLASH:
            // Flashing is synchronous and deliberately not cancellable.
            break;

        case MENU_MODEM_RESULT:
            if (modem_result_success)
                apply_remaining_and_close();
            else {
                menu_state = MENU_MAIN;
                draw_main_menu();
            }
            break;

        default:
            break;
    }

    return true;
}

void diskui_animate(void) {
    if (menu_state == MENU_CLOSED) return;

    plasma_frame++;

    if (menu_state == MENU_MAIN) {
        osd_draw_plasma_background(plasma_frame * 3, MENU_X, MENU_Y, MENU_W, MENU_H);
    } else if (menu_state == MENU_FILE_BROWSER) {
        osd_draw_plasma_background(plasma_frame * 3, FILE_X, FILE_Y, FILE_W, FILE_H);
    }
}
