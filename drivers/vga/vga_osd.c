/**
 * murm-286 - i386 PC Emulator for RP2350
 *
 * VGA OSD (On-Screen Display) - text overlay for disk manager and settings UI.
 *
 * Copyright (c) 2026 Mikhail Matveev <xtreme@rh1.tech>
 * SPDX-License-Identifier: MIT
 */

#include "vga_osd.h"
#include "font8x16.h"
#include "board_config.h"
#include <string.h>
#include <stdio.h>
#include <pico.h>
#include <pico/stdlib.h>  // For __time_critical_func
#include "gfx_scratch.h"
#include "config_save.h"
#include "vga_hw.h"
#ifdef MURM_EXT_HOST
#include "ext_host_osd.h"
#include "ext_host_client.h"
#endif

extern uint8_t gfx_buffer[];
#define osd_buffer gfx_buffer
#define OSD_GFX_BACKUP_PATH "tmp/osd.vram"

extern int active_start, active_end;
#if !defined(M2P2_HSTX_AUDIO)
extern bool SELECT_VGA;
extern uint32_t conv_color[1024], conv_color2[1024];
#endif

/*
 * tmp/osd.vram: the gfx_buffer bytes the OSD overwrites, then the video
 * state the OSD replaces with its own and puts back on exit: the active
 * window and, on PIO HDMI, the shared palette. Kept on the card, not in RAM.
 */
static const gfx_scratch_seg_t osd_state_segs[] = {
    { &active_start, sizeof(active_start) },
    { &active_end,   sizeof(active_end) },
#if !defined(M2P2_HSTX_AUDIO)
    { conv_color,    1024 * sizeof(uint32_t) },   // PIO HDMI only
#endif
};
#if defined(M2P2_HSTX_AUDIO)
#define OSD_STATE_SEGS 2
#else
#define OSD_STATE_SEGS (SELECT_VGA ? 2 : 3)
#endif

static bool osd_buffer_acquired = false;
static bool osd_buffer_backup_valid = false;
#ifdef MURM_EXT_HOST
/* The local text/font mirror is already reserved. Park its contents on
 * the SD card using the existing scratch transaction; do not borrow
 * unknown guest/XMS memory or grow either JIT arena. */
_Static_assert(OSD_BUFFER_SIZE + EXT_OSD_LEASE_BYTES <= HOST_LOCAL_VIDEO_BYTES,
               "HOST OSD scratch exceeds local backing");
static bool remote_armed, remote_scratch, local_fault;

void osd_remote_arm(void) {
    if (!osd_buffer_acquired && !local_fault)
        remote_armed = ext_host_osd_available();
}

void osd_force_local_fault(void) {
    local_fault = true;
    remote_armed = false;
    /* Keep any outstanding remote backup and local scratch intact. The
     * fatal diagnostic must not recursively enter an outstanding RPC. */
}
#endif

static bool osd_acquire_buffer(void) {
    if (osd_buffer_acquired) return true;

    // No per-frame geometry/palette updates under the OSD from here on;
    // also makes the state saved below consistent
    vga_hw_freeze(true);

    if (config_safe_setup) {
        osd_buffer_acquired = true;
        return true; /* no guest VRAM to preserve */
    }
    uint8_t *scratch = NULL;
#ifdef MURM_EXT_HOST
    if (local_fault) {
        osd_buffer_acquired = true;
        return true; /* fatal only: no SD dependency */
    }
    if (remote_armed) {
        remote_scratch = gfx_scratch_acquire_ex(
            0, OSD_BUFFER_SIZE + EXT_OSD_LEASE_BYTES, OSD_GFX_BACKUP_PATH,
            osd_state_segs, OSD_STATE_SEGS, &scratch);
        if (remote_scratch) {
            osd_buffer_backup_valid = osd_buffer_acquired = true;
            return true;
        }
        remote_armed = false;
        printf("OSD: extended scratch unavailable, local display only\n");
    }
#endif
    osd_buffer_backup_valid = gfx_scratch_acquire_ex(
        0, OSD_BUFFER_SIZE, OSD_GFX_BACKUP_PATH,
        osd_state_segs, OSD_STATE_SEGS, &scratch);

    // The backup is best-effort.  OSD must remain usable without an SD card;
    // in that case the overwritten gfx_buffer contents are simply discarded.
    osd_buffer_acquired = true;
    return true;
}

static void osd_release_buffer(void) {
    if (!osd_buffer_acquired) return;

    size_t bytes = OSD_BUFFER_SIZE;
#ifdef MURM_EXT_HOST
    if (local_fault) return; /* no guest resume or RPC after a fatal error */
    if (remote_scratch) {
        /* The backend borrows the second part of gfx_buffer. Restore the
         * remote lease BEFORE overwriting that backup with local bytes. */
        ext_host_osd_end();
        bytes += EXT_OSD_LEASE_BYTES;
    }
#endif
    bool restored = osd_buffer_backup_valid &&
        gfx_scratch_release_ex(0, bytes, OSD_GFX_BACKUP_PATH,
                               osd_state_segs, OSD_STATE_SEGS);
    if (!restored) {
#ifdef MURM_EXT_HOST
        if (remote_scratch)
            ext_host_guest_fault(EXT_FN_OSD_SCANOUT, EXT_HOST_FAULT_OSD_RESTORE, 0);
#endif
        if (osd_buffer_backup_valid)
            printf("OSD: failed to restore gfx_buffer\n");
        // No saved state to put back: rebuild it from the VGA state
        vga_hw_refresh_all();
    }
    osd_buffer_backup_valid = false;
    osd_buffer_acquired = false;
#ifdef MURM_EXT_HOST
    remote_scratch = remote_armed = false;
#endif
    vga_hw_freeze(false);
}

// OSD visibility flag
static bool osd_visible = false;

// Box drawing characters (CP437)
#define BOX_TL  0xDA  // Top-left corner
#define BOX_TR  0xBF  // Top-right corner
#define BOX_BL  0xC0  // Bottom-left corner
#define BOX_BR  0xD9  // Bottom-right corner
#define BOX_H   0xC4  // Horizontal line
#define BOX_V   0xB3  // Vertical line

// Sync encoding from vga_hw.c
#define TMPL_LINE 0xC0

// CGA colors (same as vga_hw.c)
static const uint8_t cga_colors[16] __not_in_flash("cga_colors") = {
    0x00,  // 0: Black
    0x02,  // 1: Blue
    0x08,  // 2: Green
    0x0A,  // 3: Cyan
    0x20,  // 4: Red
    0x22,  // 5: Magenta
    0x28,  // 6: Brown
    0x2A,  // 7: Light Gray
    0x15,  // 8: Dark Gray
    0x17,  // 9: Light Blue
    0x1D,  // 10: Light Green
    0x1F,  // 11: Light Cyan
    0x35,  // 12: Light Red
    0x37,  // 13: Light Magenta
    0x3D,  // 14: Yellow
    0x3F,  // 15: White
};

// Convert CGA color index to 8-bit VGA output (RRGGBB + sync)
static uint8_t __time_critical_func(color_to_output)(uint8_t color_idx) {
    return cga_colors[color_idx & 0x0F] | TMPL_LINE;
}

void osd_init(void) {
#ifdef MURM_EXT_HOST
    /* Do not discard ownership if a fault screen replaces a live menu. */
    if (osd_buffer_acquired) return;
    remote_armed = remote_scratch = false;
#endif
    osd_visible = false;
    osd_buffer_acquired = false;
    osd_buffer_backup_valid = false;
}

void osd_show(void) {
    if (!osd_acquire_buffer()) {
        printf("OSD: cannot acquire gfx_buffer scratch area\n");
        return;
    }
    // The OSD's own geometry and palette, not whatever the guest mode had:
    // the 640x400 text window, and on HDMI the text pair palette, which
    // conv_color2 keeps untouched. The originals are in tmp/osd.vram.
    vga_hw_set_osd_geometry();
#if !defined(M2P2_HSTX_AUDIO)
    if (!SELECT_VGA)
        memcpy(conv_color, conv_color2, 1024 * sizeof(uint32_t));
#endif
    osd_visible = true;
}

void osd_hide(void) {
    osd_release_buffer();
    osd_visible = false;
#ifdef MURM_EXT_HOST
    remote_armed = false;
#endif
}

#ifdef MURM_EXT_HOST
void osd_present(void) {
    if (!osd_visible || local_fault || !remote_scratch) return;
    if (!ext_host_osd_active()) {
        /* Read-only readiness check is advisory; begin owns all ordering.
         * Do not enter the backend on the fatal/local-only path. */
        if (ext_host_osd_available())
            (void)ext_host_osd_begin(gfx_buffer + OSD_BUFFER_SIZE,
                EXT_OSD_LEASE_BYTES, font_8x16, osd_buffer);
        return;
    }
    /* Full 80x25 frame for initial UAT; dirty-cell runs follow in 11.4d. */
    (void)ext_host_osd_update(0, OSD_COLS * OSD_ROWS, osd_buffer);
}

void osd_fault_mirror_remote(void) {
    /* Boot errors only: no guest has run, so no RPC can be outstanding.
     * The lease is never ended: nothing resumes after a boot error. */
    if (!local_fault || !osd_visible || ext_host_osd_active() ||
        !ext_host_osd_available())
        return;
    (void)ext_host_osd_begin(gfx_buffer + OSD_BUFFER_SIZE, EXT_OSD_LEASE_BYTES,
                             font_8x16, osd_buffer);
}
#endif

bool __time_critical_func(osd_is_visible)(void) {
    return osd_visible;
}

void osd_clear(void) {
    if (!osd_acquire_buffer()) return;
    // Fill with spaces and default attribute
    for (int i = 0; i < OSD_COLS * OSD_ROWS; i++) {
        osd_buffer[i * 2] = ' ';
        osd_buffer[i * 2 + 1] = OSD_ATTR_NORMAL;
    }
}

void osd_putchar(int x, int y, char ch, uint8_t attr) {
    if (x < 0 || x >= OSD_COLS || y < 0 || y >= OSD_ROWS) return;
    if (!osd_acquire_buffer()) return;

    int idx = (y * OSD_COLS + x) * 2;
    osd_buffer[idx] = (uint8_t)ch;
    osd_buffer[idx + 1] = attr;
}

void osd_print(int x, int y, const char *str, uint8_t attr) {
    while (*str && x < OSD_COLS) {
        osd_putchar(x++, y, *str++, attr);
    }
}

void osd_print_center(int y, const char *str, uint8_t attr) {
    int len = strlen(str);
    int x = (OSD_COLS - len) / 2;
    if (x < 0) x = 0;
    osd_print(x, y, str, attr);
}

void osd_draw_box(int x, int y, int w, int h, uint8_t attr) {
    if (w < 2 || h < 2) return;

    // Corners
    osd_putchar(x, y, BOX_TL, attr);
    osd_putchar(x + w - 1, y, BOX_TR, attr);
    osd_putchar(x, y + h - 1, BOX_BL, attr);
    osd_putchar(x + w - 1, y + h - 1, BOX_BR, attr);

    // Top and bottom edges
    for (int i = 1; i < w - 1; i++) {
        osd_putchar(x + i, y, BOX_H, attr);
        osd_putchar(x + i, y + h - 1, BOX_H, attr);
    }

    // Left and right edges
    for (int i = 1; i < h - 1; i++) {
        osd_putchar(x, y + i, BOX_V, attr);
        osd_putchar(x + w - 1, y + i, BOX_V, attr);
    }
}

void osd_draw_box_titled(int x, int y, int w, int h, const char *title, uint8_t attr) {
    osd_draw_box(x, y, w, h, attr);

    // Draw title centered in top border
    int title_len = strlen(title);
    int title_x = x + (w - title_len - 4) / 2;
    if (title_x < x + 1) title_x = x + 1;

    osd_putchar(title_x, y, ' ', attr);
    osd_print(title_x + 1, y, title, attr);
    osd_putchar(title_x + 1 + title_len, y, ' ', attr);
}

void osd_fill(int x, int y, int w, int h, char ch, uint8_t attr) {
    for (int row = y; row < y + h && row < OSD_ROWS; row++) {
        for (int col = x; col < x + w && col < OSD_COLS; col++) {
            osd_putchar(col, row, ch, attr);
        }
    }
}

void osd_draw_scrollbar(int x, int y, int rows, int first, int count, uint8_t attr) {
    const int track = rows - 2, hidden = count - rows;
    if (hidden <= 0) return;
    int thumb = track * rows / count;
    if (thumb < 1) thumb = 1;
    // At an end of the track only at that end of the list
    int from = (track - thumb) * first / hidden;
    if (from == 0 && first > 0 && track - thumb > 1) from = 1;
    osd_putchar(x, y, '\x1e', attr);
    for (int i = 0; i < track; ++i)
        osd_putchar(x, y + 1 + i, i >= from && i < from + thumb ? '\xdb' : '\xb0', attr);
    osd_putchar(x, y + rows - 1, '\x1f', attr);
}

uint8_t *osd_get_buffer(void) {
    return osd_buffer;
}

// Fast integer sine approximation for plasma effect (returns -127 to 127)
static int8_t fast_sin(int angle) {
    static const int8_t sin_table[65] = {
        0, 3, 6, 9, 12, 16, 19, 22, 25, 28, 31, 34, 37, 40, 43, 46,
        49, 51, 54, 57, 60, 62, 65, 67, 70, 72, 75, 77, 79, 81, 83, 85,
        87, 89, 91, 93, 94, 96, 97, 99, 100, 101, 103, 104, 105, 106, 107, 108,
        108, 109, 110, 110, 111, 111, 112, 112, 112, 112, 113, 113, 113, 113, 113, 113, 113
    };
    angle = angle & 255;
    int quadrant = angle >> 6;
    int idx = angle & 63;

    switch (quadrant) {
        case 0: return sin_table[idx];
        case 1: return sin_table[64 - idx];
        case 2: return -sin_table[idx];
        default: return -sin_table[64 - idx];
    }
}

void osd_draw_plasma_background(int seed, int wx, int wy, int ww, int wh) {
    static const char shade_chars[] = {' ', '\xB0', '\xB1', '\xB2', '\xDB'};

    for (int y = 0; y < OSD_ROWS; y++) {
        for (int x = 0; x < OSD_COLS; x++) {
            // Skip the window area
            if (x >= wx && x < wx + ww && y >= wy && y < wy + wh) {
                continue;
            }

            // Plasma formula with multiple sine waves
            int v1 = fast_sin(x * 8 + seed);
            int v2 = fast_sin(y * 14 + seed * 2);
            int v3 = fast_sin((x + y) * 5 + seed);
            int v4 = fast_sin((x - y) * 7 - seed * 2);

            // Normalize to 0-4 range for shade index
            int value = (v1 + v2 + v3 + v4 + 512) >> 8;
            if (value > 4) value = 4;
            if (value < 0) value = 0;

            char ch = shade_chars[value];
            osd_putchar(x, y, ch, OSD_ATTR(OSD_DARKGRAY, OSD_BLACK));
        }
    }
}

// Render OSD overlay onto a scanline
// This is called from the VGA ISR, so it must be fast
void __time_critical_func(osd_render_line_vga)(uint32_t line, uint32_t *output_buffer) {
    if (!osd_visible) return;

    // VGA output is 640x400, text mode is 80x25 with 8x16 font
    // So each character row is 16 scanlines
    uint32_t char_row = line / 16;
    uint32_t glyph_line = line & 15;

    if (char_row >= OSD_ROWS) return;

    // Get pointer to this row in the OSD buffer
    uint8_t *row_data = &osd_buffer[char_row * OSD_COLS * 2];

    // Output starts at SHIFT_PICTURE offset (VGA_SHIFT_PICTURE pixels)
    uint8_t *out = (uint8_t *)output_buffer + VGA_SHIFT_PICTURE;

    // Render each character
    // Bit order matches render_text_line: bits 1,0 are leftmost pair, etc.
    for (int col = 0; col < OSD_COLS; col++) {
        uint8_t ch = row_data[col * 2];
        uint8_t attr = row_data[col * 2 + 1];

        // Get glyph data for this scanline
        uint8_t glyph = font_8x16[ch * 16 + glyph_line];

        // Get foreground and background colors
        uint8_t fg = color_to_output(attr & 0x0F);
        uint8_t bg = color_to_output((attr >> 4) & 0x0F);

        // Render 8 pixels - bit order: 0,1,2,3,4,5,6,7 (LSB to MSB)
        *out++ = (glyph & 0x01) ? fg : bg;  // bit 0 (leftmost)
        *out++ = (glyph & 0x02) ? fg : bg;  // bit 1
        *out++ = (glyph & 0x04) ? fg : bg;  // bit 2
        *out++ = (glyph & 0x08) ? fg : bg;  // bit 3
        *out++ = (glyph & 0x10) ? fg : bg;  // bit 4
        *out++ = (glyph & 0x20) ? fg : bg;  // bit 5
        *out++ = (glyph & 0x40) ? fg : bg;  // bit 6
        *out++ = (glyph & 0x80) ? fg : bg;  // bit 7 (rightmost)
    }
}
