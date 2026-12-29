/*
 * Dummy VGA device
 * 
 * Copyright (c) 2003-2017 Fabrice Bellard
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */
// Enable Ofast optimization for VGA emulation
#pragma GCC optimize("Ofast")

#include <stdbool.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include "xrip386/click_profile.h"
#include <string.h>
#include <inttypes.h>
#include <assert.h>

#include "vga.h"
#include "video_profile.h"
#ifdef VGA_VBE101_BANDED
#include "vbe_indexed.h"
#include "compat/frank/scanout.h"
#endif
#include "compat/frank/text_overlay.h"
#include "codeprofile.h"
#ifdef MURM_EXT_SLAVE
#include "svga_vram.h"
#include "native_mem.h"
#else
#include "pci.h"
#include "mem.h"
#endif

#ifdef BUILD_ESP32
#include "esp_attr.h"
#elif defined(RP2350_BUILD)
#include "pico/stdlib.h"
#ifndef MURM_EXT_SLAVE
#include "vga_hw.h"
#endif
#define IRAM_ATTR __time_critical_func()
#else
#define IRAM_ATTR
#endif


#ifdef BUILD_ESP32
void *pcmalloc(long size);
#else
#define pcmalloc malloc
#endif

#ifdef MURM_EXT_SLAVE
/* Only this translation unit: keep the register frontend in XIP until
 * its hot paths have been profiled. Scanout placement is unchanged. */
#undef __not_in_flash_func
#undef __not_in_flash
#undef __time_critical_func
#undef __scratch_x
#define __not_in_flash_func(name) name
#define __not_in_flash(group)
#define __time_critical_func(name) name
#define __scratch_x(group)
#define memcpy murm_native_memcpy
#define memset murm_native_memset
#endif

inline static int after_eq(uint32_t a, uint32_t b)
{
    return (a - b) < (1u << 31);
}

#if BPP == 32
static void __not_in_flash_func(vga_draw_glyph8)(uint8_t *d, int linesize,
                            const uint8_t *font_ptr, int h,
                            uint32_t fgcol, uint32_t bgcol)
{
    uint32_t font_data, xorcol;

    xorcol = bgcol ^ fgcol;
    do {
        font_data = font_ptr[0];
        ((uint32_t *)d)[0] = (-((font_data >> 7)) & xorcol) ^ bgcol;
        ((uint32_t *)d)[1] = (-((font_data >> 6) & 1) & xorcol) ^ bgcol;
        ((uint32_t *)d)[2] = (-((font_data >> 5) & 1) & xorcol) ^ bgcol;
        ((uint32_t *)d)[3] = (-((font_data >> 4) & 1) & xorcol) ^ bgcol;
        ((uint32_t *)d)[4] = (-((font_data >> 3) & 1) & xorcol) ^ bgcol;
        ((uint32_t *)d)[5] = (-((font_data >> 2) & 1) & xorcol) ^ bgcol;
        ((uint32_t *)d)[6] = (-((font_data >> 1) & 1) & xorcol) ^ bgcol;
        ((uint32_t *)d)[7] = (-((font_data >> 0) & 1) & xorcol) ^ bgcol;
        font_ptr += 4;
        d += linesize;
    } while (--h);
}

static void vga_draw_glyph9(uint8_t *d, int linesize,
                            const uint8_t *font_ptr, int h,
                            uint32_t fgcol, uint32_t bgcol,
                            int dup9)
{
    uint32_t font_data, xorcol, v;

    xorcol = bgcol ^ fgcol;
    do {
        font_data = font_ptr[0];
        ((uint32_t *)d)[0] = (-((font_data >> 7)) & xorcol) ^ bgcol;
        ((uint32_t *)d)[1] = (-((font_data >> 6) & 1) & xorcol) ^ bgcol;
        ((uint32_t *)d)[2] = (-((font_data >> 5) & 1) & xorcol) ^ bgcol;
        ((uint32_t *)d)[3] = (-((font_data >> 4) & 1) & xorcol) ^ bgcol;
        ((uint32_t *)d)[4] = (-((font_data >> 3) & 1) & xorcol) ^ bgcol;
        ((uint32_t *)d)[5] = (-((font_data >> 2) & 1) & xorcol) ^ bgcol;
        ((uint32_t *)d)[6] = (-((font_data >> 1) & 1) & xorcol) ^ bgcol;
        v = (-((font_data >> 0) & 1) & xorcol) ^ bgcol;
        ((uint32_t *)d)[7] = v;
        if (dup9)
            ((uint32_t *)d)[8] = v;
        else
            ((uint32_t *)d)[8] = bgcol;
        font_ptr += 4;
        d += linesize;
    } while (--h);
}
#elif BPP == 16
static void vga_draw_glyph8(uint8_t *d, int linesize,
                            const uint8_t *font_ptr, int h,
                            uint32_t fgcol, uint32_t bgcol)
{
    uint32_t font_data, xorcol;

    xorcol = bgcol ^ fgcol;
    do {
        font_data = font_ptr[0];
        ((uint16_t *)d)[0] = (-((font_data >> 7)) & xorcol) ^ bgcol;
        ((uint16_t *)d)[1] = (-((font_data >> 6) & 1) & xorcol) ^ bgcol;
        ((uint16_t *)d)[2] = (-((font_data >> 5) & 1) & xorcol) ^ bgcol;
        ((uint16_t *)d)[3] = (-((font_data >> 4) & 1) & xorcol) ^ bgcol;
        ((uint16_t *)d)[4] = (-((font_data >> 3) & 1) & xorcol) ^ bgcol;
        ((uint16_t *)d)[5] = (-((font_data >> 2) & 1) & xorcol) ^ bgcol;
        ((uint16_t *)d)[6] = (-((font_data >> 1) & 1) & xorcol) ^ bgcol;
        ((uint16_t *)d)[7] = (-((font_data >> 0) & 1) & xorcol) ^ bgcol;
        font_ptr += 4;
        d += linesize;
    } while (--h);
}

static void vga_draw_glyph9(uint8_t *d, int linesize,
                            const uint8_t *font_ptr, int h,
                            uint32_t fgcol, uint32_t bgcol,
                            int dup9)
{
    uint32_t font_data, xorcol, v;

    xorcol = bgcol ^ fgcol;
    do {
        font_data = font_ptr[0];
        ((uint16_t *)d)[0] = ((-((font_data >> 7)) & xorcol) ^ bgcol);
        ((uint16_t *)d)[1] = ((-((font_data >> 6) & 1) & xorcol) ^ bgcol);
        ((uint16_t *)d)[2] = ((-((font_data >> 5) & 1) & xorcol) ^ bgcol);
        ((uint16_t *)d)[3] = ((-((font_data >> 4) & 1) & xorcol) ^ bgcol);
        ((uint16_t *)d)[4] = ((-((font_data >> 3) & 1) & xorcol) ^ bgcol);
        ((uint16_t *)d)[5] = ((-((font_data >> 2) & 1) & xorcol) ^ bgcol);
        ((uint16_t *)d)[6] = ((-((font_data >> 1) & 1) & xorcol) ^ bgcol);
        v = (-((font_data >> 0) & 1) & xorcol) ^ bgcol;
        ((uint16_t *)d)[7] = v;
        if (dup9)
            ((uint16_t *)d)[8] = v;
        else
            ((uint16_t *)d)[8] = bgcol;
        font_ptr += 4;
        d += linesize;
    } while (--h);
}

static inline uint32_t c69(uint16_t c)
{
    // 0000 0000 0000 rrrr rggg gggb bbbb
    // 0000 0rrr rr00 0ggg ggg0 000b bbbb
    return (c & 0x1f) | ((c & 0x7e0) << 4) | ((c & 0xf800) << 7);
}

static inline uint16_t c96(uint32_t c)
{
    // 0000 0rrr rr00 0ggg ggg0 000b bbbb
    // 0000 0000 0000 rrrr rggg gggb bbbb
    uint16_t t = (c & 0x1f) | ((c & 0x7e00) >> 4) | ((c & 0x7c0000) >> 7);
#ifdef SWAP_BYTEORDER_BPP16
    return (t << 8) | (t >> 8);
#else
    return t;
#endif
}

static void scale_3_2(uint8_t *dst, int dst_stride, uint8_t *src, int w)
{
   const static int shift[4][4] = {
       { 2, 0, 1, 0 },
       { 1, 2, 0, 0 },
       { 0, 0, 2, 1 },
       { 0, 1, 0, 2 }
   };
   int ww = w / 3 * 2;
   int idx = 0;
   for (int j = 0; j < 2; j++, idx ^= 2,
#ifdef SWAPXY
                dst += BPP / 8
#else
                dst += dst_stride
#endif
           ) {
       uint8_t *dst1 = dst;
       uint8_t *src1 = src + (j * w) * (BPP / 8);
       for (int k = 0; k < ww; k++, idx ^= 1) {
           int kk = k / 2 * 3 + (k & 1);
           uint16_t *p0 = (uint16_t *) (src1 + kk * (BPP / 8));
           uint16_t *p1 = p0 + 1;
           uint16_t *p2 = p0 + w;
           uint16_t *p3 = p1 + w;
           int sh0 = shift[idx][0];
           int sh1 = shift[idx][1];
           int sh2 = shift[idx][2];
           int sh3 = shift[idx][3];
           *(uint16_t *)dst1 = c96(((c69(*p0) << sh0) + (c69(*p1) << sh1) +
                                    (c69(*p2) << sh2) + (c69(*p3) << sh3)) >> 3);
#ifdef SWAPXY
           dst1 += dst_stride;
#else
           dst1 += BPP / 8;
#endif
       }
   }
}

static void scale_3_3(uint8_t *dst, int dst_stride, uint8_t *src, int w)
{
   for (int j = 0; j < 3; j++,
#ifdef SWAPXY
                dst += BPP / 8
#else
                dst += dst_stride
#endif
           ) {
       uint8_t *dst1 = dst;
       uint8_t *src1 = src + (j * w) * (BPP / 8);
       for (int k = 0; k < w; k++) {
           *(uint16_t *)dst1 = *(uint16_t *) (src1 + k * (BPP / 8));
#ifdef SWAPXY
           dst1 += dst_stride;
#else
           dst1 += BPP / 8;
#endif
       }
   }
}

#else
#error "bad bpp"
#endif

static const uint8_t cursor_glyph[32] = {
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
};

#if BPP == 32
static inline int c6_to_8(int v)
{
    int b;
    v &= 0x3f;
    b = v & 1;
    return (v << 2) | (b << 1) | b;
}

static inline unsigned int rgb_to_pixel(unsigned int r, unsigned int g,
                                        unsigned int b)
{
    return (r << 16) | (g << 8) | b;
}

static int update_palette256(VGAState *s, uint32_t *palette)
{
    int full_update, i;
    uint32_t v, col;

    full_update = 0;
    v = 0;
    for(i = 0; i < 256; i++) {
        int pi = i & s->pel_mask;
        v = pi * 3;
        if (s->dac_8bit) {
          col = rgb_to_pixel(s->palette[v],
                             s->palette[v + 1],
                             s->palette[v + 2]);
        } else {
          col = rgb_to_pixel(c6_to_8(s->palette[v]),
                             c6_to_8(s->palette[v + 1]),
                             c6_to_8(s->palette[v + 2]));
        }
        if (col != palette[i]) {
            full_update = 1;
            palette[i] = col;
        }
    }
    return full_update;
}

static int update_palette16(VGAState *s, uint32_t *palette)
{
    int full_update, i;
    uint32_t v, col;

    full_update = 0;
    for(i = 0; i < 16; i++) {
        v = s->ar[i];
        if (s->ar[0x10] & 0x80)
            v = ((s->ar[0x14] & 0xf) << 4) | (v & 0xf);
        else
            v = ((s->ar[0x14] & 0xc) << 4) | (v & 0x3f);
        v &= s->pel_mask;
        v = v * 3;
        col = (c6_to_8(s->palette[v]) << 16) |
            (c6_to_8(s->palette[v + 1]) << 8) |
            c6_to_8(s->palette[v + 2]);
        if (col != palette[i]) {
            full_update = 1;
            palette[i] = col;
        }
    }
    return full_update;
}
#elif BPP == 16
static int update_palette256(VGAState *s, uint32_t *palette)
{
    int full_update, i;
    uint32_t v, col;

    full_update = 0;
    v = 0;
    for(i = 0; i < 256; i++) {
        int pi = i & s->pel_mask;
        v = pi * 3;
        if (s->dac_8bit) {
            col = ((s->palette[v + 2] >> 3)) |
                ((s->palette[v + 1] >> 2) << 5) |
                ((s->palette[v] >> 3) << 11);
        } else {
            col = (s->palette[v + 2] >> 1) |
                ((s->palette[v + 1]) << 5) |
                ((s->palette[v] >> 1) << 11);
        }
        if (col != palette[i]) {
            full_update = 1;
            palette[i] = col;
        }
    }
    return full_update;
}

static int update_palette16(VGAState *s, uint32_t *palette)
{
    int full_update, i;
    uint32_t v, col;

    full_update = 0;
    for(i = 0; i < 16; i++) {
        v = s->ar[i];
        if (s->ar[0x10] & 0x80)
            v = ((s->ar[0x14] & 0xf) << 4) | (v & 0xf);
        else
            v = ((s->ar[0x14] & 0xc) << 4) | (v & 0x3f);
        v &= s->pel_mask;
        v = v * 3;
        col = (s->palette[v + 2] >> 1) |
              ((s->palette[v + 1]) << 5) |
              ((s->palette[v] >> 1) << 11);
        if (col != palette[i]) {
            full_update = 1;
            palette[i] = col;
        }
    }
    return full_update;
}
#else
#error "bad bpp"
#endif

/* VGA CRT controller register indices */
#define VGA_CRTC_H_TOTAL        0
#define VGA_CRTC_H_DISP         1
#define VGA_CRTC_H_BLANK_START  2
#define VGA_CRTC_H_BLANK_END    3
#define VGA_CRTC_H_SYNC_START   4
#define VGA_CRTC_H_SYNC_END     5
#define VGA_CRTC_V_TOTAL        6
#define VGA_CRTC_OVERFLOW       7
#define VGA_CRTC_PRESET_ROW     8
#define VGA_CRTC_MAX_SCAN       9
#define VGA_CRTC_CURSOR_START   0x0A
#define VGA_CRTC_CURSOR_END     0x0B
#define VGA_CRTC_START_HI       0x0C
#define VGA_CRTC_START_LO       0x0D
#define VGA_CRTC_CURSOR_HI      0x0E
#define VGA_CRTC_CURSOR_LO      0x0F
#define VGA_CRTC_V_SYNC_START   0x10
#define VGA_CRTC_V_SYNC_END     0x11
#define VGA_CRTC_V_DISP_END     0x12
#define VGA_CRTC_OFFSET         0x13
#define VGA_CRTC_UNDERLINE      0x14
#define VGA_CRTC_V_BLANK_START  0x15
#define VGA_CRTC_V_BLANK_END    0x16
#define VGA_CRTC_MODE           0x17
#define VGA_CRTC_LINE_COMPARE   0x18
#define VGA_CRTC_REGS           VGA_CRT_C

/* VGA sequencer register indices */
#define VGA_SEQ_RESET           0x00
#define VGA_SEQ_CLOCK_MODE      0x01
#define VGA_SEQ_PLANE_WRITE     0x02
#define VGA_SEQ_CHARACTER_MAP   0x03
#define VGA_SEQ_MEMORY_MODE     0x04

/* VGA sequencer register bit masks */
#define VGA_SR01_CHAR_CLK_8DOTS 0x01 /* bit 0: character clocks 8 dots wide are generated */
#define VGA_SR01_SCREEN_OFF     0x20 /* bit 5: Screen is off */
#define VGA_SR02_ALL_PLANES     0x0F /* bits 3-0: enable access to all planes */
#define VGA_SR04_EXT_MEM        0x02 /* bit 1: allows complete mem access to 256K */
#define VGA_SR04_SEQ_MODE       0x04 /* bit 2: directs system to use a sequential addressing mode */
#define VGA_SR04_CHN_4M         0x08 /* bit 3: selects modulo 4 addressing for CPU access to display memory */

/* VGA graphics controller register indices */
#define VGA_GFX_SR_VALUE        0x00
#define VGA_GFX_SR_ENABLE       0x01
#define VGA_GFX_COMPARE_VALUE   0x02
#define VGA_GFX_DATA_ROTATE     0x03
#define VGA_GFX_PLANE_READ      0x04
#define VGA_GFX_MODE            0x05
#define VGA_GFX_MISC            0x06
#define VGA_GFX_COMPARE_MASK    0x07
#define VGA_GFX_BIT_MASK        0x08

/* VGA graphics controller bit masks */
#define VGA_GR06_GRAPHICS_MODE  0x01

/* Mask only after the VGA address translation has produced an offset into
 * the backing array. */
static inline uint32_t __attribute__((always_inline)) vga_phys_addr_mask(const VGAState *s)
{
#ifdef MURM_EXT_SLAVE
    return (s->vbe_regs[VBE_DISPI_INDEX_ENABLE] & VBE_DISPI_ENABLED)
        ? SVGA_VRAM_BYTES - 1u : 0x3ffffu;
#elif defined(MURM_EXT_HOST)
    (void)s;
    return 0x3ffffu;
#else
    (void)s;
    return video_vram_mask;
#endif
}

static inline uint32_t __attribute__((always_inline)) vga_phys_offset(const VGAState *s, uint32_t addr)
{
    return addr & vga_phys_addr_mask(s);
}

static inline uint32_t __attribute__((always_inline)) vga_plane_word_offset(const VGAState *s, uint32_t addr)
{
    return addr & (vga_phys_addr_mask(s) >> 2);
}

#ifdef MURM_EXT_HOST
/* Only the standard 32 KiB text aperture (16K cells) and the full
 * plane 2 font store are local. All other physical bytes live on SLAVE.
 * Do not alias graphics bytes into the service display. */
static inline uint32_t host_text_offset(uint32_t addr)
{
    const unsigned plane = addr & 3u;
    const uint32_t word = addr >> 2;
    if (plane < 2 && word < HOST_TEXT_BYTES / 2u)
        return word * 2u + plane;
    if (plane == 2 && word < HOST_FONT_BYTES)
        return HOST_TEXT_BYTES + word;
    return UINT32_MAX;
}
static inline bool host_text_access(const VGAState *s)
{
    return !(s->gr[6] & 1u) && !(s->sr[4] & 8u) &&
           !(s->vbe_regs[VBE_DISPI_INDEX_ENABLE] & VBE_DISPI_ENABLED);
}
#endif

#if VGA_LENDS
static uint32_t vga_near = 0x40000u;    /* what is below is in SRAM */
static uint8_t *vga_far;                /* + offset: the rest, in PSRAM */
VGAState *vga_lender;
uint32_t vga_lent_accesses;
volatile bool vga_lent_look;
static uint8_t *__attribute__((noinline)) __not_in_flash_func(vga_far_at)(uint32_t off)
{
    vga_lent_accesses++;
    return vga_far + off;
}
/* Up to 4 bytes that do not cross a block of 4 KiB */
static inline uint8_t *__attribute__((always_inline)) vga_at(const VGAState *s, uint32_t off)
{
    return __builtin_expect(off < vga_near, 1) ? s->vga_ram + off : vga_far_at(off);
}
#else
#define vga_at(s, off) ((s)->vga_ram + (off))
#endif

static inline uint8_t vga_backing_read8(VGAState *s, uint32_t addr)
{
#ifdef MURM_EXT_SLAVE
    return svga_vram_read8(addr);
#elif defined(MURM_EXT_HOST)
    uint32_t off = host_text_offset(addr);
    return off < HOST_LOCAL_VIDEO_BYTES ? s->vga_ram[off] : 0xff;
#else
    return *vga_at(s, addr);
#endif
}

static inline void vga_backing_write8(VGAState *s, uint32_t addr, uint8_t val)
{
#ifdef MURM_EXT_SLAVE
    svga_vram_write8(addr, val);
#elif defined(MURM_EXT_HOST)
    uint32_t off = host_text_offset(addr);
    if (off < HOST_LOCAL_VIDEO_BYTES) s->vga_ram[off] = val;
#else
    *vga_at(s, addr) = val;
#endif
}

#ifdef VGA_VBE101_BANDED
/* PSRAM part of VBE 101h; NULL in every other mode. Core 0 only. */
static uint8_t *vbe101_psram;
#endif

#if FAST32
/* For fast32: where a byte written to A0000-AFFFF goes with one store and
 * nothing else (chain 4; mode Y with one plane). Anew after each change of a
 * register that takes part. No such place in VBE 101h: its banks are not
 * contiguous. */
vga_direct_t vga_direct;
static const uint32_t mask16[16];
static inline bool vga_plain(const VGAState *s)
{
    return !(s->gr[VGA_GFX_MODE] & 3) && s->gr[VGA_GFX_BIT_MASK] == 0xff &&
           !(s->gr[VGA_GFX_DATA_ROTATE] | s->gr[VGA_GFX_SR_ENABLE]);
}
#ifdef __arm__                  /* fast16_m33.S and fast32_m33.S have these numbers */
_Static_assert(offsetof(vga_direct_t, linear) == 8 && offsetof(vga_direct_t, planar) == 12 && offsetof(vga_direct_t, reads) == 16 &&
               offsetof(vga_direct_t, latch) == 20 && offsetof(vga_direct_t, read_shift) == 30, "VIDEO_...");
#endif
/* The planes to write to have changed, and nothing else (vga_direct.near) */
static __attribute__((noinline)) void __not_in_flash_func(vga_direct_planes)(const VGAState *s)
{
    const unsigned planes = s->sr[VGA_SEQ_PLANE_WRITE] & 15;
    uint8_t *const base = vga_direct.plain && planes && !(planes & (planes - 1)) ? s->vga_ram + __builtin_ctz(planes) : NULL;
    vga_direct.planes = vga_direct.plain | vga_direct.latched ? mask16[planes] : 0;
    vga_direct.base = base;
    vga_direct.planar = base ? (uintptr_t)base - (0xA0000u << 2) : 0;
}
/* OUT to the sequencer that does no more than that (mode X: for each column,
 * mostly)? Then it is done. */
bool __not_in_flash_func(vga_plane_write)(uint32_t port, uint32_t value, uint32_t size)
{
    VGAState *const s = vga_lender;
    if (!vga_direct.near || video_profile_has_6845()) return false;
    if (size == 2u && port == 0x3C4u) {
        s->sr_index = value & 7u;
        value >>= 8;
    } else if (size != 1u || port != 0x3C5u) return false;
    if (s->sr_index != VGA_SEQ_PLANE_WRITE) return false;
    s->sr[VGA_SEQ_PLANE_WRITE] = value & 15u;
    vga_direct_planes(s);
    return true;
}
static void __not_in_flash_func(vga_direct_update)(const VGAState *s)
{
    vga_direct_t now = { 0 };
#if !defined(MURM_EXT_SLAVE) && !defined(MURM_EXT_HOST)
    const uint32_t mask = vga_phys_addr_mask(s);
    const uint8_t mode = s->gr[VGA_GFX_MODE];
#ifdef VGA_VBE101_BANDED
    const bool banded = vbe101_psram != NULL;
#else
    const bool banded = false;
#endif
    if (!banded && ((s->gr[VGA_GFX_MISC] >> 2) & 3) == 1) {
        if (s->sr[VGA_SEQ_MEMORY_MODE] & VGA_SR04_CHN_4M) {
            const uint32_t bank = s->bank_offset & mask & ~0xffffu;
            if ((s->sr[VGA_SEQ_PLANE_WRITE] & 15) == 15
#if VGA_LENDS
                && bank < vga_near - 0xffffu
#endif
                ) {
                now.base = s->vga_ram + bank;
                now.linear = (uintptr_t)now.base - 0xA0000u;
            }
        } else if (mask == 0x3ffffu) {  /* (less would begin again in the middle) */
            now.shift = 2;
            now.near = !(mode & 0x10) && !s->bank_offset;
#if VGA_LENDS                       /* (who writes there looks for VGA_LENT_FROM only) */
            now.near &= vga_near >= VGA_LENT_FROM;
#endif
        }
    }
    if (now.near) {
        now.plain = vga_plain(s);
        now.latched = (mode & 3) == 1;
        now.plane_read = !(mode & 8);
        now.read_shift = (s->gr[VGA_GFX_PLANE_READ] & 3) * 8;
        now.reads = now.plane_read ? (uintptr_t)s->vga_ram - (0xA0000u << 2) : 0;
        now.latch = (uint32_t *)&s->latch;
    }
#endif
    vga_direct = now;
    if (now.near) vga_direct_planes(s);
}
#if VGA_LENDS
/* The word of all planes for a byte at A0000 + at */
#define PLANES_AT(at) ((uint32_t *)(void *)vga_lender->vga_ram + (at))
#define PLANES_END (VGA_LENT_FROM >> 2)
uint32_t vga_planes_run(uint32_t at, const uint8_t *from, uint32_t value, uint32_t n)
{
    const uint32_t to = vga_direct.planes, latch = vga_lender->latch;
    if (!to || at >= PLANES_END) return 0;
    if (n > PLANES_END - at) n = PLANES_END - at;
    uint32_t *w = PLANES_AT(at);
    for (uint32_t k = 0; k < n; ++k, ++w) {
        const uint32_t all = vga_direct.latched ? latch : (from ? from[k] : (uint8_t)(value >> (k & 3u) * 8u)) * 0x01010101u;
        *w = (*w & ~to) | (all & to);
    }
    return n;
}
uint32_t vga_planes_move(uint32_t to, uint32_t from, uint32_t n)
{
    const uint32_t planes = vga_direct.planes;
    if (!planes || !vga_direct.plane_read || to >= PLANES_END || from >= PLANES_END) return 0;
    if (n > PLANES_END - to) n = PLANES_END - to;
    if (n > PLANES_END - from) n = PLANES_END - from;
    uint32_t *w = PLANES_AT(to), latch = 0;
    const uint32_t *r = PLANES_AT(from);
    for (uint32_t k = 0; k < n; ++k, ++w) {
        latch = *r++;
        const uint32_t all = vga_direct.latched ? latch : (uint8_t)(latch >> vga_direct.read_shift) * 0x01010101u;
        *w = (*w & ~planes) | (all & planes);
    }
    if (n) vga_lender->latch = latch;
    return n;
}
#endif
#else
#define vga_direct_update(s) ((void)0)
#endif

static inline uint32_t vga_backing_read_word(VGAState *s, uint32_t word)
{
#ifdef MURM_EXT_SLAVE
    return svga_vram_read32(word * 4u);
#elif defined(MURM_EXT_HOST)
    uint32_t v = 0;
    for (unsigned i=0;i<4;++i)
        v |= (uint32_t)vga_backing_read8(s,word*4u+i) << (8u*i);
    return v;
#else
    return *(uint32_t *)vga_at(s, word * 4u);
#endif
}

static inline void vga_backing_write_word(VGAState *s, uint32_t word, uint32_t val)
{
#ifdef MURM_EXT_SLAVE
    svga_vram_write32(word * 4u, val);
#elif defined(MURM_EXT_HOST)
    for (unsigned i=0;i<4;++i)
        vga_backing_write8(s,word*4u+i,(uint8_t)(val>>(8u*i)));
#else
    *(uint32_t *)vga_at(s, word * 4u) = val;
#endif
}

#ifdef VGA_VBE101_BANDED
/* In SRAM once: inlined into each access it costs the heap 1 KiB. */
static uint8_t *__attribute__((noinline)) __not_in_flash_func(vbe101_span)(
    const VGAState *s, uint32_t off, uint32_t *len)
{
    return vbe_banded101_span(s->vga_ram, vbe101_psram, off, len);
}

/* 1, 2 or 4 bytes */
static void __attribute__((noinline)) __not_in_flash_func(vbe101_store)(
    VGAState *s, uint32_t off, uint32_t val, uint32_t size)
{
    uint32_t n = size;
    uint8_t *p = vbe101_span(s, off, &n);
    if (!p) return;
    if (n != size) vga_vbe101_write(s, off, &val, size);    /* across the end of a band */
    else if (size == 1u) *p = (uint8_t)val;
    else if (size == 2u) *(uint16_t *)p = (uint16_t)val;
    else *(uint32_t *)p = val;
}

bool vga_vbe101_attached(void)
{
    return vbe101_psram != NULL;
}

void vga_vbe101_read(VGAState *s, uint32_t off, void *data, size_t len)
{
    uint8_t *dst = data;
    while (len) {
        uint32_t n = (uint32_t)len;
        const uint8_t *src = vbe101_span(s, off, &n);
        if (!src) return;
        dos_api_memcpy(dst, src, n);
        off += n;
        dst += n;
        len -= n;
    }
}

void vga_vbe101_write(VGAState *s, uint32_t off, const void *data, size_t len)
{
    const uint8_t *src = data;
    while (len) {
        uint32_t n = (uint32_t)len;
        uint8_t *dst = vbe101_span(s, off, &n);
        if (!dst) return;
        dos_api_memcpy(dst, src, n);
        off += n;
        src += n;
        len -= n;
    }
}

void vga_vbe101_attach(VGAState *s, uint8_t *psram)
{
    nf_memset(psram, 0, VBE_BANDED101_PSRAM);
    frank_bios_gfx_set_bands(psram);
    vbe101_psram = psram;
    vga_direct_update(s);
    __atomic_store_n(&frank_scanout_format, 8u, __ATOMIC_RELEASE);
}

/* After a DISPI register write: drop the bands once the mode is not 101h. */
static void vbe101_check_mode(VGAState *s)
{
    const uint16_t *r = s->vbe_regs;
    if (!vbe101_psram ||
        ((r[VBE_DISPI_INDEX_ENABLE] & VBE_DISPI_ENABLED) &&
         r[VBE_DISPI_INDEX_XRES] == 640u && r[VBE_DISPI_INDEX_YRES] == 480u &&
         r[VBE_DISPI_INDEX_BPP] == 8u && r[VBE_DISPI_INDEX_VIRT_WIDTH] == 640u))
        return;
    __atomic_store_n(&frank_scanout_format, 0u, __ATOMIC_RELEASE);
    frank_bios_gfx_set_bands(NULL); /* waits for core 1 to leave the PSRAM */
    vbe101_psram = NULL;
}
#endif

/* One byte of a chain-4 access. */
static inline uint8_t __attribute__((always_inline))
vga_chain4_read8(VGAState *s, uint32_t addr)
{
#ifdef VGA_VBE101_BANDED
    if (vbe101_psram) {
        uint32_t n = 1;
        const uint8_t *p = vbe101_span(s, addr, &n);
        return p ? *p : 0xff;
    }
#endif
    return vga_backing_read8(s, vga_phys_offset(s, addr));
}

static inline void __attribute__((always_inline))
vga_chain4_write8(VGAState *s, uint32_t addr, uint8_t val)
{
#ifdef VGA_VBE101_BANDED
    if (vbe101_psram) {
        vbe101_store(s, addr, val, 1u);
        return;
    }
#endif
    vga_backing_write8(s, vga_phys_offset(s, addr), val);
}

/* One that crosses a block of 4 KiB: the end of the memory, or of what is in
 * SRAM */
static void __attribute__((noinline)) vga_phys_write_bytes(VGAState *s, uint32_t addr, uint32_t val, unsigned n)
{
    for (; n; --n, val >>= 8) vga_backing_write8(s, vga_phys_offset(s, addr++), (uint8_t)val);
}

static inline void __attribute__((always_inline))
vga_phys_write16(VGAState *s, uint32_t addr, uint16_t val)
{
#ifdef VGA_VBE101_BANDED
    if (vbe101_psram) {
        vbe101_store(s, addr, val, 2u);
        return;
    }
#endif
    addr = vga_phys_offset(s, addr);
    if ((addr & 0xfffu) != 0xfffu) {        /* (neither the end nor a lent part) */
#ifdef MURM_EXT_SLAVE
        svga_vram_write16(addr, val);
#elif defined(MURM_EXT_HOST)
        vga_backing_write8(s,addr,(uint8_t)val);
        vga_backing_write8(s,addr+1u,(uint8_t)(val>>8));
#else
        *(uint16_t *)vga_at(s, addr) = val;
#endif
    } else {
        vga_phys_write_bytes(s, addr, val, 2);
    }
}

static inline void __attribute__((always_inline))
vga_phys_write32(VGAState *s, uint32_t addr, uint32_t val)
{
#ifdef VGA_VBE101_BANDED
    if (vbe101_psram) {
        vbe101_store(s, addr, val, 4u);
        return;
    }
#endif
    addr = vga_phys_offset(s, addr);
    if ((addr & 0xfffu) <= 0xffcu) {
#ifdef MURM_EXT_SLAVE
        svga_vram_write32(addr, val);
#elif defined(MURM_EXT_HOST)
        for (unsigned i=0;i<4;++i)
            vga_backing_write8(s,addr+i,(uint8_t)(val>>(8u*i)));
#else
        *(uint32_t *)vga_at(s, addr) = val;
#endif
    } else {
        vga_phys_write_bytes(s, addr, val, 4);
    }
}

static inline void vga_phys_memcpy(VGAState *s, uint32_t addr,
                                   const uint8_t *src, size_t len)
{
#ifdef VGA_VBE101_BANDED
    if (vbe101_psram) {
        vga_vbe101_write(s, addr, src, len);
        return;
    }
#endif
    while (len) {
        addr = vga_phys_offset(s, addr);
        size_t chunk = (size_t)vga_phys_addr_mask(s) + 1u - addr;
#if VGA_LENDS
        if (addr < vga_near && chunk > vga_near - addr)
            chunk = vga_near - addr;
#endif
        if (chunk > len)
            chunk = len;
#ifdef MURM_EXT_SLAVE
        svga_vram_write(addr, src, chunk);
#elif defined(MURM_EXT_HOST)
        /* No local linear graphics backing store. */
        (void)src;
#else
        dos_api_memcpy(vga_at(s, addr), src, chunk);
#endif
        addr += (uint32_t)chunk;
        src += chunk;
        len -= chunk;
    }
}

#if VGA_LENDS
/* An adapter with less memory leaves the rest to the traces, whatever it shows. */
static inline bool rest_is_free(void) { return video_vram_mask != 0x3ffffu; }
/* All that is shown is before the part that can be lent. */
uint32_t vga_can_lend(void)
{
    const VGAState *const s = vga_lender;
    if (!s) return 0;
    if (rest_is_free()) return video_profile_tail_offset();
    if ((s->vbe_regs[VBE_DISPI_INDEX_ENABLE] & VBE_DISPI_ENABLED))
        return 0;
#ifdef VGA_VBE101_BANDED
    if (vbe101_psram || frank_scanout_mode()) return 0;
#endif
    const uint32_t lines = (s->cr[0x12] | (s->cr[7] & 2u) << 7 | (s->cr[7] & 0x40u) << 3) + 1u;
    const uint32_t rows = lines / ((s->cr[9] & 0x1fu) + 1u) / (s->cr[9] & 0x80u ? 2u : 1u) + 2u;
    const uint32_t from = (uint32_t)s->cr[0xc] << 8 | s->cr[0xd];
    const uint32_t shown = from + rows * 2u * s->cr[0x13];      /* to here */
    if (shown > VGA_LENT_FROM / 4u)
        return 0;
    /* fonts of text modes: 32 KiB each */
    const unsigned map = s->sr[3];
    if (!(s->gr[VGA_GFX_MISC] & 1) &&
        (((map >> 4 & 1u) | (map << 1 & 6u)) >= 6u || ((map >> 5 & 1u) | (map >> 1 & 6u)) >= 6u))
        return 0;
    /* chain 4: a program reaches 64 KiB */
    return (s->gr[VGA_GFX_MISC] & 0xDu) == 5u && s->sr[VGA_SEQ_MEMORY_MODE] & VGA_SR04_CHN_4M && !s->bank_offset &&
           shown <= 0x10000u / 4u ? VGA_LENT_CHAINED : VGA_LENT_FROM;
}
#if defined(M2P2_HSTX_AUDIO)
#include "hardware/structs/busctrl.h"
/* Both cores have the same priority on the bus after a reset. With `first`
 * core 1 is the one that waits when they want the same bank of SRAM: it has the
 * time of a line to draw one. DMA is as core 0, never after it. Not when core 1
 * reads what it shows from PSRAM (VBE): there it could be late. */
static void core0_first(bool first)
{
    busctrl_hw->priority = first ? BUSCTRL_BUS_PRIORITY_PROC0_BITS | BUSCTRL_BUS_PRIORITY_DMA_R_BITS |
                                   BUSCTRL_BUS_PRIORITY_DMA_W_BITS : 0u;
}
#else
#define core0_first(first) ((void)0)
#endif
uint8_t *vga_lend(uint8_t *copy, uint32_t *size)
{
    VGAState *const s = vga_lender;
    const uint32_t from = vga_near != 0x40000u ? 0u : vga_can_lend();
    if (!from) return NULL;
    *size = 0x40000u - from;
    if (!rest_is_free()) dos_api_memcpy(copy, s->vga_ram + from, *size);
    vga_far = copy - from;
    vga_near = from;
    vga_lent_accesses = 0;
    vga_direct_update(s);
    core0_first(true);
    return s->vga_ram + from;
}
void vga_take_back(void)
{
    VGAState *const s = vga_lender;
    if (vga_near == 0x40000u) return;
    if (!rest_is_free()) dos_api_memcpy(s->vga_ram + vga_near, vga_far + vga_near, 0x40000u - vga_near);
    vga_near = 0x40000u;
    vga_direct_update(s);
    core0_first(false);
}
#endif

static bool vbe_enabled(VGAState *s)
{
    if (!video_profile_has_vbe()) return false;
    return s->vbe_regs[VBE_DISPI_INDEX_ENABLE] & VBE_DISPI_ENABLED;
}

/*
 * Sanity check vbe register writes.
 *
 * As we don't have a way to signal errors to the guest in the bochs
 * dispi interface we'll go adjust the registers to the closest valid
 * value.
 */
static void vbe_fixup_regs(VGAState *s)
{
    uint16_t *r = s->vbe_regs;
    uint32_t bits, linelength, /*maxy,*/ offset;

    if (!vbe_enabled(s)) {
        /* vbe is turned off -- nothing to do */
        return;
    }

    /* check depth */
    switch (r[VBE_DISPI_INDEX_BPP]) {
    case 4:
    case 8:
    case 16:
    case 24:
    case 32:
        bits = r[VBE_DISPI_INDEX_BPP];
        break;
    case 15:
        bits = 16;
        break;
    default:
        bits = r[VBE_DISPI_INDEX_BPP] = 8;
        break;
    }

    /* check width */
    r[VBE_DISPI_INDEX_XRES] &= ~7u;
    if (r[VBE_DISPI_INDEX_XRES] == 0) {
        r[VBE_DISPI_INDEX_XRES] = 8;
    }
//    if (r[VBE_DISPI_INDEX_XRES] > VBE_DISPI_MAX_XRES) {
//        r[VBE_DISPI_INDEX_XRES] = VBE_DISPI_MAX_XRES;
//    }
    r[VBE_DISPI_INDEX_VIRT_WIDTH] &= ~7u;
//    if (r[VBE_DISPI_INDEX_VIRT_WIDTH] > VBE_DISPI_MAX_XRES) {
//        r[VBE_DISPI_INDEX_VIRT_WIDTH] = VBE_DISPI_MAX_XRES;
//    }
    if (r[VBE_DISPI_INDEX_VIRT_WIDTH] < r[VBE_DISPI_INDEX_XRES]) {
        r[VBE_DISPI_INDEX_VIRT_WIDTH] = r[VBE_DISPI_INDEX_XRES];
    }

    /* check height */
    linelength = r[VBE_DISPI_INDEX_VIRT_WIDTH] * bits / 8;
//    maxy = s->vbe_size / linelength;
    if (r[VBE_DISPI_INDEX_YRES] == 0) {
        r[VBE_DISPI_INDEX_YRES] = 1;
    }
//    if (r[VBE_DISPI_INDEX_YRES] > VBE_DISPI_MAX_YRES) {
//        r[VBE_DISPI_INDEX_YRES] = VBE_DISPI_MAX_YRES;
//    }
//    if (r[VBE_DISPI_INDEX_YRES] > maxy) {
//        r[VBE_DISPI_INDEX_YRES] = maxy;
//    }

    /* check offset */
//    if (r[VBE_DISPI_INDEX_X_OFFSET] > VBE_DISPI_MAX_XRES) {
//        r[VBE_DISPI_INDEX_X_OFFSET] = VBE_DISPI_MAX_XRES;
//    }
//    if (r[VBE_DISPI_INDEX_Y_OFFSET] > VBE_DISPI_MAX_YRES) {
//        r[VBE_DISPI_INDEX_Y_OFFSET] = VBE_DISPI_MAX_YRES;
//    }
    offset = r[VBE_DISPI_INDEX_X_OFFSET] * bits / 8;
    offset += r[VBE_DISPI_INDEX_Y_OFFSET] * linelength;
//    if (offset + r[VBE_DISPI_INDEX_YRES] * linelength > s->vbe_size) {
//        r[VBE_DISPI_INDEX_Y_OFFSET] = 0;
//        offset = r[VBE_DISPI_INDEX_X_OFFSET] * bits / 8;
//        if (offset + r[VBE_DISPI_INDEX_YRES] * linelength > s->vbe_size) {
//            r[VBE_DISPI_INDEX_X_OFFSET] = 0;
//            offset = 0;
//        }
//    }

    /* update vga state */
//    r[VBE_DISPI_INDEX_VIRT_HEIGHT] = maxy;
    s->vbe_line_offset = linelength;
    s->vbe_start_addr  = offset / 4;
}

static void vbe_update_vgaregs(VGAState *s)
{
    int h, shift_control;

    if (!vbe_enabled(s)) {
        /* vbe is turned off -- nothing to do */
        return;
    }

    /* graphic mode + memory map 1 */
    s->gr[VGA_GFX_MISC] = (s->gr[VGA_GFX_MISC] & ~0x0c) | 0x04 |
        VGA_GR06_GRAPHICS_MODE;
    s->cr[VGA_CRTC_MODE] |= 3; /* no CGA modes */
    s->cr[VGA_CRTC_OFFSET] = s->vbe_line_offset >> 3;
    /* width */
    s->cr[VGA_CRTC_H_DISP] =
        (s->vbe_regs[VBE_DISPI_INDEX_XRES] >> 3) - 1;
    /* height (only meaningful if < 1024) */
    h = s->vbe_regs[VBE_DISPI_INDEX_YRES] - 1;
    s->cr[VGA_CRTC_V_DISP_END] = h;
    s->cr[VGA_CRTC_OVERFLOW] = (s->cr[VGA_CRTC_OVERFLOW] & ~0x42) |
        ((h >> 7) & 0x02) | ((h >> 3) & 0x40);
    /* line compare to 1023 */
    s->cr[VGA_CRTC_LINE_COMPARE] = 0xff;
    s->cr[VGA_CRTC_OVERFLOW] |= 0x10;
    s->cr[VGA_CRTC_MAX_SCAN] |= 0x40;

    if (s->vbe_regs[VBE_DISPI_INDEX_BPP] == 4) {
        shift_control = 0;
        s->sr/*_vbe*/[VGA_SEQ_CLOCK_MODE] &= ~8; /* no double line */
        /* VBE planar 4bpp uses the normal VGA latch/write-mode path.
         * Mode 13h is our BIOS baseline, so explicitly undo its chain-4
         * addressing before exposing the A0000 64 KiB planar aperture. */
        s->sr/*_vbe*/[VGA_SEQ_MEMORY_MODE] =
            (s->sr[VGA_SEQ_MEMORY_MODE] | VGA_SR04_EXT_MEM | VGA_SR04_SEQ_MODE) &
            ~VGA_SR04_CHN_4M;
        s->sr/*_vbe*/[VGA_SEQ_PLANE_WRITE] = VGA_SR02_ALL_PLANES;
        s->gr[VGA_GFX_MODE] &= ~0x10; /* disable odd/even addressing */
    } else {
        shift_control = 2;
        /* set chain 4 mode */
        s->sr/*_vbe*/[VGA_SEQ_MEMORY_MODE] |= VGA_SR04_CHN_4M;
        /* activate all planes */
        s->sr/*_vbe*/[VGA_SEQ_PLANE_WRITE] |= VGA_SR02_ALL_PLANES;
    }
    s->gr[VGA_GFX_MODE] = (s->gr[VGA_GFX_MODE] & ~0x60) |
        (shift_control << 5);
    s->cr[VGA_CRTC_MAX_SCAN] &= ~0x9f; /* no double scan */
}

#ifndef RP2350_BUILD
/* the text refresh is just for debugging and initial boot message, so
   it is very incomplete */
static void vga_text_refresh(VGAState *s,
                             SimpleFBDrawFunc *redraw_func, void *opaque,
                             int full_update)
{
    FBDevice *fb_dev = s->fb_dev;
    int width, height, cwidth, cheight, cy, cx, x1, y1, width1, height1;
    int cx_min, cx_max, dup9;
    uint32_t ch_attr, line_offset, start_addr, ch_addr, ch_addr1, ch, cattr;
    uint8_t *vga_ram, *dst;
    const uint8_t *font_ptr;
    uint32_t fgcol, bgcol, cursor_offset, cursor_start, cursor_end;
    uint32_t now = get_uticks();
    if (after_eq(now, s->cursor_blink_time)) {
        s->cursor_blink_time = now + 133333;
        s->cursor_visible_phase = !s->cursor_visible_phase;
    }

    full_update = full_update || update_palette16(s, s->last_palette);

    vga_ram = s->vga_ram;

    const uint8_t *font_base[2];
    uint32_t v = s->sr[0x3];
    font_base[0] = vga_ram + (((v >> 4) & 1) | ((v << 1) & 6)) * 8192 * 4 + 2;
    font_base[1] = vga_ram + (((v >> 5) & 1) | ((v >> 1) & 6)) * 8192 * 4 + 2;
    
    line_offset = s->cr[0x13];
    line_offset <<= 3;

    start_addr = s->cr[0x0d] | (s->cr[0x0c] << 8);
    
    cheight = (s->cr[9] & 0x1f) + 1;
    cwidth = 8;
    if (!s->force_8dm && !(s->sr[1] & 0x01))
        cwidth++;

    width = (s->cr[0x01] + 1);
    height = s->cr[0x12] |
        ((s->cr[0x07] & 0x02) << 7) |
        ((s->cr[0x07] & 0x40) << 3);
    height = (height + 1) / cheight;
    
    width1 = width * cwidth;
    height1 = height * cheight;
#if defined(SCALE_3_2) || defined(SWAPXY)
#ifdef SCALE_3_2
    if (fb_dev->width * 3 / 2 < width1 || fb_dev->height * 3 / 2 < height1 ||
        width > MAX_TEXT_WIDTH || height > MAX_TEXT_HEIGHT || cheight > 16)
        return; /* not enough space */
    x1 = (fb_dev->width * 3 / 2 - width1) / 3;
    y1 = (fb_dev->height * 3 / 2 - height1) / 3;
    full_update = 1;
#else
    if (fb_dev->width < width1 || fb_dev->height < height1 ||
        width > MAX_TEXT_WIDTH || height > MAX_TEXT_HEIGHT || cheight > 16)
        return; /* not enough space */
    x1 = (fb_dev->width - width1) / 2;
    y1 = (fb_dev->height - height1) / 2;
    full_update = 1;
#endif
#else
    if (fb_dev->width < width1 || fb_dev->height < height1 ||
        width > MAX_TEXT_WIDTH || height > MAX_TEXT_HEIGHT)
        return; /* not enough space */
    x1 = (fb_dev->width - width1) / 2;
    y1 = (fb_dev->height - height1) / 2;
    int stride = fb_dev->stride;
#endif
    if (s->last_line_offset != line_offset ||
        s->last_start_addr != start_addr ||
        s->last_width != width ||
        s->last_height != height) {
        s->last_line_offset = line_offset;
        s->last_start_addr = start_addr;
        s->last_width = width;
        s->last_height = height;
        full_update = 1;
    }
       
    /* update cursor position */
    cursor_offset = ((s->cr[0x0e] << 8) | s->cr[0x0f]) - start_addr;
    cursor_start = s->cr[0xa];
    cursor_end = s->cr[0xb];
    if (cursor_offset != s->last_cursor_offset ||
        cursor_start != s->last_cursor_start ||
        cursor_end != s->last_cursor_end) {
#ifndef FULL_UPDATE
        /* force refresh of characters with the cursor */
        if (s->last_cursor_offset < MAX_TEXT_WIDTH * MAX_TEXT_HEIGHT)
            s->last_ch_attr[s->last_cursor_offset] = -1;
        if (cursor_offset < MAX_TEXT_WIDTH * MAX_TEXT_HEIGHT)
            s->last_ch_attr[cursor_offset] = -1;
#endif
        s->last_cursor_offset = cursor_offset;
        s->last_cursor_start = cursor_start;
        s->last_cursor_end = cursor_end;
    }

    ch_addr1 = (start_addr * 4);
    cursor_offset = (start_addr + cursor_offset) * 4;
    
#if 0
    printf("text refresh %dx%d font=%dx%d start_addr=0x%x line_offset=0x%x\n",
           width, height, cwidth, cheight, start_addr, line_offset);
#endif
#if defined(SCALE_3_2) || defined(SWAPXY)
    int cb = 6;
    int nb = (width + cb - 1) / cb;
    int cxbegin = 0;
    int cxend = cb > width ? width : cb;
    int stride = (cxend - cxbegin) * cwidth * (BPP / 8);
    for (int b = 0; b < nb; b++)
    {
    int yt = 0;
    int yy = 0;
    ch_addr1 = (start_addr * 4) + cxbegin * 4;
#endif
    for(cy = 0; cy < height; cy++) {
        ch_addr = ch_addr1;
#if defined(SCALE_3_2) || defined(SWAPXY)
        dst = s->tmpbuf + yt * stride;
#else
        dst = fb_dev->fb_data + (y1 + cy * cheight) * stride + x1 * (BPP / 8);
#endif
        cx_min = width;
        cx_max = -1;
#if defined(SCALE_3_2) || defined(SWAPXY)
        for(cx = 0; cx < cxend - cxbegin; cx++) {
#else
        for(cx = 0; cx < width; cx++) {
#endif
            ch_attr = *(uint16_t *)(vga_ram + (ch_addr & 0x1fffe));
#ifdef FULL_UPDATE
            if (1) {
#else
            if (full_update || ch_attr != s->last_ch_attr[cy * width + cx] || cursor_offset == ch_addr) {
                s->last_ch_attr[cy * width + cx] = ch_attr;
#endif
                cx_min = cx_min > cx ? cx : cx_min;
                cx_max = cx_max < cx ? cx : cx_max;
                ch = ch_attr & 0xff;
                cattr = ch_attr >> 8;

                font_ptr = font_base[(cattr >> 3) & 1] + 32 * 4 * ch;
                bgcol = s->last_palette[cattr >> 4];
                fgcol = s->last_palette[cattr & 0x0f];
                if (cwidth == 8) {
                    vga_draw_glyph8(dst, stride, font_ptr, cheight,
                                    fgcol, bgcol);
                } else {
                    dup9 = 0;
                    if (ch >= 0xb0 && ch <= 0xdf && (s->ar[0x10] & 0x04))
                        dup9 = 1;
                    vga_draw_glyph9(dst, stride, font_ptr, cheight,
                                    fgcol, bgcol, dup9);
                }
                /* cursor display */
                if (cursor_offset == ch_addr && !(cursor_start & 0x20) && s->cursor_visible_phase) {
                    int line_start, line_last, h;
                    uint8_t *dst1;
                    line_start = cursor_start & 0x1f;
                    line_last = cursor_end & 0x1f;

                    /* Handle invalid cursor shape - use underline as fallback */
                    if (line_last < line_start || line_start >= cheight) {
                        line_start = cheight > 2 ? cheight - 2 : 0;
                        line_last = cheight - 1;
                    }
                    if (line_last > cheight - 1)
                        line_last = cheight - 1;

                    h = line_last - line_start + 1;
                    dst1 = dst + stride * line_start;
                    if (cwidth == 8) {
                        vga_draw_glyph8(dst1, stride,
                                        cursor_glyph,
                                        h, fgcol, bgcol);
                    } else {
                        vga_draw_glyph9(dst1, stride,
                                        cursor_glyph,
                                        h, fgcol, bgcol, 1);
                    }
                }
            }
            ch_addr += 4;
            dst += (BPP / 8) * cwidth;
        }
#if defined(SCALE_3_2) || defined(SWAPXY)
        int k;
        for (k = 0; k < yt + cheight - 1; k += 3) {
#ifdef SCALE_3_2
#ifdef SWAPXY
                int ii0 = (BPP / 8) * ((y1 + yy) + (x1 + cxbegin * cwidth * 2 / 3) * fb_dev->height);
#else
                int ii0 = (BPP / 8) * ((y1 + yy) * fb_dev->width + x1 + cxbegin * cwidth * 2 / 3);
#endif
                scale_3_2(fb_dev->fb_data + ii0, fb_dev->stride,
                          s->tmpbuf + k * stride, stride / (BPP / 8));
                yy += 2;
#else
#ifdef SWAPXY
                int ii0 = (BPP / 8) * ((y1 + yy) + (x1 + cxbegin * cwidth) * fb_dev->height);
#else
                int ii0 = (BPP / 8) * ((y1 + yy) * fb_dev->width + x1 + cxbegin * cwidth);
#endif
                scale_3_3(fb_dev->fb_data + ii0, fb_dev->stride,
                          s->tmpbuf + k * stride, stride / (BPP / 8));
                yy += 3;
#endif
        }
        yt = k - (yt + cheight - 1);
        if (yt != 0) {
                yt = 3 - yt;
                memcpy(s->tmpbuf, s->tmpbuf + (k - 3) * stride, yt * stride);
        }
#endif
//        if (cx_max >= cx_min) {
//            redraw_func(opaque,
//                        x1 + cx_min * cwidth, y1 + cy * cheight,
//                        (cx_max - cx_min + 1) * cwidth, cheight);
//        }
        ch_addr1 += line_offset;
    }
#if defined(SCALE_3_2) || defined(SWAPXY)
    cxbegin += cb;
    cxend += cb;
    if (cxend > width) cxend = width;
    stride = (cxend - cxbegin) * cwidth * (BPP / 8);
    }
#endif
    redraw_func(opaque, 0, 0, fb_dev->width, fb_dev->height);
}
#endif

static void vga_graphic_refresh(VGAState *s,
                                SimpleFBDrawFunc *redraw_func, void *opaque,
                                int full_update)
{
    FBDevice *fb_dev = s->fb_dev;
    int w = (s->cr[0x01] + 1) * 8;
    int h = s->cr[0x12] |
        ((s->cr[0x07] & 0x02) << 7) |
        ((s->cr[0x07] & 0x40) << 3);
    h++;

    int shift_control = (s->gr[0x05] >> 5) & 3;
    int double_scan = (s->cr[0x09] >> 7);
    int multi_scan, multi_run;
    if (shift_control != 1) {
        multi_scan = (((s->cr[0x09] & 0x1f) + 1) << double_scan) - 1;
    } else {
        /* in CGA modes, multi_scan is ignored */
        /* XXX: is it correct ? */
        multi_scan = double_scan;
    }
    multi_run = multi_scan;

    uint32_t start_addr = s->cr[0x0d] | (s->cr[0x0c] << 8);
    uint32_t line_offset = s->cr[0x13];
    line_offset <<= 3;
//    uint32_t line_compare = s->cr[0x18] |
//        ((s->cr[0x07] & 0x10) << 4) |
//        ((s->cr[0x09] & 0x40) << 3);
    if (vbe_enabled(s)) {
        line_offset = s->vbe_line_offset;
        start_addr = s->vbe_start_addr;
//        line_compare = 65535;
    }
    uint32_t addr1 = 4 * start_addr;
    uint8_t *vram = s->vga_ram;
    uint32_t palette[256];
    int xdiv = 1;
    int bpp = 4;
    if (shift_control == 0 || shift_control == 1) {
        update_palette16(s, palette);
        if (s->sr[0x01] & 8) {
            xdiv = 2;
            if (shift_control == 1) // XXX
                w *= 2;
        }
    } else {
        if (!vbe_enabled(s)) {
            update_palette256(s, palette);
            xdiv = 2;
            bpp = 8;
        } else {
            bpp = s->vbe_regs[VBE_DISPI_INDEX_BPP];
            if (bpp == 8)
                update_palette256(s, palette);
        }
    }

    int y1 = 0;
    int i0 = 0;
#if defined(SCALE_3_2) || defined(SWAPXY)
#ifdef SCALE_3_2
    int hx = fb_dev->height * 3 / 2;
    int wx = fb_dev->width * 3 / 2;
    if (h < hx)
#ifdef SWAPXY
        i0 += (hx - h) / 3 * (BPP / 8);
#else
        i0 += (hx - h) / 3 * fb_dev->stride;
#endif
    else
        h = hx;
    if (w < wx)
#ifdef SWAPXY
        i0 += (wx - w) / 3 * fb_dev->stride;
#else
        i0 += (wx - w) / 3 * (BPP / 8);
#endif
    else
        w = wx;
#else
    int hx = fb_dev->height;
    int wx = fb_dev->width;
    if (h < hx)
        i0 += (hx - h) / 2 * (BPP / 8);
    else
        h = hx;
    if (w < wx)
        i0 += (wx - w) / 2 * fb_dev->stride;
    else
        w = wx;
#endif
    int yyt = 0;
    int yy = 0;
#else
    int hx = fb_dev->height;
    int wx = fb_dev->width;
    if (h < hx)
        i0 += (hx - h) / 2 * fb_dev->stride;
    else
        h = hx;
    if (w < wx)
        i0 += (wx - w) / 2 * (BPP / 8);
    else
        w = wx;
#endif
    for (int y = 0; y < h; y++) {
        uint32_t addr = addr1;
        if (!(s->cr[0x17] & 1)) {
            int shift;
            /* CGA compatibility handling */
            shift = 14 + ((s->cr[0x17] >> 6) & 1);
            addr = (addr & ~(1 << shift)) | ((y1 & 1) << shift);
        }
        if (!(s->cr[0x17] & 2)) {
            addr = (addr & ~0x8000) | ((y1 & 2) << 14);
        }
        for (int x = 0; x < w; x++) {
            int x1 = x / xdiv;
            uint32_t color;
            if (shift_control == 0) {
#if 0
                static int ega_debug = 0;
                if (ega_debug < 3 && x == 0 && y == 0) {
                    printf("[EGA] w=%d h=%d xdiv=%d line_offset=%d addr1=0x%x\n",
                           w, h, xdiv, line_offset, addr1);
                    printf("[EGA] cr17=%02x cr09=%02x multi_scan=%d double_scan=%d\n",
                           s->cr[0x17], s->cr[0x09], multi_scan, double_scan);
                    printf("[EGA] vram[0..7]=%02x %02x %02x %02x %02x %02x %02x %02x\n",
                           vram[0], vram[1], vram[2], vram[3], vram[4], vram[5], vram[6], vram[7]);
                    ega_debug++;
                }
#endif
                int k = ((vram[addr + 4 * (x1 >> 3)] >> (7 - (x1 & 7))) & 1) << 0;
                k |= ((vram[addr + 4 * (x1 >> 3) + 1] >> (7 - (x1 & 7))) & 1) << 1;
                k |= ((vram[addr + 4 * (x1 >> 3) + 2] >> (7 - (x1 & 7))) & 1) << 2;
                k |= ((vram[addr + 4 * (x1 >> 3) + 3] >> (7 - (x1 & 7))) & 1) << 3;
                color = palette[k];
            } else if (shift_control == 1) {
                int k;
                /* Check if this is CGA 640x200 2-color mode (1bpp) vs 320x200 4-color (2bpp)
                 * Use original CRTC width to distinguish: 640 = 1bpp, 320 = 2bpp */
                int crtc_width = (s->cr[0x01] + 1) * 8;
#if 0
                static int cga_debug = 0;
                if (cga_debug < 5 && x == 0 && y == 0) {
                    printf("[CGA] shift_control=%d crtc_width=%d w=%d xdiv=%d cr17=%02x sr01=%02x\n",
                           shift_control, crtc_width, w, xdiv, s->cr[0x17], s->sr[0x01]);
                    cga_debug++;
                }
#endif
                if (crtc_width >= 640) {
                    /* CGA mode 6: 640x200, 1 bit per pixel, 8 pixels per byte
                     * All pixels in plane 0 only, so don't add plane offset */
                    k = ((vram[addr + 4 * (x1 >> 3)] >> (7 - (x1 & 7))) & 1);
                } else {
                    /* CGA mode 4/5: 320x200, 2 bits per pixel, 4 pixels per byte
                     * Pixels split across planes 0 and 1 */
                    k = ((vram[addr + 4 * (x1 >> 3) + ((x1 & 4) >> 2)] >>
                          (6 - 2 * (x1 & 3))) & 3);
                }
                color = palette[k];
            } else
#if BPP == 32
            {
                switch (bpp) {
                case 8: {
                    int k = vram[addr + x1];
                    color = palette[k];
                    break;
                }
                case 15: {
                    int k = vram[addr + 2 * x1] | (vram[addr + 2 * x1 + 1] << 8);
                    int b = (k & ((1 << 5) - 1)) << 3;
                    int g = ((k >> 5) & ((1 << 5) - 1)) << 3;
                    int r = ((k >> 10) & ((1 << 5) - 1)) << 3;
                    color = b | (g << 8) | (r << 16);
                    break;
                }
                case 16: {
                    int k = vram[addr + 2 * x1] | (vram[addr + 2 * x1 + 1] << 8);
                    int b = (k & ((1 << 5) - 1)) << 3;
                    int g = ((k >> 5) & ((1 << 6) - 1)) << 2;
                    int r = ((k >> 11) & ((1 << 5) - 1)) << 3;
                    color = b | (g << 8) | (r << 16);
                    break;
                }
                case 24: {
                    color = vram[addr + 3 * x1] |
                        (vram[addr + 3 * x1 + 1] << 8) |
                        (vram[addr + 3 * x1 + 2] << 16);
                    break;
                }
                case 32: {
                    color = vram[addr + 4 * x1] |
                        (vram[addr + 4 * x1 + 1] << 8) |
                        (vram[addr + 4 * x1 + 2] << 16) |
                        (vram[addr + 4 * x1 + 3] << 24);
                    break;
                }
                default:
                    fprintf(stderr, "vga bpp is %d\n", bpp);
                    abort();
                }
            }
            int i = (BPP / 8) * (y * fb_dev->width + x) + i0;
            fb_dev->fb_data[i + 0] = color;
            fb_dev->fb_data[i + 1] = color >> 8;
            fb_dev->fb_data[i + 2] = color >> 16;
            fb_dev->fb_data[i + 3] = color >> 24;
#elif BPP == 16
            {
                switch (bpp) {
                case 8: {
                    color = palette[vram[addr + x1]];
                    break;
                }
                case 15: {
                    int k = vram[addr + 2 * x1] | (vram[addr + 2 * x1 + 1] << 8);
                    color = (k & 0x1f) | ((k & ~0x1f) << 1);
                    break;
                }
                case 16: {
                    color = vram[addr + 2 * x1] | (vram[addr + 2 * x1 + 1] << 8);
                    break;
                }
                case 24: {
                    color = ((vram[addr + 3 * x1] >> 3)) |
                        ((vram[addr + 3 * x1 + 1] >> 2) << 5) |
                        ((vram[addr + 3 * x1 + 2] >> 3) << 11);
                    break;
                }
                case 32: {
                    color = ((vram[addr + 4 * x1] >> 3)) |
                        ((vram[addr + 4 * x1 + 1] >> 2) << 5) |
                        ((vram[addr + 4 * x1 + 2] >> 3) << 11);
                    break;
                }
                default:
                    fprintf(stderr, "vga bpp is %d\n", bpp);
                    abort();
                }
            }
#if defined(SCALE_3_2) || defined(SWAPXY)
            int i = (BPP / 8) * (yyt * w + x);
            s->tmpbuf[i + 0] = color;
            s->tmpbuf[i + 1] = color >> 8;
#else
            int i = (BPP / 8) * (y * fb_dev->width + x) + i0;
            fb_dev->fb_data[i + 0] = color;
            fb_dev->fb_data[i + 1] = color >> 8;
#endif
#else
#error "bad bpp"
#endif
        }
        if (!multi_run) {
            int mask = (s->cr[0x17] & 3) ^ 3;
            if ((y1 & mask) == mask)
                addr1 += line_offset;
            y1++;
            multi_run = multi_scan;
        } else {
            multi_run--;
        }
#if defined(SCALE_3_2) || defined(SWAPXY)
        yyt++;
        if (yyt == 3) {
#ifdef SWAPXY
            int ii0 = (BPP / 8) * yy + i0;
#else
            int ii0 = (BPP / 8) * (yy * fb_dev->width) + i0;
#endif
#ifdef SCALE_3_2
            scale_3_2(fb_dev->fb_data + ii0, fb_dev->stride, s->tmpbuf, w);
            yyt = 0;
            yy += 2;
#else
            scale_3_3(fb_dev->fb_data + ii0, fb_dev->stride, s->tmpbuf, w);
            yyt = 0;
            yy += 3;
#endif
        }
#endif
    }
    redraw_func(opaque, 0, 0, fb_dev->width, fb_dev->height);
}

static void simplefb_clear(FBDevice *fb_dev,
               SimpleFBDrawFunc *redraw_func, void *opaque)
{
    memset(fb_dev->fb_data, 0, fb_dev->width * fb_dev->height * (BPP / 8));
}

/* Update VGA retrace status based on timing.
 * This must be called frequently to ensure games polling 0x3DA see the
 * retrace bits toggle. Called from both vga_step() and vga_ioport_read(). */
static int __not_in_flash_func(vga_update_retrace)(VGAState *s)
{
    uint32_t now = get_uticks();
    int ret = 0;
    if (after_eq(now, s->retrace_time)) {
        if (s->retrace_phase == 0) {
            s->st01 |= ST01_DISP_ENABLE;
            s->retrace_phase = 1;
            s->retrace_time = now + 833;
        } else if (s->retrace_phase == 1) {
            s->st01 |= ST01_V_RETRACE;
            s->retrace_phase = 2;
            s->retrace_time = now + 833;
            ret = 1;
        } else {
            s->st01 &= ~(ST01_V_RETRACE | ST01_DISP_ENABLE);
            s->retrace_phase = 0;
#if defined(BUILD_ESP32) || defined(RP2350_BUILD)
            // Faster retrace timing for embedded platforms
            s->retrace_time = now + 15000/3;
#else
            s->retrace_time = now + 15000;
#endif
        }
    }
    return ret;
}

#ifdef MURM_EXT_SLAVE
extern volatile uint8_t svga_live_status;
#endif

static inline uint8_t vga_read_status1(const VGAState *s)
{
#ifdef MURM_EXT_SLAVE
    (void)s;
    return svga_live_status;
#else
    return s->st01;
#endif
}

int __scratch_x("vga_step") vga_step(VGAState *s)
{
#ifdef RP2350_BUILD
    /* On RP2350, the DMA ISR in vga_hw.c updates st01 on every scanline
     * with real display timing. Don't fight it with the timer-based
     * retrace emulation — just detect the vblank rising edge from st01
     * to trigger vga_refresh() for mode change processing. */
    static int was_vblank = 0;
    int is_vblank = (vga_read_status1(s) & ST01_V_RETRACE) != 0;
    int ret = (is_vblank && !was_vblank) ? 1 : 0;
    was_vblank = is_vblank;
    return ret;
#else
    return vga_update_retrace(s);
#endif
}

void __not_in_flash_func(vga_refresh)(VGAState *s,
                 SimpleFBDrawFunc *redraw_func, void *opaque, int full_update)
{
    FBDevice *fb_dev = s->fb_dev;
    int graphic_mode;
    if (!(s->ar_index & 0x20)) {
        /* blank */
        graphic_mode = 0;
    } else if (s->gr[0x06] & 1) {
        /* graphic mode */
        graphic_mode = 2;
    } else {
        /* text mode */
        graphic_mode = 1;
    }
#if 0
    static int last_mode = -1;
    if (graphic_mode != last_mode) {
        printf("VGA mode change: %d -> %d (ar_index=0x%02x gr6=0x%02x)\n",
               last_mode, graphic_mode, s->ar_index, s->gr[0x06]);
        last_mode = graphic_mode;
    }
#endif

    if (graphic_mode != s->graphic_mode) {
        s->graphic_mode = graphic_mode;
        full_update = 1;
        s->cursor_blink_time = get_uticks();
#ifndef RP2350_BUILD
        simplefb_clear(fb_dev, redraw_func, opaque);
#endif
    }

#ifdef RP2350_BUILD
    // On RP2350, skip software framebuffer rendering - use hardware VGA
    // Just call the redraw callback to notify mode changes
    if (redraw_func) {
        redraw_func(opaque, 0, 0, fb_dev->width, fb_dev->height);
    }
#else
    if (s->graphic_mode == 2) {
        vga_graphic_refresh(s, redraw_func, opaque, full_update);
    } else if (s->graphic_mode == 1) {
        vga_text_refresh(s, redraw_func, opaque, full_update);
    }
#endif
}

/* force some bits to zero */
static const uint8_t sr_mask[8] __not_in_flash("sr_mask") = {
    (uint8_t)~0xfc,
    (uint8_t)~0xc2,
    (uint8_t)~0xf0,
    (uint8_t)~0xc0,
    (uint8_t)~0xf1,
    (uint8_t)~0xff,
    (uint8_t)~0xff,
    (uint8_t)~0x00,
};

static const uint8_t gr_mask[16] __not_in_flash("gr_mask") = {
    (uint8_t)~0xf0, /* 0x00 */
    (uint8_t)~0xf0, /* 0x01 */
    (uint8_t)~0xf0, /* 0x02 */
    (uint8_t)~0xe0, /* 0x03 */
    (uint8_t)~0xfc, /* 0x04 */
    (uint8_t)~0x84, /* 0x05 */
    (uint8_t)~0xf0, /* 0x06 */
    (uint8_t)~0xf0, /* 0x07 */
    (uint8_t)~0x00, /* 0x08 */
    (uint8_t)~0xff, /* 0x09 */
    (uint8_t)~0xff, /* 0x0a */
    (uint8_t)~0xff, /* 0x0b */
    (uint8_t)~0xff, /* 0x0c */
    (uint8_t)~0xff, /* 0x0d */
    (uint8_t)~0xff, /* 0x0e */
    (uint8_t)~0xff, /* 0x0f */
};

/*
 * Hercules Graphics Card (and MDA): a 6845, the mode register 3B8h, the
 * status 3BAh and the configuration switch 3BFh. The memory is the odd/even
 * text mapping of the VGA core, so byte A of the 64 KiB at B0000 is byte
 * A & 1 of cell A / 2. The upper 32 KiB at B8000 answer only when 3BFh
 * allows them: a CGA in the same machine has its memory there. The attribute
 * controller, sequencer and graphics controller registers are set up once
 * for this mapping and are out of the reach of the guest.
 */
#define HERC_MODE_GRAPHICS  0x02
#define HERC_MODE_VIDEO     0x08
#define HERC_MODE_BLINK     0x20
#define HERC_CONFIG_GRAPHICS 0x01
#define HERC_CONFIG_PAGE1    0x02

/* The 6845 has 18 registers; the rest of cr[] keeps its setting. */
static const uint8_t crtc_6845_mask[16] = {
    0xff, 0xff, 0xff, 0xff, 0x7f, 0x1f, 0x7f, 0x7f,
    0x03, 0x1f, 0x7f, 0x1f, 0x3f, 0xff, 0x3f, 0xff,
};

static uint32_t HERCULES_CODE(vga_hercules_read)(VGAState *s, uint32_t addr)
{
    if (addr >= 0x3c0)
        return 0xff;
    if (addr <= 0x3b7) {
        if (!(addr & 1))
            return s->cr_index;
        /* Start address and cursor; the others are write-only. */
        return s->cr_index >= 0x0c && s->cr_index <= 0x0f ? s->cr[s->cr_index] : 0;
    }
    if (addr != 0x3ba)
        return 0xff;
#ifdef RP2350_BUILD
    /* The card is told from an MDA by a change of bit 7 within 32768 reads.
     * On an ISA bus they last for several frames. */
    busy_wait_us_32(1);
#endif
    /* Bit 0: horizontal sync, bit 3: dots, bit 7: no vertical sync. */
    const uint8_t st01 = vga_read_status1(s);
    uint32_t val = 0x72;
    if (st01 & ST01_DISP_ENABLE) val |= 0x01;
    if (!(st01 & ST01_V_RETRACE)) val |= 0x80;
    if ((val & 0x81) == 0x80) val |= 0x08;
    return val;
}

static void HERCULES_CODE(vga_hercules_write)(VGAState *s, uint32_t addr, uint32_t val)
{
    if (addr <= 0x3b7) {
        if (!(addr & 1))
            s->cr_index = val & 0x1f;
        else if (s->cr_index < sizeof(crtc_6845_mask))
            s->cr[s->cr_index] = val & crtc_6845_mask[s->cr_index];
    } else if (addr == 0x3b8) {
        /* 3BFh guards setting these two bits, not clearing them. */
        unsigned allowed = s->cga_mode_control & (HERC_MODE_GRAPHICS | HERC_MODE_PAGE1);
        if (s->hercules_config & HERC_CONFIG_GRAPHICS) allowed |= HERC_MODE_GRAPHICS;
        if (s->hercules_config & HERC_CONFIG_PAGE1) allowed |= HERC_MODE_PAGE1;
        s->cga_mode_control = val & (allowed | (uint8_t)~(HERC_MODE_GRAPHICS | HERC_MODE_PAGE1));
        s->ar[0x10] = (s->ar[0x10] & ~8u) | (val & HERC_MODE_BLINK ? 8u : 0u);
    } else if (addr == 0x3bf) {
        s->hercules_config = val & (HERC_CONFIG_GRAPHICS | HERC_CONFIG_PAGE1);
        /* Memory map: B0000-B7FFF, or from A0000 on (less A0000-AFFFF). */
        s->gr[VGA_GFX_MISC] = val & HERC_CONFIG_PAGE1 ? 0x02 : 0x0a;
    }
}

/*
 * Tandy Graphics Adapter (Tandy 1000): the ports of a CGA, the video array
 * behind 3DAh (index) and 3DEh (data), and the page register 3DFh. The 128 KiB
 * of video memory are its own, not the top of the conventional memory, and
 * linear: page P is at P * 16 KiB. The guest sees one page at B8000, twice, or
 * two of them.
 */
static uint32_t TGA_CODE(vga_tga_read)(VGAState *s, uint32_t addr)
{
    if (addr >= 0x3d0 && addr <= 0x3d7) {
        if (!(addr & 1))
            return s->cr_index;
        /* Start address and cursor; the others are write-only. */
        return s->cr_index >= 0x0c && s->cr_index <= 0x0f ? s->cr[s->cr_index] : 0;
    }
    return addr == 0x3da ? vga_read_status1(s) : 0xff;
}

static void TGA_CODE(vga_tga_write)(VGAState *s, uint32_t addr, uint32_t val)
{
    if (addr >= 0x3d0 && addr <= 0x3d7) {
        if (!(addr & 1))
            s->cr_index = val & 0x1f;
        else if (s->cr_index < sizeof(crtc_6845_mask))
            s->cr[s->cr_index] = val & crtc_6845_mask[s->cr_index];
    } else if (addr == 0x3d8) {
        s->cga_mode_control = val;
        s->ar[0x10] = val & TGA_MODE_BLINK ? 8u : 0u;
    } else if (addr == 0x3d9) {
        s->cga_color_select = val;
    } else if (addr == 0x3da) {
        s->ar_index = val & 0x1f;
    } else if (addr == 0x3df) {
        s->tga_pages = val;
    } else if (addr == 0x3de) {
        if (s->ar_index & 0x10)
            s->ar[s->ar_index & 0x0f] = val & 0x0f;
        else if (s->ar_index == 0x01)
            s->ar[0x12] = val & 0x0f;
        else if (s->ar_index == 0x02)
            s->ar[0x11] = val & 0x0f;
        else if (s->ar_index == 0x03)
            s->tga_mode = val;
    }
}

/* ADDR counts from B8000, less than 32 KiB. */
static inline uint32_t vga_tga_cpu_offset(const VGAState *s, uint32_t addr)
{
    const uint32_t page = vga_tga_page(s, s->tga_pages >> 3);
    return page + (page & 0x4000u ? addr & 0x3fffu : addr);
}

static uint8_t TGA_CODE(vga_tga_mem_read)(const VGAState *s, uint32_t addr)
{
    return s->vga_ram[vga_tga_cpu_offset(s, addr)];
}

static void TGA_CODE(vga_tga_mem_write)(VGAState *s, uint32_t addr, uint8_t val)
{
    if (!(addr & 1)) frank_overlay_erase((addr & 0x3fffu) >> 1);
    s->vga_ram[vga_tga_cpu_offset(s, addr)] = val;
}

uint32_t __not_in_flash_func(vga_ioport_read)(VGAState *s, uint32_t addr)
{
    int val, index;

    if (video_profile_has_6845())
        return video_profile_is_tga() ? vga_tga_read(s, addr) : vga_hercules_read(s, addr);

    /* Always handle status registers 0x3BA and 0x3DA regardless of color mode.
     * Some games (like Goblins) poll 0x3BA for vertical retrace even in color mode.
     * Update retrace status on each read so tight polling loops see changes. */
    if (addr == 0x3ba || addr == 0x3da) {
#if XRIP_CLICK_PROFILE
        if (click_profile_recording)
            click_profile_vga_status();
#endif
        if (video_profile_is_mcga()) {
        // W/A for [M]CGA "snow suppress" way (TODO: may be required to make it smarter)
        s->st01 ^= ST01_DISP_ENABLE;
        }
        /* st01 is updated by the VGA ISR on every scanline — just return it.
         * Wolf3D polling this port sees exact hardware vblank timing. */
        val = vga_read_status1(s);
        s->ar_flip_flop = 0;
        goto done;
    }

    /* check port range access depending on color/monochrome mode */
    if ((addr >= 0x3b0 && addr <= 0x3bf && (s->msr & MSR_COLOR_EMULATION)) ||
        (addr >= 0x3d0 && addr <= 0x3df && !(s->msr & MSR_COLOR_EMULATION))) {
        val = 0xff;
    } else {
        switch(addr) {
        case 0x3c0:
            /* The address register reads back in either state of the
             * flip-flop. The Incredible Machine reads it right after INT 10h
             * AX=1013h, which leaves the flip-flop at "data", and writes it
             * back later: a zero here turned its picture off for good. */
            val = s->ar_index;
            break;
        case 0x3c1:
            index = s->ar_index & 0x1f;
            if (index < 21)
                val = s->ar[index];
            else
                val = 0;
            break;
        case 0x3c2:
            val = s->st00;
            break;
        case 0x3c4:
            val = s->sr_index;
            break;
        case 0x3c5:
            val = s->sr[s->sr_index];
#ifdef DEBUG_VGA_REG
            printf("vga: read SR%x = 0x%02x\n", s->sr_index, val);
#endif
            break;
        case 0x3c7:
            val = s->dac_state;
            break;
        case 0x3c6:
            val = s->pel_mask;
            break;
        case 0x3c8:
            val = s->dac_write_index;
            break;
        case 0x3c9:
            val = s->palette[s->dac_read_index * 3 + s->dac_sub_index];
            if (++s->dac_sub_index == 3) {
                s->dac_sub_index = 0;
                s->dac_read_index++;
            }
            break;
        case 0x3ca:
            val = s->fcr;
            break;
        case 0x3cc:
            val = s->msr;
            break;
        case 0x3ce:
            val = s->gr_index;
            break;
        case 0x3cf:
            val = s->gr[s->gr_index];
#ifdef DEBUG_VGA_REG
            printf("vga: read GR%x = 0x%02x\n", s->gr_index, val);
#endif
            break;
        case 0x3b4:
        case 0x3d4:
            val = s->cr_index;
            break;
        case 0x3b5:
        case 0x3d5:
            val = s->cr[s->cr_index];
#ifdef DEBUG_VGA_REG
            printf("vga: read CR%x = 0x%02x\n", s->cr_index, val);
#endif
            break;
        /* Note: 0x3ba and 0x3da are handled before the switch statement
         * to ensure they work regardless of color/monochrome mode */
        default:
            val = 0x00;
            break;
        }
    }
done:
#if defined(DEBUG_VGA)
    printf("VGA: read addr=0x%04x data=0x%02x\n", addr, val);
#endif
    return val;
}

void __not_in_flash_func(vga_ioport_write)(VGAState *s, uint32_t addr, uint32_t val)
{
    int index;

    /* check port range access depending on color/monochrome mode */
    if ((addr >= 0x3b0 && addr <= 0x3bf && (s->msr & MSR_COLOR_EMULATION)) ||
        (addr >= 0x3d0 && addr <= 0x3df && !(s->msr & MSR_COLOR_EMULATION)))
        return;

    if (video_profile_has_6845()) {
        if (video_profile_is_tga())
            vga_tga_write(s, addr, val);
        else
            vga_hercules_write(s, addr, val);
        return;
    }

#ifdef DEBUG_VGA
    printf("VGA: write addr=0x%04x data=0x%02x\n", addr, val);
#endif

    switch(addr) {
    case 0x3c0:
        if (s->ar_flip_flop == 0) {
            val &= 0x3f;
            s->ar_index = val;
        } else {
            index = s->ar_index & 0x1f;
            switch(index) {
            case 0x00 ... 0x0f:
                s->ar[index] = val & 0x3f;
                s->palette_dirty = 1;  // Palette index mapping changed
                break;
            case 0x10:
                s->ar[index] = val & ~0x10;
                s->palette_dirty = 1;  // Affects palette selection
                break;
            case 0x11:
                s->ar[index] = val;
                break;
            case 0x12:
                val &= ~0xc0;
                if (s->ar[index] != val)
                    s->palette_dirty = 1;  // Planes that select the colour
                s->ar[index] = val;
                break;
            case 0x13:
                s->ar[index] = val & ~0xf0;
                break;
            case 0x14:
                s->ar[index] = val & ~0xf0;
                s->palette_dirty = 1;  // Affects palette color select
                break;
            default:
                break;
            }
        }
        s->ar_flip_flop ^= 1;
        break;
    case 0x3c2:
        s->cga_text_cols = 0;
        s->cga_cr1 = s->cga_cr6 = 0;
        s->cga_mode_control = 0;
        s->cga_color_select_valid = 0;
        s->msr = val & ~0x10;
        break;
    case 0x3c4:
        s->sr_index = val & 7;
        break;
    case 0x3c5:
#ifdef DEBUG_VGA_REG
        printf("vga: write SR%x = 0x%02x\n", s->sr_index, val);
#endif
        s->sr[s->sr_index] = val & sr_mask[s->sr_index];
#if FAST32
        if (s->sr_index == VGA_SEQ_PLANE_WRITE && vga_direct.near) {
            vga_direct_planes(s);
            break;
        }
#endif
        vga_direct_update(s);
#if VGA_LENDS
        if (s->sr_index == VGA_SEQ_MEMORY_MODE) vga_lent_look = true;
#endif
        break;
    case 0x3c6:
        s->pel_mask = val;
        s->palette_dirty = 1;
        break;
    case 0x3c7:
        s->dac_read_index = val;
        s->dac_sub_index = 0;
        s->dac_state = 3;
        break;
    case 0x3c8:
        s->dac_write_index = val;
        s->dac_sub_index = 0;
        s->dac_state = 0;
        break;
    case 0x3c9:
        s->dac_cache[s->dac_sub_index] = val;
        if (++s->dac_sub_index == 3) {
            memcpy(&s->palette[s->dac_write_index * 3], s->dac_cache, 3);
            s->palette_dirty = 1;
            s->dac_sub_index = 0;
            s->dac_write_index++;
        }
        break;
    case 0x3ce:
        s->gr_index = val & 0x0f;
        break;
    case 0x3cf:
#ifdef DEBUG_VGA_REG
        printf("vga: write GR%x = 0x%02x\n", s->gr_index, val);
#endif
        s->gr[s->gr_index] = val & gr_mask[s->gr_index];
#if FAST32
        if (vga_direct.near) {          /* what changes nothing there, or little */
            if (s->gr_index == VGA_GFX_PLANE_READ) vga_direct.read_shift = (val & 3) * 8;
            if (s->gr_index != VGA_GFX_MODE && s->gr_index != VGA_GFX_MISC && vga_direct.plain == vga_plain(s)) break;
        }
#endif
        vga_direct_update(s);
        break;
    case 0x3b4:
    case 0x3d4:
        s->cr_index = val;
        break;
    case 0x3b5:
    case 0x3d5:
#ifdef DEBUG_VGA_REG
        printf("vga: write CR%x = 0x%02x\n", s->cr_index, val);
#endif
        /* CGA programs counts, not VGA display-end values. Capture its
         * geometry even when VGA CR11 protects registers 0..7. */
        if (addr == 0x3d5) {
            if (s->cr_index == 1) s->cga_cr1 = val;
            if (s->cr_index == 6) s->cga_cr6 = val;
        }
        if (s->cr_index >= 0x10 && s->cr_index <= 0x18) {
            s->cga_text_cols = 0;
            s->cga_cr1 = s->cga_cr6 = 0;
        }
        /* handle CR0-7 protection */
        if ((s->cr[0x11] & 0x80) && s->cr_index <= 7) {
            /* can always write bit 4 of CR7 */
            if (s->cr_index == 7)
                s->cr[7] = (s->cr[7] & ~0x10) | (val & 0x10);
            return;
        }
        switch(s->cr_index) {
        case 0x01: /* horizontal display end */
        case 0x07:
        case 0x09:
        case 0x0c: /* start address high */
        case 0x0d: /* start address low */
        case 0x12: /* vertical display end */
        default:
            s->cr[s->cr_index] = val;
#if VGA_LENDS
            vga_lent_look = true;
#endif
            break;
        }
        break;
    case 0x3d8: {
        /* Legacy CGA text enable. A real MC6845 uses R1 columns, R6
         * character rows and an 8-scanline ROM font. Do not reinterpret
         * arbitrary VGA modes or replace guest-loaded VGA fonts. */
        unsigned cols = (val & 1) ? 80u : 40u;
        const unsigned burst_changed = (s->cga_mode_control ^ val) & 4u;
        s->cga_mode_control = val;
        s->cga_text_cols = 0;
        if ((val & 0x0a) == 0x08 && s->cga_cr1 == cols &&
            s->cga_cr6 > 0 && s->cga_cr6 <= 30 && s->cr[9] == 7) {
            s->cga_text_rows = s->cga_cr6;
            s->cga_text_cols = cols;
        }
        /* DOS software may use the CGA mode-control port solely to toggle
         * blink in a standard VGA text mode, without programming a 6845.
         * Keep geometry detection separate from this compatibility latch. */
        if ((val & 0x0a) == 0x08 &&
            (s->cga_text_cols || !(s->gr[6] & 1u)))
            s->ar[0x10] = (s->ar[0x10] & ~8u) | ((val & 0x20u) >> 2);
        /* A color-burst change also selects the third RGB palette.  Reuse
         * the last explicit color-select write, without modifying geometry
         * or a native VGA palette that has never used the legacy latch. */
        if (burst_changed && s->cga_color_select_valid &&
            (s->gr[6] & 0x0du) == 0x0du &&
            (s->gr[5] & 0x60u) == 0x20u && s->cr[1] < 79) {
            val = s->cga_color_select;
            goto cga_apply_color_select;
        }
        break;
    }
    case 0x3d9:
        s->cga_color_select = val & 0x3fu;
        s->cga_color_select_valid = 1;
    cga_apply_color_select:
        /* Legacy CGA color-select compatibility for B800 graphics.
         * Map RGBI into the same DAC indices as the native VGA BIOS.
         * Leave non-CGA graphics and text palette registers alone. */
        if ((s->gr[6] & 0x0d) == 0x0d) {
            unsigned rgb = val & 0x0fu;
            unsigned index = (rgb & 7u) | ((rgb & 8u) << 1);
            if ((s->gr[5] & 0x60) == 0x20 && s->cr[1] < 79) {
                unsigned bright = val & 0x10u;
                unsigned alt = (val >> 5) & 1u;
                s->ar[0] = index;
                if (s->cga_mode_control & 4u) {
                    s->ar[1] = 3u | bright;
                    s->ar[2] = 4u | bright;
                    s->ar[3] = 7u | bright;
                } else {
                    s->ar[1] = (2u | alt) | bright;
                    s->ar[2] = (4u | alt) | bright;
                    s->ar[3] = (6u | alt) | bright;
                }
                s->palette_dirty = 1;
            } else if ((s->gr[5] & 0x60) == 0 && s->cr[1] >= 79) {
                s->ar[0] = 0;
                s->ar[1] = index;
                s->palette_dirty = 1;
            }
        }
        break;
    case 0x3ba:
    case 0x3da:
        s->fcr = val & 0x10;
        break;
    }
}

#define VGA_IO(base) \
static uint32_t vga_read_ ## base(void *opaque, uint32_t addr, int size_log2)\
{\
    return vga_ioport_read(opaque, base + addr);\
}\
static void vga_write_ ## base(void *opaque, uint32_t addr, uint32_t val, int size_log2)\
{\
    return vga_ioport_write(opaque, base + addr, val);\
}

void vbe_write(VGAState *s, uint32_t offset, uint32_t val)
{
    if (!video_profile_has_vbe() && offset != 0)
        return;
    if (offset == 0) {
        s->vbe_index = val;
    } else {
#ifdef DEBUG_VBE
        printf("VBE write: index=0x%04x val=0x%04x\n", s->vbe_index, val);
#endif
        switch(s->vbe_index) {
        case VBE_DISPI_INDEX_ID:
            if (val >= VBE_DISPI_ID0 && val <= VBE_DISPI_ID5)
                s->vbe_regs[s->vbe_index] = val;
            break;
        case VBE_DISPI_INDEX_ENABLE:
            if ((val & VBE_DISPI_ENABLED) &&
                !(s->vbe_regs[VBE_DISPI_INDEX_ENABLE] & VBE_DISPI_ENABLED)) {
                s->vbe_regs[VBE_DISPI_INDEX_VIRT_WIDTH] =
                    s->vbe_regs[VBE_DISPI_INDEX_XRES];
                s->vbe_regs[VBE_DISPI_INDEX_VIRT_HEIGHT] =
                    s->vbe_regs[VBE_DISPI_INDEX_YRES];
                s->vbe_regs[VBE_DISPI_INDEX_X_OFFSET] = 0;
                s->vbe_regs[VBE_DISPI_INDEX_Y_OFFSET] = 0;
            } else {
                s->bank_offset = 0;
            }
            s->dac_8bit = (val & VBE_DISPI_8BIT_DAC) > 0;
            s->vbe_regs[s->vbe_index] = val;
            vbe_fixup_regs(s);
            vbe_update_vgaregs(s);
#ifdef VGA_VBE101_BANDED
            vbe101_check_mode(s);
#endif
            /* Only a mode enable may clear display memory. A disable must
             * preserve the guest bytes, including the native mode backup. */
            if ((val & VBE_DISPI_ENABLED) && !(val & VBE_DISPI_NOCLEARMEM)) {
                const uint64_t bytes =
                    (uint64_t)s->vbe_regs[VBE_DISPI_INDEX_YRES] * s->vbe_line_offset;
                const size_t vram_size = (size_t)s->vga_ram_size;
#ifdef MURM_EXT_SLAVE
                if (val & VBE_DISPI_ENABLED)
                    svga_vram_fill(0, 0, bytes < vram_size ? (size_t)bytes : vram_size);
#elif defined(MURM_EXT_HOST)
                /* The remote VBE write already cleared its own VRAM. */
                (void)bytes; (void)vram_size;
#else
                size_t clear = bytes < vram_size ? (size_t)bytes : vram_size;
#if VGA_LENDS
                vga_lent_look = true;
                if (clear > vga_near) {
                    nf_memset(vga_far + vga_near, 0, clear - vga_near);
                    clear = vga_near;
                }
#endif
                nf_memset(s->vga_ram, 0, clear);
#ifdef VGA_VBE101_BANDED
                if (vbe101_psram)
                    nf_memset(vbe101_psram, 0, VBE_BANDED101_PSRAM);
#endif
#endif
            }
            break;
        case VBE_DISPI_INDEX_XRES:
        case VBE_DISPI_INDEX_YRES:
        case VBE_DISPI_INDEX_BPP:
        case VBE_DISPI_INDEX_VIRT_WIDTH:
        case VBE_DISPI_INDEX_VIRT_HEIGHT:
        case VBE_DISPI_INDEX_X_OFFSET:
        case VBE_DISPI_INDEX_Y_OFFSET:
            s->vbe_regs[s->vbe_index] = val;
            vbe_fixup_regs(s);
            vbe_update_vgaregs(s);
#ifdef VGA_VBE101_BANDED
            vbe101_check_mode(s);
#endif
            break;
        case VBE_DISPI_INDEX_BANK:
#ifdef VGA_VBE101_BANDED
            if (vbe101_psram) val &= VBE_BANDED101_BANKS - 1u;
            else
#endif
            val &= (s->vga_ram_size >> 16) - 1;
            s->vbe_regs[s->vbe_index] = val;
            s->bank_offset = (val << 16);
            break;
        }
        vga_direct_update(s);
    }
}

uint32_t vbe_read(VGAState *s, uint32_t offset)
{
    uint32_t val;

    if (offset == 0) {
        val = s->vbe_index;
    } else {
        if (s->vbe_regs[VBE_DISPI_INDEX_ENABLE] & VBE_DISPI_GETCAPS) {
            switch(s->vbe_index) {
            case VBE_DISPI_INDEX_XRES:
#ifdef SCALE_3_2
                val = s->fb_dev->width * 3 / 2;
#else
                val = s->fb_dev->width;
#endif
                break;
            case VBE_DISPI_INDEX_YRES:
#ifdef SCALE_3_2
                val = s->fb_dev->height * 3 / 2;
#else
                val = s->fb_dev->height;
#endif
                break;
            case VBE_DISPI_INDEX_BPP:
                val = 32;
                break;
            default:
                goto read_reg;
            }
        } else {
        read_reg:
            if (s->vbe_index < VBE_DISPI_INDEX_NB)
                val = s->vbe_regs[s->vbe_index];
            else
                val = 0;
        }
#ifdef DEBUG_VBE
        printf("VBE read: index=0x%04x val=0x%04x\n", s->vbe_index, val);
#endif
    }
    return val;
}

#define cbswap_32(__x) \
((uint32_t)( \
                (((uint32_t)(__x) & (uint32_t)0x000000ffUL) << 24) | \
                (((uint32_t)(__x) & (uint32_t)0x0000ff00UL) <<  8) | \
                (((uint32_t)(__x) & (uint32_t)0x00ff0000UL) >>  8) | \
                (((uint32_t)(__x) & (uint32_t)0xff000000UL) >> 24) ))

#ifdef HOST_WORDS_BIGENDIAN
#define PAT(x) cbswap_32(x)
#else
#define PAT(x) (x)
#endif

#ifdef HOST_WORDS_BIGENDIAN
#define GET_PLANE(data, p) (((data) >> (24 - (p) * 8)) & 0xff)
#else
#define GET_PLANE(data, p) (((data) >> ((p) * 8)) & 0xff)
#endif

static const uint32_t mask16[16] __not_in_flash("mask16") = {
    PAT(0x00000000),
    PAT(0x000000ff),
    PAT(0x0000ff00),
    PAT(0x0000ffff),
    PAT(0x00ff0000),
    PAT(0x00ff00ff),
    PAT(0x00ffff00),
    PAT(0x00ffffff),
    PAT(0xff000000),
    PAT(0xff0000ff),
    PAT(0xff00ff00),
    PAT(0xff00ffff),
    PAT(0xffff0000),
    PAT(0xffff00ff),
    PAT(0xffffff00),
    PAT(0xffffffff),
};

#define VGA_SEQ_RESET           0x00
#define VGA_SEQ_CLOCK_MODE      0x01
#define VGA_SEQ_PLANE_WRITE     0x02
#define VGA_SEQ_CHARACTER_MAP   0x03
#define VGA_SEQ_MEMORY_MODE     0x04

#define VGA_SR01_CHAR_CLK_8DOTS 0x01 /* bit 0: character clocks 8 dots wide are generated */
#define VGA_SR01_SCREEN_OFF     0x20 /* bit 5: Screen is off */
#define VGA_SR02_ALL_PLANES     0x0F /* bits 3-0: enable access to all planes */
#define VGA_SR04_EXT_MEM        0x02 /* bit 1: allows complete mem access to 256K */
#define VGA_SR04_SEQ_MODE       0x04 /* bit 2: directs system to use a sequential addressing mode */
#define VGA_SR04_CHN_4M         0x08 /* bit 3: selects modulo 4 addressing for CPU access to display memory */

#define VGA_GFX_SR_VALUE        0x00
#define VGA_GFX_SR_ENABLE       0x01
#define VGA_GFX_COMPARE_VALUE   0x02
#define VGA_GFX_DATA_ROTATE     0x03
#define VGA_GFX_PLANE_READ      0x04
#define VGA_GFX_MODE            0x05
#define VGA_GFX_MISC            0x06
#define VGA_GFX_COMPARE_MASK    0x07
#define VGA_GFX_BIT_MASK        0x08

//#define DEBUG_VGA_MEM
//#define TARGET_FMT_plx "%x"
/* A word or dword: at once in chain 4 with all planes */
static void __attribute__((noinline)) __not_in_flash_func(vga_mem_write_wide)(VGAState *s, uint32_t addr, uint32_t val, unsigned size)
{
#ifdef MURM_EXT_HOST
    if (!host_text_access(s)) return;
#endif
    if (!(s->sr[VGA_SEQ_MEMORY_MODE] & VGA_SR04_CHN_4M) || (s->sr[VGA_SEQ_PLANE_WRITE] & 15) != 15) {
        for (; size; --size, val >>= 8) vga_mem_write(s, addr++, (uint8_t)val);
        return;
    }
	cp_vga_write();
#ifdef DEBUG_VGA_MEM
    printf("vga: [0x" TARGET_FMT_plx "] = 0x%02x\n", addr, val);
#endif
    /* convert to VGA memory offset */
    addr &= 0x1ffff;
    switch((s->gr[VGA_GFX_MISC] >> 2) & 3) {
    case 0:
        break;
    case 1:
        if (addr >= 0x10000)
            return;
        addr += s->bank_offset;
        break;
    case 2:
        addr -= 0x10000;
        if (addr >= 0x8000)
            return;
        break;
    default:
    case 3:
        addr -= 0x18000;
        if (addr >= 0x8000)
            return;
        break;
    }

    /* chain 4 mode : simplest access */
    if (size == 2u) vga_phys_write16(s, addr, (uint16_t)val);
    else vga_phys_write32(s, addr, val);
}
void IRAM_ATTR vga_mem_write16(VGAState *s, uint32_t addr, uint16_t val) { vga_mem_write_wide(s, addr, val, 2u); }
void IRAM_ATTR vga_mem_write32(VGAState *s, uint32_t addr, uint32_t val) { vga_mem_write_wide(s, addr, val, 4u); }

#ifdef MURM_EXT_HOST
bool vga_host_chain4_span(const VGAState *s, uint32_t addr, uint32_t len)
{
    return (s->sr[VGA_SEQ_MEMORY_MODE] & VGA_SR04_CHN_4M) &&
           (s->sr[VGA_SEQ_PLANE_WRITE] & 0x0f) == 0x0f &&
           ((s->gr[VGA_GFX_MISC] >> 2) & 3) == 1 &&
           (s->bank_offset == 0 ||
            ((s->vbe_regs[VBE_DISPI_INDEX_ENABLE] & VBE_DISPI_ENABLED) &&
             s->bank_offset < HOST_REMOTE_VRAM_BYTES &&
             !(s->bank_offset & 0xffffu))) &&
           len && addr < 0x10000u && len <= 0x10000u - addr;
}
#endif

uint8_t *vga_chain4_write_span(VGAState *s, uint32_t addr, uint32_t len)
{
#ifdef MURM_EXT_HOST
    (void)s; (void)addr; (void)len;
    return NULL;
#endif
    /* Plain writes in the 64 KiB A000 aperture with every plane enabled. */
    if (!(s->sr[VGA_SEQ_MEMORY_MODE] & VGA_SR04_CHN_4M) ||
        (s->sr[VGA_SEQ_PLANE_WRITE] & 0x0f) != 0x0f ||
        ((s->gr[VGA_GFX_MISC] >> 2) & 3) != 1 ||
        addr >= 0x10000u || len > 0x10000u - addr)
        return NULL;
#ifdef MURM_EXT_SLAVE
    addr = vga_phys_offset(s, addr + s->bank_offset);
    if (len > vga_phys_addr_mask(s) + 1u - addr)
        return NULL;
    return svga_vram_span(addr, len);
#else
#ifdef VGA_VBE101_BANDED
    if (vbe101_psram) {
        uint32_t n = len;
        uint8_t *p = vbe101_span(s, addr + (uint32_t)s->bank_offset, &n);
        return n == len ? p : NULL;
    }
#endif
    if (s->bank_offset) return NULL;
    return (uint8_t *)s->vga_ram + addr;
#endif
}

#ifdef VGA_VBE101_BANDED
uint8_t *vga_vbe101_write_span(VGAState *s, uint32_t addr, uint32_t *len)
{
    uint32_t n = *len;
    if (!vbe101_psram || !vbe101_span(s, addr + (uint32_t)s->bank_offset, &n))
        return NULL;
    uint8_t *p = vga_chain4_write_span(s, addr, n);
    if (p) *len = n;
    return p;
}
#endif

/* Like vga_mem_read(), chain4 reads neither use the plane-write mask
 * nor load the VGA latch. Restrict the fast path to an unwrapped,
 * contiguous A000 bank backed by a single physical region. */
const uint8_t *vga_chain4_read_span(VGAState *s, uint32_t addr, uint32_t len)
{
#if defined(MURM_EXT_SLAVE) && !CODE_PROFILE
    if (!(s->sr[VGA_SEQ_MEMORY_MODE] & VGA_SR04_CHN_4M) ||
        ((s->gr[VGA_GFX_MISC] >> 2) & 3) != 1 ||
        !len || addr >= 0x10000u || len > 0x10000u - addr)
        return NULL;
    addr = vga_phys_offset(s, addr + s->bank_offset);
    if (len > vga_phys_addr_mask(s) + 1u - addr)
        return NULL;
    return svga_vram_span(addr, len);
#else
    /* Retain per-byte profiling and other build configurations. */
    (void)s; (void)addr; (void)len;
    return NULL;
#endif
}

bool vga_mem_write_string(VGAState *s, uint32_t addr, uint8_t *buf, int len)
{
#ifdef MURM_EXT_HOST
    (void)s; (void)addr; (void)buf; (void)len;
    return false; /* RPC backend implements the actual transfer. */
#endif
    if (len <= 0 || !(s->sr[VGA_SEQ_MEMORY_MODE] & VGA_SR04_CHN_4M)) {
        return false;
    }

    int memory_map_mode, plane, mask;

#ifdef DEBUG_VGA_MEM
    printf("vga: [0x" TARGET_FMT_plx "] = 0x%02x\n", addr, val);
#endif
    /* convert to VGA memory offset */
    memory_map_mode = (s->gr[VGA_GFX_MISC] >> 2) & 3;
    addr &= 0x1ffff;
    switch(memory_map_mode) {
    case 0:
        break;
    case 1:
        if (addr >= 0x10000)
            return false;
        addr += s->bank_offset;
        break;
    case 2:
        addr -= 0x10000;
        if (addr >= 0x8000)
            return false;
        break;
    default:
    case 3:
        addr -= 0x18000;
        if (addr >= 0x8000)
            return false;
        break;
    }

    /* chain 4 mode : simplest access */
    plane = addr & 3;
    mask = (1 << plane);
    if (s->sr[VGA_SEQ_PLANE_WRITE] & mask) {
        vga_phys_memcpy(s, addr, buf, (size_t)len);
        return true;
    }
    return false;
}

static bool __attribute__((noinline)) __not_in_flash_func(reduced_linear_mono_access)(const VGAState *s)
{
    int w = (s->cr[0x01] + 1) * 8;
    int h = s->cr[0x12] |
            ((s->cr[0x07] & 0x02) << 7) |
            ((s->cr[0x07] & 0x40) << 3);
    h++;

    return w >= 640 && h >= 480 &&
           !(s->sr[VGA_SEQ_MEMORY_MODE] & VGA_SR04_CHN_4M) &&
           !(s->gr[VGA_GFX_MODE] & 0x10) &&
           s->sr[VGA_SEQ_PLANE_WRITE] == 0x01 &&
           ((s->gr[VGA_GFX_MISC] >> 2) & 3) == 1;
}

void __not_in_flash("vga_mem_write") vga_mem_write(VGAState *s, uint32_t addr, uint8_t val8)
{
#ifdef MURM_EXT_HOST
    if (!host_text_access(s)) return;
#endif
	cp_vga_write();
#if VGA_LENDS
    if (vga_direct.linear && addr < 0x10000u) {
        vga_direct.base[addr] = val8;
        return;
    }
    if (vga_direct.planes && addr < PLANES_END) {
        const uint32_t to = vga_direct.planes, all = vga_direct.latched ? s->latch : val8 * 0x01010101u;
        uint32_t *const w = PLANES_AT(addr);
        *w = (*w & ~to) | (all & to);
        return;
    }
#endif
    uint32_t val = val8;

    int memory_map_mode, plane, write_mode, b, func_select, mask;
    uint32_t write_mask, bit_mask, set_mask;

#ifdef DEBUG_VGA_MEM
    printf("vga: [0x" TARGET_FMT_plx "] = 0x%02x\n", addr, val);
#endif
    /* convert to VGA memory offset */
    memory_map_mode = (s->gr[VGA_GFX_MISC] >> 2) & 3;
    addr &= 0x1ffff;
    switch(memory_map_mode) {
    case 0:
        /* Page 1 of Hercules is mapped: still nothing at A0000. */
        if (addr < 0x10000 && video_profile_is_hercules())
            return;
        break;
    case 1:
        if (addr >= 0x10000)
            return;
        addr += s->bank_offset;
        break;
    case 2:
        addr -= 0x10000;
        if (addr >= 0x8000)
            return;
        break;
    default:
    case 3:
        addr -= 0x18000;
        if (addr >= 0x8000)
            return;
        if (video_profile_is_tga()) {
            vga_tga_mem_write(s, addr, val8);
            return;
        }
        break;
    }

    if ((video_profile_is_vga128() || video_profile_is_mcga()) && reduced_linear_mono_access(s)) {
        vga_backing_write8(s, vga_phys_offset(s, addr), (uint8_t)val);
        return;
    }

    if (s->sr[VGA_SEQ_MEMORY_MODE] & VGA_SR04_CHN_4M) {
        /* chain 4 mode : simplest access */
        plane = addr & 3;
        mask = (1 << plane);
        if (s->sr[VGA_SEQ_PLANE_WRITE] & mask) {
            vga_chain4_write8(s, addr, (uint8_t)val);
#ifdef DEBUG_VGA_MEM
            printf("vga: chain4: [0x" TARGET_FMT_plx "]\n", addr);
#endif
//            s->plane_updated |= mask; /* only used to detect font change */
//            memory_region_set_dirty(&s->vram, addr, 1);
        }
    } else if (s->gr[VGA_GFX_MODE] & 0x10) {
        /* odd/even mode (aka text mode mapping) */
        plane = (s->gr[VGA_GFX_PLANE_READ] & 2) | (addr & 1);
        mask = (1 << plane);
        if (s->sr[VGA_SEQ_PLANE_WRITE] & mask) {
            addr = ((addr & ~1) << 1) | plane;
            addr = vga_phys_offset(s, addr);
            if (plane == 0) frank_overlay_erase(addr >> 2);
            vga_backing_write8(s, addr, val);
#ifdef DEBUG_VGA_MEM
            printf("vga: odd/even: [0x" TARGET_FMT_plx "]\n", addr);
#endif
//            s->plane_updated |= mask; /* only used to detect font change */
//            memory_region_set_dirty(&s->vram, addr, 1);
        }
    } else {
        /* standard VGA latched access */
        write_mode = s->gr[VGA_GFX_MODE] & 3;
        if (!write_mode && s->gr[VGA_GFX_BIT_MASK] == 0xff &&
            !(s->gr[VGA_GFX_DATA_ROTATE] | s->gr[VGA_GFX_SR_ENABLE])) {
            /* the byte itself into the planes (mode Y): no latch, one
             * plane or all of them without reading the others */
            mask = s->sr[VGA_SEQ_PLANE_WRITE] & 15;
            if (mask && !(mask & (mask - 1))) {
                vga_backing_write8(s, vga_plane_word_offset(s, addr) * 4u +
                                   (uint32_t)__builtin_ctz(mask), val8);
                return;
            }
            if (mask == 15) {
                vga_backing_write_word(s, vga_plane_word_offset(s, addr), val * 0x01010101u);
                return;
            }
        }
        switch(write_mode) {
        default:
        case 0:
            /* rotate */
            b = s->gr[VGA_GFX_DATA_ROTATE] & 7;
            val = ((val >> b) | (val << (8 - b))) & 0xff;
            val |= val << 8;
            val |= val << 16;

            /* apply set/reset mask */
            set_mask = mask16[s->gr[VGA_GFX_SR_ENABLE]];
            val = (val & ~set_mask) |
                (mask16[s->gr[VGA_GFX_SR_VALUE]] & set_mask);
            bit_mask = s->gr[VGA_GFX_BIT_MASK];
            break;
        case 1:
            val = s->latch;
            goto do_write;
        case 2:
            val = mask16[val & 0x0f];
            bit_mask = s->gr[VGA_GFX_BIT_MASK];
            break;
        case 3:
            /* rotate */
            b = s->gr[VGA_GFX_DATA_ROTATE] & 7;
            val = (val >> b) | (val << (8 - b));

            bit_mask = s->gr[VGA_GFX_BIT_MASK] & val;
            val = mask16[s->gr[VGA_GFX_SR_VALUE]];
            break;
        }

        /* apply logical operation */
        func_select = s->gr[VGA_GFX_DATA_ROTATE] >> 3;
        switch(func_select) {
        case 0:
        default:
            /* nothing to do */
            break;
        case 1:
            /* and */
            val &= s->latch;
            break;
        case 2:
            /* or */
            val |= s->latch;
            break;
        case 3:
            /* xor */
            val ^= s->latch;
            break;
        }

        /* apply bit mask */
        bit_mask |= bit_mask << 8;
        bit_mask |= bit_mask << 16;
        val = (val & bit_mask) | (s->latch & ~bit_mask);

    do_write:
        /* mask data according to sr[2] */
        mask = s->sr[VGA_SEQ_PLANE_WRITE];
//        s->plane_updated |= mask; /* only used to detect font change */
        write_mask = mask16[mask];
        addr = vga_plane_word_offset(s, addr);
        vga_backing_write_word(s, addr,
            (vga_backing_read_word(s, addr) & ~write_mask) | (val & write_mask));
#ifdef DEBUG_VGA_MEM
        printf("vga: latch: [0x" TARGET_FMT_plx "] mask=0x%08x val=0x%08x\n",
               addr * 4, write_mask, val);
#endif
//        memory_region_set_dirty(&s->vram, addr << 2, sizeof(uint32_t));
    }
}

uint8_t __not_in_flash_func(vga_mem_read)(VGAState *s, uint32_t addr)
{
#ifdef MURM_EXT_HOST
    if (!host_text_access(s)) return 0xff;
#endif
	cp_vga_read();
#if VGA_LENDS
    if (vga_direct.linear && addr < 0x10000u) return vga_direct.base[addr];
    if (vga_direct.plane_read && addr < PLANES_END) {
        s->latch = *PLANES_AT(addr);
        return (uint8_t)(s->latch >> vga_direct.read_shift);
    }
#endif
    int memory_map_mode, plane;
    uint32_t ret;

    /* convert to VGA memory offset */
    memory_map_mode = (s->gr[VGA_GFX_MISC] >> 2) & 3;
    addr &= 0x1ffff;
    switch(memory_map_mode) {
    case 0:
        if (addr < 0x10000 && video_profile_is_hercules())
            return 0xff;
        break;
    case 1:
        if (addr >= 0x10000)
            return 0xff;
        addr += s->bank_offset;
        break;
    case 2:
        addr -= 0x10000;
        if (addr >= 0x8000)
            return 0xff;
        break;
    default:
    case 3:
        addr -= 0x18000;
        if (addr >= 0x8000)
            return 0xff;
        if (video_profile_is_tga())
            return vga_tga_mem_read(s, addr);
        break;
    }

    if ((video_profile_is_vga128() || video_profile_is_mcga()) && reduced_linear_mono_access(s)) {
        return vga_backing_read8(s, vga_phys_offset(s, addr));
    }

    if (s->sr[VGA_SEQ_MEMORY_MODE] & VGA_SR04_CHN_4M) {
        /* chain 4 mode : simplest access */
//        assert(addr < s->vram_size);
        ret = vga_chain4_read8(s, addr);
    } else if (s->gr[VGA_GFX_MODE] & 0x10) {
        /* odd/even mode (aka text mode mapping) */
        plane = (s->gr[VGA_GFX_PLANE_READ] & 2) | (addr & 1);
        addr = ((addr & ~1) << 1) | plane;
        addr = vga_phys_offset(s, addr);
        ret = vga_backing_read8(s, addr);
    } else {
        /* standard VGA latched access */
        addr = vga_plane_word_offset(s, addr);
        s->latch = vga_backing_read_word(s, addr);

        if (!(s->gr[VGA_GFX_MODE] & 0x08)) {
            /* read mode 0 */
            plane = s->gr[VGA_GFX_PLANE_READ];
            ret = GET_PLANE(s->latch, plane);
        } else {
            /* read mode 1 */
            ret = (s->latch ^ mask16[s->gr[VGA_GFX_COMPARE_VALUE]]) &
                mask16[s->gr[VGA_GFX_COMPARE_MASK]];
            ret |= ret >> 16;
            ret |= ret >> 8;
            ret = (~ret) & 0xff;
        }
    }
    return ret;
}

/* Where vga_mem_write() would put n characters and their attributes: the low
 * halves of n words, in the text mode mapping with planes 0 and 1 */
static uint8_t *vga_text_cells(const VGAState *s, uint32_t at, uint32_t n, uint32_t *word)
{
#if defined(MURM_EXT_HOST) || defined(MURM_EXT_SLAVE)
    (void)s; (void)at; (void)n; (void)word;
    return NULL;
#else
    const unsigned map = (s->gr[VGA_GFX_MISC] >> 2) & 3;        /* 2: B0000, 3: B8000 */
    if (map < 2 || (map == 3 && video_profile_is_tga()) || !(s->gr[VGA_GFX_MODE] & 0x10) ||
        (s->sr[VGA_SEQ_MEMORY_MODE] & VGA_SR04_CHN_4M) || (s->sr[VGA_SEQ_PLANE_WRITE] & 3) != 3 ||
        (s->gr[VGA_GFX_PLANE_READ] & 2))
        return NULL;
    at -= map == 2 ? 0x10000u : 0x18000u;
    if ((at & 1) || at >= 0x8000u || !n || n > (0x8000u - at) / 2u) return NULL;
    const uint32_t first = vga_phys_offset(s, at * 2u), last = vga_phys_offset(s, at * 2u + 4u * (n - 1u));
    if (last != first + 4u * (n - 1u)) return NULL;
    uint8_t *const p = vga_at(s, first);
    *word = first >> 2;
    return vga_at(s, last) == p + (last - first) ? p : NULL;
#endif
}

bool vga_text_row(VGAState *s, uint32_t to, uint32_t from, uint16_t cell, uint32_t n)
{
    uint32_t word, other;
    uint8_t *d = vga_text_cells(s, to, n, &word);
    const uint8_t *p = from == VGA_TEXT_FILL ? d : vga_text_cells(s, from, n, &other);
    if (!d || !p) return false;
    for (; n; --n, ++word, d += 4) {
        if (from != VGA_TEXT_FILL) { cell = *(const uint16_t *)(const void *)p; p += 4; }
        frank_overlay_erase(word);
        *(uint16_t *)(void *)d = cell;
    }
    return true;
}

static void vga_initmode(VGAState *s);

VGAState *vga_init(char *vga_ram, int vga_ram_size,
                   uint8_t *fb, int width, int height)
{
    VGAState *s;

#ifdef MURM_EXT_SLAVE
    static VGAState state __attribute__((section(".scratch_y.vga_state")));
    static FBDevice device __attribute__((section(".scratch_y.vga_device")));
    s = &state;
    FBDevice *fb_dev = &device;
#else
    s = pcmalloc(sizeof(*s));
    FBDevice *fb_dev = pcmalloc(sizeof(FBDevice));
#endif
    memset(s, 0, sizeof(*s));
    s->fb_dev = fb_dev;
    memset(s->fb_dev, 0, sizeof(FBDevice));
    s->graphic_mode = 0;
    s->cursor_blink_time = get_uticks();
    s->cursor_visible_phase = 1;
    s->retrace_time = get_uticks();
    s->retrace_phase = 0;
    fb_dev->width = width;
    fb_dev->height = height;
#ifdef SWAPXY
    fb_dev->stride = height * (BPP / 8);
#else
    fb_dev->stride = width * (BPP / 8);
#endif
    fb_dev->fb_data = fb;

    s->vga_ram = (uint8_t *) vga_ram;
#if VGA_LENDS
    vga_lender = s;
#endif
    s->vga_ram_size = vga_ram_size;

    s->vbe_regs[VBE_DISPI_INDEX_ID] = VBE_DISPI_ID5;
    s->vbe_regs[VBE_DISPI_INDEX_VIDEO_MEMORY_64K] = s->vga_ram_size >> 16;

    vga_initmode(s);
    vga_direct_update(s);
    return s;
}

void vga_set_force_8dm(VGAState *s, int v)
{
    s->force_8dm = v;
}

#ifndef MURM_EXT_SLAVE
PCIDevice *vga_pci_init(VGAState *s, PCIBus *bus,
                        void *o, void (*set_bar)(void *, int, uint32_t, bool))
{
    PCIDevice *d;
    d = pci_register_device(bus, "VGA", -1, 0x1234, 0x1111, 0x00, 0x0300);

#ifdef MURM_EXT_HOST
    /* The native VBE BIOS advertises banked modes only. Until raw VRAM
     * RPC is implemented, never install a local PCI framebuffer BAR. */
    (void)s; (void)o; (void)set_bar;
#else
    uint32_t bar_size;
    bar_size = 1;
    while (bar_size < s->vga_ram_size)
        bar_size <<= 1;
    pci_register_bar(d, 0, bar_size, PCI_ADDRESS_SPACE_MEM, o, set_bar);
#endif
    return d;
}
#endif

// from vgabios
// stdvga mode 2
static const uint8_t pal_ega[] = {
    0x00,0x00,0x00, 0x00,0x00,0x2a, 0x00,0x2a,0x00, 0x00,0x2a,0x2a,
    0x2a,0x00,0x00, 0x2a,0x00,0x2a, 0x2a,0x2a,0x00, 0x2a,0x2a,0x2a,
    0x00,0x00,0x15, 0x00,0x00,0x3f, 0x00,0x2a,0x15, 0x00,0x2a,0x3f,
    0x2a,0x00,0x15, 0x2a,0x00,0x3f, 0x2a,0x2a,0x15, 0x2a,0x2a,0x3f,
    0x00,0x15,0x00, 0x00,0x15,0x2a, 0x00,0x3f,0x00, 0x00,0x3f,0x2a,
    0x2a,0x15,0x00, 0x2a,0x15,0x2a, 0x2a,0x3f,0x00, 0x2a,0x3f,0x2a,
    0x00,0x15,0x15, 0x00,0x15,0x3f, 0x00,0x3f,0x15, 0x00,0x3f,0x3f,
    0x2a,0x15,0x15, 0x2a,0x15,0x3f, 0x2a,0x3f,0x15, 0x2a,0x3f,0x3f,
    0x15,0x00,0x00, 0x15,0x00,0x2a, 0x15,0x2a,0x00, 0x15,0x2a,0x2a,
    0x3f,0x00,0x00, 0x3f,0x00,0x2a, 0x3f,0x2a,0x00, 0x3f,0x2a,0x2a,
    0x15,0x00,0x15, 0x15,0x00,0x3f, 0x15,0x2a,0x15, 0x15,0x2a,0x3f,
    0x3f,0x00,0x15, 0x3f,0x00,0x3f, 0x3f,0x2a,0x15, 0x3f,0x2a,0x3f,
    0x15,0x15,0x00, 0x15,0x15,0x2a, 0x15,0x3f,0x00, 0x15,0x3f,0x2a,
    0x3f,0x15,0x00, 0x3f,0x15,0x2a, 0x3f,0x3f,0x00, 0x3f,0x3f,0x2a,
    0x15,0x15,0x15, 0x15,0x15,0x3f, 0x15,0x3f,0x15, 0x15,0x3f,0x3f,
    0x3f,0x15,0x15, 0x3f,0x15,0x3f, 0x3f,0x3f,0x15, 0x3f,0x3f,0x3f
};

const static uint8_t actl[] __not_in_flash("actl") = {
    0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x14, 0x07,
    0x38, 0x39, 0x3a, 0x3b, 0x3c, 0x3d, 0x3e, 0x3f,
    0x0c, 0x00, 0x0f, 0x08 };

const static uint8_t sequ[] __not_in_flash("sequ") = { 0x00, 0x03, 0x00, 0x02 };

const static uint8_t grdc[] __not_in_flash("grdc") = {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x0e, 0x0f, 0xff };

const static uint8_t crtc[] __not_in_flash("crtc") = {
    0x5f, 0x4f, 0x50, 0x82, 0x55, 0x81, 0xbf, 0x1f,
    0x00, 0x4f, 0x0d, 0x0e, 0x00, 0x00, 0x00, 0x00,
    0x9c, 0x8e, 0x8f, 0x28, 0x1f, 0x96, 0xb9, 0xa3,
    0xff };

const static uint8_t vgafont16[256 * 16] = {
 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x7e, 0x81, 0xa5, 0x81, 0x81, 0xbd, 0x99, 0x81, 0x81, 0x7e, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x7e, 0xff, 0xdb, 0xff, 0xff, 0xc3, 0xe7, 0xff, 0xff, 0x7e, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x6c, 0xfe, 0xfe, 0xfe, 0xfe, 0x7c, 0x38, 0x10, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x10, 0x38, 0x7c, 0xfe, 0x7c, 0x38, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x18, 0x3c, 0x3c, 0xe7, 0xe7, 0xe7, 0x18, 0x18, 0x3c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x18, 0x3c, 0x7e, 0xff, 0xff, 0x7e, 0x18, 0x18, 0x3c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x18, 0x3c, 0x3c, 0x18, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xe7, 0xc3, 0xc3, 0xe7, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x3c, 0x66, 0x42, 0x42, 0x66, 0x3c, 0x00, 0x00, 0x00, 0x00, 0x00,
 0xff, 0xff, 0xff, 0xff, 0xff, 0xc3, 0x99, 0xbd, 0xbd, 0x99, 0xc3, 0xff, 0xff, 0xff, 0xff, 0xff,
 0x00, 0x00, 0x1e, 0x0e, 0x1a, 0x32, 0x78, 0xcc, 0xcc, 0xcc, 0xcc, 0x78, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x3c, 0x66, 0x66, 0x66, 0x66, 0x3c, 0x18, 0x7e, 0x18, 0x18, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x3f, 0x33, 0x3f, 0x30, 0x30, 0x30, 0x30, 0x70, 0xf0, 0xe0, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x7f, 0x63, 0x7f, 0x63, 0x63, 0x63, 0x63, 0x67, 0xe7, 0xe6, 0xc0, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x18, 0x18, 0xdb, 0x3c, 0xe7, 0x3c, 0xdb, 0x18, 0x18, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x80, 0xc0, 0xe0, 0xf0, 0xf8, 0xfe, 0xf8, 0xf0, 0xe0, 0xc0, 0x80, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x02, 0x06, 0x0e, 0x1e, 0x3e, 0xfe, 0x3e, 0x1e, 0x0e, 0x06, 0x02, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x18, 0x3c, 0x7e, 0x18, 0x18, 0x18, 0x7e, 0x3c, 0x18, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x00, 0x66, 0x66, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x7f, 0xdb, 0xdb, 0xdb, 0x7b, 0x1b, 0x1b, 0x1b, 0x1b, 0x1b, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x7c, 0xc6, 0x60, 0x38, 0x6c, 0xc6, 0xc6, 0x6c, 0x38, 0x0c, 0xc6, 0x7c, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xfe, 0xfe, 0xfe, 0xfe, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x18, 0x3c, 0x7e, 0x18, 0x18, 0x18, 0x7e, 0x3c, 0x18, 0x7e, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x18, 0x3c, 0x7e, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x7e, 0x3c, 0x18, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x18, 0x0c, 0xfe, 0x0c, 0x18, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x30, 0x60, 0xfe, 0x60, 0x30, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xc0, 0xc0, 0xc0, 0xfe, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x24, 0x66, 0xff, 0x66, 0x24, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x10, 0x38, 0x38, 0x7c, 0x7c, 0xfe, 0xfe, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0xfe, 0xfe, 0x7c, 0x7c, 0x38, 0x38, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x18, 0x3c, 0x3c, 0x3c, 0x18, 0x18, 0x18, 0x00, 0x18, 0x18, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x66, 0x66, 0x66, 0x24, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x6c, 0x6c, 0xfe, 0x6c, 0x6c, 0x6c, 0xfe, 0x6c, 0x6c, 0x00, 0x00, 0x00, 0x00,
 0x18, 0x18, 0x7c, 0xc6, 0xc2, 0xc0, 0x7c, 0x06, 0x06, 0x86, 0xc6, 0x7c, 0x18, 0x18, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0xc2, 0xc6, 0x0c, 0x18, 0x30, 0x60, 0xc6, 0x86, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x38, 0x6c, 0x6c, 0x38, 0x76, 0xdc, 0xcc, 0xcc, 0xcc, 0x76, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x30, 0x30, 0x30, 0x60, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x0c, 0x18, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x18, 0x0c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x30, 0x18, 0x0c, 0x0c, 0x0c, 0x0c, 0x0c, 0x0c, 0x18, 0x30, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x66, 0x3c, 0xff, 0x3c, 0x66, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x18, 0x18, 0x7e, 0x18, 0x18, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x18, 0x18, 0x18, 0x30, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xfe, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x18, 0x18, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x02, 0x06, 0x0c, 0x18, 0x30, 0x60, 0xc0, 0x80, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x3c, 0x66, 0xc3, 0xc3, 0xdb, 0xdb, 0xc3, 0xc3, 0x66, 0x3c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x18, 0x38, 0x78, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x7e, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x7c, 0xc6, 0x06, 0x0c, 0x18, 0x30, 0x60, 0xc0, 0xc6, 0xfe, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x7c, 0xc6, 0x06, 0x06, 0x3c, 0x06, 0x06, 0x06, 0xc6, 0x7c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x0c, 0x1c, 0x3c, 0x6c, 0xcc, 0xfe, 0x0c, 0x0c, 0x0c, 0x1e, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0xfe, 0xc0, 0xc0, 0xc0, 0xfc, 0x06, 0x06, 0x06, 0xc6, 0x7c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x38, 0x60, 0xc0, 0xc0, 0xfc, 0xc6, 0xc6, 0xc6, 0xc6, 0x7c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0xfe, 0xc6, 0x06, 0x06, 0x0c, 0x18, 0x30, 0x30, 0x30, 0x30, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x7c, 0xc6, 0xc6, 0xc6, 0x7c, 0xc6, 0xc6, 0xc6, 0xc6, 0x7c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x7c, 0xc6, 0xc6, 0xc6, 0x7e, 0x06, 0x06, 0x06, 0x0c, 0x78, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x18, 0x18, 0x00, 0x00, 0x00, 0x18, 0x18, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x18, 0x18, 0x00, 0x00, 0x00, 0x18, 0x18, 0x30, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x06, 0x0c, 0x18, 0x30, 0x60, 0x30, 0x18, 0x0c, 0x06, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x7e, 0x00, 0x00, 0x7e, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x60, 0x30, 0x18, 0x0c, 0x06, 0x0c, 0x18, 0x30, 0x60, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x7c, 0xc6, 0xc6, 0x0c, 0x18, 0x18, 0x18, 0x00, 0x18, 0x18, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x7c, 0xc6, 0xc6, 0xde, 0xde, 0xde, 0xdc, 0xc0, 0x7c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x10, 0x38, 0x6c, 0xc6, 0xc6, 0xfe, 0xc6, 0xc6, 0xc6, 0xc6, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0xfc, 0x66, 0x66, 0x66, 0x7c, 0x66, 0x66, 0x66, 0x66, 0xfc, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x3c, 0x66, 0xc2, 0xc0, 0xc0, 0xc0, 0xc0, 0xc2, 0x66, 0x3c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0xf8, 0x6c, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x6c, 0xf8, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0xfe, 0x66, 0x62, 0x68, 0x78, 0x68, 0x60, 0x62, 0x66, 0xfe, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0xfe, 0x66, 0x62, 0x68, 0x78, 0x68, 0x60, 0x60, 0x60, 0xf0, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x3c, 0x66, 0xc2, 0xc0, 0xc0, 0xde, 0xc6, 0xc6, 0x66, 0x3a, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0xc6, 0xc6, 0xc6, 0xc6, 0xfe, 0xc6, 0xc6, 0xc6, 0xc6, 0xc6, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x3c, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x3c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x1e, 0x0c, 0x0c, 0x0c, 0x0c, 0x0c, 0xcc, 0xcc, 0xcc, 0x78, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0xe6, 0x66, 0x66, 0x6c, 0x78, 0x78, 0x6c, 0x66, 0x66, 0xe6, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0xf0, 0x60, 0x60, 0x60, 0x60, 0x60, 0x60, 0x62, 0x66, 0xfe, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0xc3, 0xe7, 0xff, 0xff, 0xdb, 0xc3, 0xc3, 0xc3, 0xc3, 0xc3, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0xc6, 0xe6, 0xf6, 0xfe, 0xde, 0xce, 0xc6, 0xc6, 0xc6, 0xc6, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x7c, 0xc6, 0xc6, 0xc6, 0xc6, 0xc6, 0xc6, 0xc6, 0xc6, 0x7c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0xfc, 0x66, 0x66, 0x66, 0x7c, 0x60, 0x60, 0x60, 0x60, 0xf0, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x7c, 0xc6, 0xc6, 0xc6, 0xc6, 0xc6, 0xc6, 0xd6, 0xde, 0x7c, 0x0c, 0x0e, 0x00, 0x00,
 0x00, 0x00, 0xfc, 0x66, 0x66, 0x66, 0x7c, 0x6c, 0x66, 0x66, 0x66, 0xe6, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x7c, 0xc6, 0xc6, 0x60, 0x38, 0x0c, 0x06, 0xc6, 0xc6, 0x7c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0xff, 0xdb, 0x99, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x3c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0xc6, 0xc6, 0xc6, 0xc6, 0xc6, 0xc6, 0xc6, 0xc6, 0xc6, 0x7c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0xc3, 0xc3, 0xc3, 0xc3, 0xc3, 0xc3, 0xc3, 0x66, 0x3c, 0x18, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0xc3, 0xc3, 0xc3, 0xc3, 0xc3, 0xdb, 0xdb, 0xff, 0x66, 0x66, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0xc3, 0xc3, 0x66, 0x3c, 0x18, 0x18, 0x3c, 0x66, 0xc3, 0xc3, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0xc3, 0xc3, 0xc3, 0x66, 0x3c, 0x18, 0x18, 0x18, 0x18, 0x3c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0xff, 0xc3, 0x86, 0x0c, 0x18, 0x30, 0x60, 0xc1, 0xc3, 0xff, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x3c, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x3c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x80, 0xc0, 0xe0, 0x70, 0x38, 0x1c, 0x0e, 0x06, 0x02, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x3c, 0x0c, 0x0c, 0x0c, 0x0c, 0x0c, 0x0c, 0x0c, 0x0c, 0x3c, 0x00, 0x00, 0x00, 0x00,
 0x10, 0x38, 0x6c, 0xc6, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0x00, 0x00,
 0x30, 0x30, 0x18, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x78, 0x0c, 0x7c, 0xcc, 0xcc, 0xcc, 0x76, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0xe0, 0x60, 0x60, 0x78, 0x6c, 0x66, 0x66, 0x66, 0x66, 0x7c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x7c, 0xc6, 0xc0, 0xc0, 0xc0, 0xc6, 0x7c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x1c, 0x0c, 0x0c, 0x3c, 0x6c, 0xcc, 0xcc, 0xcc, 0xcc, 0x76, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x7c, 0xc6, 0xfe, 0xc0, 0xc0, 0xc6, 0x7c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x38, 0x6c, 0x64, 0x60, 0xf0, 0x60, 0x60, 0x60, 0x60, 0xf0, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x76, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0x7c, 0x0c, 0xcc, 0x78, 0x00,
 0x00, 0x00, 0xe0, 0x60, 0x60, 0x6c, 0x76, 0x66, 0x66, 0x66, 0x66, 0xe6, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x18, 0x18, 0x00, 0x38, 0x18, 0x18, 0x18, 0x18, 0x18, 0x3c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x06, 0x06, 0x00, 0x0e, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x66, 0x66, 0x3c, 0x00,
 0x00, 0x00, 0xe0, 0x60, 0x60, 0x66, 0x6c, 0x78, 0x78, 0x6c, 0x66, 0xe6, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x38, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x3c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0xe6, 0xff, 0xdb, 0xdb, 0xdb, 0xdb, 0xdb, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0xdc, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x7c, 0xc6, 0xc6, 0xc6, 0xc6, 0xc6, 0x7c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0xdc, 0x66, 0x66, 0x66, 0x66, 0x66, 0x7c, 0x60, 0x60, 0xf0, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x76, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0x7c, 0x0c, 0x0c, 0x1e, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0xdc, 0x76, 0x66, 0x60, 0x60, 0x60, 0xf0, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x7c, 0xc6, 0x60, 0x38, 0x0c, 0xc6, 0x7c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x10, 0x30, 0x30, 0xfc, 0x30, 0x30, 0x30, 0x30, 0x36, 0x1c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0x76, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0xc3, 0xc3, 0xc3, 0xc3, 0x66, 0x3c, 0x18, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0xc3, 0xc3, 0xc3, 0xdb, 0xdb, 0xff, 0x66, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0xc3, 0x66, 0x3c, 0x18, 0x3c, 0x66, 0xc3, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0xc6, 0xc6, 0xc6, 0xc6, 0xc6, 0xc6, 0x7e, 0x06, 0x0c, 0xf8, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0xfe, 0xcc, 0x18, 0x30, 0x60, 0xc6, 0xfe, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x0e, 0x18, 0x18, 0x18, 0x70, 0x18, 0x18, 0x18, 0x18, 0x0e, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x18, 0x18, 0x18, 0x18, 0x00, 0x18, 0x18, 0x18, 0x18, 0x18, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x70, 0x18, 0x18, 0x18, 0x0e, 0x18, 0x18, 0x18, 0x18, 0x70, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x76, 0xdc, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x10, 0x38, 0x6c, 0xc6, 0xc6, 0xc6, 0xfe, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x3c, 0x66, 0xc2, 0xc0, 0xc0, 0xc0, 0xc2, 0x66, 0x3c, 0x0c, 0x06, 0x7c, 0x00, 0x00,
 0x00, 0x00, 0xcc, 0x00, 0x00, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0x76, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x0c, 0x18, 0x30, 0x00, 0x7c, 0xc6, 0xfe, 0xc0, 0xc0, 0xc6, 0x7c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x10, 0x38, 0x6c, 0x00, 0x78, 0x0c, 0x7c, 0xcc, 0xcc, 0xcc, 0x76, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0xcc, 0x00, 0x00, 0x78, 0x0c, 0x7c, 0xcc, 0xcc, 0xcc, 0x76, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x60, 0x30, 0x18, 0x00, 0x78, 0x0c, 0x7c, 0xcc, 0xcc, 0xcc, 0x76, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x38, 0x6c, 0x38, 0x00, 0x78, 0x0c, 0x7c, 0xcc, 0xcc, 0xcc, 0x76, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x3c, 0x66, 0x60, 0x60, 0x66, 0x3c, 0x0c, 0x06, 0x3c, 0x00, 0x00, 0x00,
 0x00, 0x10, 0x38, 0x6c, 0x00, 0x7c, 0xc6, 0xfe, 0xc0, 0xc0, 0xc6, 0x7c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0xc6, 0x00, 0x00, 0x7c, 0xc6, 0xfe, 0xc0, 0xc0, 0xc6, 0x7c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x60, 0x30, 0x18, 0x00, 0x7c, 0xc6, 0xfe, 0xc0, 0xc0, 0xc6, 0x7c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x66, 0x00, 0x00, 0x38, 0x18, 0x18, 0x18, 0x18, 0x18, 0x3c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x18, 0x3c, 0x66, 0x00, 0x38, 0x18, 0x18, 0x18, 0x18, 0x18, 0x3c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x60, 0x30, 0x18, 0x00, 0x38, 0x18, 0x18, 0x18, 0x18, 0x18, 0x3c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0xc6, 0x00, 0x10, 0x38, 0x6c, 0xc6, 0xc6, 0xfe, 0xc6, 0xc6, 0xc6, 0x00, 0x00, 0x00, 0x00,
 0x38, 0x6c, 0x38, 0x00, 0x38, 0x6c, 0xc6, 0xc6, 0xfe, 0xc6, 0xc6, 0xc6, 0x00, 0x00, 0x00, 0x00,
 0x18, 0x30, 0x60, 0x00, 0xfe, 0x66, 0x60, 0x7c, 0x60, 0x60, 0x66, 0xfe, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x6e, 0x3b, 0x1b, 0x7e, 0xd8, 0xdc, 0x77, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x3e, 0x6c, 0xcc, 0xcc, 0xfe, 0xcc, 0xcc, 0xcc, 0xcc, 0xce, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x10, 0x38, 0x6c, 0x00, 0x7c, 0xc6, 0xc6, 0xc6, 0xc6, 0xc6, 0x7c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0xc6, 0x00, 0x00, 0x7c, 0xc6, 0xc6, 0xc6, 0xc6, 0xc6, 0x7c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x60, 0x30, 0x18, 0x00, 0x7c, 0xc6, 0xc6, 0xc6, 0xc6, 0xc6, 0x7c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x30, 0x78, 0xcc, 0x00, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0x76, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x60, 0x30, 0x18, 0x00, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0x76, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0xc6, 0x00, 0x00, 0xc6, 0xc6, 0xc6, 0xc6, 0xc6, 0xc6, 0x7e, 0x06, 0x0c, 0x78, 0x00,
 0x00, 0xc6, 0x00, 0x7c, 0xc6, 0xc6, 0xc6, 0xc6, 0xc6, 0xc6, 0xc6, 0x7c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0xc6, 0x00, 0xc6, 0xc6, 0xc6, 0xc6, 0xc6, 0xc6, 0xc6, 0xc6, 0x7c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x18, 0x18, 0x7e, 0xc3, 0xc0, 0xc0, 0xc0, 0xc3, 0x7e, 0x18, 0x18, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x38, 0x6c, 0x64, 0x60, 0xf0, 0x60, 0x60, 0x60, 0x60, 0xe6, 0xfc, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0xc3, 0x66, 0x3c, 0x18, 0xff, 0x18, 0xff, 0x18, 0x18, 0x18, 0x00, 0x00, 0x00, 0x00,
 0x00, 0xfc, 0x66, 0x66, 0x7c, 0x62, 0x66, 0x6f, 0x66, 0x66, 0x66, 0xf3, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x0e, 0x1b, 0x18, 0x18, 0x18, 0x7e, 0x18, 0x18, 0x18, 0x18, 0x18, 0xd8, 0x70, 0x00, 0x00,
 0x00, 0x18, 0x30, 0x60, 0x00, 0x78, 0x0c, 0x7c, 0xcc, 0xcc, 0xcc, 0x76, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x0c, 0x18, 0x30, 0x00, 0x38, 0x18, 0x18, 0x18, 0x18, 0x18, 0x3c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x18, 0x30, 0x60, 0x00, 0x7c, 0xc6, 0xc6, 0xc6, 0xc6, 0xc6, 0x7c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x18, 0x30, 0x60, 0x00, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0x76, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x76, 0xdc, 0x00, 0xdc, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x00, 0x00, 0x00, 0x00,
 0x76, 0xdc, 0x00, 0xc6, 0xe6, 0xf6, 0xfe, 0xde, 0xce, 0xc6, 0xc6, 0xc6, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x3c, 0x6c, 0x6c, 0x3e, 0x00, 0x7e, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x38, 0x6c, 0x6c, 0x38, 0x00, 0x7c, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x30, 0x30, 0x00, 0x30, 0x30, 0x60, 0xc0, 0xc6, 0xc6, 0x7c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xfe, 0xc0, 0xc0, 0xc0, 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xfe, 0x06, 0x06, 0x06, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0xc0, 0xc0, 0xc2, 0xc6, 0xcc, 0x18, 0x30, 0x60, 0xce, 0x9b, 0x06, 0x0c, 0x1f, 0x00, 0x00,
 0x00, 0xc0, 0xc0, 0xc2, 0xc6, 0xcc, 0x18, 0x30, 0x66, 0xce, 0x96, 0x3e, 0x06, 0x06, 0x00, 0x00,
 0x00, 0x00, 0x18, 0x18, 0x00, 0x18, 0x18, 0x18, 0x3c, 0x3c, 0x3c, 0x18, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x36, 0x6c, 0xd8, 0x6c, 0x36, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0xd8, 0x6c, 0x36, 0x6c, 0xd8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x11, 0x44, 0x11, 0x44, 0x11, 0x44, 0x11, 0x44, 0x11, 0x44, 0x11, 0x44, 0x11, 0x44, 0x11, 0x44,
 0x55, 0xaa, 0x55, 0xaa, 0x55, 0xaa, 0x55, 0xaa, 0x55, 0xaa, 0x55, 0xaa, 0x55, 0xaa, 0x55, 0xaa,
 0xdd, 0x77, 0xdd, 0x77, 0xdd, 0x77, 0xdd, 0x77, 0xdd, 0x77, 0xdd, 0x77, 0xdd, 0x77, 0xdd, 0x77,
 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18,
 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0xf8, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18,
 0x18, 0x18, 0x18, 0x18, 0x18, 0xf8, 0x18, 0xf8, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18,
 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0xf6, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xfe, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36,
 0x00, 0x00, 0x00, 0x00, 0x00, 0xf8, 0x18, 0xf8, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18,
 0x36, 0x36, 0x36, 0x36, 0x36, 0xf6, 0x06, 0xf6, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36,
 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36,
 0x00, 0x00, 0x00, 0x00, 0x00, 0xfe, 0x06, 0xf6, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36,
 0x36, 0x36, 0x36, 0x36, 0x36, 0xf6, 0x06, 0xfe, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0xfe, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x18, 0x18, 0x18, 0x18, 0x18, 0xf8, 0x18, 0xf8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xf8, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18,
 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x1f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18,
 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x1f, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0xff, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18,
 0x18, 0x18, 0x18, 0x18, 0x18, 0x1f, 0x18, 0x1f, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18,
 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x37, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36,
 0x36, 0x36, 0x36, 0x36, 0x36, 0x37, 0x30, 0x3f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x3f, 0x30, 0x37, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36,
 0x36, 0x36, 0x36, 0x36, 0x36, 0xf7, 0x00, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0x00, 0xf7, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36,
 0x36, 0x36, 0x36, 0x36, 0x36, 0x37, 0x30, 0x37, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36,
 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0x00, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x36, 0x36, 0x36, 0x36, 0x36, 0xf7, 0x00, 0xf7, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36,
 0x18, 0x18, 0x18, 0x18, 0x18, 0xff, 0x00, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0x00, 0xff, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36,
 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x3f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x18, 0x18, 0x18, 0x18, 0x18, 0x1f, 0x18, 0x1f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x1f, 0x18, 0x1f, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3f, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36,
 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0xff, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36, 0x36,
 0x18, 0x18, 0x18, 0x18, 0x18, 0xff, 0x18, 0xff, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18,
 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0xf8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1f, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18,
 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
 0xf0, 0xf0, 0xf0, 0xf0, 0xf0, 0xf0, 0xf0, 0xf0, 0xf0, 0xf0, 0xf0, 0xf0, 0xf0, 0xf0, 0xf0, 0xf0,
 0x0f, 0x0f, 0x0f, 0x0f, 0x0f, 0x0f, 0x0f, 0x0f, 0x0f, 0x0f, 0x0f, 0x0f, 0x0f, 0x0f, 0x0f, 0x0f,
 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x76, 0xdc, 0xd8, 0xd8, 0xd8, 0xdc, 0x76, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x78, 0xcc, 0xcc, 0xcc, 0xd8, 0xcc, 0xc6, 0xc6, 0xc6, 0xcc, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0xfe, 0xc6, 0xc6, 0xc0, 0xc0, 0xc0, 0xc0, 0xc0, 0xc0, 0xc0, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0xfe, 0x6c, 0x6c, 0x6c, 0x6c, 0x6c, 0x6c, 0x6c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0xfe, 0xc6, 0x60, 0x30, 0x18, 0x30, 0x60, 0xc6, 0xfe, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x7e, 0xd8, 0xd8, 0xd8, 0xd8, 0xd8, 0x70, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x66, 0x66, 0x66, 0x66, 0x66, 0x7c, 0x60, 0x60, 0xc0, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x76, 0xdc, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x7e, 0x18, 0x3c, 0x66, 0x66, 0x66, 0x3c, 0x18, 0x7e, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x38, 0x6c, 0xc6, 0xc6, 0xfe, 0xc6, 0xc6, 0x6c, 0x38, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x38, 0x6c, 0xc6, 0xc6, 0xc6, 0x6c, 0x6c, 0x6c, 0x6c, 0xee, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x1e, 0x30, 0x18, 0x0c, 0x3e, 0x66, 0x66, 0x66, 0x66, 0x3c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x7e, 0xdb, 0xdb, 0xdb, 0x7e, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x03, 0x06, 0x7e, 0xdb, 0xdb, 0xf3, 0x7e, 0x60, 0xc0, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x1c, 0x30, 0x60, 0x60, 0x7c, 0x60, 0x60, 0x60, 0x30, 0x1c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x7c, 0xc6, 0xc6, 0xc6, 0xc6, 0xc6, 0xc6, 0xc6, 0xc6, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0xfe, 0x00, 0x00, 0xfe, 0x00, 0x00, 0xfe, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x18, 0x18, 0x7e, 0x18, 0x18, 0x00, 0x00, 0xff, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x30, 0x18, 0x0c, 0x06, 0x0c, 0x18, 0x30, 0x00, 0x7e, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x0c, 0x18, 0x30, 0x60, 0x30, 0x18, 0x0c, 0x00, 0x7e, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x0e, 0x1b, 0x1b, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18,
 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0xd8, 0xd8, 0xd8, 0x70, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x18, 0x18, 0x00, 0x7e, 0x00, 0x18, 0x18, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x76, 0xdc, 0x00, 0x76, 0xdc, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x38, 0x6c, 0x6c, 0x38, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x18, 0x18, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x18, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x0f, 0x0c, 0x0c, 0x0c, 0x0c, 0x0c, 0xec, 0x6c, 0x6c, 0x3c, 0x1c, 0x00, 0x00, 0x00, 0x00,
 0x00, 0xd8, 0x6c, 0x6c, 0x6c, 0x6c, 0x6c, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x70, 0xd8, 0x30, 0x60, 0xc8, 0xf8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x7c, 0x7c, 0x7c, 0x7c, 0x7c, 0x7c, 0x7c, 0x00, 0x00, 0x00, 0x00, 0x00,
 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
};

/* CGA RGBI and the IBM 256-color DAC palette from rh1tech/frank-dos. */
static void vga_cga_rgb(uint8_t *rgb, unsigned color)
{
    uint8_t intensity = (color & 8u) ? 0x15u : 0;
    rgb[0] = ((color & 4u) ? 0x2Au : 0) + intensity;
    rgb[1] = color == 6 ? 0x15u : ((color & 2u) ? 0x2Au : 0) + intensity;
    rgb[2] = ((color & 1u) ? 0x2Au : 0) + intensity;
}

static void vga_load_256_palette(uint8_t *dac)
{
    static const uint8_t gray[] = {
        0, 5, 8, 11, 14, 17, 20, 24, 28, 32, 36, 40, 45, 50, 56, 63
    };
    static const uint8_t levels[][5] = {
        {0x00,0x10,0x1F,0x2F,0x3F}, {0x1F,0x27,0x2F,0x37,0x3F}, {0x2D,0x31,0x36,0x3A,0x3F},
        {0x00,0x07,0x0E,0x15,0x1C}, {0x0E,0x11,0x15,0x18,0x1C}, {0x14,0x16,0x18,0x1A,0x1C},
        {0x00,0x04,0x08,0x0C,0x10}, {0x08,0x0A,0x0C,0x0E,0x10}, {0x0B,0x0C,0x0D,0x0F,0x10},
    };
    static const uint8_t hues[][3] = {
        {0,0,4}, {1,0,4}, {2,0,4}, {3,0,4}, {4,0,4}, {4,0,3}, {4,0,2}, {4,0,1},
        {4,0,0}, {4,1,0}, {4,2,0}, {4,3,0}, {4,4,0}, {3,4,0}, {2,4,0}, {1,4,0},
        {0,4,0}, {0,4,1}, {0,4,2}, {0,4,3}, {0,4,4}, {0,3,4}, {0,2,4}, {0,1,4},
    };

    for (unsigned i = 0; i < 16; ++i, dac += 3)
        vga_cga_rgb(dac, i);
    for (unsigned i = 0; i < sizeof(gray); ++i, dac += 3)
        dac[0] = dac[1] = dac[2] = gray[i];

    for (unsigned w = 0; w < sizeof(levels) / sizeof(levels[0]); ++w)
        for (unsigned i = 0; i < sizeof(hues) / sizeof(hues[0]); ++i)
            for (unsigned c = 0; c < 3; ++c)
                *dac++ = levels[w][hues[i][c]];

    memset(dac, 0, 8 * 3);
}

void vga_load_default_palette(VGAState *s, VGADefaultPalette palette)
{
    switch (palette) {
    case VGA_DEFAULT_PALETTE_CGA:
        /* The 200-line modes wire DAC bit 4 to CGA intensity. */
        for (unsigned i = 0; i < 64; ++i)
            vga_cga_rgb(&s->palette[3 * i], (i & 7u) | ((i & 0x10u) >> 1));
        break;
    case VGA_DEFAULT_PALETTE_MONO:
        /* Bits 3 and 4 are the video and the intensity signal of the
         * monochrome adapter: black, normal, dim (intensity alone), bright. */
        for (unsigned i = 0; i < 64; ++i) {
            const uint8_t level = ((i & 0x08u) ? 0x2a : 0) + ((i & 0x10u) ? 0x15 : 0);
            s->palette[3 * i] = s->palette[3 * i + 1] = s->palette[3 * i + 2] = level;
        }
        break;
    case VGA_DEFAULT_PALETTE_256:
        vga_load_256_palette(s->palette);
        break;
    case VGA_DEFAULT_PALETTE_EGA:
        memcpy(s->palette, pal_ega, sizeof(pal_ega));
        break;
    }
    s->pel_mask = 0xFF;
    s->palette_dirty = 1;
}

static void vga_initmode(VGAState *s)
{
    vga_load_default_palette(s, VGA_DEFAULT_PALETTE_EGA);

    for (int i = 0; i <= 0x13; i++)
        s->ar[i] = actl[i];
    s->ar[0x14] = 0;

    s->sr[0] = 0x3;
    for (int i = 0; i < 4; i++)
        s->sr[i + 1] = sequ[i];

    for (int i = 0; i <= 8; i++)
        s->gr[i] = grdc[i];

    for (int i = 0; i <= 0x18; i++)
        s->cr[i] = crtc[i];

    s->msr = 0x67;

    // clear screen
#ifdef MURM_EXT_HOST
    for (unsigned i=0;i<HOST_TEXT_BYTES;i+=2) {
        s->vga_ram[i]=0x20;
        s->vga_ram[i+1]=0x07;
    }
    nf_memset(s->vga_ram+HOST_TEXT_BYTES,0,HOST_FONT_BYTES);
    for (unsigned i=0;i<256;++i)
        for (unsigned j=0;j<16;++j)
            s->vga_ram[HOST_TEXT_BYTES+i*32+j]=vgafont16[i*16+j];
#else
#ifdef MURM_EXT_SLAVE
    // Legacy text/planes occupy only the first 256 KiB of physical SRAM.
    const int text_bytes = 256 * 1024;
#else
    const int text_bytes = s->vga_ram_size;
#endif
    for (int i = 0; i < text_bytes / 4; i++) {
        s->vga_ram[i * 4] = 0x20;
        s->vga_ram[i * 4 + 1] = 0x07;
    }

    // load font
    for (int i = 0; i < 256; i++) {
        for (int j = 0; j < 16; j++) {
            s->vga_ram[i * 32 * 4 + j * 4 + 2] = vgafont16[i * 16 + j];
        }
    }

#endif /* MURM_EXT_HOST */
    s->ar_index = 0x20;
}

void vga_hercules_reset(VGAState *s, const uint8_t *font)
{
    s->hercules_config = 0;
    s->cga_mode_control = 0;        /* no video until the BIOS sets the mode */
    s->msr = 0;                     /* no colour ports, now and later */
    s->sr[VGA_SEQ_PLANE_WRITE] = 0x03;
    s->sr[VGA_SEQ_CHARACTER_MAP] = 0;
    s->sr[VGA_SEQ_MEMORY_MODE] = VGA_SR04_EXT_MEM;
    memset(s->gr, 0, sizeof(s->gr));
    s->gr[VGA_GFX_MODE] = 0x10;     /* odd/even */
    s->gr[VGA_GFX_MISC] = 0x0a;     /* B0000-B7FFF */
    s->gr[VGA_GFX_BIT_MASK] = 0xff;
    s->ar[0x10] = 0x0a;             /* monochrome text, blinking */
    s->cr[0x14] = 0x0d;             /* underline in the last line */
    for (unsigned ch = 0; ch < 256; ++ch)
        for (unsigned y = 0; y < 14; ++y)
            s->vga_ram[(ch * 32u + y) * 4u + 2u] = font[ch * 14u + y];
}

void vga_tga_reset(VGAState *s)
{
    s->cga_mode_control = 0;        /* no video until the BIOS sets the mode */
    s->cga_color_select = 0;
    s->tga_mode = 0;
    s->tga_pages = 0x3f;
    s->msr = MSR_COLOR_EMULATION;   /* no monochrome ports, now and later */
    /* B8000-BFFFF, one byte an access: the rest of the way of a byte does not
     * matter. */
    s->sr[VGA_SEQ_MEMORY_MODE] = VGA_SR04_EXT_MEM;
    memset(s->gr, 0, sizeof(s->gr));
    s->gr[VGA_GFX_MISC] = 0x0e;
    memset(s->ar, 0, sizeof(s->ar));
    for (unsigned i = 0; i < 16; ++i)
        s->ar[i] = i;
    s->ar[0x12] = 0x0f;
    s->ar_index = 0;
}

//=============================================================================
// Accessor functions for hardware VGA driver integration
//=============================================================================

/* The modes as below, from 3D8h. Not asked for a scanline. */
static __attribute__((noinline)) int vga_tga_mode(const VGAState *s)
{
    return !(s->cga_mode_control & TGA_MODE_VIDEO) ? 0 :
           s->cga_mode_control & TGA_MODE_GRAPHICS ? 2 : 1;
}

static int HERCULES_CODE(vga_hercules_mode)(const VGAState *s)
{
    return !(s->cga_mode_control & HERC_MODE_VIDEO) ? 0 :
           s->cga_mode_control & HERC_MODE_GRAPHICS ? 2 : 1;
}

static int HERCULES_CODE(vga_hercules_graphics_mode)(const VGAState *s, int *width, int *height)
{
    if (vga_hercules_mode(s) != 2) return 0;
    if (width)  *width  = vga_hercules_columns(s) * 16;
    if (height) *height = s->cr[0x06] * ((s->cr[0x09] & 0x1f) + 1);
    return 11;
}

// Visible columns are derived from CRTC Horizontal Display End (index 0x01).
// In text modes this is 39 (40 cols) or 79 (80 cols).
int __time_critical_func(vga_get_text_cols)(VGAState *s) {
    if (!s) return 80;
    if (s->cga_text_cols) return s->cga_text_cols;
    int cols = (int)s->cr[0x01] + 1;
    if (cols == 40 || cols == 80) return cols;
    // Fallback: clamp to sane values
    return (cols < 60) ? 40 : 80;
}

/* Get current VGA mode: 0=blank, 1=text, 2=graphics */
int __not_in_flash("vga_get_mode") vga_get_mode(VGAState *s)
{
    if (s->cga_text_cols) return 1;
    if (video_profile_has_6845())
        return video_profile_is_tga() ? vga_tga_mode(s) : vga_hercules_mode(s);
    if (!(s->ar_index & 0x20)) {
        return 0;  // blank
    } else if (s->gr[0x06] & 1) {
        return 2;  // graphics
    } else {
        return 1;  // text
    }
}

/* Get VGA start address (for scrolling) */
uint16_t vga_get_start_addr(VGAState *s)
{
    return (s->cr[0x0c] << 8) | s->cr[0x0d];
}

/* Get VGA panning (horizontal pixel scrolling, 0-7) */
uint8_t vga_get_panning(VGAState *s)
{
    return s->ar[0x13] & 0x0F;
}

/* Get cursor info for external VGA drivers */
void __time_critical_func(vga_get_cursor_info)(VGAState *s, int *x, int *y, int *start, int *end, int *visible)
{
    if (!s) {
        if (x) *x = 0;
        if (y) *y = 0;
        if (start) *start = 0;
        if (end) *end = 0;
        if (visible) *visible = 0;
        return;
    }

    // Get cursor offset from CRT registers (0x0E=high, 0x0F=low)
    uint16_t cursor_pos = (s->cr[0x0e] << 8) | s->cr[0x0f];
    uint16_t start_addr = (s->cr[0x0c] << 8) | s->cr[0x0d];
    int cursor_offset = cursor_pos - start_addr;  // Relative to visible screen

    // Calculate x, y from offset
    int width = s->cga_text_cols ? s->cga_text_cols : (s->cr[0x01] + 1);
    if (width <= 0) width = 80;

    if (x) *x = cursor_offset % width;
    if (y) *y = cursor_offset / width;
    if (start) *start = s->cr[0x0a] & 0x1f;
    if (end) *end = s->cr[0x0b] & 0x1f;

    // Cursor is hidden if start > end or if cursor disable bit is set
    if (visible) *visible = !((s->cr[0x0a] & 0x20) || ((s->cr[0x0a] & 0x1f) > (s->cr[0x0b] & 0x1f)));
}

/* Legacy cursor function (for compatibility) */
void vga_get_cursor(VGAState *s, int *x, int *y, int *start, int *end)
{
    vga_get_cursor_info(s, x, y, start, end, NULL);
}

/* Get pointer to VGA DAC palette (768 bytes: 256 colors × 3 RGB values, each 0-63) */
const uint8_t* __time_critical_func(vga_get_palette)(VGAState *s)
{
    return s->palette;
}

/* Check if palette was modified since last call (clears the flag) */
int __time_critical_func(vga_is_palette_dirty)(VGAState *s)
{
    int dirty = s->palette_dirty;
    s->palette_dirty = 0;
    return dirty;
}

/* Get EGA 16-color palette (applies AC palette register indirection)
 * Fills palette16 with 16 entries of RGB triplets (48 bytes total)
 */
void __time_critical_func(vga_get_palette16)(VGAState *s, uint8_t *palette16)
{
    for (int i = 0; i < 16; i++) {
        int v = s->ar[i & s->ar[0x12]];  // AC12h: color plane enable
        if (s->ar[0x10] & 0x80)
            v = ((s->ar[0x14] & 0xf) << 4) | (v & 0xf);
        else
            v = ((s->ar[0x14] & 0xc) << 4) | (v & 0x3f);
        v = v * 3;
        palette16[i * 3 + 0] = s->palette[v + 0];  // R
        palette16[i * 3 + 1] = s->palette[v + 1];  // G
        palette16[i * 3 + 2] = s->palette[v + 2];  // B
    }
}

/* Lines of a 400- or 480-line picture before the vertical blanking.
 * It normally begins below the picture. A program can move it up to hide the
 * lines it uses for something else: The Incredible Machine shows 400 lines of
 * mode 12h and keeps its second page in the memory right below them.
 * The blanking begins after line VBS and lasts until the low 7 bits of the
 * line number equal VBE. Pictures of fewer lines are scaled by their height,
 * and are left alone. Asked once a frame: from flash. */
static __attribute__((noinline)) int vga_unblanked_lines(const VGAState *s, int h)
{
    if (h <= 350 || video_profile_is_ega() || video_profile_is_mcga()) return h;
    const int start = s->cr[0x15] | ((s->cr[0x07] & 0x08) << 5) |
                      ((s->cr[0x09] & 0x20) << 4);
    if (start < 350 || start + 1 >= h) return h;
    const int len = (s->cr[0x16] - start) & 0x7f;
    /* It ends before the picture does: the lines after it are shown. */
    if (start + (len ? len : 0x80) < h) return h;
    return start + 1;
}

/* Get detailed graphics mode information for hardware rendering
 * Returns: 0=text, 1=CGA 4-color, 2=EGA 16-color, 3=VGA 256-color (mode 13h),
 *          4=CGA 2-color, 5=Mode X (VGA 256-color planar unchained),
 *          7=VBE packed 8bpp, 8=VGA/MCGA 640x480x2, 9=VBE 800x600x4 planar,
 *          10=VBE 320x200 packed direct colour (15/16/24bpp),
 *          11=Hercules 720x348x2
 * Also fills in width, height if pointers are non-NULL
 */
int __time_critical_func(vga_get_graphics_mode)(VGAState *s, int *width, int *height)
{
    if (video_profile_is_hercules())
        return vga_hercules_graphics_mode(s, width, height);

    // Check if display is enabled
    if (!(s->ar_index & 0x20)) {
        return 0;  // blank/text
    }

    // Check if graphics mode
    if (!(s->gr[0x06] & 1)) {
        return 0;  // text mode
    }

    // Hardware-renderer fast paths for VBE modes.
    if (video_profile_has_vbe() && vbe_enabled(s)) {
        if (width)  *width  = s->vbe_regs[VBE_DISPI_INDEX_XRES];
        if (height) *height = s->vbe_regs[VBE_DISPI_INDEX_YRES];
        if (s->vbe_regs[VBE_DISPI_INDEX_BPP] == 8)
            return 7;  // VBE packed 8bpp
        if (s->vbe_regs[VBE_DISPI_INDEX_BPP] == 4)
            return 9;  // VBE planar 4bpp
#if !defined(MURM_EXT_HOST) && !defined(MURM_EXT_SLAVE)
        if (s->vbe_regs[VBE_DISPI_INDEX_XRES] == 320 &&
            s->vbe_regs[VBE_DISPI_INDEX_YRES] == 200 &&
            (s->vbe_regs[VBE_DISPI_INDEX_BPP] == 15 ||
             s->vbe_regs[VBE_DISPI_INDEX_BPP] == 16 ||
             s->vbe_regs[VBE_DISPI_INDEX_BPP] == 24))
            return 10; // VBE 10Dh/10Eh/10Fh packed direct colour
#endif
    }

    // Get shift_control to determine graphics mode type
    int shift_control = (s->gr[0x05] >> 5) & 3;

    // Calculate dimensions
    int w = (s->cr[0x01] + 1) * 8;
    int h = s->cr[0x12] |
        ((s->cr[0x07] & 0x02) << 7) |
        ((s->cr[0x07] & 0x40) << 3);
    h++;

    // Handle double-scan and multi-scan for height calculation
    int double_scan = (s->cr[0x09] >> 7);
    int multi_scan = 1;
    if (shift_control != 1) {
        multi_scan = (((s->cr[0x09] & 0x1f) + 1) << double_scan);
    }
    if (multi_scan > 1) {
        h = (h + multi_scan - 1) / multi_scan;
    } else {
        h = vga_unblanked_lines(s, h);
    }

    // For VGA 256-color mode (shift_control == 2), CRTC width is doubled.
    if (shift_control == 2) {
        w = w / 2;
    }

    if (width)  *width  = w;
    if (height) *height = h;

    // -----------------------------------------------------------------------
    // Mode X detection — check SR[4] BEFORE shift_control.
    //
    // Wolf3D calls VGAWRITEMODE(0/1/2) constantly, overwriting GR[5] bits 5-6
    // (shift_control). SR[4] is set once by VL_DePlaneVGA and never changed.
    //   VL_DePlaneVGA: SR[4] = (old & ~8) | 4  →  chain4=0 (bit3), seq=1 (bit2)
    // -----------------------------------------------------------------------
    int rv;
    if (!video_profile_is_ega() && !video_profile_is_mcga() &&
        !(s->sr[VGA_SEQ_MEMORY_MODE] & VGA_SR04_CHN_4M) &&   /* chain4 OFF */
         (s->sr[VGA_SEQ_MEMORY_MODE] & VGA_SR04_SEQ_MODE) &&  /* sequential ON */
         (s->ar[0x10] & 0x40)) {                              /* 8-bit DAC color */
        // Four 8-bit pixels per CRTC character clock, even while GR[5]
        // is temporarily changed by a guest switching write modes.
        if (width) *width = (s->cr[0x01] + 1) * 4;
        rv = 5;  // Mode X
    } else
    if (shift_control == 0) {
        /* SeaBIOS may leave the Bochs DISPI enable state out of the host fast
         * path after programming a standard planar mode.  Recognise VBE 102h
         * from the actual VGA register geometry as well, so physical timing
         * selection is BIOS-independent. */
        if (w == 800 && h == 600 &&
            !(s->sr[VGA_SEQ_MEMORY_MODE] & VGA_SR04_CHN_4M))
            rv = 9;
        else if (s->sr[VGA_SEQ_PLANE_WRITE] == 0x01 && w >= 640 && h >= 480)
            rv = 8;  // VGA/MCGA mode 11h: packed one-plane monochrome
        else if ((s->gr[0x06] & 0x0C) == 0x0C && w >= 640)
            rv = 4;  // CGA 2-color
        else if (!(s->cr[0x17] & 0x01) && w >= 640)
            rv = 4;  // CGA 2-color
        else
            rv = 2;  // EGA planar 16-color
    } else if (shift_control == 1) {
        rv = (w >= 640) ? 4 : 1;  // CGA 2- or 4-color
    } else {
        rv = 3;  // Mode 13h chain4 256-color
    }

    return rv;
}

/* Get VGA line offset (bytes per scanline in video memory)
 * For EGA planar mode, this is the number of uint32_t words per line
 */
int __time_critical_func(vga_get_line_offset)(VGAState *s)
{
    if (s->cga_text_cols) return s->cga_text_cols / 2;
    // cr[0x13] is the line offset in words (2 bytes each)
    // For planar mode, each "word" is a 32-bit value (4 planes packed)
    return s->cr[0x13];
}

/* Get Line Compare register (scanline where video address resets to 0) */
int vga_get_line_compare(VGAState *s)
{
    int lc = s->cr[0x18] |
             ((s->cr[0x07] & 0x10) << 4) |
             ((s->cr[0x09] & 0x40) << 3);
    return lc;
}

/* Check if VGA is in Vertical Retrace */
bool __not_in_flash_func(vga_in_retrace)(VGAState *s)
{
    return (vga_read_status1(s) & ST01_V_RETRACE) != 0;
}

/* Get cursor blink phase (1 = visible, 0 = hidden during blink)
 * Also updates the blink state based on time for hardware VGA drivers
 * that don't use vga_display_update_text */
int __time_critical_func(vga_get_cursor_blink_phase)(VGAState *s)
{
    uint32_t now = get_uticks();
    if (after_eq(now, s->cursor_blink_time)) {
        s->cursor_blink_time = now + 133333;  // ~3.75 Hz blink rate
        s->cursor_visible_phase = !s->cursor_visible_phase;
    }
    return s->cursor_visible_phase;
}

/* Get character cell height (from CRT register 0x09 max scan line + 1)
 * Typically 8 for CGA-style modes or 16 for VGA text mode */
int __time_critical_func(vga_get_char_height)(VGAState *s)
{
    if (!s) return 16;
    if (s->cga_text_cols) return 8;
    int cheight = (s->cr[0x09] & 0x1f) + 1;
    if (cheight <= 0) cheight = 16;
    return cheight;
}

/* Get pointer to font data for character `ch` in font bank A (SR3 bits 1:0,5:4).
 * Returns a pointer into vga_ram plane 2, stride = 4 bytes between rows.
 * `cheight` rows are valid starting from the returned pointer.
 * Returns NULL if vga_state is NULL.
 */
const uint8_t * __time_critical_func(vga_get_font_ptr)(VGAState *s, uint8_t ch, int attr_bit3)
{
    if (!s) return NULL;
    /* SR3 font select: same decode as vga_text_refresh */
    uint32_t v = s->sr[0x3];
    int bank = attr_bit3 & 1;
    uint32_t slot;
    if (bank == 0)
        slot = (((v >> 4) & 1) | ((v << 1) & 6));   /* font A */
    else
        slot = (((v >> 5) & 1) | ((v >> 1) & 6));   /* font B */
    /* Each slot is 8192 uint32_t words = 8192*4 bytes. Plane 2 byte = offset+2. */
#ifdef MURM_EXT_HOST
    return s->vga_ram + HOST_TEXT_BYTES + slot * 8192u + (uint32_t)ch * 32u;
#else
    return s->vga_ram + slot * 8192 * 4 + 2 + (uint32_t)ch * 32 * 4;
#endif
}
