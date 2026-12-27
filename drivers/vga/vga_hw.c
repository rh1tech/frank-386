/**
 * murm-286 - i386 PC Emulator for RP2350
 *
 * VGA Driver - based on pico-286's vga-nextgen by xrip.
 * Reads directly from emulator VRAM and renders text/graphics on-the-fly.
 *
 * Copyright (c) 2026 Mikhail Matveev <xtreme@rh1.tech>
 * SPDX-License-Identifier: MIT
 */

#pragma GCC optimize("Ofast")

#include "../../src/video_profile.h"
#include "../../src/vbe_truecolor.h"
#include "../../src/vbe_indexed.h"
#include "../video_timing.h"
#include "../../src/compat/frank/scanout.h"
#include "../../src/compat/frank/text_overlay.h"
#include "vga_hw.h"
#include "vga_text_attr.h"
#include "vga_osd.h"
#include "vga_tga.h"
#include "font8x16.h"
#include "font8x8.h"
#include "debug.h"
#include "board_config.h"
#include "tsr_callback.h"
#if defined(M2P2_HSTX_AUDIO)
#include "hstx_video.h"
#include "hstx_audio.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hardware/clocks.h"
#include "hardware/dma.h"
#include "hardware/gpio.h"
#include "hardware/irq.h"
#include "hardware/pio.h"
#include "hardware/sync.h"
#include "hardware/timer.h"
#include "hardware/vreg.h"
#include "pico/time.h"
#include <arm_acle.h>
#include "../../drivers/psram/psram_init.h"

bool SELECT_VGA = false;
static bool boot_output_forced = false;
extern bool required_to_repair_text_pal;

// ============================================================================
// PIO Program
// ============================================================================

static const uint16_t pio_vga_instructions[] = {
    0x6008,  // out pins, 8
};

static const struct pio_program pio_vga_program = {
    .instructions = pio_vga_instructions,
    .length = 1,
    .origin = -1,
};

// ============================================================================
// VGA Timing (640x480 @ 60Hz - standard? VGA text mode timing)
// ============================================================================
#ifndef VGA_SHIFT_PICTURE
#define VGA_SHIFT_PICTURE 144
#endif

#define VGA_CLK 25175000.0f

#define LINE_SIZE       800
#define N_LINES_TOTAL   525
#define N_LINES_VISIBLE 480
#define LINE_VS_BEGIN   490
#define LINE_VS_END     491

// Default active area for 400-line modes (text, CGA, EGA ≤400, mode 13h)
#define DEFAULT_ACTIVE_START  40
#define DEFAULT_ACTIVE_END    (DEFAULT_ACTIVE_START + 400)  // 440

// Dynamic active area — adjusted by vga_hw_set_gfx_mode() for 480-line modes
int active_start = DEFAULT_ACTIVE_START;
int active_end   = DEFAULT_ACTIVE_END;

#if DIAG
extern volatile uint32_t dos_diag_code;
extern volatile uint32_t dos_diag_kernel_code;

/*
 * Draw the native diagnostic latch in the otherwise blank 40-line top border.
 * 8x16 built-in font, white-on-black, no locks/calls into DOS.
 */
static inline void __time_critical_func(render_diag_border_vga)(
    uint32_t line, uint32_t *output_buffer)
{
    uint32_t code;
    const char *prefix;
    uint32_t glyph_line;

    /*
     * Keep the native application and FDOS/kernel producers independent.
     * The standard 640x400-in-640x480 modes have 40 blank lines above:
     *
     *   lines  2..17: APP:xxxxxxxx
     *   lines 22..37: KRN:xxxxxxxx
     */
    if (active_start < 40)
        return;

    if (line >= 2 && line < 18) {
        code = dos_diag_code;
        prefix = "APP:";
        glyph_line = line - 2;
    } else if (line >= 22 && line < 38) {
        code = dos_diag_kernel_code;
        prefix = "KRN:";
        glyph_line = line - 22;
    } else {
        return;
    }

    if (!code)
        return;

    static const char hex[] = "0123456789ABCDEF";
    uint8_t *out = (uint8_t *)output_buffer + VGA_SHIFT_PICTURE;
    const uint8_t fg = 0xC0u | 0x3fu;
    const uint8_t bg = 0xC0u;
    const int x0 = 8;

    for (int col = 0; col < 12; ++col) {
        char ch = (col < 4)
            ? prefix[col]
            : hex[(code >> ((11 - col) * 4)) & 0x0f];

        uint8_t glyph = font_8x16[(uint8_t)ch * 16 + glyph_line];
        uint8_t *d = out + x0 + col * 8;
        for (int bit = 0; bit < 8; ++bit)
            d[bit] = (glyph & (1u << bit)) ? fg : bg;
    }
}
#endif

#define HS_SIZE             96
#define SHIFT_PICTURE       VGA_SHIFT_PICTURE  // Where active video starts (from board_config.h)

// Sync encoding in bits 6-7
#define TMPL_LINE           0xC0
#define TMPL_HS             0x80
#define TMPL_VS             0x40
#define TMPL_VHS            0x00

// ============================================================================
// Module State
// ============================================================================

// Line pattern buffers:
// 0 = hsync template, 1 = vsync template, 2-3 = active video (2-line ping-pong)
// In 800x600 and 720x480 only 0-1 are used, as a ping-pong pair for every line.
static uint32_t* lines_pattern[4];

/*
 * Scanline memory for both outputs, in SCRATCH_Y (its own SRAM bank, not
 * heap). VGA 640x480: 4 x 800 bytes. VGA 800x600: 2 x up to 1108 bytes,
 * 720x480: 2 x 900 bytes. HDMI uses the same block (the outputs are
 * exclusive): 640x480 4 x 400 bytes, 800x600 2 x up to 528 bytes, 720x480
 * 2 x 400 bytes.
 */
#define VIDEO_LINES_WORDS   800u
#define VIDEO_SVGA_BUF_WORDS (MURM_TIMING_800_60_VGA(MURM_TIMING_HTOTAL) / 4u)
_Static_assert(2u * VIDEO_SVGA_BUF_WORDS <= VIDEO_LINES_WORDS,
               "SVGA VGA ping-pong must fit the existing line storage");
uint32_t video_lines[VIDEO_LINES_WORDS] __scratch_y("video_lines");

void *nf_memset(void *ptr, int value, size_t len);
void *dos_api_memcpy(void *dst, const void *src, size_t len);

// DMA channels
static int dma_data_chan = -1;
static int dma_ctrl_chan = -1;

// PIO state
static uint vga_sm = 0;

static volatile int update_requested = 0;  // Set by update call

#ifdef MURM_EXT_HOST
#define GFX_BUFFER_SIZE HOST_LOCAL_VIDEO_BYTES
#else
#define GFX_BUFFER_SIZE (256u * 1024u)
#endif
uint8_t gfx_buffer[GFX_BUFFER_SIZE] __attribute__((section(".bss.gfx_buffer"), aligned(4)));

// VGA renderer hot palettes.  Keep these in SRAM9 so Core 1 palette
// lookups do not contend with Core 0 for SRAM0..3.
//
// Text needs 128 foreground/background pairs: 128 * 2 = 256 B.
// Bright backgrounds reuse the existing foreground entries (no extra LUT).
// Graphics needs one 16-bit dither pair per DAC entry: 256 * 2 = 512 B.
// The opposite dither phase is just a byte swap, so a second 256-entry table
// is redundant.  Total SCRATCH_Y cost: 768 B.
static uint16_t vga_text_attr_colors[128] __scratch_y("vga_text_attr_colors");
uint16_t palette_a[256] __scratch_y("vga_palette_a");

static inline uint16_t vga_palette_phase(uint8_t idx, bool swap_phase) {
    uint16_t v = palette_a[idx];
    return swap_phase ? (uint16_t)((v << 8) | (v >> 8)) : v;
}

static inline uint16_t vga_text_pair(uint16_t colors, uint32_t bits) {
    uint8_t fg = (uint8_t)colors;
    uint8_t bg = (uint8_t)(colors >> 8);
    uint8_t left  = (bits & 1u) ? fg : bg;
    uint8_t right = (bits & 2u) ? fg : bg;
    return (uint16_t)left | ((uint16_t)right << 8);
}

// 16-color EGA palette (for 16-color modes) - 8-bit VGA format with sync bits
static uint8_t ega_palette[16];

// CGA 4-color palette - 8-bit VGA format with sync bits
// Default to palette 1 high intensity: black, cyan, magenta, white
static uint8_t cga_palette[4];

// Current video mode (0=blank, 1=text, 2=graphics)
int current_mode = 1;  // Default text mode

// Graphics sub-mode: 1=CGA4, 2=EGA, 3=VGA256, 4=CGA2, 5=ModeX, 7=VBE packed8, 8=mono640
int gfx_submode = 3;
int gfx_width = 320;
int gfx_height = 200;
int gfx_line_offset = 40;  // Words per line (40 for 320px EGA, 80 for 640px)
int gfx_sram_stride = 41;  // Words per line in SRAM buffer (width/8 + 1)

// Cursor state
int cursor_x = 0, cursor_y = 0;
int cursor_start = 0, cursor_end = 15;
int cursor_blink_state = 1;
volatile unsigned vga_text_blink_state = VGA_TEXT_INTENSITY;

// Direct pointer to VGA register state (set once by core0 after vga_init).
// ISR reads cr[], ar[] directly at the right moment — no volatile intermediates.
VGAState* __scratch_y("vga_state") vga_state = NULL;

// Per-frame values latched by ISR from vga_state->cr[] late in vblank
uint16_t __scratch_y("frame_vram_offset") frame_vram_offset   = 0;
uint8_t  __scratch_y("frame_pixel_panning") frame_pixel_panning = 0;
int      __scratch_y("frame_line_compare") frame_line_compare  = -1;

#include "vga_hercules.h"

int text_cols = 80;
// Stride in *character cells* (uint32_t per cell in gfx_buffer text layout).
// For VGA CRTC Offset (0x13): cells_per_row = cr13 * 2 (80-col -> 40*2, 40-col -> 20*2).
int text_stride_cells = 80;
unsigned text_line_shift = 0;  // source glyph scanline repeat (0 or 1)

inline static void vga_hw_submit_text_geom(int cols, int stride_cells) {
    if (cols != 40 && cols != 80)
        return;
    if (stride_cells <= 0 || stride_cells > 256)
        return;
    text_cols = cols;
    text_stride_cells = stride_cells;
}

// ============================================================================
// Color Conversion
// ============================================================================

// Dithering lookup tables from quakegeneric
// These map 3-bit values (0-7) to 2-bit values with different rounding
// conv0 rounds down more, conv1 rounds up more
// Alternating between them spatially creates perceived intermediate colors
static const uint8_t conv0[] = { 0b00, 0b00, 0b01, 0b10, 0b10, 0b10, 0b11, 0b11 };
static const uint8_t conv1[] = { 0b00, 0b01, 0b01, 0b01, 0b10, 0b11, 0b11, 0b11 };

// Convert 6-bit VGA DAC values (0-63) to 8-bit output with sync bits
// Used for EGA/CGA palettes (no dithering)
static inline uint8_t vga_color_to_output(uint8_t r6, uint8_t g6, uint8_t b6) {
    // Map 6-bit VGA colors to 2-bit per channel (RRGGBB in bits 0-5)
    // Bits 6-7 are sync: 0xC0 = no sync pulses during active video
    uint8_t r2 = r6 >> 4;  // 6-bit to 2-bit
    uint8_t g2 = g6 >> 4;
    uint8_t b2 = b6 >> 4;
    return TMPL_LINE | (r2 << 4) | (g2 << 2) | b2;
}

static inline int c6_to_8(int v)
{
    v &= 0x3f;
    int b = v & 1;
    return (v << 2) | (b << 1) | b;
}

void graphics_set_palette_hdmi(const uint8_t R, const uint8_t G, const uint8_t B,  uint8_t i);
void graphics_set_mono_palette_hdmi(const uint8_t rgb[6]);
#if !defined(M2P2_HSTX_AUDIO)
void hdmi_update_vga256_remap(const uint8_t *palette);
#endif
void graphics_set_palette_hdmi2(
    const uint8_t R1, const uint8_t G1, const uint8_t B1,
    const uint8_t R2, const uint8_t G2, const uint8_t B2,
    uint8_t i
);


// Convert 6-bit VGA DAC values to 16-bit dithered output
// Returns: low byte = c_hi (conv0), high byte = c_lo (conv1)
// When output as 16-bit, adjacent pixels get different colors for spatial dithering
static void vga_color_to_dithered(uint8_t r6, uint8_t g6, uint8_t b6, uint32_t idx) {
    if (!SELECT_VGA) {
        graphics_set_palette_hdmi(c6_to_8(r6), c6_to_8(g6), c6_to_8(b6), idx);
        return;
    }
    // Convert 6-bit (0-63) to 3-bit (0-7) for dither table lookup
    // 63/7 ≈ 9, so divide by 9
    uint8_t r = r6 / 9;
    uint8_t g = g6 / 9;
    uint8_t b = b6 / 9;
    if (r > 7) r = 7;
    if (g > 7) g = 7;
    if (b > 7) b = 7;

    uint8_t c_hi = TMPL_LINE | (conv0[r] << 4) | (conv0[g] << 2) | conv0[b];
    uint8_t c_lo = TMPL_LINE | (conv1[r] << 4) | (conv1[g] << 2) | conv1[b];

    palette_a[idx] = (uint16_t)c_hi | ((uint16_t)c_lo << 8);
}

static void init_palettes(void) {
    // Standard 16-color text palette (CGA colors)
    // Each entry is 6-bit: RRGGBB
    static const uint8_t cga_colors[16] = {
        0x00 | TMPL_LINE,  // 0: Black
        0x02 | TMPL_LINE,  // 1: Blue
        0x08 | TMPL_LINE,  // 2: Green
        0x0A | TMPL_LINE,  // 3: Cyan
        0x20 | TMPL_LINE,  // 4: Red
        0x22 | TMPL_LINE,  // 5: Magenta
        0x28 | TMPL_LINE,  // 6: Brown (dark yellow)
        0x2A | TMPL_LINE,  // 7: Light Gray
        0x15 | TMPL_LINE,  // 8: Dark Gray
        0x17 | TMPL_LINE,  // 9: Light Blue
        0x1D | TMPL_LINE,  // 10: Light Green
        0x1F | TMPL_LINE,  // 11: Light Cyan
        0x35 | TMPL_LINE,  // 12: Light Red
        0x37 | TMPL_LINE,  // 13: Light Magenta
        0x3D | TMPL_LINE,  // 14: Yellow
        0x3F | TMPL_LINE,  // 15: White
    };
    
    // Store only foreground/background colors.  The four two-pixel
    // combinations are assembled in registers by vga_text_pair().
    for (int i = 0; i < 128; i++) {
        uint8_t fg = cga_colors[i & 0x0F];
        uint8_t bg = cga_colors[(i >> 4) & 0x07];
        vga_text_attr_colors[i] = (uint16_t)fg | ((uint16_t)bg << 8);
    }

    // Initialize 256-color dithered palette with black (will be overwritten by emulator)
    for (int i = 0; i < 256; i++) {
        vga_color_to_dithered(0, 0, 0, i);
    }
    
    // Initialize CGA 4-color palette (palette 1 high intensity: black, cyan, magenta, white)
    // Use direct RGB values for proper CGA colors
    cga_palette[0] = vga_color_to_output(0, 0, 0);     // Black
    cga_palette[1] = vga_color_to_output(0, 63, 63);   // Cyan (bright)
    cga_palette[2] = vga_color_to_output(63, 0, 63);   // Magenta (bright)
    cga_palette[3] = vga_color_to_output(63, 63, 63);  // White
}

// ============================================================================
// DMA Interrupt Handler - Renders each scanline
// ============================================================================

unsigned __time_critical_func(vga_hw_mode_x_line)(unsigned line, unsigned *width) {
    const unsigned doubled = gfx_height * 2 <= active_end - active_start;
    unsigned row = line >> doubled;
    unsigned start = frame_vram_offset;
    const int compare = frame_line_compare;
    if (compare >= 0 && line > (unsigned)compare) {
        // The first line after the compare starts at address zero.
        row = (line - ((unsigned)compare + 1u)) >> doubled;
        start = 0;
    }
    *width = gfx_width < 320 ? (unsigned)gfx_width : 320u;
    // CR13 is in words; each address indexes four packed plane bytes.
    return (start + row * (unsigned)gfx_line_offset * 2u) & (video_vram_mask >> 2);
}

// One dword of unchained VGA memory holds four adjacent pixels.
static void __time_critical_func(render_gfx_line_vga_planar256)(uint32_t line, uint32_t *output_buffer) {
    uint8_t *out = (uint8_t *)output_buffer + SHIFT_PICTURE;
    unsigned width;
    const unsigned base = vga_hw_mode_x_line(line, &width);
    const unsigned border = 320u - width;
    if (border) {
        nf_memset(out, TMPL_LINE, border);
        nf_memset(out + border + width * 2u, TMPL_LINE, border);
    }

    uint32_t *out32 = (uint32_t *)(out + border);
    const uint32_t *src32 = (const uint32_t *)gfx_buffer;
    const unsigned mask = video_vram_mask >> 2;
    // Select dither phase per scanline
    bool swap_phase = ((line >> (gfx_height * 2 <= active_end - active_start)) & 1u) == 0;
    for (unsigned i = 0; i < width / 4u; i++) {
        uint32_t pixels = src32[(base + i) & mask];
        uint16_t p0 = vga_palette_phase((uint8_t)pixels, swap_phase);
        uint16_t p1 = vga_palette_phase((uint8_t)(pixels >> 8), swap_phase);
        uint16_t p2 = vga_palette_phase((uint8_t)(pixels >> 16), swap_phase);
        uint16_t p3 = vga_palette_phase((uint8_t)(pixels >> 24), swap_phase);
        *out32++ = (uint32_t)p0 | ((uint32_t)p1 << 16);
        *out32++ = (uint32_t)p2 | ((uint32_t)p3 << 16);
    }
}


// Render graphics line directly from SRAM framebuffer (for IRQ use)
// Uses dithered 16-bit palette for ~2197 perceived colors
static void __time_critical_func(render_gfx_line_from_sram)(uint32_t line, uint32_t *output_buffer) {
    uint32_t *out32 = (uint32_t *)((uint8_t *)output_buffer + SHIFT_PICTURE);

    // Determine source line based on graphics height
    // If height > 200 (e.g. 400 in Mode X), map 1:1
    // If height <= 200 (e.g. 320x200), double lines
    uint32_t src_line;
    if (gfx_height > 200) {
        src_line = line;
    } else {
        src_line = line / 2;
    }

    const uint32_t height = gfx_height > 0 ? (uint32_t)gfx_height : 200u;
    if (src_line >= height) {
        // Blank line below visible area
        nf_memset(out32, TMPL_LINE, 640);
    } else {
        // Read from VRAM (stable during active video)
        // Stride comes from CRTC Offset (CR13) which is in words for VGA.
        // We use 32-bit words for fetch, so convert words->dwords.
        uint32_t stride = (gfx_line_offset > 0) ? ((uint32_t)gfx_line_offset * 2u) : 80u;
        uint32_t offset;
        if (frame_line_compare >= 0 && src_line >= (uint32_t)frame_line_compare) {
            offset = (src_line - frame_line_compare) * stride;
        } else {
            offset = frame_vram_offset + src_line * stride;
        }

        offset &= 0xFFFF;

        // offset is in dwords; gfx_buffer is bytes, so byte offset = offset * 4
        const uint32_t *src32 = (const uint32_t *)(gfx_buffer + offset * 4);
        // Select dither phase per scanline
        bool swap_phase = (src_line & 1u) == 0;
        // 320 pixels -> 80 dwords
        for (int i = 0; i < 80; i++) {
            uint32_t pixels = src32[i];
            uint16_t p0 = vga_palette_phase((uint8_t)pixels, swap_phase);
            uint16_t p1 = vga_palette_phase((uint8_t)(pixels >> 8), swap_phase);
            uint16_t p2 = vga_palette_phase((uint8_t)(pixels >> 16), swap_phase);
            uint16_t p3 = vga_palette_phase((uint8_t)(pixels >> 24), swap_phase);
            *out32++ = (uint32_t)p0 | ((uint32_t)p1 << 16);
            *out32++ = (uint32_t)p2 | ((uint32_t)p3 << 16);
        }
    }
}

// Render VBE 100h: 640x400x8 packed pixels, one VRAM byte per pixel.
static void __time_critical_func(render_gfx_line_vbe8)(uint32_t line,
                                                        uint32_t *output_buffer) {
    uint32_t *out32 = (uint32_t *)((uint8_t *)output_buffer + SHIFT_PICTURE);

    const uint8_t *src = vbe_indexed100_row(vga_state, line);
    if (!src) {
        nf_memset(out32, TMPL_LINE, 640);
        return;
    }

    bool swap_phase = (line & 1u) != 0;

    /*
     * Two neighbouring source pixels use opposite dither phases. Pack four
     * physical pixels per uint32 without horizontal doubling.
     */
    for (int i = 0; i < 160; ++i) {
        uint16_t q0 = vga_palette_phase(src[i * 4 + 0], swap_phase);
        uint16_t q1 = vga_palette_phase(src[i * 4 + 1], swap_phase);
        uint16_t q2 = vga_palette_phase(src[i * 4 + 2], swap_phase);
        uint16_t q3 = vga_palette_phase(src[i * 4 + 3], swap_phase);
        uint8_t p0 = (uint8_t)(q0 & 0xFFu);
        uint8_t p1 = (uint8_t)(q1 >> 8);
        uint8_t p2 = (uint8_t)(q2 & 0xFFu);
        uint8_t p3 = (uint8_t)(q3 >> 8);
        out32[i] = (uint32_t)p0 |
                   ((uint32_t)p1 << 8) |
                   ((uint32_t)p2 << 16) |
                   ((uint32_t)p3 << 24);
    }
}


// Render CGA 4-color graphics line (320x200, 2 bits per pixel, interleaved)
// VGA stores CGA data in odd/even mode with interleaved planes
static void __time_critical_func(render_gfx_line_cga)(uint32_t line, uint32_t *output_buffer) {
    uint32_t *out32 = (uint32_t *)((uint8_t *)output_buffer + SHIFT_PICTURE);

    // CGA 320x200 mode (doubled to 640x400)
    uint32_t src_line = line / 2;
    if (src_line >= 200) {
        // Blank line
        nf_memset(out32, TMPL_LINE, 640);
    } else {
        // CGA interleaved scanlines:
        // Even lines (0,2,4,...) at offset 0x0000
        // Odd lines (1,3,5,...) at offset 0x2000
        uint32_t cga_bank = (src_line & 1) ? 0x2000 : 0x0000;
        uint32_t cga_row = src_line >> 1;  // Which row within bank (0-99)
        uint32_t cga_line_offset;
        if (frame_line_compare >= 0 && src_line >= (uint32_t)frame_line_compare) {
            cga_line_offset = cga_bank + (src_line - frame_line_compare) * 80;
        } else {
            cga_line_offset = frame_vram_offset + cga_bank + cga_row * 80;
        }
        cga_line_offset &= 0xFFFF;

        const uint8_t *src = gfx_buffer;

        // In CGA/odd-even mode, data is stored linearly in planes 0 and 1
        // Even bytes go to plane 0, odd bytes go to plane 1
        // VGA address = ((cga_addr & ~1) << 1) | (cga_addr & 1)
        // This spreads byte pairs across 4-byte boundaries

        // 80 bytes per CGA scanline = 320 pixels, doubled to 640
        for (int i = 0; i < 80; i++) {
            uint32_t cga_addr = cga_line_offset + i;
            uint32_t vga_addr = ((cga_addr & ~1) << 1) | (cga_addr & 1);
            uint8_t byte = src[vga_addr];

            // Extract 4 pixels (2 bits each), MSB first
            uint8_t p0 = cga_palette[(byte >> 6) & 3];
            uint8_t p1 = cga_palette[(byte >> 4) & 3];
            uint8_t p2 = cga_palette[(byte >> 2) & 3];
            uint8_t p3 = cga_palette[byte & 3];

            // Double each pixel horizontally (4 pixels -> 8 output pixels)
            *out32++ = (p0) | (p0 << 8) | (p1 << 16) | (p1 << 24);
            *out32++ = (p2) | (p2 << 8) | (p3 << 16) | (p3 << 24);
        }
    }
}

// Render CGA 2-color graphics line (640x200, 1 bit per pixel, interleaved)
// Mode 6: 640x200 monochrome CGA mode
// Memory layout: planar (4 bytes per screen byte), plane 0 only contains data
// Row interleaving: even rows at bank 0, odd rows at bank 1 (0x2000 offset)
static void __time_critical_func(render_gfx_line_cga2)(uint32_t line, uint32_t *output_buffer) {
    uint32_t *out32 = (uint32_t *)((uint8_t *)output_buffer + SHIFT_PICTURE);

    // CGA 640x200 mode (doubled to 640x400)
    uint32_t src_line = line / 2;
    if (src_line >= 200) {
        // Blank line
        nf_memset(out32, TMPL_LINE, 640);
    } else {
        // CGA interleaved scanlines:
        // Even lines (0,2,4,...) at offset 0x0000
        // Odd lines (1,3,5,...) at offset 0x2000 (which is 0x800 words)
        // Each "byte" of screen data is stored at 4-byte boundaries (planar layout)
        uint32_t bank_offset = (src_line & 1) ? 0x2000 : 0x0000;
        uint32_t row_in_bank = src_line >> 1;  // Which row within bank (0-99)
        // Base address for this scanline (in bytes): bank + row * 80 bytes/row
        // In planar layout: multiply by 4 to get actual byte offset
        uint32_t offset;
        if (frame_line_compare >= 0 && src_line >= (uint32_t)frame_line_compare) {
            offset = bank_offset + (src_line - frame_line_compare) * 80;
        } else {
            offset = frame_vram_offset + bank_offset + row_in_bank * 80;
        }
        offset &= 0xFFFF;
        uint32_t base_addr = offset * 4;
        const uint8_t *src = gfx_buffer;

        // CGA 2-color palette: 0 = black, 1 = white (or foreground color)
        uint8_t bg = cga_palette[0];  // Background (black)
        uint8_t fg = cga_palette[3];  // Foreground (white)

        // 80 bytes per CGA scanline = 640 pixels (1 bit per pixel)
        // Data is in plane 0 (every 4th byte in planar layout)
        for (int i = 0; i < 80; i++) {
            // In planar layout, plane 0 is at offset 0, 4, 8, 12, ...
            uint8_t byte = src[base_addr + i * 4];

            // Extract 8 pixels (1 bit each), MSB first
            // Output directly (no horizontal doubling since 640 is native width)
            uint8_t p0 = (byte & 0x80) ? fg : bg;
            uint8_t p1 = (byte & 0x40) ? fg : bg;
            uint8_t p2 = (byte & 0x20) ? fg : bg;
            uint8_t p3 = (byte & 0x10) ? fg : bg;
            uint8_t p4 = (byte & 0x08) ? fg : bg;
            uint8_t p5 = (byte & 0x04) ? fg : bg;
            uint8_t p6 = (byte & 0x02) ? fg : bg;
            uint8_t p7 = (byte & 0x01) ? fg : bg;

            // 8 pixels = 8 bytes = 2 x uint32_t (no doubling)
            *out32++ = (p0) | (p1 << 8) | (p2 << 16) | (p3 << 24);
            *out32++ = (p4) | (p5 << 8) | (p6 << 16) | (p7 << 24);
        }
    }
}

// Render VGA/MCGA mode 11h: 640x480x2, one packed bit per pixel.
// VGA128/MCGA store this mode linearly (80 bytes/scanline); full VGA
// keeps plane 0 in the normal four-plane representation.
static void __time_critical_func(render_gfx_line_mono640)(uint32_t line, uint32_t *output_buffer) {
    uint32_t *out32 = (uint32_t *)((uint8_t *)output_buffer + SHIFT_PICTURE);

    if (line >= (uint32_t)gfx_height || gfx_width != 640) {
        nf_memset(out32, TMPL_LINE, 640);
        return;
    }

    uint32_t stride = gfx_line_offset > 0 ? (uint32_t)gfx_line_offset * 2u : 80u;
    uint32_t offset;
    if (frame_line_compare >= 0 && line >= (uint32_t)frame_line_compare)
        offset = (line - (uint32_t)frame_line_compare) * stride;
    else
        offset = frame_vram_offset + line * stride;
    offset &= 0xFFFFu;

    const uint8_t bg = TMPL_LINE;
    const uint8_t fg = TMPL_LINE | 0x3f;
    /* 128 KiB VGA and MCGA store this mode linearly, the others in plane 0. */
    const uint32_t step = video_profile_is_vga128() || video_profile_is_mcga() ? 1u : 4u;
    for (int i = 0; i < 80; ++i) {
        uint8_t byte = gfx_buffer[(offset + (uint32_t)i) * step];
        uint8_t p0 = (byte & 0x80) ? fg : bg;
        uint8_t p1 = (byte & 0x40) ? fg : bg;
        uint8_t p2 = (byte & 0x20) ? fg : bg;
        uint8_t p3 = (byte & 0x10) ? fg : bg;
        uint8_t p4 = (byte & 0x08) ? fg : bg;
        uint8_t p5 = (byte & 0x04) ? fg : bg;
        uint8_t p6 = (byte & 0x02) ? fg : bg;
        uint8_t p7 = (byte & 0x01) ? fg : bg;
        *out32++ = (uint32_t)p0 | ((uint32_t)p1 << 8) |
                   ((uint32_t)p2 << 16) | ((uint32_t)p3 << 24);
        *out32++ = (uint32_t)p4 | ((uint32_t)p5 << 8) |
                   ((uint32_t)p6 << 16) | ((uint32_t)p7 << 24);
    }
}

uint32_t __not_in_flash("spread8_lut") spread8_lut[256];
// Spread 8 bits of a byte into positions 0,4,8,...28
static inline uint32_t spread8(uint32_t plane) {
    plane = (plane | (plane << 12)) & 0x000F000Fu;
    plane = (plane | (plane <<  6)) & 0x03030303u;
    plane = (plane | (plane <<  3)) & 0x11111111u;
    return plane;
}

// Merge 4 plane bytes [P3|P2|P1|P0] into 8 nibbles (pixel color indices).
static inline uint32_t ega_pack8_from_planes(const uint32_t ega_planes) {
    const uint32_t pixel1 = spread8_lut[ega_planes        & 0xFFu];
    const uint32_t pixel2 = spread8_lut[(ega_planes >> 8) & 0xFFu];
    const uint32_t pixel3 = spread8_lut[(ega_planes >> 16) & 0xFFu];
    const uint32_t pixel4 = spread8_lut[ega_planes >> 24];

    return pixel1 | pixel2 << 1 | pixel3 << 2 | pixel4 << 3;
}

// Render EGA planar 16-color graphics line
// Supports both 320x200 (doubled) and 640x350 (native) modes
// Reads from SRAM buffer (copied from PSRAM during main loop)
static void __time_critical_func(render_gfx_line_ega)(uint32_t line, uint32_t *output_buffer) {
    uint32_t *out32 = (uint32_t *)((uint8_t *)output_buffer + SHIFT_PICTURE);

    // Determine if we need pixel doubling (for 320-wide modes)
    int double_pixels = (gfx_width <= 320);

    // Determine source line with appropriate scaling
    // 400 display lines -> gfx_height source lines
    // gfx_height is the actual number of unique scanlines in VRAM
    uint32_t src_line;
    int height = gfx_height > 0 ? gfx_height : 200;

    // Calculate vertical scale factor: how many display lines per source line
    // For 400 display lines and 200 source lines: scale = 2 (double each line)
    // For 400 display lines and 100 source lines: scale = 4 (quadruple each line)
    // For 400 display lines and 350 source lines: scale ≈ 1.14
    if (height <= 100) {
        // Very low res (e.g., 640x100 doubled twice): each source line shows 4x
        src_line = line >> 2;
    } else if (height <= 200) {
        // 200-line mode: double vertically (400/2 = 200)
        src_line = line >> 1;
    } else if (height <= 350) {
        // 350-line mode: map active display lines to 350 source lines
        // Scale: src = line * 350 / 400 = line * 7 / 8
        int ega_active_lines = active_end - active_start;
        src_line = (line * height) / ega_active_lines;
    } else {
        // 400-line mode: 1:1 mapping
        src_line = line;
    }

    // Check if source line is beyond the actual height
    if (src_line >= (uint32_t)height) {
        // Blank line - fast fill
        nf_memset(out32, TMPL_LINE, 640);
        return;
    }
    uint32_t stride = gfx_line_offset > 0 ? (gfx_line_offset * 2) : (gfx_width / 8);

    uint32_t offset;
    if (frame_line_compare >= 0 && src_line >= (uint32_t)frame_line_compare) {
        offset = (src_line - frame_line_compare) * stride;
    } else {
        offset = frame_vram_offset + src_line * stride;
    }

    offset &= 0xFFFF;

    const uint32_t *src32 = (const uint32_t *)(gfx_buffer + offset * 4);
    int panning = frame_pixel_panning;
    int shift = panning * 4;

    // Loop over display width
    int words_to_render = gfx_width / 8;
    if (words_to_render > 80) words_to_render = 80; // Cap at 640px

    if (double_pixels) {
        // 320-wide mode: double each pixel horizontally
        for (int i = 0; i < words_to_render; i++) {
            uint32_t ega_planes = src32[i];
            uint32_t eight_pixels = ega_pack8_from_planes(ega_planes);

            if (panning > 0) {
                uint32_t next_planes = src32[i+1];
                uint32_t next_eight = ega_pack8_from_planes(next_planes);
                eight_pixels = (eight_pixels << shift) | (next_eight >> (32 - shift));
            }

            // Lookup and double each pixel
            uint8_t c0 = ega_palette[eight_pixels >> 28];
            uint8_t c1 = ega_palette[(eight_pixels >> 24) & 0xF];
            uint8_t c2 = ega_palette[(eight_pixels >> 20) & 0xF];
            uint8_t c3 = ega_palette[(eight_pixels >> 16) & 0xF];
            uint8_t c4 = ega_palette[(eight_pixels >> 12) & 0xF];
            uint8_t c5 = ega_palette[(eight_pixels >> 8) & 0xF];
            uint8_t c6 = ega_palette[(eight_pixels >> 4) & 0xF];
            uint8_t c7 = ega_palette[eight_pixels & 0xF];

            // 4 x 32-bit writes = 16 bytes (8 doubled pixels)
            *out32++ = c0 | (c0 << 8) | (c1 << 16) | (c1 << 24);
            *out32++ = c2 | (c2 << 8) | (c3 << 16) | (c3 << 24);
            *out32++ = c4 | (c4 << 8) | (c5 << 16) | (c5 << 24);
            *out32++ = c6 | (c6 << 8) | (c7 << 16) | (c7 << 24);
        }
    } else {
        // 640-wide mode: no horizontal doubling
        for (int i = 0; i < words_to_render; i++) {
            uint32_t ega_planes = src32[i];
            uint32_t eight_pixels = ega_pack8_from_planes(ega_planes);

            if (panning > 0) {
                uint32_t next_planes = src32[i+1];
                uint32_t next_eight = ega_pack8_from_planes(next_planes);
                eight_pixels = (eight_pixels << shift) | (next_eight >> (32 - shift));
            }

            // Lookup each pixel (no doubling)
            uint8_t c0 = ega_palette[eight_pixels >> 28];
            uint8_t c1 = ega_palette[(eight_pixels >> 24) & 0xF];
            uint8_t c2 = ega_palette[(eight_pixels >> 20) & 0xF];
            uint8_t c3 = ega_palette[(eight_pixels >> 16) & 0xF];
            uint8_t c4 = ega_palette[(eight_pixels >> 12) & 0xF];
            uint8_t c5 = ega_palette[(eight_pixels >> 8) & 0xF];
            uint8_t c6 = ega_palette[(eight_pixels >> 4) & 0xF];
            uint8_t c7 = ega_palette[eight_pixels & 0xF];

            // 2 x 32-bit writes = 8 bytes (8 pixels, no doubling)
            *out32++ = c0 | (c1 << 8) | (c2 << 16) | (c3 << 24);
            *out32++ = c4 | (c5 << 8) | (c6 << 16) | (c7 << 24);
        }
    }
}

// 80 cols: one uint16 = 2 pixels (left in low byte, right in high byte)
// 40 cols: need true 2x horizontal scaling per pixel: A B -> A A B B
static void __time_critical_func(out16_2x_per_pixel)(uint16_t **pp, uint16_t v) {
    uint16_t *p = *pp;
    uint8_t a = (uint8_t)(v & 0xFF);
    uint8_t b = (uint8_t)(v >> 8);
    *p++ = (uint16_t)a | ((uint16_t)a << 8);  // A A
    *p++ = (uint16_t)b | ((uint16_t)b << 8);  // B B
    *pp = p;
}

/* Every mode of the Tandy adapter. The pairs of colours stand in the second
 * half of the 640 bytes and spread from there to all of them. */
static void TGA_CODE(vga_render_tga)(uint32_t line, uint8_t *out) {
    const uint8_t *pairs = out + 640u - TGA_PAIRS;
    vga_tga_render_line(vga_state, line >> 1, out + 640u - TGA_PAIRS);
    for (unsigned i = 0; i < TGA_PAIRS; ++i, out += 2) {
        const unsigned pair = pairs[i];
        out[0] = (uint8_t)vga_text_attr_colors[pair >> 4];
        out[1] = (uint8_t)vga_text_attr_colors[pair & 15u];
    }
}

// Helper function to render a single text line
static void __time_critical_func(render_text_line)(uint32_t line, uint32_t *output_buffer) {
    uint16_t *out16 = (uint16_t *)((uint8_t *)output_buffer + SHIFT_PICTURE);
    if (video_profile_is_tga()) {
        vga_render_tga(line, (uint8_t *)out16);
        return;
    }

    const bool cga_font = vga_state && vga_state->cga_text_cols;
    int char_height = cga_font ? 8 : vga_get_char_height(vga_state);
    if (char_height <= 0 || char_height > 32)
        char_height = 16;

    const unsigned shift = text_line_shift;
    line >>= shift;
    uint32_t char_row = line / (uint32_t)char_height;
    uint32_t glyph_line = line % (uint32_t)char_height;
    uint32_t text_rows = ((uint32_t)(active_end - active_start) >> shift) / (uint32_t)char_height;

    int cols = text_cols;
    int double_h = (cols == 40);  // 40 columns => 2x horizontal scaling
    const unsigned blink = vga_text_blink_state;
    const unsigned underline = vga_text_underline_key(vga_state ? vga_state->cr[0x14] : 0x1fu,
                                                      glyph_line);
    const bool mono = vga_state && vga_text_is_mono(vga_state->ar[0x10]);

    if (char_row < text_rows) {
        // Use snapped start address for the frame (prevents mid-frame tearing).
#ifdef MURM_EXT_HOST
        const uint16_t *cells = (const uint16_t *)gfx_buffer;
        const uint32_t first = frame_vram_offset + char_row * (uint32_t)text_stride_cells;
#else
        const uint32_t *base = (const uint32_t *)(gfx_buffer + ((uint32_t)frame_vram_offset << 2));
        const uint32_t *text_row = base + (char_row * (uint32_t)text_stride_cells);
#endif

        for (int col = 0; col < cols; col++) {
#ifdef MURM_EXT_HOST
            uint16_t cell = cells[(first + (unsigned)col) & (HOST_TEXT_BYTES/2u-1u)];
#else
            uint16_t cell = text_row[col];
#endif
            uint8_t ch   = (uint8_t)(cell & 0xFF);
            uint8_t attr = (uint8_t)(cell >> 8);
            /* Use font from VGA plane 2 (supports loaded fonts via SR3).
             * Stride between rows is 4 bytes (interleaved planes).
             * Fall back to built-in font8x16 if vga_state is unavailable. */
            uint8_t glyph;
            if (vga_text_glyph_hidden(attr, blink)) {
                glyph = 0;
            } else if (vga_text_underlined(attr, underline)) {
                glyph = 0xFF;
            } else if (frank_overlay_row((frame_vram_offset + char_row *
                           (unsigned)text_stride_cells + (unsigned)col) & 0x3fffu,
                           ch, glyph_line, (unsigned)char_height, &glyph)) {
                /* FRANK character. Keep VGA colours, blink and cursor. */
            } else if (cga_font) {
                glyph = __rbit(font_8x8[(unsigned)ch * 8 + glyph_line]) >> 24;
            } else {
                const uint8_t *fp = vga_get_font_ptr(vga_state, ch, (attr >> 3) & 1);
                if (fp) {
                    glyph = __rbit(fp[glyph_line * VGA_FONT_ROW_STRIDE]) >> 24;
                } else {
                    glyph = glyph_line < 16 ? font_8x16[ch * 16 + glyph_line] : 0;
                }
            }
            uint8_t effective = vga_text_effective_attr(attr, blink);
            if (mono) effective = vga_text_mono_attr(effective);
            uint16_t colors = vga_text_color_pair(vga_text_attr_colors, effective);

            if (cursor_blink_state && col == cursor_x &&
                char_row == (uint32_t)cursor_y &&
                glyph_line >= (uint32_t)cursor_start &&
                glyph_line <= (uint32_t)cursor_end) {
                glyph = 0xFF;
            }

            // 8px glyph -> 4x uint16 (каждый uint16 = 2 пикселя)
            uint16_t v;
            if (!double_h) {
                v = vga_text_pair(colors, glyph & 3u);           *out16++ = v;
                v = vga_text_pair(colors, (glyph >> 2) & 3u);    *out16++ = v;
                v = vga_text_pair(colors, (glyph >> 4) & 3u);    *out16++ = v;
                v = vga_text_pair(colors, (glyph >> 6) & 3u);    *out16++ = v;
            } else {
                // true per-pixel doubling: (A,B) -> (A,A,B,B)
                v = vga_text_pair(colors, glyph & 3u);           out16_2x_per_pixel(&out16, v);
                v = vga_text_pair(colors, (glyph >> 2) & 3u);    out16_2x_per_pixel(&out16, v);
                v = vga_text_pair(colors, (glyph >> 4) & 3u);    out16_2x_per_pixel(&out16, v);
                v = vga_text_pair(colors, (glyph >> 6) & 3u);    out16_2x_per_pixel(&out16, v);
            }
        }
    }
}

void __time_critical_func(pre_render_line)(void) {
    // Check retrace and submit frame (fast path)
    // We must check this frequently to catch the VBLANK edge
    static bool was_in_retrace = false;
    if (!vga_state) return;
    bool in_retrace = vga_in_retrace(vga_state);
    // Latch values at the END of retrace (falling edge of VBLANK)
    if (was_in_retrace && !in_retrace) {
        // Text geometry:
        // - visible cols from CRTC 0x01 (40/80)
        // - stride in cells from CRTC 0x13 (offset) * 2
        int cols = vga_get_text_cols(vga_state);
        int cr13 = vga_get_line_offset(vga_state);   // CRTC offset register
        int stride_cells = cr13 * 2;
        vga_hw_submit_text_geom(cols, stride_cells);
    }
    was_in_retrace = in_retrace;
}

// Dispatch to appropriate renderer based on current mode
static void __not_in_flash_func(render_line)(uint32_t line, uint32_t *output_buffer) {
    pre_render_line();
    // --- Верхнее поле ---
    if (line < (uint32_t)active_start) {
        nf_memset((uint8_t *)output_buffer + SHIFT_PICTURE, TMPL_LINE, 640);
#if DIAG
        render_diag_border_vga(line, output_buffer);
#endif
        return;
    }

    // --- Нижнее поле ---
    if (line >= (uint32_t)active_end) {
        nf_memset((uint8_t *)output_buffer + SHIFT_PICTURE, TMPL_LINE, 640);
        return;
    }

    // --- Активная зона 640×400 ---
    line -= active_start;
    // If OSD is visible, it takes over the display completely
    // (it temporarily occupies the start of gfx_buffer, with the guest bytes backed up)
    if (osd_is_visible()) {
        osd_render_line_vga(line, output_buffer);
        return;
    }
#if defined(PICO_RP2350) && PICO_RP2350 && !defined(MURM_EXT_HOST)
    if (current_mode == 2) {
        const unsigned format = frank_scanout_mode();
        uint8_t *out = (uint8_t *)output_buffer + SHIFT_PICTURE;
        if (format == 16u) {
            if (line >= 480u) { nf_memset(out, TMPL_LINE, 640); return; }
            const uint16_t *src = (const uint16_t *)gfx_buffer + (line >> 1) * 320u;
            uint16_t *dst = (uint16_t *)out;
            for (unsigned x = 0; x < 320u; ++x) {
                unsigned c = frank_rgb222(src[x]) | TMPL_LINE;
                dst[x] = (uint16_t)(c | (c << 8));
            }
            return;
        }
        if (format == 8u) {
            const uint8_t *src = frank_indexed_row(gfx_buffer, line);
            if (src) {
                const bool phase = (line & 1u) != 0;
                uint32_t *dst = (uint32_t *)out;
                for (unsigned x = 0; x < 160u; ++x) {
                    uint16_t a = vga_palette_phase(src[x*4u], phase);
                    uint16_t b = vga_palette_phase(src[x*4u+1u], phase);
                    uint16_t c = vga_palette_phase(src[x*4u+2u], phase);
                    uint16_t d = vga_palette_phase(src[x*4u+3u], phase);
                    dst[x] = (a & 255u) | ((uint32_t)(b >> 8) << 8) |
                             ((uint32_t)(c & 255u) << 16) | ((uint32_t)(d >> 8) << 24);
                }
            } else nf_memset(out, TMPL_LINE, 640);
            frank_indexed_row_done(line);
            return;
        }
    }
#endif
    if (current_mode == 1) {
        // Text mode now rendered from linear framebuffer
        render_text_line(line, output_buffer);
        return;
    }
    if (current_mode == 2) {
#ifdef MURM_EXT_HOST
        nf_memset((uint8_t *)output_buffer + SHIFT_PICTURE, TMPL_LINE, 640);
        return;
#endif
        // Graphics mode - choose renderer based on submode
        if (gfx_submode == 1) {
            // CGA 4-color
            render_gfx_line_cga(line, output_buffer);
        } else if (gfx_submode == 2 || gfx_submode == 6) {
            // EGA planar 16-color
            render_gfx_line_ega(line, output_buffer);
        } else if (gfx_submode == 4) {
            // CGA 2-color (640x200 monochrome)
            render_gfx_line_cga2(line, output_buffer);
        } else if (gfx_submode == 8) {
            // VGA/MCGA mode 11h: 640x480x2
            render_gfx_line_mono640(line, output_buffer);
        } else if (gfx_submode == 9 || gfx_submode == HERC_SUBMODE) {
            // VBE 102h and Hercules are shown in physical 800x600 and
            // 720x480 (vga_isr_800); this only covers the frame before the
            // switch: black
            nf_memset((uint8_t *)output_buffer + SHIFT_PICTURE, TMPL_LINE, 640);
        } else if (gfx_submode == 5) {
            // VGA 256-color planar (Mode X)
            render_gfx_line_vga_planar256(line, output_buffer);
        } else if (gfx_submode == 7) {
            // VBE 100h: 640x400x256 packed pixels
            render_gfx_line_vbe8(line, output_buffer);
#if !defined(MURM_EXT_HOST) && !defined(M2P2_HSTX_AUDIO)
        } else if (gfx_submode == 10) {
            unsigned bpp;
            const uint8_t *src = vbe_truecolor_row(vga_state, line, &bpp);
            uint16_t *dst = (uint16_t *)((uint8_t *)output_buffer + SHIFT_PICTURE);
            if (!src) { nf_memset(dst, TMPL_LINE, 640); return; }
            for (unsigned x = 0; x < 320u; ++x) {
                const unsigned c = frank_rgb222(vbe_truecolor_next(&src, bpp)) | TMPL_LINE;
                dst[x] = (uint16_t)(c | (c << 8));
            }
#endif
        } else if (!video_profile_is_ega()) {
            // VGA/MCGA 256-color mode 13h
            render_gfx_line_from_sram(line, output_buffer);
        }
        return;
    }
    // mode 0 = blanked (AR bit5 cleared during BIOS mode transitions).
    // Emit black pixels with sync bits so the monitor sees a valid signal.
    nf_memset((uint8_t *)output_buffer + SHIFT_PICTURE, TMPL_LINE, 640);
}

static inline void vga_hw_set_mode(int mode);
extern volatile uint8_t video_phys_target;

static int last_vga_mode = -1;

/* 720 dots in text and in graphics. The renderers take the rest from the
 * 6845. The OSD is drawn in 640x480, and the physical mode comes back here
 * when it is gone. */
static void HERCULES_CODE(vga_hw_new_frame_hercules)(void) {
    int cx, cy, cs, ce;
    if (vga_6845_cursor_info(vga_state, &cx, &cy, &cs, &ce)) {
        vga_hw_set_cursor(cx, cy, cs, ce, 0);
        cursor_blink_state = vga_get_cursor_blink_phase(vga_state);
    } else {
        vga_hw_set_cursor(-1, -1, 0, 0, 0);
    }
    vga_text_blink_state = vga_text_attr_state(vga_state->ar[0x10], time_us_32());
    current_mode = 2;
    gfx_submode = HERC_SUBMODE;
    const uint8_t want = osd_is_visible() ? 0 : HERC_PHYS_MODE;
    if (want == video_phys_target) return;
#if defined(M2P2_HSTX_AUDIO)
    if (want) hstx_audio_no_vic();
#endif
    video_phys_request(want);
}

/* Text for the outputs, its graphics modes, too: 640 dots of the 16 colours,
 * which the text renderers get from vga_tga.c. */
static void TGA_CODE(vga_hw_new_frame_tga)(void) {
    int cx, cy, cs, ce;
    if (vga_6845_cursor_info(vga_state, &cx, &cy, &cs, &ce)) {
        vga_hw_set_cursor(cx, cy, cs, ce, 0);
        cursor_blink_state = vga_get_cursor_blink_phase(vga_state);
    } else {
        vga_hw_set_cursor(-1, -1, 0, 0, 0);
    }
    vga_text_blink_state = vga_text_attr_state(vga_state->ar[0x10], time_us_32());
    if (last_vga_mode != 1) {
        vga_hw_set_mode(1);
        last_vga_mode = 1;
    }
    const int lines = (int)vga_tga_lines(vga_state) * 2;
    active_start = (N_LINES_VISIBLE - lines) / 2;
    active_end = active_start + lines;
}

static void vga_hw_new_frame_deferred(void) {
    if (!vga_state) return;
    if (video_profile_has_6845()) {
        if (video_profile_is_tga())
            vga_hw_new_frame_tga();
        else
            vga_hw_new_frame_hercules();
        return;
    }
    // Update cursor
    int cx, cy, cs, ce, cv;
    vga_get_cursor_info(vga_state, &cx, &cy, &cs, &ce, &cv);
    int char_height = vga_get_char_height(vga_state);
    if (cv) {
        vga_hw_set_cursor(cx, cy, cs, ce, char_height);
        // Sync cursor blink phase with emulator
        cursor_blink_state = vga_get_cursor_blink_phase(vga_state);
    } else {
        vga_hw_set_cursor(-1, -1, 0, 0, 16);  // Hide cursor
    }

    // Update VGA mode
    int vga_mode = vga_get_mode(vga_state);
    const bool mode_changed = vga_mode != last_vga_mode;
    if (mode_changed) {
        vga_hw_set_mode(vga_mode);
        last_vga_mode = vga_mode;
    }

    if (vga_mode == 1) {
        /* Attribute blink is independent of cursor visibility and phase. */
        vga_text_blink_state = vga_text_attr_state(vga_state->ar[0x10], time_us_32());
        /* MC6845 R6 counts rows; VGA vertical display end counts lines. */
        const bool cga_text = vga_state->cga_text_cols != 0;
        unsigned lines = cga_text ? (unsigned)vga_state->cga_text_rows * 8u :
                         (vga_state->cr[0x12] |
                          ((vga_state->cr[7] & 2u) << 7) |
                          ((vga_state->cr[7] & 0x40u) << 3)) + 1u;
        unsigned shift = cga_text ? 0u : (vga_state->cr[9] >> 7) & 1u;
        if (!shift && lines <= N_LINES_VISIBLE / 2) {
            shift = 1;
            lines *= 2;
        }
        if (lines > N_LINES_VISIBLE) lines = N_LINES_VISIBLE;
        text_line_shift = shift;
        active_start = (N_LINES_VISIBLE - (int)lines) / 2;
        active_end = active_start + (int)lines;
    }

    // Update palette and graphics submode for graphics modes
    if (vga_mode == 2) {
#ifdef MURM_EXT_HOST
        return; /* Graphics belongs to SLAVE; no local palette or mode work. */
#endif
        const int previous_submode = gfx_submode;
        const bool palette_dirty = vga_is_palette_dirty(vga_state);
        int gfx_w, gfx_h;
        int gfx_submode = vga_get_graphics_mode(vga_state, &gfx_w, &gfx_h);
        int line_offset = vga_get_line_offset(vga_state);
        if (gfx_submode == 2) {
            if (gfx_w <= 320) {
                gfx_submode = 6; // EGA 320*
            }
        }
        const bool refresh_palette = palette_dirty || mode_changed ||
                                     previous_submode != gfx_submode;
        vga_hw_set_gfx_mode(gfx_submode, gfx_w, gfx_h, line_offset);

#if !defined(MURM_EXT_HOST)
        if (gfx_submode == 10) {
#if !defined(M2P2_HSTX_AUDIO)
            // PIO DVI uses its existing palette LUT as a fixed RGB332 cube.
            // Do not modify the emulated DAC; a later indexed mode reloads it.
            if (!SELECT_VGA && refresh_palette) {
                for (unsigned i = 0; i < 252u; ++i) {
                    const unsigned r = i >> 5, g = (i >> 2) & 7u, b = i & 3u;
                    graphics_set_palette_hdmi((r << 5) | (r << 2) | (r >> 1),
                                              (g << 5) | (g << 2) | (g >> 1),
                                              b * 85u, i);
                }
            }
#endif
            return;
        }
#endif
        if (gfx_submode == 1 || gfx_submode == 4) {
            if (!refresh_palette) return;
            // Resolve guest AC -> DAC once, not in a scanline ISR.
            uint8_t rgb[48];
            vga_get_palette16(vga_state, rgb);
            if (gfx_submode == 1) {
                for (unsigned i = 0; i < 4; ++i) {
                    const uint8_t *p = rgb + 3u * i;
                    if (SELECT_VGA)
                        cga_palette[i] = vga_color_to_output(p[0], p[1], p[2]);
                    else
                        graphics_set_palette_hdmi(c6_to_8(p[0]), c6_to_8(p[1]),
                                                  c6_to_8(p[2]), i);
                }
            } else if (SELECT_VGA) {
                cga_palette[0] = vga_color_to_output(rgb[0], rgb[1], rgb[2]);
                cga_palette[3] = vga_color_to_output(rgb[3], rgb[4], rgb[5]);
            } else {
                uint8_t pair_rgb[6];
                for (unsigned i = 0; i < 6; ++i)
                    pair_rgb[i] = c6_to_8(rgb[i]);
                graphics_set_mono_palette_hdmi(pair_rgb);
            }
            return;
        }

        // Restore the full DAC LUT on transitions out of CGA, even if
        // only the graphics geometry changed (no DAC write). The paired
        // planar modes use their own palette on both PIO DVI and HSTX.
        if (refresh_palette) {
            if (SELECT_VGA || (gfx_submode != 2 && gfx_submode != 9))
                vga_hw_set_palette(vga_get_palette(vga_state));
        }

        // AC and DAC writes set palette_dirty. Do not rebuild 256 TMDS
        // pairs every frame, especially during the shorter SVGA scanlines.
        if (gfx_submode == 2 || gfx_submode == 6 || gfx_submode == 9) {
            static uint8_t last_ega_pal[48];
            uint8_t ega_pal[48];
            vga_get_palette16(vga_state, ega_pal);
            if (refresh_palette || memcmp(ega_pal, last_ega_pal, sizeof ega_pal)) {
                vga_hw_set_palette16(ega_pal);
                memcpy(last_ega_pal, ega_pal, sizeof ega_pal);
            }
            return;
        }
        // Mode 11h keeps its existing black/white rendering, independent
        // of the previously selected CGA foreground/background.
        if (gfx_submode == 8 && !SELECT_VGA && refresh_palette) {
            const uint8_t rgb[6] = {0, 0, 0, 255, 255, 255};
            graphics_set_mono_palette_hdmi(rgb);
        }
    }
}

// ============================================================================
// Core 1 ISR load meter
// Displayed as a 5-pixel-tall bar in the inactive region BELOW the active
// picture (lines active_end .. N_LINES_VISIBLE-1, typically 440..479 = 40 px).
//   RED    = ISR busy time fraction of full frame
//   GREEN  = remaining budget
//   YELLOW = 4px marker at left edge when a missed/late ISR was detected
// 640 pixels wide = full frame budget.
// ============================================================================
#define LOAD_BAR_ENABLE  0   // set to 0 to disable
#define LOAD_BAR_HEIGHT  10   // 5px ISR load + 5px new_frame duration

#if LOAD_BAR_ENABLE
static uint32_t isr_busy_us_acc  = 0;
static uint32_t isr_busy_us_prev = 0;
static uint32_t blank_frame_count = 0;
static uint32_t blank_frame_prev  = 0;
// Missed ISR: detected when current_line jumps by >1 between two calls
static uint32_t missed_isr_count = 0;
static uint32_t missed_isr_prev  = 0;
// Once any missed ISR or blank frame is detected, stay yellow forever
static uint32_t anomaly_ever_seen = 0;
// PIO TX stall detected (FDEBUG.TXSTALL) - confirmed sync loss
static uint32_t pio_stall_ever_seen = 0;
// Max observed vga_hw_new_frame duration in µs (for debugging long new_frame calls)
static uint32_t new_frame_max_us = 0;

// Frame period in µs — computed in vga_hw_init() to avoid overflow.
static uint32_t frame_period_us = 16688u;

// Render the load bar directly into a line buffer.
// Called for absolute scanlines in range [active_end .. active_end+LOAD_BAR_HEIGHT).
static void __time_critical_func(render_load_bar)(uint32_t abs_line,
                                                   uint32_t *output_buffer) {
    if (abs_line < (uint32_t)active_end) return;
    if (abs_line >= (uint32_t)active_end + LOAD_BAR_HEIGHT) return;

    uint8_t *out = (uint8_t *)output_buffer + SHIFT_PICTURE;

    // Top 5 rows: ISR total load (red/green/yellow/blue as before)
    // Bottom 5 rows: vga_hw_new_frame() duration vs 32µs budget (orange/green)
    bool is_bottom = (abs_line >= (uint32_t)active_end + 5);

    if (!is_bottom) {
        // ISR load bar
        uint32_t busy  = isr_busy_us_prev;
        uint32_t total = frame_period_us ? frame_period_us : 16688u;
        if (busy > total) busy = total;
        uint32_t red_px = (busy * 640u) / total;

        uint8_t idle_color;
        if (pio_stall_ever_seen)
            idle_color = 0xC3u;  // blue
        else if (anomaly_ever_seen)
            idle_color = 0xFCu;  // yellow
        else
            idle_color = 0xCCu;  // green

        for (uint32_t x = 0; x < 640; x++)
            out[x] = (x < red_px) ? 0xF0u : idle_color;
    } else {
        // new_frame duration bar: budget = 32µs = one scanline
        // ORANGE pixel: R=3,G=1,B=0 → 0xC0|0x34 = 0xF4
        uint32_t nf = new_frame_max_us;
        uint32_t budget = 32u;
        if (nf > 640u) nf = 640u;  // cap visual at 640µs (20× budget)
        // Scale: 640px = 20 × budget; each px = 1µs
        uint32_t orange_px = (nf < 640u) ? nf : 640u;
        // Mark the budget boundary with a bright white tick
        for (uint32_t x = 0; x < 640; x++) {
            if (x == budget)
                out[x] = 0xFFu;  // white tick at 32µs mark
            else if (x < orange_px)
                out[x] = 0xF4u;  // orange: used new_frame time
            else
                out[x] = 0xCCu;  // green: spare
        }
    }
}
#endif

// Deferred frame update flag (set in ISR, processed outside)
volatile uint32_t __scratch_y("frame_update_request") frame_update_request = 0;

// ============================================================================
// Physical 800x600 output for VBE 102h and 720x480 for Hercules (shared
// with the HDMI driver)
// ============================================================================
/*
 * video_phys_target / video_phys_cur: 0 = 640x480 (every other mode),
 * 1 = 800x600@72 (50.4 MHz pixel clock, an integer divider at 504 MHz),
 * 2 = 800x600@60 (backend/clock-specific timing, +/+ sync),
 * 3 = 720x480@60 (Hercules: both text and graphics, -/- sync).
 *
 * The per-frame update asks for a mode with video_phys_request(); the
 * video ISR applies it at its next line without stopping DMA or PIO: it
 * swaps the PIO divider and the line DMA reload count (taken on the next
 * trigger) and switches its line buffers. The monitor sees one broken frame
 * and resyncs, as on any mode change.
 */
volatile uint8_t video_phys_target = 0;
volatile uint8_t video_phys_cur = 0;
volatile uint32_t video_phys_div = 0;    // PIO clkdiv register for the target
static uint8_t video_svga_sel = 1;       // menu: 1 = 72 Hz, 2 = 60 Hz

// Current 800x600 or 720x480 timing, in pixels / lines (set by video_svga_timing())
uint16_t svga_line_px, svga_hs_px, svga_active_x;
uint16_t svga_height, svga_lines_total, svga_vs_begin, svga_vs_end;
bool svga_negative;                      // sync polarity

/* PIO clock divider register for a physical mode: the VGA PIO outputs one
 * pixel per cycle, the HDMI one bit (1/10 pixel) per cycle. */
static uint32_t __attribute__((noinline)) video_phys_div_calc(uint8_t t) {
    float hz;
    if (t == 1) {
        hz = MURM_TIMING_800_72(MURM_TIMING_PCLK);
    } else if (t == 2) {
        // Keep the divider tied to the already selected geometry, including
        // VGA reclocking: selecting a new row requires a full mode switch.
        if (SELECT_VGA && svga_line_px == MURM_TIMING_800_60_VGA(MURM_TIMING_HTOTAL))
            hz = MURM_TIMING_800_60_VGA(MURM_TIMING_PCLK);
        else if (!SELECT_VGA && svga_line_px == MURM_TIMING_800_60_DVI(MURM_TIMING_HTOTAL))
            hz = MURM_TIMING_800_60_DVI(MURM_TIMING_PCLK);
        else
            hz = MURM_TIMING_800_60_VESA(MURM_TIMING_PCLK);
    } else if (t == HERC_PHYS_MODE) {
        hz = SELECT_VGA ? MURM_TIMING_720_VGA(MURM_TIMING_PCLK) :
                          MURM_TIMING_720_HDMI(MURM_TIMING_PCLK);
    } else {
        hz = SELECT_VGA ? VGA_CLK : MURM_TIMING_640_HSTX(MURM_TIMING_PCLK);
    }
    if (!SELECT_VGA) hz *= 10.0f;
    float d = (float)clock_get_hz(clk_sys) / hz;
    uint32_t di = (uint32_t)d;
    uint32_t df = (uint32_t)((d - (float)di) * 256.0f);
    return (di << 16) | (df << 8);
}

static void video_svga_timing(uint8_t t);

/* Flash, not inlined: called from RAM code only when the mode changes. The
 * 800x600 timing is set here, ahead of the switch; while an 800x600 ISR
 * still runs with the other refresh, that only spoils the switching frame. */
void __attribute__((noinline)) video_phys_request(uint8_t t) {
    if (t)
        video_svga_timing(t);
    video_phys_div = video_phys_div_calc(t);
    __dmb();
    video_phys_target = t;
}

void vga_hw_set_svga_refresh(int hz) {
    video_svga_sel = (hz == 60) ? 2 : 1;
}

static void video_svga_timing(uint8_t t) {
    // PIO consumers send sync, back porch, picture, front porch in that
    // order. These are the same fields used by the HSTX timing catalogue.
#define APPLY_ROW(p, w, h, fp, hs, bp, vf, vs, vb, pos, div) do { \
        svga_line_px = (w) + (fp) + (hs) + (bp); \
        svga_hs_px = (hs); svga_active_x = (hs) + (bp); \
        svga_height = (h); svga_negative = !(pos); \
        svga_lines_total = (h) + (vf) + (vs) + (vb); \
        svga_vs_begin = (h) + (vf); svga_vs_end = (h) + (vf) + (vs) - 1; \
    } while (0)
    if (t == HERC_PHYS_MODE) {
        if (SELECT_VGA)
            MURM_TIMING_720_VGA(APPLY_ROW);
        else
            MURM_TIMING_720_HDMI(APPLY_ROW);
    } else if (t != 2) {
        MURM_TIMING_800_72(APPLY_ROW);
    } else if (SELECT_VGA && clock_get_hz(clk_sys) % MURM_TIMING_800_60_VGA(MURM_TIMING_PCLK) == 0) {
        // Integer VGA PIO divider, using the already allocated video_lines.
        MURM_TIMING_800_60_VGA(APPLY_ROW);
#if !defined(M2P2_HSTX_AUDIO)
    } else if (!SELECT_VGA && clock_get_hz(clk_sys) == 504000000u) {
        // 504 / (10 * 33.6) = 1.5, rather than the legacy 1.26 divider.
        MURM_TIMING_800_60_DVI(APPLY_ROW);
#endif
    } else {
        MURM_TIMING_800_60_VESA(APPLY_ROW);
    }
#undef APPLY_ROW
}

#if defined(PICO_RP2350) && PICO_RP2350
/* Published by the physical scanout core, not the emulated PIT. */
volatile uint32_t frank_video_frame_count;
#endif

/* VGA latches CRTC Start Address at the beginning of vertical retrace.
 * HSTX publishes that edge separately from its late-blank geometry update. */
void __not_in_flash_func(video_latch_start_address)(void) {
    if (!vga_state) return;
    const volatile uint8_t *cr = vga_state->cr;
    // Core 0 writes the CRTC registers. Re-read the high byte if it
    // changed during the sample. Separate guest OUTs are not atomic.
    uint8_t hi, lo;
    do {
        hi = cr[0x0c];
        lo = cr[0x0d];
    } while (hi != cr[0x0c]);
    frame_vram_offset = (uint16_t)((hi << 8) | lo);
#if defined(PICO_RP2350) && PICO_RP2350
    __dmb();
    ++frank_video_frame_count;
#endif
}

void __not_in_flash_func(video_latch_frame_aux)(int visible) {
    if (!vga_state) return;
    const uint8_t *cr = vga_state->cr;
    frame_pixel_panning = vga_state->ar[0x13] & 0x07;
    int lc = (int)cr[0x18]
           | (((int)cr[0x07] & 0x10) << 4)
           | (((int)cr[0x09] & 0x40) << 3);
    frame_line_compare = (lc < visible && (lc > 0 || gfx_submode == 5)) ? lc : -1;
}

/* Keep the existing combined late-blank snapshot for non-HSTX outputs. */
void __not_in_flash_func(video_latch_frame)(int visible) {
    video_latch_start_address();
    video_latch_frame_aux(visible);
}

/* 640x480: buffer pointers and sync templates (init, and back from 800). */
static void __not_in_flash_func(vga_lines_640_init)(void) {
    for (int i = 0; i < 4; i++)
        lines_pattern[i] = video_lines + i * (LINE_SIZE / 4);
    uint8_t *b = (uint8_t *)lines_pattern[0];
    nf_memset(b, TMPL_LINE, LINE_SIZE);
    nf_memset(b, TMPL_HS, HS_SIZE);
    b = (uint8_t *)lines_pattern[1];
    nf_memset(b, TMPL_VS, LINE_SIZE);
    nf_memset(b, TMPL_VHS, HS_SIZE);
    for (int i = 2; i < 4; i++) {
        b = (uint8_t *)lines_pattern[i];
        nf_memset(b, TMPL_LINE, LINE_SIZE);
        nf_memset(b, TMPL_HS, HS_SIZE);
    }
}

#define SVGA_ROLE_ACTIVE 0u
#define SVGA_ROLE_BLANK  1u
#define SVGA_ROLE_VSYNC  2u
static uint8_t vga_svga_role[2];
static uint32_t vga_svga_line;

/* +/+ polarity: sync bits idle low; -/- (720x480): high. Bit 6 = HSYNC,
 * bit 7 = VSYNC. Active and blank lines share the template; the active part
 * is drawn per line. */
static void __not_in_flash_func(vga_svga_template)(uint8_t *buf, uint32_t role) {
    uint8_t base = (role == SVGA_ROLE_VSYNC) ? 0x80 : 0x00;
    const uint8_t idle = svga_negative ? TMPL_LINE : 0;
    nf_memset(buf, base ^ idle, svga_line_px);
    nf_memset(buf, (base | 0x40) ^ idle, svga_hs_px);
}

/* VBE 102h line, 800 pixels: one gfx_buffer dword = the four plane bytes of
 * 8 pixels; 100 dwords per line. ega_palette carries the 640x480 (-/-) idle
 * sync bits, masked off here. */
static void __not_in_flash_func(vga_render_vbe4_800)(uint32_t line, uint8_t *buf) {
    uint32_t *out = (uint32_t *)(buf + svga_active_x);
    if (current_mode != 2 || gfx_submode != 9) {
        nf_memset(out, 0, 800);
        return;
    }
    const uint32_t *src = (const uint32_t *)gfx_buffer;
    uint32_t off = (uint32_t)frame_vram_offset + line * 100u;
    for (uint32_t x = 0; x < 100u; ++x) {
        uint32_t p = ega_pack8_from_planes(src[(off + x) & 0xffffu]);
        out[0] = ((uint32_t)ega_palette[p >> 28] |
                  (uint32_t)ega_palette[(p >> 24) & 15u] << 8 |
                  (uint32_t)ega_palette[(p >> 20) & 15u] << 16 |
                  (uint32_t)ega_palette[(p >> 16) & 15u] << 24) & 0x3F3F3F3Fu;
        out[1] = ((uint32_t)ega_palette[(p >> 12) & 15u] |
                  (uint32_t)ega_palette[(p >> 8) & 15u] << 8 |
                  (uint32_t)ega_palette[(p >> 4) & 15u] << 16 |
                  (uint32_t)ega_palette[p & 15u] << 24) & 0x3F3F3F3Fu;
        out += 2;
    }
}

/* Hercules line, 720 pixels. A nibble of dots makes a mask of four pixels:
 * the product puts its bits in bit 0 of the bytes. */
typedef uint32_t __attribute__((may_alias, aligned(1))) herc_pixels_t;

static inline __attribute__((always_inline)) uint32_t herc_pixels(
        unsigned dots, uint32_t fg, uint32_t bg) {
    const uint32_t ones = ((dots & 15u) * 0x00204081u) & 0x01010101u;
    return bg ^ ((ones * 255u) & (fg ^ bg));
}

static inline __attribute__((always_inline)) uint32_t herc_vga_color(unsigned color) {
    return (vga_text_attr_colors[color & 15u] & 0xffu) * 0x01010101u;
}

static void HERCULES_CODE(vga_render_hercules)(uint32_t line, uint8_t *buf) {
    uint8_t *out = buf + svga_active_x;
    herc_line_t at;
    const bool shown = !osd_is_visible() && herc_line(line, &at);
    if (!shown || at.width < HERC_WIDTH)
        nf_memset(out, TMPL_LINE, HERC_WIDTH);
    if (!shown)
        return;
    out += (HERC_WIDTH - at.width) / 2u;
    if (at.mode == 2) {
        const uint32_t fg = herc_vga_color(HERC_WHITE), bg = herc_vga_color(HERC_BLACK);
        const uint32_t bank = herc_graphics_bank(&at);
        for (unsigned col = 0; col < at.cols; ++col) {
            unsigned dots = herc_graphics_dots(&at, bank, col);
            for (unsigned i = 0; i < 4u; ++i, dots >>= 4, out += 4)
                *(herc_pixels_t *)out = herc_pixels(dots, fg, bg);
        }
        return;
    }
    const uint8_t *font = herc_text_font(&at);
    const int cursor = herc_text_cursor(&at);
    const bool underline = herc_text_underline(&at);
    unsigned cached = 0x100u;
    uint32_t fg = 0, bg = 0;
    for (unsigned col = 0; col < at.cols; ++col, out += 9) {
        unsigned attr;
        const unsigned dots = herc_text_dots(&at, font, cursor, underline, col, &attr);
        if (attr != cached) {
            const unsigned colors = herc_text_colors(attr);
            fg = herc_vga_color(colors);
            bg = herc_vga_color(colors >> 4);
            cached = attr;
        }
        *(herc_pixels_t *)out = herc_pixels(dots, fg, bg);
        *(herc_pixels_t *)(out + 4) = herc_pixels(dots >> 4, fg, bg);
        out[8] = (uint8_t)(dots & 0x100u ? fg : bg);
    }
}

static void __not_in_flash_func(vga_phys_switch)(uint8_t t) {
    VGA_PIO->sm[vga_sm].clkdiv = video_phys_div;
    if (t) {
        lines_pattern[0] = video_lines;
        lines_pattern[1] = video_lines + VIDEO_SVGA_BUF_WORDS;
        vga_svga_role[0] = vga_svga_role[1] = 0xFF;
        vga_svga_line = 0;
        dma_channel_set_trans_count(dma_data_chan, svga_line_px / 4u, false);
    } else {
        vga_lines_640_init();
        dma_channel_set_trans_count(dma_data_chan, LINE_SIZE / 4, false);
    }
    video_phys_cur = t;
}

/*
 * 800x600 and 720x480 scanline ISR. Same pipeline as the 640x480 one: at entry line N+1
 * is being sent and the control source set here is used for N+2. Every
 * line, blank ones included, goes through two ping-pong buffers (both line
 * totals are even, so the parity holds across the frame wrap); a buffer
 * is re-templated only when its role (active/blank/vsync) changes.
 */
static void __not_in_flash_func(vga_isr_800)(void) {
    uint32_t line = vga_svga_line;
    vga_svga_line = (line + 1u >= svga_lines_total) ? 0u : line + 1u;
    if (line == 0)
        frame_update_request = 1;

    if (vga_state) {
        if (line >= svga_height)
            vga_state->st01 |= ST01_V_RETRACE;
        else
            vga_state->st01 &= ~ST01_V_RETRACE;
        vga_state->st01 &= ~ST01_DISP_ENABLE;
    }
    if (line + 4u == svga_lines_total)
        video_latch_frame(svga_height);

    uint32_t prep = line + 2u;
    if (prep >= svga_lines_total)
        prep -= svga_lines_total;
    uint32_t b = prep & 1u;
    uint32_t role = (prep < svga_height) ? SVGA_ROLE_ACTIVE :
                    (prep >= svga_vs_begin && prep <= svga_vs_end) ? SVGA_ROLE_VSYNC :
                    SVGA_ROLE_BLANK;
    uint8_t *buf = (uint8_t *)lines_pattern[b];
    dma_channel_set_read_addr(dma_ctrl_chan, &lines_pattern[b], false);
    if (vga_svga_role[b] != role) {
        vga_svga_template(buf, role);
        vga_svga_role[b] = (uint8_t)role;
    }
    if (role == SVGA_ROLE_ACTIVE) {
        if (video_profile_is_hercules())
            vga_render_hercules(prep, buf);
        else
            vga_render_vbe4_800(prep, buf);
    }

    if (vga_state)
        vga_state->st01 |= ST01_DISP_ENABLE;
    tsr1_dispatch();
}

static void __isr  __not_in_flash_func(dma_handler_vga)(void) {
    dma_hw->ints0 = 1u << dma_ctrl_chan;
    if (video_phys_target != video_phys_cur)
        vga_phys_switch(video_phys_target);
    if (video_phys_cur) {
        vga_isr_800();
        return;
    }
    static uint32_t __scratch_y("current_line") current_line = 0;
    uint32_t line = current_line++;

#if LOAD_BAR_ENABLE
    static uint32_t __scratch_y("prev_line") prev_line    = 0xFFFFFFFF;
    uint32_t t_enter = timer_hw->timerawl;
    // Check PIO FDEBUG.TXSTALL - sticky bit set if PIO ever ran out of data
    // This is the definitive indicator of a DMA underrun causing sync loss.
    uint32_t txstall_bit = 1u << (8 + vga_sm);
    if (VGA_PIO->fdebug & txstall_bit) {
        VGA_PIO->fdebug = txstall_bit;  // clear (write 1 to clear)
        pio_stall_ever_seen = 1;
    }

    // Detect missed ISR: DMA advanced more than 1 line between two ISR calls
    if (prev_line != 0xFFFFFFFF && line > prev_line + 1)
        missed_isr_count += line - prev_line - 1;
    prev_line = line;
#endif

    if (line >= N_LINES_TOTAL) {
        line = current_line = 
#if LOAD_BAR_ENABLE
        prev_line =
#endif
         0;
#if LOAD_BAR_ENABLE
        isr_busy_us_prev  = isr_busy_us_acc;
        isr_busy_us_acc   = 0;
        blank_frame_prev  = blank_frame_count;
        blank_frame_count = 0;
        missed_isr_prev   = missed_isr_count;
        missed_isr_count  = 0;
        if (missed_isr_prev || blank_frame_prev)
            anomaly_ever_seen = 1;
       /* {
            uint32_t t0 = timer_hw->timerawl;
            vga_hw_new_frame();
            uint32_t dt = timer_hw->timerawl - t0;
            if (dt > new_frame_max_us) new_frame_max_us = dt;
            // If new_frame took more than one scanline (~32µs), that's a problem
            if (dt > 32) anomaly_ever_seen = 1;
        }*/
        if (vga_state && vga_get_mode(vga_state) == 0)
            blank_frame_count = 1;
#endif
        // Defer heavy frame work outside ISR
        frame_update_request = 1;
    }
    
    // Update VGA status register 1 (port 0x3DA) from ISR — this is the
    // authoritative source. Core0 reads it as-is without any logic.
    // Bit 0 (DISP_ENABLE): 0 = active display, 1 = blanking interval
    // Bit 3 (V_RETRACE):   1 = vertical retrace, 0 = active display
    if (vga_state) {
        if (line >= N_LINES_VISIBLE) {
            vga_state->st01 |= ST01_V_RETRACE;
        } else {
            vga_state->st01 &= ~ST01_V_RETRACE;
        }
        vga_state->st01 &= ~ST01_DISP_ENABLE; // start visible line-part
    }

    // Latch frame state late in vblank.  The control-channel IRQ is raised
    // only after that channel has already programmed and chained the next
    // data transfer, so this ISR always prepares the line TWO transfers ahead.
    if (line == N_LINES_TOTAL - 4)
        video_latch_frame(N_LINES_VISIBLE);

    /*
     * At ISR entry data line N+1 is already being transmitted.  The control
     * source selected here will be consumed when N+1 finishes, i.e. for N+2.
     * Render N+2 into the opposite ping-pong buffer; never touch the buffer
     * currently being read by data DMA.
     */
    uint32_t prepare_line = line + 2;
    if (prepare_line >= N_LINES_TOTAL)
        prepare_line -= N_LINES_TOTAL;

    if (prepare_line >= N_LINES_VISIBLE) {
        uint32_t sync_buf =
            (prepare_line >= LINE_VS_BEGIN && prepare_line <= LINE_VS_END) ? 1u : 0u;
        dma_channel_set_read_addr(dma_ctrl_chan, &lines_pattern[sync_buf], false);
    } else {
        uint32_t render_buf = 2u + (prepare_line & 1u);

        dma_channel_set_read_addr(dma_ctrl_chan, &lines_pattern[render_buf], false);
        render_line(prepare_line, lines_pattern[render_buf]);
#if LOAD_BAR_ENABLE
        // Load bar goes into the inactive region below active_end (e.g. lines 440-479)
        render_load_bar(prepare_line, lines_pattern[render_buf]);
#endif
    }

    if (vga_state) {
        vga_state->st01 |= ST01_DISP_ENABLE; // start invisible line-part
    }
#if LOAD_BAR_ENABLE
    // Accumulate ISR busy time (µs)
    isr_busy_us_acc += timer_hw->timerawl - t_enter;
#endif

    /* Native TSR1 hook: called once per scanline on core1, after the
       time-critical VGA DMA/render work is complete. Client callbacks run
       in this IRQ context and must return quickly or video timing will fail. */
    tsr1_dispatch();
}

// ============================================================================
// Public API
// ============================================================================
int testPins(uint32_t pin0, uint32_t pin1);
void graphics_init_hdmi();
// From main.c — needed for safe flash access at high clock speeds
extern void set_flash_timings(int cpu_mhz, int cfg_flash);

// HDMI TMDS requires an exact 252 MHz PIO clock. Boost clk_sys to 504 MHz
// so the PIO divider is an integer 2 (no jitter).
#define HDMI_SYS_CLOCK_MHZ 504

static void hdmi_boost_clock(void) {
    int cur_mhz = clock_get_hz(clk_sys) / 1000000;
    if (cur_mhz >= HDMI_SYS_CLOCK_MHZ) return;
    vreg_disable_voltage_limit();
    vreg_set_voltage(VREG_VOLTAGE_1_60);
    sleep_ms(50);
    qspi_hold();        /* core 0 waits in init_hardware() */
    set_flash_timings(HDMI_SYS_CLOCK_MHZ, FLASH_MAX_FREQ_MHZ);
    qspi_release();
    set_sys_clock_khz(HDMI_SYS_CLOCK_MHZ * 1000, false);
    /* clk_peri moved with clk_sys; the UART's divisors did not. */
    extern void console_reclock(void);
    console_reclock();
    // Immediately reinit PSRAM for the new clock speed.
    // Without this, PSRAM runs at ~177 MHz (overclocked) until
    // reconfigure_clocks runs much later, causing intermittent hangs.
    qspi_hold();
    psram_init_with_freq(get_psram_pin(), PSRAM_MAX_FREQ_MHZ);
    qspi_release();
}

/* Recalculate and apply VGA PIO clock divider after a sysclk change. */
void vga_hw_reclock(void) {
    if (!SELECT_VGA) return;
    // Whatever physical mode is on now (640x480 or 800x600)
    VGA_PIO->sm[vga_sm].clkdiv = video_phys_div_calc(video_phys_cur);
#if LOAD_BAR_ENABLE
    frame_period_us = (uint32_t)((float)(LINE_SIZE * N_LINES_TOTAL) * 1000000.0f / VGA_CLK);
#endif
}


void vga_hw_set_boot_output(bool select_vga)
{
    SELECT_VGA = select_vga;
    boot_output_forced = true;
    DBG_PRINT("  Boot video override: %s\n", SELECT_VGA ? "VGA" : "HDMI");
}

void vga_hw_init(void) {
    for(uint32_t i = 0; i < 256; ++i) {
        spread8_lut[i] = spread8(i);
    }
#if defined(M2P2_HSTX_AUDIO)
#if defined(FORCE_VGA)
    const bool hstx_vga = true;
#elif defined(FORCE_HDMI)
    const bool hstx_vga = false;
#else
    const bool hstx_vga = boot_output_forced ? SELECT_VGA : hstx_video_probe_vga();
#endif
    hstx_video_set_vga(hstx_vga);
    // SELECT_VGA selects the PIO renderer. Both HSTX outputs use the HDMI renderer.
    SELECT_VGA = false;
    DBG_PRINT("  Video output: HSTX %s\n", hstx_vga ? "VGA" : "HDMI");
    graphics_init_hdmi();
#else
    #if defined(FORCE_VGA)
        /* Skip the pin probe and commit to VGA. Wins over FORCE_HDMI so a
         * board that defaults to HDMI can still be built for VGA without
         * unpicking its board block. */
        SELECT_VGA = true;
    #elif defined(FORCE_HDMI)
        SELECT_VGA = false;
    #else
        if (!boot_output_forced) {
        #if defined(BOARD_Z2)
            /* Waveshare RP2350-PiZero has HDMI output only. */
            SELECT_VGA = false;
        #else
            uint8_t linkVGA01 = testPins(VGA_BASE_PIN, VGA_BASE_PIN + 1);
            #if defined(BOARD_Z0) || defined(BOARD_Z2) || defined(BOARD_DV)
                SELECT_VGA = linkVGA01 == 0x1F;
            #else
                SELECT_VGA = (linkVGA01 == 0) || (linkVGA01 == 0x1F);
            #endif
            // If HDMI detected, reset tested pins to clean hi-Z state.
            // testPins leaves pull-downs enabled via gpio_deinit(), which can
            // disturb the HDMI differential pair during clock boost.
            if (!SELECT_VGA) {
                gpio_init(VGA_BASE_PIN);
                gpio_set_dir(VGA_BASE_PIN, GPIO_IN);
                gpio_disable_pulls(VGA_BASE_PIN);
                gpio_init(VGA_BASE_PIN + 1);
                gpio_set_dir(VGA_BASE_PIN + 1, GPIO_IN);
                gpio_disable_pulls(VGA_BASE_PIN + 1);
            }
        #endif
        }
    #endif
    DBG_PRINT("  Video output: %s\n", SELECT_VGA ? "VGA" : "HDMI");
    if (!SELECT_VGA) {
        hdmi_boost_clock();
        graphics_init_hdmi();
        return;
    }
    DBG_PRINT("VGA Init (pico-286 style)...\n");

    init_palettes();

    // Calculate clock divider
    float sys_clk = (float)clock_get_hz(clk_sys);
    float clk_div = sys_clk / VGA_CLK;

#if LOAD_BAR_ENABLE
    // Frame period: LINE_SIZE pixels per line, N_LINES_TOTAL lines, at VGA_CLK px/s
    // Use float to avoid 32-bit overflow (800*525*1e6 ≈ 4.2e11)
    frame_period_us = (uint32_t)((float)(LINE_SIZE * N_LINES_TOTAL) * 1000000.0f / VGA_CLK);

    DBG_PRINT("  System clock: %.1f MHz\n", sys_clk / 1e6f);
    DBG_PRINT("  Clock divider: %.4f\n", clk_div);
    DBG_PRINT("  Frame period: %lu us\n", (unsigned long)frame_period_us);
#endif    
    // Line buffers and their sync templates
    vga_lines_640_init();

    // Initialize PIO
    uint offset = pio_add_program(VGA_PIO, &pio_vga_program);
    vga_sm = pio_claim_unused_sm(VGA_PIO, true);
    
    // Configure GPIO pins
    for (int i = 0; i < 8; i++) {
        gpio_init(VGA_BASE_PIN + i);
        gpio_set_dir(VGA_BASE_PIN + i, GPIO_OUT);
        pio_gpio_init(VGA_PIO, VGA_BASE_PIN + i);
        gpio_set_slew_rate(VGA_BASE_PIN + i, GPIO_SLEW_RATE_FAST);
        gpio_set_drive_strength(VGA_BASE_PIN + i, GPIO_DRIVE_STRENGTH_8MA);
    }
    
    // Configure PIO state machine
    pio_sm_set_consecutive_pindirs(VGA_PIO, vga_sm, VGA_BASE_PIN, 8, true);
    
    pio_sm_config c = pio_get_default_sm_config();
    sm_config_set_wrap(&c, offset, offset);
    sm_config_set_fifo_join(&c, PIO_FIFO_JOIN_TX);
    sm_config_set_out_shift(&c, true, true, 32);
    sm_config_set_out_pins(&c, VGA_BASE_PIN, 8);
    
    pio_sm_init(VGA_PIO, vga_sm, offset, &c);
    
    // Set clock divider (16.8 fixed point format: 16 bits integer, 8 bits fraction)
    // clk_div is a float, convert to 24.8 fixed point
    uint32_t div_int = (uint32_t)clk_div;
    uint32_t div_frac = (uint32_t)((clk_div - div_int) * 256.0f);
    uint32_t div_reg = (div_int << 16) | (div_frac << 8);
    VGA_PIO->sm[vga_sm].clkdiv = div_reg;
    
    DBG_PRINT("  Clock divider reg: 0x%08x (int=%d, frac=%d)\n", div_reg, div_int, div_frac);
    
    pio_sm_set_enabled(VGA_PIO, vga_sm, true);
    
    // Initialize DMA
    dma_data_chan = dma_claim_unused_channel(true);
    dma_ctrl_chan = dma_claim_unused_channel(true);
    
    // Data channel
    dma_channel_config c0 = dma_channel_get_default_config(dma_data_chan);
    channel_config_set_transfer_data_size(&c0, DMA_SIZE_32);
    channel_config_set_read_increment(&c0, true);
    channel_config_set_write_increment(&c0, false);
    channel_config_set_high_priority(&c0, true);
    
    uint dreq = (VGA_PIO == pio0) ? DREQ_PIO0_TX0 + vga_sm : DREQ_PIO1_TX0 + vga_sm;
    channel_config_set_dreq(&c0, dreq);
    channel_config_set_chain_to(&c0, dma_ctrl_chan);
    
    dma_channel_configure(dma_data_chan, &c0, &VGA_PIO->txf[vga_sm],
                          lines_pattern[0], LINE_SIZE / 4, false);
    
    // Control channel
    dma_channel_config c1 = dma_channel_get_default_config(dma_ctrl_chan);
    channel_config_set_transfer_data_size(&c1, DMA_SIZE_32);
    channel_config_set_read_increment(&c1, false);
    channel_config_set_write_increment(&c1, false);
    channel_config_set_high_priority(&c1, true);
    channel_config_set_chain_to(&c1, dma_data_chan);
    
    dma_channel_configure(dma_ctrl_chan, &c1,
                          &dma_hw->ch[dma_data_chan].read_addr,
                          &lines_pattern[0], 1, false);
    
    // Set up interrupt with highest priority to prevent preemption
    // VGA timing is critical - the ISR must run within ~32us (one scanline)
    // to update the DMA read address before the next transfer starts.
    // Priority 0x00 = highest priority on ARM Cortex-M.
    irq_set_exclusive_handler(VGA_DMA_IRQ, dma_handler_vga);
    irq_set_priority(VGA_DMA_IRQ, 0x00);
    dma_channel_set_irq0_enabled(dma_ctrl_chan, true);
    irq_set_enabled(VGA_DMA_IRQ, true);
    
    // Start DMA
    dma_start_channel_mask(1u << dma_data_chan);
    
    DBG_PRINT("  VGA started (640x400 text mode, IRQ priority=0x00)!\n");
#endif
}

static inline void vga_hw_set_mode(int mode) {
    if (!SELECT_VGA && vga_state) { // W/A
        if (mode == 1 && current_mode != 1) { // switch to text
            required_to_repair_text_pal = true;
        }
        if (mode == 2 && current_mode != 2) { // switch to graphics
//            vga_state->palette_dirty = 1;
        }
    }
    // Ignore mode 0 (blank): this is a transient state the BIOS sets
    // while reprogramming registers during mode switches.  If we apply
    // it we permanently black out the display until the next reboot.
    // The render_line() fallback already outputs a valid blank scanline
    // for current_mode==0 so the monitor signal stays clean.
    if (mode == 0) return;
    if (mode == 1) {
        active_start = DEFAULT_ACTIVE_START;
        active_end = DEFAULT_ACTIVE_END;
        if (video_phys_target)
            video_phys_request(0);   // back to 640x480
    }
    current_mode = mode;
}

void __time_critical_func(vga_hw_set_cursor)(int x, int y, int start, int end, int char_height) {
    cursor_x = x;
    cursor_y = y;
    /* Both renderers compare the source glyph scanline, before scaling. */
    (void)char_height;
    cursor_start = start;
    cursor_end = end;
}

// These setters are no longer used — ISR reads VGA registers directly.
// Kept as stubs so any remaining callers still compile.
void vga_hw_set_vram_offset(uint16_t offset)  { (void)offset; }
void vga_hw_set_panning(uint8_t panning)       { (void)panning; }
void vga_hw_set_line_compare(int line)          { (void)line; }

void vga_hw_set_vga_state(VGAState *s) {
    vga_state = s;
}

// Update palette from emulator's 6-bit VGA DAC values
// palette_data is 768 bytes (256 entries × 3 bytes RGB, each 0-63)
// Uses dithering for ~2197 perceived colors from 64 actual colors
void vga_hw_set_palette(const uint8_t *palette_data) {
    for (int i = 0; i < 256; i++) {
        uint8_t r6 = palette_data[i * 3 + 0];
        uint8_t g6 = palette_data[i * 3 + 1];
        uint8_t b6 = palette_data[i * 3 + 2];
        vga_color_to_dithered(r6, g6, b6, i);
    }
#if !defined(M2P2_HSTX_AUDIO)
    if (!SELECT_VGA)
        hdmi_update_vga256_remap(palette_data);
#endif
}

// Update EGA 16-color palette from AC palette registers
// palette16_data is 48 bytes (16 entries × 3 bytes RGB, each 0-63)
void vga_hw_set_palette16(const uint8_t *palette16_data) {
#if defined(M2P2_HSTX_AUDIO)
    const bool diagonal_only = hstx_video_is_vga();
#else
    const bool diagonal_only = false;
#endif
    for (int i = 0; i < 16; i++) {
        uint8_t r6 = palette16_data[i * 3 + 0];
        uint8_t g6 = palette16_data[i * 3 + 1];
        uint8_t b6 = palette16_data[i * 3 + 2];
        if (SELECT_VGA) {
            ega_palette[i] = vga_color_to_output(r6, g6, b6);
        } else {
            if (gfx_submode == 2 || gfx_submode == 9) {
                // Analog HSTX caches only diagonal pairs, one word per colour.
                for (int j = diagonal_only ? i : 0; j < (diagonal_only ? i + 1 : 16); j++) {
                    uint8_t rj = palette16_data[j * 3 + 0];
                    uint8_t gj = palette16_data[j * 3 + 1];
                    uint8_t bj = palette16_data[j * 3 + 2];
                    graphics_set_palette_hdmi2(
                        c6_to_8(r6), c6_to_8(g6), c6_to_8(b6),
                        c6_to_8(rj), c6_to_8(gj), c6_to_8(bj),
                        (i << 4) | j
                    );
                }
            } else {
                graphics_set_palette_hdmi(c6_to_8(r6), c6_to_8(g6), c6_to_8(b6), i);
            }
        }
    }
}

// Set graphics sub-mode: 1=CGA4, 2=EGA, 3=VGA256, 4=CGA2, 5=ModeX, 7=VBE packed8, 8=mono640
/* Settings menu: stretch 350-line modes over 400 lines (every 8th line
 * doubled) instead of showing them 1:1 with black bands. Default off. */
static uint8_t vga_stretch_350 = 0;

void vga_hw_set_stretch_350(bool on) {
    vga_stretch_350 = on ? 1 : 0;
}

void __time_critical_func(vga_hw_set_gfx_mode)(int submode, int width, int height, int line_offset) {
    gfx_submode = submode;
    gfx_width = width;
    gfx_height = height;
    gfx_line_offset = (submode == 5 || line_offset > 0) ? line_offset : (width / 8);
    gfx_sram_stride = (width / 8) + 1;

    // Adjust active display area based on mode requirements
    if (submode == 5) {
        const int lines = height <= N_LINES_VISIBLE / 2 ? height * 2 :
                          (height < N_LINES_VISIBLE ? height : N_LINES_VISIBLE);
        active_start = (N_LINES_VISIBLE - lines) / 2;
        active_end = active_start + lines;
    } else if (height > 400) {
        // 480-line modes, including VGA mode 12h.
        active_start = 0;
        active_end = N_LINES_VISIBLE;  // 480
    } else if (!vga_stretch_350 && height > 200 && height < 400) {
        // 350-line EGA modes (0Fh/10h) and the like: show them 1:1, centred
        // in the 400-line window. Stretching 350 source lines over 400
        // output lines repeats every 8th line, which shows as lines that are
        // thicker than the rest. The renderers then map line -> src 1:1.
        active_start = DEFAULT_ACTIVE_START + (int)((400u - (unsigned)height) >> 1);
        active_end = active_start + height;
    } else {
        active_start = DEFAULT_ACTIVE_START;
        active_end = DEFAULT_ACTIVE_END;
    }

    // VBE 102h: physical 800x600 at the refresh chosen in the menu.
    // Analog HSTX has a single 42 MHz (~60 Hz) SVGA timing.
    uint8_t want = (submode == 9 && width == 800 && height == 600) ? video_svga_sel : 0;
#if defined(M2P2_HSTX_AUDIO)
    if (want && hstx_video_is_vga()) want = 2;
#endif
    if (want != video_phys_target)
        video_phys_request(want);
}

extern uint32_t conv_color[1024], conv_color2[1024];

/*
 * While the OSD is up, the per-frame update (geometry, palettes, cursor,
 * mode switches) is frozen: it would otherwise put the guest mode's
 * geometry and palette back under the OSD every frame. It runs from a
 * timer on core 1, the OSD on core 0, hence the busy flag.
 */
static volatile uint8_t vga_hw_frozen = 0;
static volatile uint8_t vga_hw_deferred_busy = 0;

void vga_hw_freeze(bool on) {
    vga_hw_frozen = on ? 1 : 0;
    __dmb();
    if (on) {
        while (vga_hw_deferred_busy)
            tight_loop_contents();
        // The OSD is drawn in 640x480: wait for the video ISR to leave
        // 800x600 (asked for by the frozen per-frame update, below). The
        // timeout covers video not running yet (early boot errors).
        uint32_t t0 = time_us_32();
        while (video_phys_cur && time_us_32() - t0 < 100000u)
            tight_loop_contents();
    }
}

/* OSD geometry: the 640x400 text window, whatever mode the guest is in. */
void vga_hw_set_osd_geometry(void) {
    active_start = DEFAULT_ACTIVE_START;
    active_end = DEFAULT_ACTIVE_END;
}

/*
 * Fallback when the state saved by the OSD could not be read back (no SD
 * card): have the next frame rebuild mode, geometry and palettes from the
 * emulated VGA state.
 */
void vga_hw_refresh_all(void) {
    last_vga_mode = -1;
    if (vga_state)
        vga_state->palette_dirty = 1;
    if (!SELECT_VGA)
        required_to_repair_text_pal = true;
    vga_hw_set_osd_geometry();
}

void __not_in_flash_func(vga_hw_process_deferred)(void) {
    if (!frame_update_request)
        return;
    frame_update_request = 0;
    vga_hw_deferred_busy = 1;
    __dmb();
    if (vga_hw_frozen) {
        if (video_phys_target)
            video_phys_request(0);   // OSD: 640x480
        vga_hw_deferred_busy = 0;
        return;
    }
#if LOAD_BAR_ENABLE
    uint32_t t0 = timer_hw->timerawl;
#endif
#if !defined(M2P2_HSTX_AUDIO)
    if (!SELECT_VGA && required_to_repair_text_pal) {
        required_to_repair_text_pal = false;
        // Restore the text pair palette
        dos_api_memcpy(conv_color, conv_color2, 1024 * sizeof(uint32_t));
        if (vga_state)
            vga_state->palette_dirty = 1;
    }
#endif
    vga_hw_new_frame_deferred();
#if LOAD_BAR_ENABLE
    uint32_t dt = timer_hw->timerawl - t0;
    if (dt > new_frame_max_us)
        new_frame_max_us = dt;
    if (dt > 32)
        anomaly_ever_seen = 1;
#endif
    vga_hw_deferred_busy = 0;
}
