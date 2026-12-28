/*
 * disp_vbe8.c - packed 8 bpp VGA/VBE display driver.
 *
 * A mode that fits the local VRAM buffer is drawn directly in it. Otherwise
 * (EXT HOST; 101h on a single board with the VGA 512K adapter) allocate the
 * single addressable GDI surface and send dirty rectangles via RAW VRAM
 * (API v25). The BIOS must accept the mode and the VRAM must fit it.
 * Keep 100h as the default; 101h/103h require BIOS support.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "dos.h"
#include "conio.h"
#include "dos_video.h"
#include "winddi.h"

static const struct { uint16_t mode; int w, h; } vbe8_modes[] = {
    { 0x100, 640, 400 },     /* default: largest 8 bpp mode that fits 256 KB */
    { 0x101, 640, 480 },     /* VGA 512K or EXT HOST; else the BIOS rejects it */
    { 0x103, 800, 600 },     /* EXT HOST, digital output only */
    { 0x013, 320, 200 },     /* plain VGA, always present */
};

static win_surface surf;
static uint16_t saved_mode;
static const dos_video_raw_api *remote;     /* NULL: surf.bits is the VRAM */

static int bios_set_mode(uint16_t mode)
{
    union REGS r = { 0 };
    if (mode < 0x100) {
        r.w.ax = mode;
        int386(0x10, &r, &r);
        return 0;
    }
    r.w.ax = 0x4F02;
    r.w.bx = mode;
    int386(0x10, &r, &r);
    return r.w.ax == 0x004F ? 0 : -1;
}

static uint16_t bios_get_mode(void)
{
    union REGS r = { 0 };
    r.w.ax = 0x4F03;
    int386(0x10, &r, &r);
    if (r.w.ax == 0x004F && (r.w.bx & 0x3FFFu) >= 0x100u)
        return r.w.bx & 0x3FFFu;
    memset(&r, 0, sizeof(r));
    r.h.ah = 0x0F;
    int386(0x10, &r, &r);
    return r.h.al & 0x7F;
}

static int vbe8_enable(int want_w, int want_h, int want_bpp)
{
    if (surf.bits || (want_bpp && want_bpp != 8))
        return -1;
    uint32_t size = 0, raw_size = 0;
    uint8_t *fb = dos_video_get_buffer(&size);
    const dos_video_raw_api *raw = dos_video_raw();
    if (!fb)
        size = 0;
    if (raw && raw->size && raw->write)
        raw_size = raw->size();
    for (unsigned i = 0; i < sizeof(vbe8_modes) / sizeof(vbe8_modes[0]); i++) {
        int w = vbe8_modes[i].w, h = vbe8_modes[i].h;
        size_t bytes = (size_t)w * h;
        const dos_video_raw_api *api = bytes > size ? raw : NULL;
        if ((want_w && w != want_w) || (want_h && h != want_h) ||
            (api ? bytes > raw_size : bytes > size))
            continue;
        uint8_t *bits = api ? (uint8_t *)calloc(bytes, 1) : fb;
        if (!bits)
            continue;
        saved_mode = bios_get_mode();
        if (bios_set_mode(vbe8_modes[i].mode)) {
            if (api) free(bits);
            continue;
        }
        /* A normal BIOS mode set clears VRAM. The separate GDI surface was
         * zeroed above; no redundant full-frame transfer is necessary. */
        remote = api;
        surf.bits = bits;
        surf.width = w;
        surf.height = h;
        surf.pitch = w;
        surf.bpp = 8;
        return 0;
    }
    return -1;
}

static void vbe8_disable(void)
{
    if (!surf.bits)
        return;
    bios_set_mode(saved_mode ? saved_mode : 3);
    if (remote) free(surf.bits);
    remote = NULL;
    memset(&surf, 0, sizeof(surf));
}

static const win_surface *vbe8_surface(void) { return surf.bits ? &surf : NULL; }

static void vbe8_set_palette(int first, int count, const uint8_t *rgb)
{
    if (!surf.bits || !rgb || first < 0 || first >= 256 || count <= 0)
        return;
    if (count > 256 - first) count = 256 - first;
    outp(0x3C8, (uint8_t)first);
    for (int i = 0; i < 3 * count; i++)
        outp(0x3C9, (uint8_t)(rgb[i] >> 2));       /* 6-bit DAC */
}

static void vbe8_flush(int l, int t, int r, int b)
{
    if (!remote || !surf.bits)
        return;
    if (l < 0) l = 0;
    if (t < 0) t = 0;
    if (r > surf.width) r = surf.width;
    if (b > surf.height) b = surf.height;
    if (r <= l || b <= t)
        return;
    /* Full-width dirty bands are contiguous, avoiding per-row packet tails. */
    if (l == 0 && r == surf.pitch) {
        uint32_t off = (uint32_t)t * surf.pitch;
        remote->write(off, surf.bits + off, (size_t)(b - t) * surf.pitch);
        return;
    }
    for (int y = t; y < b; ++y) {
        uint32_t off = (uint32_t)y * surf.pitch + l;
        if (!remote->write(off, surf.bits + off, (size_t)(r - l)))
            break;
    }
}

const win_display_driver win_disp_vbe8 = {
    WINDDI_VERSION, "VBE8", vbe8_enable, vbe8_disable, vbe8_surface,
    vbe8_set_palette, vbe8_flush,
    "VBE 256 colours (built in)", 256,
    NULL, NULL,
};
