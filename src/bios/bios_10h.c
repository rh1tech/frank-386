#include "video_profile.h"
#include "../compat/frank/text_overlay.h"
#if defined(M2P2_HSTX_AUDIO)
#include "hstx_video.h"
#endif
#include <stdio.h>
#include "286/cpu.h"
#include "bios.h"
#include "pc.h"
#include "vga.h"
#ifdef MURM_EXT_HOST
#include "ext_host_vga.h"
#include "ext_host_client.h"
#include "svga_rpc.h"
#endif
#include "board_config.h"
#ifdef VGA_VBE101_BANDED
#include "vbe_indexed.h"
#include "fdos/psram_alloc.h"
#include "fdos/psram_layout.h"
#endif
#include "hardware/clocks.h"

#define BIOS_FONT_SEG       0xF000
#define BIOS_FONT8X16_OFF   0xA000
#define BIOS_FONT8X14_OFF   0xB000
#define BIOS_FONT8X8_OFF    0xBE00

/*
 * INT 10h/AX=1A00h Display Combination Code values.
 *
 * 08h = VGA with analog color display.
 *
 * The native BIOS exposes a VGA-compatible adapter plus a deliberately small
 * VBE 1.2 extension (including 100h packed and 102h 800x600x4 planar).  The legacy display
 * combination code still reports a normal VGA color display, which is what DOS
 * software expects from AX=1A00h.
 */
#define BIOS10_DCC_VGA_COLOR_ANALOG  0x08
#define BIOS10_DCC_EGA_COLOR          0x04
#define BIOS10_DCC_MCGA_COLOR_ANALOG  0x0C

/*
 * INT 10h/AX=1B00h GET FUNCTIONALITY/STATE INFORMATION.
 *
 * ES:DI points to a 64-byte caller buffer.  The first field is a far pointer
 * to the static functionality table.  Keep that table in guest-visible BIOS
 * ROM area, below the built-in font tables.
 */
#define BIOS10_FUNC_STATIC_SEG        BIOS_FONT_SEG
#define BIOS10_FUNC_STATIC_OFF        0x9000
#define BIOS10_FUNC_INFO_SIZE         0x40

/*
 * Minimal VBE 1.2 ROM data. Keep it below the functionality table/font area.
 */
#define BIOS10_VBE_ROM_SEG             BIOS_FONT_SEG
#define BIOS10_VBE_MODELIST_OFF        0x9040
#define BIOS10_VBE_OEM_OFF             0x9050
#define BIOS10_VBE_WINFUNC_OFF         0x9060
#define BIOS10_VBE_MODE_640x400x8      0x0100
#define BIOS10_VBE_MODE_640x480x8      0x0101
#define BIOS10_VBE_MODE_800x600x4      0x0102
#define BIOS10_VBE_MODE_800x600x8      0x0103
#define BIOS10_VBE_MODE_320x200x15     0x010D
#define BIOS10_VBE_MODE_320x200x16     0x010E
#define BIOS10_VBE_MODE_320x200x24     0x010F
#define BIOS10_VBE_WINDOW_KB           64
#ifdef MURM_EXT_HOST
#define BIOS10_VBE_TOTAL_64K_BLOCKS    (HOST_REMOTE_VRAM_BYTES >> 16)
#else
#define BIOS10_VBE_TOTAL_64K_BLOCKS    4
#endif

/*
 * Supported video modes bitmap for INT 10h/AX=1B00h static table.
 *
 * Bits set here match vga_modes[]:
 *   00h..07h, 0Dh..13h
 */
static uint32_t bios10_func_modes_bitmap(void)
{
    switch (video_adapter_profile) {
    case VIDEO_ADAPTER_EGA128:
    case VIDEO_ADAPTER_EGA256: return 0x0001E0FFu;
    case VIDEO_ADAPTER_VGA128: return 0x000BE0FFu;
    case VIDEO_ADAPTER_MCGA:   return 0x000A00FFu;
    default:                   return 0x000FE0FFu;
    }
}

/*
 * INT 10h/AH=12h/BL=10h GET EGA/VGA INFORMATION constants.
 */
#define BIOS10_EGA_INFO_COLOR_IO      0x00  /* active CRTC is 3Dxh */
#define BIOS10_EGA_INFO_MONO_IO       0x01  /* active CRTC is 3Bxh */

/*
 * INT 10h/AH=12h/BL=10h memory-size code returned in BL.
 *
 * 00h =  64 KiB
 * 01h = 128 KiB
 * 02h = 192 KiB
 * 03h = 256 KiB
 *
 * Plain VGA has 256 KiB addressable video RAM.
 */
#define BIOS10_EGA_INFO_MEM_64K       0x00
#define BIOS10_EGA_INFO_MEM_128K      0x01
#define BIOS10_EGA_INFO_MEM_256K      0x03

/*
 * EGA/VGA switch byte fallback for BDA 40:88.
 *
 * 09h is the usual VGA/EGA enhanced color configuration value after mode set:
 * primary EGA/VGA color display, enhanced mode.
 */
#define BIOS10_EGA_SWITCHES_COLOR_ENH 0x09

/*
 * INT 10h/AH=13h write-string mode bits in AL.
 */
#define BIOS10_WRITE_STRING_UPDATE_CURSOR  0x01
#define BIOS10_WRITE_STRING_HAS_ATTRS      0x02

/*
 * VGA Attribute Controller ports/registers.
 *
 * 3DAh read resets the Attribute Controller flip-flop to "index" state.
 * 3C0h is then used first as index port, then as data port.
 * 3C1h reads the selected Attribute Controller register.
 */
#define VGA_INPUT_STATUS_1_COLOR_PORT  0x3DA
#define VGA_ATTR_INDEX_DATA_PORT       0x3C0
#define VGA_ATTR_DATA_READ_PORT        0x3C1

#define VGA_ATTR_ENABLE_DISPLAY        0x20
#define VGA_ATTR_MODE_CONTROL_REG      0x10
#define VGA_ATTR_OVERSCAN_COLOR_REG    0x11
#define VGA_ATTR_COLOR_SELECT_REG      0x14
#define VGA_ATTR_MODE_P54S             0x80

/*
 * VGA DAC / PEL ports.
 *
 * 3C8h = DAC write index.
 * 3C9h = DAC data port: red, green, blue, each 6 bits on standard VGA.
 */
#define VGA_DAC_WRITE_INDEX_PORT       0x3C8
#define VGA_DAC_DATA_PORT              0x3C9
#define VGA_DAC_READ_INDEX_PORT        0x3C7
#define VGA_PEL_MASK_PORT              0x3C6
#define VGA_MISC_OUTPUT_READ_PORT      0x3CC
#define VGA_MISC_OUTPUT_WRITE_PORT     0x3C2
#define VGA_SEQ_INDEX_PORT             0x3C4
#define VGA_SEQ_DATA_PORT              0x3C5
#define VGA_GFX_INDEX_PORT             0x3CE
#define VGA_GFX_DATA_PORT              0x3CF
#define BIOS10_STATE_BLOCK             64

/*
 * INT 10h/AH=0Bh/BH=01h CGA palette selector bits.
 *
 * BL bit 0 selects the CGA 320x200 4-color palette:
 *   0 = green / red     / brown
 *   1 = cyan  / magenta / white
 *
 * BL bit 1 selects high-intensity variant.
 */
#define BIOS10_CGA_PALETTE_ALT         0x01
#define BIOS10_CGA_PALETTE_INTENSE     0x02

/*
 * VGA Attribute Controller palette indexes corresponding to classic CGA
 * 320x200 4-color palettes.
 */
#define BIOS10_CGA_PAL0_COLOR1         0x02
#define BIOS10_CGA_PAL0_COLOR2         0x04
#define BIOS10_CGA_PAL0_COLOR3         0x06
#define BIOS10_CGA_PAL1_COLOR1         0x03
#define BIOS10_CGA_PAL1_COLOR2         0x05
#define BIOS10_CGA_PAL1_COLOR3         0x07

/*
 * INT 10h/AH=0Ch WRITE GRAPHICS PIXEL constants.
 *
 * AL bit 7 requests XOR drawing for graphics modes except 256-color mode 13h.
 * In mode 13h all 8 bits of AL are the pixel color.
 */
#define BIOS10_PIXEL_XOR               0x80

/*
 * Physical VGA memory bases used by BIOS graphics modes.
 */
#define VGA_MEM_BASE_CGA               0xB8000u
#define VGA_MEM_BASE_MDA               0xB0000u
#define VGA_MEM_BASE_GFX               0xA0000u

/*
 * VGA text character generator layout used by this emulator.
 *
 * Low-level renderer reads font bytes from VGA RAM plane 2:
 *
 *   block_base + ch * 32 * 4 + row * 4 + 2
 *
 * where:
 *   32 = maximum VGA character-cell height in bytes;
 *   *4 = emulator stores VGA planes as four consecutive bytes;
 *   +2 = plane 2, the standard VGA font plane.
 *
 * BL in INT 10h/AX=11xx selects one of eight 8 KiB font blocks.
 */
#define BIOS10_FONT_BLOCK_COUNT        8
#define BIOS10_FONT_CHARS_PER_BLOCK    256
#define BIOS10_FONT_MAX_HEIGHT         32
#define BIOS10_FONT_BLOCK_BYTES        (BIOS10_FONT_CHARS_PER_BLOCK * BIOS10_FONT_MAX_HEIGHT)

/*
 * EGA/VGA BIOS Data Area fields used by alternate-select services.
 */
/* Имена и адреса строго по seabios/src/std/bda.h:
 *   40:65 video_msr    - тень Mode-Select Register порта 3x8h
 *   40:87 video_ctl    - бит0 cursor emulation, бит1 grayscale?, бит7 no_clear
 *   40:89 modeset_ctl  - биты 7/4 scan lines, бит1 grayscale summing
 * Прежние имена VIDEO_CTL/VIDEO_MODE_OPTIONS/VIDEO_DISPLAY_DATA были
 * смещены на одно поле и приводили к чтению/записи не тех байт. */
#define BIOS10_BDA_VIDEO_MSR           0x465
#define BIOS10_BDA_VIDEO_CTL           0x487
#define BIOS10_CTL_NO_DEFAULT_PALETTE   0x08
#define BIOS10_BDA_MODESET_CTL         0x489

/*
 * BIOS-private flag: AH=12h/BL=30h explicitly selected a text scan-line
 * mode, so the next mode set should apply it.
 *
 * Живёт в modeset_ctl (40:89) бит 6 - он не используется ни SeaBIOS
 * (vgainit.c: modeset_ctl = 0x51), ни этим BIOS.  Раньше флаг занимал
 * video_ctl бит 7, который SeaBIOS отводит под no_clear (vgabios.c:303),
 * из-за чего set-mode с mode|0x80 ложно взводил флаг, а обычный set-mode
 * (video_ctl = 0x60) стирал выбор BL=30h до того, как он применялся.
 */
#define BIOS10_MC_SCANLINE_SELECTED    0x40

/*
 * BDA 40:89 scan-line selection bits.
 *
 * VGA BIOS convention:
 *   bits 7,4 = 00b -> 350 scan lines
 *   bits 7,4 = 01b -> 400 scan lines
 *   bits 7,4 = 10b -> 200 scan lines
 */
#define BIOS10_MC_VGA_ACTIVE           0x01
#define BIOS10_MC_SCANLINE_MASK        0x90
#define BIOS10_MC_SCANLINE_350         0x00
#define BIOS10_MC_SCANLINE_400         0x10
#define BIOS10_MC_SCANLINE_200         0x80
#define BIOS10_MC_GRAYSCALE_SUMMING    0x02

/*
 * Convert the logical cursor shape stored in BDA to the physical shape
 * required by the current character-cell height, then program the CRTC.
 *
 * The BDA value itself remains unchanged, so INT 10h/AH=03h returns the
 * same shape that was set by software.
 */
static void bios_10h_program_cursor_shape(CPU* cpu, uint16_t shape)
{
    uint8_t start = shape >> 8;
    uint8_t end = shape;

    /*
     * Match SeaBIOS get_cursor_shape().
     * BDA video_ctl bit 0:
     *   0 = emulate old 8-scan-line cursor values
     *   1 = use supplied scan lines directly
     */
    if ((read86(BIOS10_BDA_VIDEO_CTL) & 0x01) == 0) {
        uint8_t emu_start = start & 0x3F;
        uint8_t emu_end = end & 0x1F;
        uint16_t height = readw86(0x485);

        if (height > 8 && emu_end < 8 && emu_start < 0x20) {
            if (emu_end != (uint8_t)(emu_start + 1))
                emu_start =
                    ((uint16_t)(emu_start + 1) * height / 8) - 1;
            else
                emu_start =
                    ((uint16_t)(emu_end + 1) * height / 8) - 2;

            emu_end = ((uint16_t)(emu_end + 1) * height / 8) - 1;
            start = emu_start;
            end = emu_end;
        }
    }

    uint16_t crtc = readw86(0x463);
    if (crtc == 0)
        crtc = 0x3D4;

    cpu_portout8(crtc, 0x0A);
    cpu_portout8(crtc + 1, start);
    cpu_portout8(crtc, 0x0B);
    cpu_portout8(crtc + 1, end);
}

/*
 * Forward declaration: mode-set scan-line selection needs to load the
 * corresponding ROM font into VGA plane-2 font RAM.  The full implementation
 * is below the AX=11xx font services.
 */
static void bios_10h_load_font_block(CPU* cpu,
                                     uint8_t block,
                                     uint32_t src,
                                     uint16_t first_char,
                                     uint16_t count,
                                     uint8_t bytes_per_char);

/* Линейный адрес ROM-шрифта по высоте знакоместа (8/14/16). */
static uint32_t bios_10h_rom_font_src(uint8_t height)
{
    switch (height) {
    case 8:  return ((uint32_t)BIOS_FONT_SEG << 4) + BIOS_FONT8X8_OFF;
    case 14: return ((uint32_t)BIOS_FONT_SEG << 4) + BIOS_FONT8X14_OFF;
    default: return ((uint32_t)BIOS_FONT_SEG << 4) + BIOS_FONT8X16_OFF;
    }
}

/*
 * Update hardware text-mode cursor through the VGA CRT Controller.
 *
 * IBM PC compatible VGA/MDA/CGA adapters store the cursor position
 * inside CRTC registers:
 *
 *   index 0Eh = cursor location high byte
 *   index 0Fh = cursor location low byte
 *
 * The cursor position is NOT stored as X/Y coordinates.
 * Instead, hardware uses a linear character-cell index relative
 * to the start of display memory.
 *
 * Example for standard 80x25 text mode:
 *
 *   row 0 col 0  -> position 0
 *   row 0 col 1  -> position 1
 *   row 1 col 0  -> position 80
 *
 * VGA text memory is organized as:
 *
 *   one character cell = 2 bytes
 *     byte 0 = ASCII character
 *     byte 1 = attribute/color
 *
 * BDA fields used:
 *
 *   40:4A = screen columns
 *   40:4C = video page size in bytes
 *   40:63 = CRTC base port
 *
 * Typical CRTC ports:
 *
 *   3D4h = color adapters (CGA/EGA/VGA)
 *   3B4h = monochrome adapters (MDA/Hercules)
 *
 * page_size is measured in BYTES, while cursor position is measured
 * in CHARACTER CELLS, therefore:
 *
 *   page_size / 2
 *
 * is used when converting page offset into character coordinates.
 *
 * Access protocol:
 *
 *   out(crtc, index)
 *   out(crtc+1, value)
 *
 * This matches real VGA hardware programming.
 */
static void bios_10h_set_crtc_cursor(CPU* cpu,
                                     uint8_t page,
                                     uint8_t row,
                                     uint8_t col)
{
    if (page != read86(0x462)) return;
    /*
     * Number of text columns.
     * Usually 80 in mode 03h.
     */
    uint16_t cols = readw86(0x44A);

    /*
     * Video page size in bytes.
     * Standard VGA text page:
     *   80 * 25 * 2 = 4000 bytes
     * BIOS often rounds to 4096 (1000h).
     */
    uint16_t page_size = readw86(0x44C);

    /*
     * CRT controller I/O base port.
     *
     * 3D4h = color text modes
     * 3B4h = monochrome
     */
    uint16_t crtc = readw86(0x463);

    if (cols == 0)
        cols = 80;

    if (page_size == 0)
        page_size = 0x1000;

    if (crtc == 0)
        crtc = 0x3D4;

    /*
     * Convert page-relative X/Y coordinates into
     * absolute character-cell index.
     *
     * page_size is bytes -> divide by 2 because:
     *   one text cell = 2 bytes
     */
    uint16_t pos =
        (uint16_t)(page * (page_size / 2)) +
        (uint16_t)row * cols +
        col;

#ifdef MURM_EXT_HOST
    if (ext_host_vga_text_cursor(((PC *)cpu->cb.io)->vga, crtc, pos)) return;
#endif

    /*
     * VGA_CRTC_CURSOR_HI (0Eh)
     */
    cpu_portout8(crtc, 0x0E);
    cpu_portout8(crtc + 1, pos >> 8);

    /*
     * VGA_CRTC_CURSOR_LO (0Fh)
     */
    cpu_portout8(crtc, 0x0F);
    cpu_portout8(crtc + 1, pos & 0xFF);
}

typedef struct {
    uint8_t misc;
    uint8_t seq[5];
    uint8_t crtc[25];
    uint8_t gc[9];
    uint8_t ac[21];
} VgaRegs;

typedef struct {
    uint8_t mode;
    uint8_t text;
    uint16_t cols;
    uint8_t rows_minus_1;
    uint8_t char_height;
    uint16_t page_size;
    uint16_t crtc_base;
    uint32_t clear_base;
    uint32_t clear_size;
    const VgaRegs *regs;
} VgaMode;

static const VgaRegs vga_80x25_text = {
    0x67,
    {0x03,0x00,0x03,0x00,0x02},
    {0x5F,0x4F,0x50,0x82,0x55,0x81,0xBF,0x1F,
     0x00,0x4F,0x0D,0x0E,0x00,0x00,0x00,0x00,
     0x9C,0x0E,0x8F,0x28,0x1F,0x96,0xB9,0xA3,0xFF},
    {0x00,0x00,0x00,0x00,0x00,0x10,0x0E,0x00,0xFF},
    {0x00,0x01,0x02,0x03,0x04,0x05,0x14,0x07,
     0x38,0x39,0x3A,0x3B,0x3C,0x3D,0x3E,0x3F,
     0x0C,0x00,0x0F,0x08,0x00}
};

static const VgaRegs vga_40x25_text = {
    0x67,
    {0x03,0x08,0x03,0x00,0x02},
    {0x2D,0x27,0x28,0x90,0x2B,0x80,0xBF,0x1F,
     0x00,0x4F,0x0D,0x0E,0x00,0x00,0x00,0x00,
     0x9C,0x0E,0x8F,0x14,0x1F,0x96,0xB9,0xA3,0xFF},
    {0x00,0x00,0x00,0x00,0x00,0x10,0x0E,0x00,0xFF},
    {0x00,0x01,0x02,0x03,0x04,0x05,0x14,0x07,
     0x38,0x39,0x3A,0x3B,0x3C,0x3D,0x3E,0x3F,
     0x0C,0x00,0x0F,0x08,0x00}
};

static const VgaRegs vga_320x200x4 = {
    0x63,
    {0x03,0x09,0x03,0x00,0x02},
    {0x2D,0x27,0x28,0x90,0x2B,0x80,0xBF,0x1F,
     0x00,0xC1,0x00,0x00,0x00,0x00,0x00,0x00,
     0x9C,0x0E,0x8F,0x14,0x00,0x96,0xB9,0xA3,0xFF},
    {0x00,0x00,0x00,0x00,0x00,0x30,0x0F,0x00,0xFF},
    {0x00,0x13,0x15,0x17,0x02,0x04,0x06,0x07,
     0x10,0x11,0x12,0x13,0x14,0x15,0x16,0x17,
     0x01,0x00,0x03,0x00,0x00}
};

static const VgaRegs vga_640x200x2 = {
    0x63,
    {0x03,0x01,0x01,0x00,0x06},
    {0x5F,0x4F,0x50,0x82,0x54,0x80,0xBF,0x1F,
     0x00,0xC1,0x00,0x00,0x00,0x00,0x00,0x00,
     0x9C,0x0E,0x8F,0x28,0x00,0x96,0xB9,0xA3,0xFF},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x0D,0x00,0xFF},
    {0x00,0x17,0x17,0x17,0x17,0x17,0x17,0x17,
     0x17,0x17,0x17,0x17,0x17,0x17,0x17,0x17,
     0x01,0x00,0x01,0x00,0x00}
};

static const VgaRegs vga_320x200x16 = {
    0x63,
    {0x03,0x01,0x0F,0x00,0x06},
    {0x2D,0x27,0x28,0x90,0x2B,0x80,0xBF,0x1F,
     0x00,0x41,0x00,0x00,0x00,0x00,0x00,0x00,
     0x9C,0x0E,0x8F,0x14,0x00,0x96,0xB9,0xA3,0xFF},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x05,0x0F,0xFF},
    {0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,
     0x10,0x11,0x12,0x13,0x14,0x15,0x16,0x17,
     0x01,0x00,0x0F,0x00,0x00}
};

static const VgaRegs vga_640x200x16 = {
    0x63,
    {0x03,0x01,0x0F,0x00,0x06},
    {0x5F,0x4F,0x50,0x82,0x54,0x80,0xBF,0x1F,
     0x00,0x41,0x00,0x00,0x00,0x00,0x00,0x00,
     0x9C,0x0E,0x8F,0x28,0x00,0x96,0xB9,0xA3,0xFF},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x05,0x0F,0xFF},
    {0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,
     0x10,0x11,0x12,0x13,0x14,0x15,0x16,0x17,
     0x01,0x00,0x0F,0x00,0x00}
};

static const VgaRegs vga_640x350x16 = {
    0xA3,
    {0x03,0x01,0x0F,0x00,0x06},
    {0x5F,0x4F,0x50,0x82,0x54,0x80,0xBF,0x1F,
     0x00,0x40,0x00,0x00,0x00,0x00,0x00,0x00,
     0x83,0x85,0x5D,0x28,0x0F,0x63,0xBA,0xE3,0xFF},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x05,0x0F,0xFF},
    {0x00,0x01,0x02,0x03,0x04,0x05,0x14,0x07,
     0x38,0x39,0x3A,0x3B,0x3C,0x3D,0x3E,0x3F,
     0x01,0x00,0x0F,0x00,0x00}
};

static const VgaRegs vga_640x480x2 = {
    0xE3,
    {0x03,0x01,0x01,0x00,0x06},
    {0x5F,0x4F,0x50,0x82,0x54,0x80,0x0B,0x3E,
     0x00,0x40,0x00,0x00,0x00,0x00,0x00,0x00,
     0xEA,0x8C,0xDF,0x28,0x00,0xE7,0x04,0xE3,0xFF},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x05,0x0F,0xFF},
    {0x00,0x01,0x02,0x03,0x04,0x05,0x14,0x07,
     0x38,0x39,0x3A,0x3B,0x3C,0x3D,0x3E,0x3F,
     0x01,0x00,0x0F,0x00,0x00}
};

static const VgaRegs vga_640x480x16 = {
    0xE3,
    {0x03,0x01,0x0F,0x00,0x06},
    {0x5F,0x4F,0x50,0x82,0x54,0x80,0x0B,0x3E,
     0x00,0x40,0x00,0x00,0x00,0x00,0x00,0x00,
     0xEA,0x8C,0xDF,0x28,0x00,0xE7,0x04,0xE3,0xFF},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x05,0x0F,0xFF},
    {0x00,0x01,0x02,0x03,0x04,0x05,0x14,0x07,
     0x38,0x39,0x3A,0x3B,0x3C,0x3D,0x3E,0x3F,
     0x01,0x00,0x0F,0x00,0x00}
};

static const VgaRegs vga_320x200x256 = {
    0x63,
    {0x03,0x01,0x0F,0x00,0x0E},
    {0x5F,0x4F,0x50,0x82,0x54,0x80,0xBF,0x1F,
     0x00,0x41,0x00,0x00,0x00,0x00,0x00,0x00,
     0x9C,0x0E,0x8F,0x28,0x40,0x96,0xB9,0xA3,0xFF},
    {0x00,0x00,0x00,0x00,0x00,0x40,0x05,0x0F,0xFF},
    {0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,
     0x08,0x09,0x0A,0x0B,0x0C,0x0D,0x0E,0x0F,
     0x41,0x00,0x0F,0x00,0x00}
};

/* Mode 07h: the monochrome adapter. Miscellaneous Output bit 0 puts the CRTC
 * at 3B4h, GR06h the buffer at B0000h, CR14h the underline into the last line
 * of the character. The attribute registers leave black, normal and bright. */
static const VgaRegs vga_80x25_mono = {
    0x66,
    {0x03,0x00,0x03,0x00,0x02},
    {0x5F,0x4F,0x50,0x82,0x55,0x81,0xBF,0x1F,
     0x00,0x4F,0x0D,0x0E,0x00,0x00,0x00,0x00,
     0x9C,0x0E,0x8F,0x28,0x0F,0x96,0xB9,0xA3,0xFF},
    {0x00,0x00,0x00,0x00,0x00,0x10,0x0A,0x00,0xFF},
    {0x00,0x08,0x08,0x08,0x08,0x08,0x08,0x08,
     0x10,0x18,0x18,0x18,0x18,0x18,0x18,0x18,
     0x0E,0x00,0x0F,0x08,0x00}
};

/* Mode 0Fh: 10h on the monochrome adapter, CRTC at 3B4h. Planes 0 (video) and
 * 2 (intensity) make the pixel, AC12h takes the other two out of it. */
static const VgaRegs vga_640x350_mono = {
    0xA2,
    {0x03,0x01,0x0F,0x00,0x06},
    {0x5F,0x4F,0x50,0x82,0x54,0x80,0xBF,0x1F,
     0x00,0x40,0x00,0x00,0x00,0x00,0x00,0x00,
     0x83,0x85,0x5D,0x28,0x0F,0x63,0xBA,0xE3,0xFF},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x05,0x05,0xFF},
    {0x00,0x08,0x00,0x00,0x18,0x18,0x00,0x00,
     0x00,0x08,0x00,0x00,0x00,0x18,0x00,0x00,
     0x0B,0x00,0x05,0x00,0x00}
};

static const VgaMode vga_modes[] = {
    {0x00,1,40,24,16,0x0800,0x3D4,0xB8000,0x8000,&vga_40x25_text},
    {0x01,1,40,24,16,0x0800,0x3D4,0xB8000,0x8000,&vga_40x25_text},
    {0x02,1,80,24,16,0x1000,0x3D4,0xB8000,0x8000,&vga_80x25_text},
    {0x03,1,80,24,16,0x1000,0x3D4,0xB8000,0x8000,&vga_80x25_text},

    {0x04,0,40,24,8, 0x4000,0x3D4,0xB8000,0x4000,&vga_320x200x4},
    {0x05,0,40,24,8, 0x4000,0x3D4,0xB8000,0x4000,&vga_320x200x4},
    {0x06,0,80,24,8, 0x4000,0x3D4,0xB8000,0x4000,&vga_640x200x2},
    {0x07,1,80,24,16,0x1000,0x3B4,0xB0000,0x8000,&vga_80x25_mono},
    /* Tandy; the registers are in bios10_tga_set_mode() */
    {0x08,0,20,24,8, 0x4000,0x3D4,0xB8000,0x4000,NULL},
    {0x09,0,40,24,8, 0x8000,0x3D4,0xB8000,0x8000,NULL},
    {0x0A,0,80,24,8, 0x8000,0x3D4,0xB8000,0x8000,NULL},

    {0x0D,0,40,24,8, 0x2000,0x3D4,0xA0000,0x20000,&vga_320x200x16},
    {0x0E,0,80,24,8, 0x4000,0x3D4,0xA0000,0x20000,&vga_640x200x16},
    {0x0F,0,80,24,14,0x8000,0x3B4,0xA0000,0x20000,&vga_640x350_mono},
    {0x10,0,80,24,14,0x8000,0x3D4,0xA0000,0x20000,&vga_640x350x16},
    {0x11,0,80,29,16,0x0000,0x3D4,0xA0000,0x09600,&vga_640x480x2},
    {0x12,0,80,29,16,0x0000,0x3D4,0xA0000,0x20000,&vga_640x480x16},
    {0x13,0,40,24,8, 0x1000,0x3D4,0xA0000,0x10000,&vga_320x200x256},
};

/* The last refused mode, for the notice on the screen. Programs try several
 * modes in a row, so a graphics mode that works within a second cancels it.
 * A text mode does not: that is how a program gives up. */
static uint16_t bios10_refused_mode;
static bool bios10_refused_taken;
static bool bios10_vbe_probed;          /* 4F00h, and no VBE mode set since */
static uint32_t bios10_refused_first_us, bios10_refused_last_us;

static void bios10_mode_refused(uint16_t mode)
{
    const uint32_t now = get_uticks();
    /* One notice for a program that keeps trying. */
    if (mode != bios10_refused_mode || now - bios10_refused_last_us > 10000000u) {
        bios10_refused_mode = mode;
        bios10_refused_first_us = now;
        bios10_refused_taken = false;
    }
    bios10_refused_last_us = now;
}

extern PC *pc;
uint16_t bios_10h_take_refused_mode(void)
{
    if (!bios10_refused_mode || bios10_refused_taken ||
        get_uticks() - bios10_refused_first_us < 1000000u)
        return 0;
    /* Hercules graphics is set in the registers. FRACTINT asks the BIOS for
     * mode 08h just before that. */
    if (video_profile_is_hercules() && vga_get_mode(pc->vga) == 2) {
        bios10_refused_mode = 0;
        return 0;
    }
    bios10_refused_taken = true;
    return bios10_refused_mode;
}

static const VgaMode *vga_find_mode(uint8_t mode)
{
    if (!video_profile_supports_mode(mode))
        return NULL;
    for (uint8_t i = 0; i < sizeof(vga_modes) / sizeof(vga_modes[0]); i++) {
        if (vga_modes[i].mode == mode)
            return &vga_modes[i];
    }
    return NULL;
}

static bool bios_10h_uses_cga_dac(uint8_t mode)
{
    return (mode >= 0x04 && mode <= 0x06) || mode == 0x0D || mode == 0x0E;
}

static void vga_program_regs(CPU* cpu, const VgaRegs *r, uint16_t crtc_base)
{
    cpu_portout8(0x3C2, r->misc);

    for (uint8_t i = 0; i < 5; i++) {
        cpu_portout8(0x3C4, i);
        cpu_portout8(0x3C5, r->seq[i]);
    }

    cpu_portout8(crtc_base, 0x11);
    cpu_portout8(crtc_base + 1, r->crtc[0x11] & 0x7F);

    for (uint8_t i = 0; i < 25; i++) {
        cpu_portout8(crtc_base, i);
        cpu_portout8(crtc_base + 1, r->crtc[i]);
    }

    for (uint8_t i = 0; i < 9; i++) {
        cpu_portout8(0x3CE, i);
        cpu_portout8(0x3CF, r->gc[i]);
    }

    (void)cpu_portin8(crtc_base + 6);

    for (uint8_t i = 0; i < 21; i++) {
        cpu_portout8(0x3C0, i);
        cpu_portout8(0x3C0, r->ac[i]);
    }

    cpu_portout8(0x3C0, 0x20);
}

/*
 * Return true for BIOS text modes backed by character/attribute memory.
 *
 * Supported here:
 *   00h/01h  40x25 color text
 *   02h/03h  80x25 color text
 *   07h      80x25 monochrome text
 *
 * Graphics modes need font rendering and pixel addressing: the handlers
 * route them to the bios10_gfx_* layer below.
 */
static bool bios_10h_is_text_mode(uint8_t mode)
{
    return mode <= 0x03 || mode == 0x07;
}

/*
 * Return the physical base address of text video RAM for current mode.
 *
 * Color text modes use B800:0000.
 * Monochrome mode 07h uses B000:0000.
 */
static uint32_t bios_10h_text_base(uint8_t mode)
{
    return (mode == 0x07) ? 0xB0000u : 0xB8000u;
}

/* -------------------------------------------------------------------------
 * Graphics-mode text and pixel layer.
 *
 * One description of the active graphics surface serves AH=05h..0Eh and
 * AH=13h.  All addresses are guest addresses: write86()/read86() go through
 * the VGA memory emulation, which applies the odd/even, planar or chain-4
 * mapping of the current mode.  Nothing here may use the renderer's
 * internal plane offsets.
 *
 * Reference for the character operations: SeaBIOS vgasrc/vgafb.c
 * (gfx_write_char, gfx_read_char, gfx_move_chars, gfx_clear_chars).
 * ---------------------------------------------------------------------- */

#define BIOS10_GFX_CGA4        0   /* 04h/05h: 2 bpp, even/odd banks at B800 */
#define BIOS10_GFX_CGA2        1   /* 06h: 1 bpp, even/odd banks at B800 */
#define BIOS10_GFX_MONO        2   /* 11h: one bit plane at A000 */
#define BIOS10_GFX_PLANAR      3   /* 0Dh/0Eh/0Fh/10h/12h: four planes at A000 */
#define BIOS10_GFX_LINEAR      4   /* 13h: one byte per pixel at A000 */
#define BIOS10_GFX_TGA16       5   /* 08h/09h: 4 bpp, 2 or 4 banks at B800 */
#define BIOS10_GFX_TGA4        6   /* 0Ah: bit 0 of 8 pixels, then bit 1, 4 banks */
#define BIOS10_GFX_MAX_CHEIGHT 32u

typedef struct {
    uint8_t  kind;
    uint8_t  cell_bytes;    /* bytes of one character cell on a scanline */
    uint8_t  cheight;       /* scanlines per character row */
    uint8_t  cols;          /* character grid */
    uint8_t  rows;
    uint8_t  page;
    uint8_t  banks;         /* of 8 KiB, which the scanlines take in turn; 1 = none */
    uint16_t width;         /* pixels */
    uint16_t height;        /* scanlines */
    uint16_t stride;        /* bytes per scanline */
    uint32_t base;          /* guest address of the page */
} Bios10Gfx;

/* compat/frank/gfx.c: a native application owns the display surface. */
bool frank_gfx_active(void);

/*
 * Describe the current graphics mode for page PAGE.
 *
 * Returns false in text modes, for a page the mode does not have, and when
 * BDA 40:49 does not describe the real surface: VBE modes and the native
 * framebuffer lease keep 12h/13h there with a different geometry, so the
 * text layer must stay away from them.
 *
 * Modes with a single page ignore PAGE, as the IBM BIOS does: CGA-era
 * programs call these services with arbitrary BH.
 */
static bool bios10_gfx_get(CPU* cpu, Bios10Gfx *g, uint8_t page)
{
    const uint8_t mode = read86(0x449);
    const VgaMode *m = vga_find_mode(mode);
    const PC *pc = cpu->cb.io;

    if (!m || m->text)
        return false;
    if (frank_gfx_active() ||
        (pc->vga->vbe_regs[VBE_DISPI_INDEX_ENABLE] & VBE_DISPI_ENABLED))
        return false;

    g->width = (uint16_t)(m->cols * 8u);
    g->height = (uint16_t)((m->rows_minus_1 + 1u) * m->char_height);
    g->page = 0;
    g->base = VGA_MEM_BASE_GFX;
    g->banks = 1;
    g->cell_bytes = 1;
    g->stride = 80;

    switch (mode) {
    case 0x04:
    case 0x05:
        g->kind = BIOS10_GFX_CGA4;
        g->cell_bytes = 2;
        g->base = VGA_MEM_BASE_CGA;
        g->banks = 2;
        break;
    case 0x06:
        g->kind = BIOS10_GFX_CGA2;
        g->base = VGA_MEM_BASE_CGA;
        g->banks = 2;
        break;
    case 0x08:
    case 0x09:
        g->kind = BIOS10_GFX_TGA16;
        g->cell_bytes = 4;
        g->base = VGA_MEM_BASE_CGA;
        g->banks = mode == 0x08 ? 2 : 4;
        g->stride = mode == 0x08 ? 80 : 160;
        break;
    case 0x0A:
        g->kind = BIOS10_GFX_TGA4;
        g->cell_bytes = 2;
        g->base = VGA_MEM_BASE_CGA;
        g->banks = 4;
        g->stride = 160;
        break;
    case 0x11:
        g->kind = BIOS10_GFX_MONO;
        break;
    case 0x13:
        g->kind = BIOS10_GFX_LINEAR;
        g->cell_bytes = 8;
        g->stride = 320;
        break;
    default:
        g->kind = BIOS10_GFX_PLANAR;
        g->stride = m->cols;
        if (page) {
            if (!m->page_size || page >= 0x10000u / m->page_size)
                return false;
            g->page = page;
            g->base += (uint32_t)page * m->page_size;
        }
        break;
    }

    /* The character grid comes from the BDA (AX=1121h..1124h change it),
     * clamped to what the mode can show. */
    unsigned cheight = readw86(0x485);
    if (cheight == 0 || cheight > BIOS10_GFX_MAX_CHEIGHT)
        cheight = m->char_height;
    unsigned cols = readw86(0x44A);
    if (cols == 0 || cols > m->cols)
        cols = m->cols;
    unsigned rows = read86(0x484) + 1u;
    if (rows > g->height / cheight)
        rows = g->height / cheight;

    g->cheight = (uint8_t)cheight;
    g->cols = (uint8_t)cols;
    g->rows = (uint8_t)rows;
    return true;
}

static inline uint32_t bios10_gfx_scan_addr(const Bios10Gfx *g, unsigned scan)
{
    return g->base + (scan & (g->banks - 1u)) * 0x2000u +
           (uint32_t)(scan / g->banks) * g->stride;
}

/*
 * Glyph source, as SeaBIOS get_font_data(): INT 43h points at the table for
 * the current character height; with 8-line cells the characters 80h..FFh
 * come from INT 1Fh.  POST and mode set point both at the ROM fonts.  The
 * Tandy BIOS has INT 44h in the place of INT 43h.
 */
static uint32_t bios10_gfx_font_addr(uint8_t ch, unsigned cheight)
{
    unsigned vec = video_profile_is_tga() ? 0x44u : 0x43u, index = ch;

    if (cheight == 8u && ch >= 128u) {
        vec = 0x1Fu;
        index = ch - 128u;
    }
    const uint16_t off = readw86(vec * 4u);
    const uint16_t seg = readw86(vec * 4u + 2u);
    if (!off && !seg)
        return bios_10h_rom_font_src((uint8_t)cheight) + (uint32_t)ch * cheight;
    return ((uint32_t)seg << 4) + off + index * cheight;
}

/*
 * Planar modes: Sequencer/Graphics Controller state used by the BIOS.
 *
 * The caller's registers are saved and put back, index registers included,
 * so a program (or an interrupt handler printing through DOS) does not lose
 * its own write mode, bit mask or plane selection.
 */
typedef struct {
    uint8_t seq_index, gc_index;
    uint8_t sr2;                    /* plane write mask */
    uint8_t gr0, gr1, gr3, gr4, gr5, gr8;
} Bios10PlanarState;

static inline uint8_t bios10_gc_read(CPU* cpu, uint8_t index)
{
    cpu_portout8(0x3CE, index);
    return cpu_portin8(0x3CF);
}

static inline void bios10_gc_write(CPU* cpu, uint8_t index, uint8_t value)
{
    cpu_portout8(0x3CE, index);
    cpu_portout8(0x3CF, value);
}

static inline void bios10_seq_plane_mask(CPU* cpu, uint8_t mask)
{
    cpu_portout8(0x3C4, 0x02);
    cpu_portout8(0x3C5, mask);
}

/* Save the state and establish the baseline: write mode 0, read mode 0,
 * no set/reset, no rotate or logical function, full bit mask. */
static void bios10_planar_enter(CPU* cpu, Bios10PlanarState *st)
{
    st->seq_index = cpu_portin8(0x3C4);
    st->gc_index = cpu_portin8(0x3CE);
    cpu_portout8(0x3C4, 0x02);
    st->sr2 = cpu_portin8(0x3C5);
    st->gr0 = bios10_gc_read(cpu, 0);
    st->gr1 = bios10_gc_read(cpu, 1);
    st->gr3 = bios10_gc_read(cpu, 3);
    st->gr4 = bios10_gc_read(cpu, 4);
    st->gr5 = bios10_gc_read(cpu, 5);
    st->gr8 = bios10_gc_read(cpu, 8);

    bios10_gc_write(cpu, 1, 0x00);
    bios10_gc_write(cpu, 3, 0x00);
    bios10_gc_write(cpu, 5, st->gr5 & (uint8_t)~0x0Bu);
    bios10_gc_write(cpu, 8, 0xFF);
}

static void bios10_planar_leave(CPU* cpu, const Bios10PlanarState *st)
{
    bios10_seq_plane_mask(cpu, st->sr2);
    bios10_gc_write(cpu, 0, st->gr0);
    bios10_gc_write(cpu, 1, st->gr1);
    bios10_gc_write(cpu, 3, st->gr3);
    bios10_gc_write(cpu, 4, st->gr4);
    bios10_gc_write(cpu, 5, st->gr5);
    bios10_gc_write(cpu, 8, st->gr8);
    cpu_portout8(0x3C4, st->seq_index);
    cpu_portout8(0x3CE, st->gc_index);
}

/* Route reads and writes to one plane (SeaBIOS stdvga_planar4_plane). */
static inline void bios10_planar_plane(CPU* cpu, unsigned plane)
{
    bios10_seq_plane_mask(cpu, (uint8_t)(1u << plane));
    bios10_gc_write(cpu, 4, (uint8_t)plane);
}

/* Tandy modes: byte B of a cell whose set bits in BITS have the color COLOR
 * and whose others are 0. */
static uint8_t bios10_tga_pixels(const Bios10Gfx *g, unsigned b,
                                 uint8_t bits, uint8_t color)
{
    if (g->kind == BIOS10_GFX_TGA4)
        return (color >> b) & 1u ? bits : 0u;
    bits = (uint8_t)(bits << (b * 2u));
    return (uint8_t)((bits & 0x80u ? (color & 15u) << 4 : 0u) |
                     (bits & 0x40u ? color & 15u : 0u));
}

/*
 * Draw CNT copies of character CH starting at cell (ROW, COL); the run
 * continues into the following rows.  ATTR is the BL of AH=09h/0Ah/0Eh:
 * the color, with bit 7 = XOR into the screen.  In the 256-color mode BL
 * is the whole color and there is no XOR.  Without XOR the cell is
 * overwritten and its background is color 0.  The cursor is not touched.
 */
static void bios10_gfx_write_chars(CPU* cpu, const Bios10Gfx *g,
                                   unsigned row, unsigned col,
                                   uint8_t ch, uint8_t attr, uint16_t cnt)
{
    if (row >= g->rows || col >= g->cols || cnt == 0)
        return;

    uint8_t glyph[BIOS10_GFX_MAX_CHEIGHT];
    const uint32_t font = bios10_gfx_font_addr(ch, g->cheight);
    for (unsigned y = 0; y < g->cheight; ++y)
        glyph[y] = read86(font + y);

    const bool planar = g->kind == BIOS10_GFX_PLANAR;
    const bool xor_mode = g->kind != BIOS10_GFX_LINEAR &&
                          (attr & BIOS10_PIXEL_XOR) != 0;
    const unsigned first = row * g->cols + col;
    unsigned last = first + cnt;
    if (last > (unsigned)g->rows * g->cols)
        last = (unsigned)g->rows * g->cols;

    Bios10PlanarState st;
    if (planar)
        bios10_planar_enter(cpu, &st);

    /* A planar surface is written plane by plane; the others have one layer. */
    for (unsigned layer = 0; layer < (planar ? 4u : 1u); ++layer) {
        if (planar)
            bios10_planar_plane(cpu, layer);
        for (unsigned pos = first; pos < last; ++pos) {
            const unsigned x = (pos % g->cols) * g->cell_bytes;
            const unsigned y0 = (pos / g->cols) * g->cheight;
            for (unsigned y = 0; y < g->cheight; ++y) {
                const uint32_t addr = bios10_gfx_scan_addr(g, y0 + y) + x;
                const uint8_t bits = glyph[y];

                if (g->kind == BIOS10_GFX_LINEAR) {
                    for (unsigned b = 0; b < 8u; ++b)
                        write86(addr + b, (bits & (0x80u >> b)) ? attr : 0);
                } else if (g->kind == BIOS10_GFX_CGA4) {
                    const unsigned color = attr & 3u;
                    for (unsigned b = 0; b < 2u; ++b) {
                        uint8_t pixels = 0;
                        for (unsigned px = 0; px < 4u; ++px) {
                            if (bits & (0x80u >> (b * 4u + px)))
                                pixels |= (uint8_t)(color << (6u - 2u * px));
                        }
                        if (xor_mode)
                            pixels ^= read86(addr + b);
                        write86(addr + b, pixels);
                    }
                } else if (g->kind >= BIOS10_GFX_TGA16) {
                    for (unsigned b = 0; b < g->cell_bytes; ++b) {
                        uint8_t pixels = bios10_tga_pixels(g, b, bits, attr);
                        if (xor_mode)
                            pixels ^= read86(addr + b);
                        write86(addr + b, pixels);
                    }
                } else {
                    /* One bit per pixel in this layer. */
                    uint8_t pixels = ((attr >> layer) & 1u) ? bits : 0;
                    if (xor_mode)
                        pixels ^= read86(addr);
                    write86(addr, pixels);
                }
            }
        }
    }

    if (planar)
        bios10_planar_leave(cpu, &st);
}

/*
 * Scroll the cell window (TOP,LEFT)-(BOTTOM,RIGHT) by LINES character rows.
 * The caller has clamped the window to the grid and LINES to 1..height;
 * LINES == height clears the window.
 *
 * Destination scanlines are walked away from the source, so each source
 * scanline is read before it is overwritten.  Planar modes move all four
 * planes at once through the latches (write mode 1) and blank with
 * set/reset, as the IBM BIOS does.
 *
 * ATTR is the BH of AH=06h/07h.  CGA modes store it as a raw byte (IBM BIOS
 * GRAPHICS_UP/GRAPHICS_DOWN: MOV AL,BH / REP STOSB); in the other modes it
 * is the color of the blanked rows.
 */
static void bios10_gfx_scroll(CPU* cpu, const Bios10Gfx *g,
                              unsigned top, unsigned left,
                              unsigned bottom, unsigned right,
                              unsigned lines, bool down, uint8_t attr)
{
    const unsigned x0 = left * g->cell_bytes;
    const unsigned bytes = (right - left + 1u) * g->cell_bytes;
    const unsigned scan_top = top * g->cheight;
    const unsigned scans = (bottom - top + 1u) * g->cheight;
    const unsigned shift = lines * g->cheight;
    const unsigned moved = shift < scans ? scans - shift : 0u;
    const bool planar = g->kind == BIOS10_GFX_PLANAR;
    uint8_t fill = attr;
    Bios10PlanarState st;

    if (planar) {
        bios10_planar_enter(cpu, &st);
        bios10_seq_plane_mask(cpu, 0x0F);
        bios10_gc_write(cpu, 5, (st.gr5 & (uint8_t)~0x0Bu) | 0x01u);
    }
    for (unsigned i = 0; i < moved; ++i) {
        const unsigned scan = down ? scan_top + scans - 1u - i : scan_top + i;
        const uint32_t dst = bios10_gfx_scan_addr(g, scan) + x0;
        const uint32_t src =
            bios10_gfx_scan_addr(g, down ? scan - shift : scan + shift) + x0;
        for (unsigned b = 0; b < bytes; ++b)
            write86(dst + b, read86(src + b));
    }

    if (planar) {
        /* Write mode 0 with set/reset on every plane: the CPU byte is
         * ignored and each written pixel takes the color. */
        bios10_gc_write(cpu, 5, st.gr5 & (uint8_t)~0x0Bu);
        bios10_gc_write(cpu, 0, attr & 0x0Fu);
        bios10_gc_write(cpu, 1, 0x0F);
        fill = 0;
    } else if (g->kind == BIOS10_GFX_MONO) {
        fill = (attr & 1u) ? 0xFFu : 0x00u;
    }
    for (unsigned i = moved; i < scans; ++i) {
        const unsigned scan = down ? scan_top + scans - 1u - i : scan_top + i;
        const uint32_t dst = bios10_gfx_scan_addr(g, scan) + x0;
        for (unsigned b = 0; b < bytes; ++b)
            write86(dst + b, g->kind >= BIOS10_GFX_TGA16 ?
                             bios10_tga_pixels(g, b % g->cell_bytes, 0xFF, attr) : fill);
    }

    if (planar)
        bios10_planar_leave(cpu, &st);
}

/* Pixel X of the Tandy scanline at LINE */
static uint8_t bios10_tga_pixel_read(CPU* cpu, const Bios10Gfx *g,
                                     uint32_t line, unsigned x)
{
    if (g->kind == BIOS10_GFX_TGA16)
        return (read86(line + (x >> 1)) >> (x & 1u ? 0 : 4)) & 15u;
    const unsigned shift = 7u - (x & 7u);
    line += (x >> 3) * 2u;
    return (uint8_t)(((read86(line) >> shift) & 1u) |
                     ((read86(line + 1u) >> shift) & 1u) << 1);
}

/*
 * AH=08h in graphics modes (SeaBIOS gfx_read_char): rebuild the bit pattern
 * of the cell - any non-zero pixel is foreground - and look it up in the
 * current font.  *CH is the first matching character, 0 when nothing
 * matches; *ATTR is the foreground color found.
 */
static void bios10_gfx_read_char(CPU* cpu, const Bios10Gfx *g,
                                 unsigned row, unsigned col,
                                 uint8_t *ch, uint8_t *attr)
{
    uint8_t lines[BIOS10_GFX_MAX_CHEIGHT];
    uint8_t fg = 0;
    const bool planar = g->kind == BIOS10_GFX_PLANAR;
    Bios10PlanarState st;

    *ch = 0;
    *attr = 0;
    if (row >= g->rows || col >= g->cols)
        return;

    for (unsigned y = 0; y < g->cheight; ++y)
        lines[y] = 0;

    if (planar)
        bios10_planar_enter(cpu, &st);
    for (unsigned layer = 0; layer < (planar ? 4u : 1u); ++layer) {
        if (planar)
            bios10_gc_write(cpu, 4, (uint8_t)layer);
        for (unsigned y = 0; y < g->cheight; ++y) {
            const uint32_t addr =
                bios10_gfx_scan_addr(g, row * g->cheight + y) + col * g->cell_bytes;

            if (g->kind == BIOS10_GFX_LINEAR) {
                for (unsigned b = 0; b < 8u; ++b) {
                    const uint8_t v = read86(addr + b);
                    if (v) {
                        lines[y] |= (uint8_t)(0x80u >> b);
                        fg = v;
                    }
                }
            } else if (g->kind == BIOS10_GFX_CGA4) {
                for (unsigned b = 0; b < 2u; ++b) {
                    const uint8_t v = read86(addr + b);
                    for (unsigned px = 0; px < 4u; ++px) {
                        const uint8_t c = (v >> (6u - 2u * px)) & 3u;
                        if (c) {
                            lines[y] |= (uint8_t)(0x80u >> (b * 4u + px));
                            fg = c;
                        }
                    }
                }
            } else if (g->kind >= BIOS10_GFX_TGA16) {
                for (unsigned px = 0; px < 8u; ++px) {
                    const uint8_t c = bios10_tga_pixel_read(cpu, g, addr, px);
                    if (c) {
                        lines[y] |= (uint8_t)(0x80u >> px);
                        fg = c;
                    }
                }
            } else {
                const uint8_t v = read86(addr);
                lines[y] |= v;
                if (v)
                    fg |= (uint8_t)(1u << layer);
            }
        }
    }
    if (planar)
        bios10_planar_leave(cpu, &st);

    for (unsigned car = 0; car < 256u; ++car) {
        const uint32_t font = bios10_gfx_font_addr((uint8_t)car, g->cheight);
        unsigned y = 0;
        while (y < g->cheight && read86(font + y) == lines[y])
            ++y;
        if (y == g->cheight) {
            *ch = (uint8_t)car;
            *attr = fg;
            return;
        }
    }
}

/*
 * AH=0Eh in graphics modes.
 *
 * The glyph goes through the AH=09h path in color COLOR (bit 7 = XOR), then
 * the cursor of the surface's page advances.  At the bottom the whole grid
 * scrolls up by one character row and the new row gets background 0.
 */
static void bios10_gfx_teletype(CPU* cpu, const Bios10Gfx *g,
                                uint8_t ch, uint8_t color)
{
    const uint32_t cur_addr = 0x450u + g->page * 2u;
    const uint16_t cur = readw86(cur_addr);
    unsigned row = cur >> 8;
    unsigned col = cur & 0xffu;

    switch (ch) {
        case 0x07: /* BEL */
            return;

        case 0x08: /* BS */
            if (col > 0)
                --col;
            break;

        case 0x0D: /* CR */
            col = 0;
            break;

        case 0x0A: /* LF */
            ++row;
            break;

        default:
            bios10_gfx_write_chars(cpu, g, row, col, ch, color, 1);
            if (++col >= g->cols) {
                col = 0;
                ++row;
            }
            break;
    }

    if (row >= g->rows) {
        bios10_gfx_scroll(cpu, g, 0, 0, g->rows - 1u, g->cols - 1u, 1, false, 0);
        row = g->rows - 1u;
    }

    writew86(cur_addr, (uint16_t)((row << 8) | col));
    bios_10h_set_crtc_cursor(cpu, g->page, (uint8_t)row, (uint8_t)col);
}

/*
 * AH=0Ch.  VALUE is AL: the color, with bit 7 = XOR except in the 256-color
 * mode.  Planar modes use write mode 2 through the bit mask, so one latch
 * read and one write update all four planes.
 */
static void bios10_gfx_put_pixel(CPU* cpu, const Bios10Gfx *g,
                                 unsigned x, unsigned y, uint8_t value)
{
    if (x >= g->width || y >= g->height)
        return;

    const uint32_t line = bios10_gfx_scan_addr(g, y);
    const bool xor_mode = (value & BIOS10_PIXEL_XOR) != 0;

    if (g->kind == BIOS10_GFX_LINEAR) {
        write86(line + x, value);
    } else if (g->kind == BIOS10_GFX_CGA4) {
        const uint32_t addr = line + (x >> 2);
        const unsigned shift = (3u - (x & 3u)) * 2u;
        const uint8_t pix = (uint8_t)((value & 3u) << shift);
        uint8_t old = read86(addr);

        if (xor_mode)
            old ^= pix;
        else
            old = (uint8_t)((old & ~(3u << shift)) | pix);
        write86(addr, old);
    } else if (g->kind == BIOS10_GFX_PLANAR) {
        const uint32_t addr = line + (x >> 3);
        Bios10PlanarState st;

        bios10_planar_enter(cpu, &st);
        bios10_seq_plane_mask(cpu, 0x0F);
        bios10_gc_write(cpu, 3, xor_mode ? 0x18 : 0x00);
        bios10_gc_write(cpu, 5, (st.gr5 & (uint8_t)~0x0Bu) | 0x02u);
        bios10_gc_write(cpu, 8, (uint8_t)(0x80u >> (x & 7u)));
        (void)read86(addr);                 /* load the latches */
        write86(addr, value & 0x0Fu);
        bios10_planar_leave(cpu, &st);
    } else if (g->kind >= BIOS10_GFX_TGA16) {
        /* The pixel is one bit of the cell. */
        const uint8_t bit = (uint8_t)(0x80u >> (x & 7u));
        const uint32_t addr = line + (x >> 3) * g->cell_bytes;

        for (unsigned b = 0; b < g->cell_bytes; ++b) {
            const uint8_t mask = bios10_tga_pixels(g, b, bit, 0x0F);
            if (!mask)
                continue;
            const uint8_t pix = bios10_tga_pixels(g, b, bit, value);
            const uint8_t old = read86(addr + b);
            write86(addr + b, (uint8_t)(xor_mode ? old ^ pix : (old & ~mask) | pix));
        }
    } else {
        const uint32_t addr = line + (x >> 3);
        const uint8_t mask = (uint8_t)(0x80u >> (x & 7u));
        uint8_t old = read86(addr);

        if (xor_mode) {
            if (value & 1u)
                old ^= mask;
        } else if (value & 1u) {
            old |= mask;
        } else {
            old &= (uint8_t)~mask;
        }
        write86(addr, old);
    }
}

/* AH=0Dh: the color of one pixel, 0 outside the surface. */
static uint8_t bios10_gfx_get_pixel(CPU* cpu, const Bios10Gfx *g,
                                    unsigned x, unsigned y)
{
    if (x >= g->width || y >= g->height)
        return 0;

    const uint32_t line = bios10_gfx_scan_addr(g, y);

    if (g->kind == BIOS10_GFX_LINEAR)
        return read86(line + x);
    if (g->kind == BIOS10_GFX_CGA4)
        return (read86(line + (x >> 2)) >> ((3u - (x & 3u)) * 2u)) & 3u;
    if (g->kind >= BIOS10_GFX_TGA16)
        return bios10_tga_pixel_read(cpu, g, line, x);

    const uint32_t addr = line + (x >> 3);
    const uint8_t mask = (uint8_t)(0x80u >> (x & 7u));

    if (g->kind == BIOS10_GFX_PLANAR) {
        Bios10PlanarState st;
        uint8_t color = 0;

        bios10_planar_enter(cpu, &st);
        for (unsigned plane = 0; plane < 4u; ++plane) {
            bios10_gc_write(cpu, 4, (uint8_t)plane);
            if (read86(addr) & mask)
                color |= (uint8_t)(1u << plane);
        }
        bios10_planar_leave(cpu, &st);
        return color;
    }
    return (read86(addr) & mask) ? 1u : 0u;
}

/*
 * Select the displayed page: BDA 40:62/40:4E and the CRTC start address.
 *
 * BDA 40:4C is the page size in bytes and 40:4E the byte offset of the
 * active page in the regen buffer.  The CRTC start address counts character
 * cells in text modes (two bytes each) and bytes in graphics modes - SeaBIOS
 * set_active_page() / stdvga_set_displaystart().
 *
 * CRTC registers:
 *   0Ch = start address high
 *   0Dh = start address low
 */
static void bios_10h_set_display_page(CPU* cpu, uint8_t page)
{
    uint16_t page_size = readw86(0x44C);
    uint16_t crtc = readw86(0x463);

    if (page_size == 0)
        page_size = 0x1000;
    if (crtc == 0)
        crtc = 0x3D4;

    uint16_t offset = (uint16_t)page * page_size;
    uint16_t start = bios_10h_is_text_mode(read86(0x449)) ? offset / 2 : offset;

    writew86(0x44E, offset);
    write86(0x462, page);

    cpu_portout8(crtc, 0x0C);
    cpu_portout8(crtc + 1, start >> 8);
    cpu_portout8(crtc, 0x0D);
    cpu_portout8(crtc + 1, start & 0xFF);
}

/*
 * Return physical address of text cell at page,row,col.
 *
 * Each text cell is two bytes:
 *   byte 0 = character
 *   byte 1 = attribute
 */
static uint32_t bios_10h_text_cell(uint8_t mode,
                                   uint8_t page,
                                   uint8_t row,
                                   uint8_t col)
{
    uint16_t cols = readw86(0x44A);
    uint16_t page_size = readw86(0x44C);

    if (cols == 0)
        cols = 80;
    if (page_size == 0)
        page_size = 0x1000;

    return bios_10h_text_base(mode) +
           (uint32_t)page * page_size +
           ((uint32_t)row * cols + col) * 2u;
}

/* Bytes of text memory with this character and attribute */
static void bios_text_fill(CPU *cpu, uint32_t dst, unsigned bytes, uint8_t ch, uint8_t attr)
{
    VGAState *const vga = ((PC *)cpu->cb.io)->vga;
#ifdef MURM_EXT_HOST
    if (ext_host_vga_fill(vga, dst - 0xa0000u, bytes, ch, attr)) return;
#else
    if (vga_text_row(vga, dst - 0xa0000u, VGA_TEXT_FILL, (uint16_t)(ch | attr << 8), bytes / 2u)) return;
#endif
    for (unsigned i = 0; i < bytes; i += 2) {
        write86(dst + i, ch);
        write86(dst + i + 1, attr);
    }
}

/*
 * Return character height selected by INT 10h/AH=12h/BL=30h.
 *
 * This is used only after that service was explicitly called.  Otherwise
 * normal mode-table defaults remain in effect.
 */
static uint8_t bios_10h_selected_scanline_char_height(void)
{
    switch (read86(BIOS10_BDA_MODESET_CTL) & BIOS10_MC_SCANLINE_MASK) {
    case BIOS10_MC_SCANLINE_200:
        return 8;
    case BIOS10_MC_SCANLINE_350:
        return 14;
    case BIOS10_MC_SCANLINE_400:
    default:
        return 16;
    }
}

/* Mode 07h underlines in the last line of the character, whatever font is
 * loaded. The colour modes keep the underline below the character. */
static void bios_10h_program_mono_underline(CPU* cpu, uint8_t height)
{
    if (read86(0x449) != 0x07)
        return;
    cpu_portout8(0x3B4, 0x14);
    cpu_portout8(0x3B5, (height - 1) & 0x1F);
}

/*
 * Apply AH=12h/BL=30h text scan-line selection on the next mode set.
 *
 * VGA BIOS semantics: the request does not immediately change the current
 * mode; it changes how the following text-mode set is initialized.
 *
 * For this native BIOS:
 *   200 scan lines -> 8x8 ROM font, 25 rows
 *   350 scan lines -> 8x14 ROM font, 25 rows
 *   400 scan lines -> 8x16 ROM font, 25 rows
 *
 * This intentionally differs from AX=1102h font loading, where 8x8 can
 * produce 50-row text.  AH=12h/BL=30h is a mode-set policy, not a direct
 * "switch to 50 rows" request.
 */
static void bios_10h_apply_selected_text_scanlines(CPU* cpu)
{
    uint8_t mctl = read86(BIOS10_BDA_MODESET_CTL);
    if (!(mctl & BIOS10_MC_SCANLINE_SELECTED))
        return;
    /* Одноразовая политика: гасим флаг сразу, чтобы следующий set-mode
       вернулся к таблице режимов. */
    write86(BIOS10_BDA_MODESET_CTL, mctl & ~BIOS10_MC_SCANLINE_SELECTED);

    uint8_t height = bios_10h_selected_scanline_char_height();

    bios_10h_load_font_block(cpu, 0, bios_10h_rom_font_src(height),
                             0, 256, height);

    write86(0x484, 24);
    writew86(0x485, height);

    uint16_t crtc = readw86(0x463);
    if (crtc == 0)
        crtc = 0x3D4;

    cpu_portout8(crtc, 0x09);
    uint8_t reg09 = cpu_portin8(crtc + 1);
    reg09 = (reg09 & 0xE0) | ((height - 1) & 0x1F);
    cpu_portout8(crtc, 0x09);
    cpu_portout8(crtc + 1, reg09);
    bios_10h_program_mono_underline(cpu, height);
}

/* Point INT 43h (graphics character table) at the ROM font of HEIGHT. */
static void bios10_set_int43_rom_font(uint8_t height)
{
    uint16_t off;

    switch (height) {
    case 8:  off = BIOS_FONT8X8_OFF;  break;
    case 14: off = BIOS_FONT8X14_OFF; break;
    case 16: off = BIOS_FONT8X16_OFF; break;
    default: return;
    }
    writew86(0x43 * 4 + 0, off);
    writew86(0x43 * 4 + 2, BIOS_FONT_SEG);
}

/* Mode 07h of the monochrome adapter, the only one. The colour text modes
 * give it as well: like the PC BIOS with the monochrome adapter in the
 * equipment word. A graphics mode is refused; Hercules graphics is set by
 * the programs themselves. */
static bool bios10_hercules_set_mode(CPU *cpu, uint8_t raw_mode)
{
    static const uint8_t text_6845[16] = {
        0x61, 0x50, 0x52, 0x0F, 0x19, 0x06, 0x19, 0x19,
        0x02, 0x0D, 0x0B, 0x0C, 0x00, 0x00, 0x00, 0x00
    };
    const uint8_t mode = raw_mode & 0x7F;

    if (mode > 0x03 && mode != 0x07) {
        bios10_mode_refused(mode);
        cf = 1;
        return true;
    }

    frank_overlay_reset();
    /* 3BFh is left alone, as the PC BIOS does not know it. */
    cpu_portout8(0x3B8, 0x01);                  /* video off */
    for (unsigned i = 0; i < sizeof(text_6845); ++i) {
        cpu_portout8(0x3B4, (uint8_t)i);
        cpu_portout8(0x3B5, text_6845[i]);
    }

    write86 (0x449, 0x07);
    writew86(0x44A, 80);
    writew86(0x44C, 0x1000);
    writew86(0x44E, 0x0000);
    for (uint8_t page = 0; page < 8; page++)
        writew86(0x450 + page * 2, 0x0000);
    writew86(0x460, 0x0B0C);
    write86 (0x462, 0x00);
    writew86(0x463, 0x3B4);
    write86 (BIOS10_BDA_VIDEO_MSR, 0x29);
    write86 (0x466, 0x30);

    if (!(raw_mode & 0x80)) {
        for (uint32_t off = 0; off < 0x8000u; off += 2) {
            write86(0xB0000u + off + 0, ' ');
            write86(0xB0000u + off + 1, 0x07);
        }
    }
    cpu_portout8(0x3B8, 0x29);                  /* 80x25, video, blinking */

    CPU_AL = 0x30;
    cf = 0;
    return true;
}

/* Write a register of the Tandy video array. */
static void bios10_tga_register(CPU* cpu, uint8_t index, uint8_t value)
{
    cpu_portout8(0x3DA, index);
    cpu_portout8(0x3DE, value);
}

/* The page register 3DFh and its shadow 40:8A. */
static void bios10_tga_pages(CPU* cpu, uint8_t value)
{
    write86(0x48A, value);
    cpu_portout8(0x3DF, value);
}

/* The modes of the Tandy 1000: those of the CGA in cells of 8 lines, 08h
 * (160x200x16), 09h (320x200x16) and 0Ah (640x200x4). */
static bool bios10_tga_set_mode(CPU *cpu, uint8_t raw_mode)
{
    /* Total and shown characters, cursor included, for 40 and 80 columns of
     * text, 16 and 32 KiB of graphics. */
    static const uint8_t crtc[4][16] = {
        { 0x38, 0x28, 0x2D, 0x0A, 0x1F, 0x06, 0x19, 0x1C,
          0x02, 0x07, 0x06, 0x07, 0x00, 0x00, 0x00, 0x00 },
        { 0x71, 0x50, 0x5A, 0x0A, 0x1F, 0x06, 0x19, 0x1C,
          0x02, 0x07, 0x06, 0x07, 0x00, 0x00, 0x00, 0x00 },
        { 0x38, 0x28, 0x2D, 0x0A, 0x7F, 0x06, 0x64, 0x70,
          0x02, 0x01, 0x06, 0x07, 0x00, 0x00, 0x00, 0x00 },
        { 0x71, 0x50, 0x5A, 0x0A, 0x3F, 0x06, 0x32, 0x38,
          0x02, 0x03, 0x06, 0x07, 0x00, 0x00, 0x00, 0x00 },
    };
    static const uint8_t mode_3d8[11] =
        { 0x2C, 0x28, 0x2D, 0x29, 0x2A, 0x2E, 0x1E, 0x29, 0x2A, 0x2B, 0x3B };
    const uint8_t mode = raw_mode & 0x7F;
    const VgaMode *m = vga_find_mode(mode);

    if (!m) {
        bios10_mode_refused(mode);
        cf = 1;
        return true;
    }
    if (!m->text)
        bios10_refused_mode = 0;

    const uint8_t color = mode == 0x06 || mode == 0x0A ? 0x3F : 0x30;
    const uint8_t *regs = crtc[m->text ? mode >> 1 : mode < 0x09 ? 2 : 3];

    frank_overlay_reset();
    cpu_portout8(0x3D8, mode_3d8[mode] & ~0x08u);   /* video off */
    for (uint8_t i = 0; i < 16; ++i) {
        cpu_portout8(0x3D4, i);
        cpu_portout8(0x3D5, regs[i]);
    }
    cpu_portout8(0x3D9, color);
    bios10_tga_register(cpu, 0x01, 0x0F);       /* all of the palette */
    bios10_tga_register(cpu, 0x02, 0x00);       /* border */
    bios10_tga_register(cpu, 0x03, mode < 0x08 ? 0x00 : mode < 0x0A ? 0x14 : 0x0C);
    for (uint8_t i = 0; i < 16; ++i)
        bios10_tga_register(cpu, 0x10 + i, i);
    /* The last page of 16 KiB, or of 32 KiB and four banks: where the memory
     * of a Tandy 1000 has the screen. */
    bios10_tga_pages(cpu, mode < 0x09 ? 0x3F : 0xF6);

    write86 (0x449, mode);
    writew86(0x44A, m->cols);
    writew86(0x44C, m->page_size);
    writew86(0x44E, 0x0000);
    for (uint8_t page = 0; page < 8; page++)
        writew86(0x450 + page * 2, 0x0000);
    writew86(0x460, 0x0607);
    write86 (0x462, 0x00);
    writew86(0x463, 0x3D4);
    write86 (BIOS10_BDA_VIDEO_MSR, mode_3d8[mode]);
    write86 (0x466, color);
    write86 (0x484, m->rows_minus_1);
    writew86(0x485, 8);

    if (!(raw_mode & 0x80)) {
        for (uint32_t off = 0; off < (m->text ? 0x4000u : m->clear_size); off += 2) {
            write86(0xB8000u + off + 0, m->text ? ' ' : 0);
            write86(0xB8000u + off + 1, m->text ? 0x07 : 0);
        }
    }
    cpu_portout8(0x3D8, mode_3d8[mode]);

    CPU_AL = mode == 0x06 ? 0x3F : mode < 0x08 ? 0x30 : 0x20;
    cf = 0;
    return true;
}

/*
VIDEO - SET VIDEO MODE
AH = 00h
AL = desired video mode (see #00010)

Return:
AL = video mode flag (Phoenix, AMI BIOS)
20h mode > 7
30h modes 0-5 and 7
3Fh mode 6
AL = CRT controller mode byte (Phoenix 386 BIOS v1.10)

Desc: Specify the display mode for the currently active display adapter
*/
static bool bios_10h_00h(CPU* cpu)
{
    uint8_t raw_mode = CPU_AL;
    uint8_t mode = raw_mode & 0x7F;
    bool no_clear = (raw_mode & 0x80) != 0;

    if (video_profile_has_6845())
        return video_profile_is_tga() ? bios10_tga_set_mode(cpu, raw_mode)
                                      : bios10_hercules_set_mode(cpu, raw_mode);

    const VgaMode *m = vga_find_mode(mode);
    if (!m) {
        bios10_mode_refused(mode);
        cf = 1;
        return true;
    }
    if (!m->text)
        bios10_refused_mode = 0;

    /* Legacy VGA mode set must leave DISPI/VBE mode first. */
    if (video_profile_has_vbe()) {
        cpu_portout16(0x1CE, VBE_DISPI_INDEX_ENABLE);
        cpu_portout16(0x1CF, VBE_DISPI_DISABLED);
    }

    frank_overlay_reset();
    vga_program_regs(cpu, m->regs, m->crtc_base);

    uint8_t video_ctl = read86(BIOS10_BDA_VIDEO_CTL) & BIOS10_CTL_NO_DEFAULT_PALETTE;
    if (!(video_ctl & BIOS10_CTL_NO_DEFAULT_PALETTE)) {
        PC *pc = cpu->cb.io;
        VGADefaultPalette palette = VGA_DEFAULT_PALETTE_EGA;
        if (bios_10h_uses_cga_dac(mode))
            palette = VGA_DEFAULT_PALETTE_CGA;
        else if (mode == 0x07 || mode == 0x0F)
            palette = VGA_DEFAULT_PALETTE_MONO;
        else if (mode == 0x13)
            palette = VGA_DEFAULT_PALETTE_256;
#ifdef MURM_EXT_HOST
        ext_host_vga_default_palette(pc->vga, palette);
#else
        vga_load_default_palette(pc->vga, palette);
#endif
    }

    write86 (0x449, mode);
    writew86(0x44A, m->cols);
    writew86(0x44C, m->page_size);
    writew86(0x44E, 0x0000);
    write86 (0x462, 0x00);
    writew86(0x463, m->crtc_base);
    /* 40:66 shadows the CGA color-select register 3D9h.  Mode set leaves
     * palette 1 with intensity for the text and 320x200 CGA modes (30h)
     * and white on black for 640x200 (3Fh): IBM BIOS SET_MODE, DOSBox
     * INT10_SetVideoMode.  The EGA/VGA graphics modes do not use the byte.
     * 40:67 is not video data and is left alone. */
    if (mode <= 0x07)
        write86(0x466, mode == 0x06 ? 0x3F : 0x30);
    write86 (0x484, m->rows_minus_1);
    writew86(0x485, m->char_height);

    for (uint8_t page = 0; page < 8; page++)
        writew86(0x450 + page * 2, 0x0000);

    if (m->text)
        writew86(0x460, 0x0607);

    /* SeaBIOS vga_set_mode: video_ctl/video_switches/modeset_ctl.
       video_ctl - это BDA 0x487 (vgabios.c:303: 0x60 = 256K, адаптер
       активен; бит 7 = no_clear). Пишем канонические IBM-значения
       3x8 по номеру режима. */
    if (!video_profile_is_mcga())
        video_ctl |= video_profile_has_256k_vram() ? 0x60 : 0x20;
    write86(BIOS10_BDA_VIDEO_CTL, video_ctl | (no_clear ? 0x80 : 0x00));
    {
        static const uint8_t crt_msr[8] =
            { 0x2C, 0x28, 0x2D, 0x29, 0x2A, 0x2E, 0x1E, 0x29 };
        write86(BIOS10_BDA_VIDEO_MSR, (mode < 8) ? crt_msr[mode] : 0x29);
    }
    write86(0x488, 0xF9);                               /* video_switches */
    write86(0x48A, video_profile_is_mcga() ? BIOS10_DCC_MCGA_COLOR_ANALOG :
                   (video_profile_is_ega() ? BIOS10_DCC_EGA_COLOR : BIOS10_DCC_VGA_COLOR_ANALOG));
    if (m->text) {
        /* Плоскость 2 - общая планарная память: легальные записи
           графических режимов (Mode X/Y и т.п.) стирают знакогенератор.
           Как в SeaBIOS vga_set_mode, текстовый mode-set ВСЕГДА
           перезаливает ROM-шрифт режима в plane 2; политика
           AH=12h/BL=30h ниже лишь заменяет его другим по высоте. */
        bios_10h_load_font_block(cpu, 0,
                                 bios_10h_rom_font_src(m->char_height),
                                 0, 256, m->char_height);
        bios_10h_apply_selected_text_scanlines(cpu);
        bios_10h_program_cursor_shape(cpu, readw86(0x460));
    }

    /* SeaBIOS vgabios.c:305 - бит7 modeset_ctl (запрос 200 строк) гасится
       на set-mode.  Делаем это ПОСЛЕ текстового пути: иначе выбор
       AH=12h/BL=30h AL=00h стирался раньше, чем применялся. */
    write86(BIOS10_BDA_MODESET_CTL,
            read86(BIOS10_BDA_MODESET_CTL) & 0x7F);

    /* INT 43h -> ROM font of the character height now in effect (SeaBIOS
       vga_set_mode, DOSBox FinishSetMode).  Text output in graphics modes
       takes its glyphs through this vector. */
    bios10_set_int43_rom_font((uint8_t)readw86(0x485));

    if (!no_clear) {
#ifdef MURM_EXT_HOST
        PC *pc = cpu->cb.io;
        if (ext_host_vga_fill(pc->vga, m->clear_base - 0xa0000u,
                              m->clear_size, m->text ? ' ' : 0, m->text ? 7 : 0)) {
            /* Same ordered byte writes, in RPC blocks. */
        } else
#endif
        if (m->text) {
            bios_text_fill(cpu, m->clear_base, m->clear_size, ' ', 0x07);
        } else {
            for (uint32_t off = 0; off < m->clear_size; off++)
                write86(m->clear_base + off, 0x00);
        }
    }

    bios_10h_set_crtc_cursor(cpu, 0, 0, 0);

    CPU_AL = (mode == 0x06) ? 0x3F :
             (mode <= 0x07) ? 0x30 :
                               0x20;

    cf = 0;
    return true;
}

/* -------------------------------------------------------------------------
 * Minimal VBE 1.2 services.
 *
 * Standard banked modes supported by the selected scanout backend.
 * Standalone modes stay within 256 KiB of SRAM, except 101h: it needs the
 * VGA512 profile, which has the other 256 KiB in PSRAM (vbe_indexed.h). The
 * EXT HOST uses the remote 512 KiB DISPI address space.
 * ---------------------------------------------------------------------- */

typedef struct {
    uint16_t mode;
    uint16_t xres;
    uint16_t yres;
    uint16_t bytes_per_scanline;
    uint8_t bpp;
    uint8_t planes;
    uint8_t banks;
    uint8_t memory_model;
    uint8_t red_size, red_pos;
    uint8_t green_size, green_pos;
    uint8_t blue_size, blue_pos;
    uint8_t rsvd_size, rsvd_pos;
} Bios10VbeMode;

static const Bios10VbeMode bios10_vbe_modes[] = {
    { BIOS10_VBE_MODE_640x400x8,  640, 400, 640, 8,  1, 4, 4,
      0, 0, 0, 0, 0, 0, 0, 0 },
#if defined(MURM_EXT_HOST)
    { BIOS10_VBE_MODE_640x480x8,  640, 480, 640, 8,  1, 5, 4,
      0, 0, 0, 0, 0, 0, 0, 0 },
#elif defined(VGA_VBE101_BANDED)
    { BIOS10_VBE_MODE_640x480x8,  640, 480, 640, 8,  1, VBE_BANDED101_BANKS, 4,
      0, 0, 0, 0, 0, 0, 0, 0 },
#endif
    { BIOS10_VBE_MODE_800x600x4,  800, 600, 100, 4,  4, 1, 3,
      0, 0, 0, 0, 0, 0, 0, 0 },
#ifdef MURM_EXT_HOST
    { BIOS10_VBE_MODE_800x600x8,  800, 600, 800, 8,  1, 8, 4,
      0, 0, 0, 0, 0, 0, 0, 0 },
#else
    /* Current SLAVE has no scanout for these packed true-color modes. */
    { BIOS10_VBE_MODE_320x200x15, 320, 200, 640, 15, 1, 2, 6,
      5, 10, 5, 5, 5, 0, 1, 15 },
    { BIOS10_VBE_MODE_320x200x16, 320, 200, 640, 16, 1, 2, 6,
      5, 11, 6, 5, 5, 0, 0, 0 },
    { BIOS10_VBE_MODE_320x200x24, 320, 200, 960, 24, 1, 3, 6,
      8, 16, 8, 8, 8, 0, 0, 0 },
#endif
};
_Static_assert((sizeof(bios10_vbe_modes) / sizeof(bios10_vbe_modes[0]) + 1u) * 2u
               <= BIOS10_VBE_OEM_OFF - BIOS10_VBE_MODELIST_OFF,
               "VBE mode list overlaps OEM string");

#ifdef VGA_VBE101_BANDED
/* Not a DOS segment. 0xffff..0xfffc: JIT, audio, stream trace, workload. */
#define BIOS10_VBE101_OWNER 0xfffbu

/* The PSRAM part of the VGA512 VRAM, or NULL without that profile. */
static uint8_t *bios10_vbe101_psram(void)
{
    if (!video_profile_is_vga512())
        return NULL;
    const fdos_psram_span *span = fdos_native_span_next(BIOS10_VBE101_OWNER, NULL);
    return span ? (uint8_t *)((uintptr_t)PSRAM_BASE_ADDR + FDOS_XMS_EMB_BASE_PHYS + span->base)
                : NULL;
}
#endif

/* Called once the PSRAM pool is empty. Held for good: DOS extenders lock all
 * free XMS before they set a video mode. */
void bios_10h_reserve_vram(void)
{
#ifdef VGA_VBE101_BANDED
    if (video_profile_is_vga512())
        (void)fdos_native_span_reserve(BIOS10_VBE101_OWNER, VBE_BANDED101_PSRAM);
#endif
}

extern PC *pc;

uint32_t bios_10h_vram_bytes(void)
{
#ifdef VGA_VBE101_BANDED
    if (bios10_vbe101_psram())
        return VBE_BANDED101_BYTES;
#endif
    return pc ? (uint32_t)pc->vga_mem_size : 0u;
}

static bool bios10_vbe_mode_available(uint16_t mode)
{
#if defined(MURM_EXT_HOST)
    if (mode == BIOS10_VBE_MODE_800x600x4 || mode == BIOS10_VBE_MODE_800x600x8)
        return (ext_host_video_capabilities() & EXT_CAP_800X600) != 0;
    return true;
#elif defined(VGA_VBE101_BANDED)
    /* A native indexed surface owns the same scanout. */
    return mode != BIOS10_VBE_MODE_640x480x8 ||
           (bios10_vbe101_psram() && !frank_gfx_active());
#else
    (void)mode;
    return true;
#endif
}

static const Bios10VbeMode *bios10_vbe_find_mode(uint16_t mode)
{
    if (!bios10_vbe_mode_available(mode))
        return NULL;
    for (uint8_t i = 0; i < sizeof(bios10_vbe_modes) / sizeof(bios10_vbe_modes[0]); i++) {
        if (bios10_vbe_modes[i].mode == mode)
            return &bios10_vbe_modes[i];
    }
    return NULL;
}
static inline void bios10_vbe_reg_write(CPU *cpu, uint16_t index, uint16_t value)
{
    cpu_portout16(0x1CE, index);
    cpu_portout16(0x1CF, value);
}

/* Common register programming for INT 10h and native framebuffer leases.
 * Caller establishes the VGA baseline and disables DISPI first. */
static inline void bios10_vbe_program_mode(CPU *cpu, uint16_t w, uint16_t h,
                                          uint16_t bpp, bool no_clear)
{
    bios10_vbe_reg_write(cpu, VBE_DISPI_INDEX_XRES, w);
    bios10_vbe_reg_write(cpu, VBE_DISPI_INDEX_YRES, h);
    bios10_vbe_reg_write(cpu, VBE_DISPI_INDEX_BPP, bpp);
    bios10_vbe_reg_write(cpu, VBE_DISPI_INDEX_BANK, 0);
    bios10_vbe_reg_write(cpu, VBE_DISPI_INDEX_ENABLE,
                         VBE_DISPI_ENABLED |
                         (no_clear ? VBE_DISPI_NOCLEARMEM : 0));
}

static inline uint16_t bios10_vbe_reg_read(CPU *cpu, uint16_t index)
{
    cpu_portout16(0x1CE, index);
    return cpu_portin16(0x1CF);
}

static inline void bios10_vbe_ok(CPU *cpu)
{
    CPU_AX = 0x004F;
    cf = 0;
}

static inline void bios10_vbe_fail(CPU *cpu)
{
    CPU_AX = 0x014F;
    cf = 0;
}

static void bios10_write_far_ptr(uint32_t dst, uint16_t seg, uint16_t off)
{
    writew86(dst + 0, off);
    writew86(dst + 2, seg);
}

static bool bios_10h_4F00h(CPU *cpu)
{
    bios10_vbe_probed = true;
    bios10_refused_mode = 0;

    uint32_t dst = ((uint32_t)CPU_ES << 4) + CPU_DI;
    uint32_t modelist = ((uint32_t)BIOS10_VBE_ROM_SEG << 4) +
                         BIOS10_VBE_MODELIST_OFF;

    /*
     * Publish exactly the modes handled by 4F01h/4F02h.  VideoModePtr is a
     * persistent far pointer, so the list itself lives in the guest-visible
     * BIOS area rather than in the caller's temporary controller-info block.
     */
    for (uint8_t i = 0; i < sizeof(bios10_vbe_modes) / sizeof(bios10_vbe_modes[0]); ++i) {
        const uint16_t mode = bios10_vbe_modes[i].mode;
        if (bios10_vbe_mode_available(mode)) {
            writew86(modelist, mode);
            modelist += 2;
        }
    }
    writew86(modelist, 0xFFFFu);

    /* VBE 1.x controller information block is 256 bytes. */
    for (uint16_t i = 0; i < 256; ++i)
        write86(dst + i, 0);

    write86(dst + 0, 'V');
    write86(dst + 1, 'E');
    write86(dst + 2, 'S');
    write86(dst + 3, 'A');
    writew86(dst + 4, 0x0102);  /* VBE 1.2 */

    bios10_write_far_ptr(dst + 6, BIOS10_VBE_ROM_SEG, BIOS10_VBE_OEM_OFF);
    writedw86(dst + 10, 0x00000000u); /* capabilities */
    bios10_write_far_ptr(dst + 14, BIOS10_VBE_ROM_SEG, BIOS10_VBE_MODELIST_OFF);
#ifdef VGA_VBE101_BANDED
    writew86(dst + 18, bios10_vbe101_psram() ? VBE_BANDED101_BANKS
                                             : BIOS10_VBE_TOTAL_64K_BLOCKS);
#else
    writew86(dst + 18, BIOS10_VBE_TOTAL_64K_BLOCKS);
#endif

    bios10_vbe_ok(cpu);
    return true;
}

static bool bios_10h_4F01h(CPU *cpu)
{
    uint16_t mode = CPU_CX & 0x3FFFu;
    uint32_t dst = ((uint32_t)CPU_ES << 4) + CPU_DI;
    const Bios10VbeMode *m = bios10_vbe_find_mode(mode);

    if (!m) {
        bios10_vbe_fail(cpu);
        return true;
    }

    for (uint16_t i = 0; i < 256; ++i)
        write86(dst + i, 0);

    /* VbeModeInfoBlock, VBE 1.2 fields. */
    writew86(dst + 0x00, 0x0019); /* supported | color | graphics */
    write86 (dst + 0x02, 0x07);   /* WinA relocatable/readable/writable */
    write86 (dst + 0x03, 0x00);   /* no WinB */
    writew86(dst + 0x04, BIOS10_VBE_WINDOW_KB); /* granularity, KiB */
    writew86(dst + 0x06, BIOS10_VBE_WINDOW_KB); /* window size, KiB */
    writew86(dst + 0x08, 0xA000); /* WinA segment */
    writew86(dst + 0x0A, 0x0000); /* WinB segment */
    bios10_write_far_ptr(dst + 0x0C,
                         BIOS10_VBE_ROM_SEG, BIOS10_VBE_WINFUNC_OFF);
    writew86(dst + 0x10, m->bytes_per_scanline);
    writew86(dst + 0x12, m->xres);
    writew86(dst + 0x14, m->yres);
    write86 (dst + 0x16, 8);      /* character cell width */
    write86 (dst + 0x17, 16);     /* character cell height */
    write86 (dst + 0x18, m->planes);
    write86 (dst + 0x19, m->bpp);
    write86 (dst + 0x1A, m->banks);
    write86 (dst + 0x1B, m->memory_model);
    write86 (dst + 0x1C, 64);     /* bank size, KiB */

    uint32_t image_bytes = (uint32_t)m->bytes_per_scanline * m->yres * m->planes;
    uint32_t image_capacity = BIOS10_VBE_TOTAL_64K_BLOCKS * 65536u;
#ifdef MURM_EXT_HOST
    /* 501 KiB is guaranteed SRAM; the final 11 KiB is optional PSRAM.
     * Do not advertise image pages that need the optional tail.
     * The planar window is still one 64 KiB aperture per plane. */
    image_capacity = m->planes == 4 ? 256u * 1024u : 501u * 1024u;
#endif
    uint8_t pages = (uint8_t)(image_capacity / image_bytes);
    write86(dst + 0x1D, pages ? (uint8_t)(pages - 1) : 0);
    write86(dst + 0x1E, 0);

    write86(dst + 0x1F, m->red_size);
    write86(dst + 0x20, m->red_pos);
    write86(dst + 0x21, m->green_size);
    write86(dst + 0x22, m->green_pos);
    write86(dst + 0x23, m->blue_size);
    write86(dst + 0x24, m->blue_pos);
    write86(dst + 0x25, m->rsvd_size);
    write86(dst + 0x26, m->rsvd_pos);
    write86(dst + 0x27, 0);

    /* VBE 2.0+ LFB field deliberately stays zero: these modes are banked. */
    writedw86(dst + 0x28, 0x00000000u);

    bios10_vbe_ok(cpu);
    return true;
}

static bool bios_10h_4F02h(CPU *cpu)
{
    uint16_t req = CPU_BX;
    uint16_t mode = req & 0x3FFFu;
    bool no_clear = (req & 0x8000u) != 0;
    const Bios10VbeMode *m = bios10_vbe_find_mode(mode);

    /* Linear-framebuffer requests are not supported by this VBE 1.2 facade. */
    if ((req & 0x4000u) || !m) {
        if (mode >= 0x100u)
            bios10_mode_refused(req & 0x7FFFu);
        bios10_vbe_fail(cpu);
        return true;
    }

    /* Establish a known VGA/DAC baseline before enabling DISPI. */
    {
        uint16_t saved_ax = CPU_AX;
        CPU_AH = 0x00;
        CPU_AL = 0x13;
        bios_10h_00h(cpu);
        CPU_AX = saved_ax;
    }

    bios10_vbe_probed = false;
    bios10_vbe_reg_write(cpu, VBE_DISPI_INDEX_ENABLE, VBE_DISPI_DISABLED);
    bios10_vbe_program_mode(cpu, m->xres, m->yres, m->bpp, no_clear);
#ifdef VGA_VBE101_BANDED
    if (mode == BIOS10_VBE_MODE_640x480x8)
        vga_vbe101_attach(pc->vga, bios10_vbe101_psram());
#endif

    bios10_vbe_ok(cpu);
    return true;
}

static bool bios_10h_4F03h(CPU *cpu)
{
    uint16_t enable = bios10_vbe_reg_read(cpu, VBE_DISPI_INDEX_ENABLE);

    if (enable & VBE_DISPI_ENABLED) {
        uint16_t x = bios10_vbe_reg_read(cpu, VBE_DISPI_INDEX_XRES);
        uint16_t y = bios10_vbe_reg_read(cpu, VBE_DISPI_INDEX_YRES);
        uint16_t bpp = bios10_vbe_reg_read(cpu, VBE_DISPI_INDEX_BPP);
        const Bios10VbeMode *found = NULL;

        for (uint8_t i = 0; i < sizeof(bios10_vbe_modes) / sizeof(bios10_vbe_modes[0]); i++) {
            const Bios10VbeMode *m = &bios10_vbe_modes[i];
            if (m->xres == x && m->yres == y && m->bpp == bpp &&
                bios10_vbe_mode_available(m->mode)) {
                found = m;
                break;
            }
        }

        if (!found) {
            bios10_vbe_fail(cpu);
            return true;
        }
        CPU_BX = found->mode;
    } else {
        CPU_BX = read86(0x449); /* standard VGA mode */
    }

    bios10_vbe_ok(cpu);
    return true;
}

static bool bios_10h_4F05h(CPU *cpu)
{
    if (CPU_BL != 0) { /* only window A exists */
        bios10_vbe_fail(cpu);
        return true;
    }

    if (!(bios10_vbe_reg_read(cpu, VBE_DISPI_INDEX_ENABLE) &
          VBE_DISPI_ENABLED)) {
        /* Heroes of Might and Magic: its mode is not in the list, so it does
         * not set any and goes on drawing blindly. */
        if (bios10_vbe_probed && CPU_BH == 0)
            bios10_mode_refused(bios10_refused_mode ? bios10_refused_mode
                                                    : BIOS_10H_NO_VBE_MODE);
        bios10_vbe_fail(cpu);
        return true;
    }

    switch (CPU_BH) {
    case 0x00: { /* set window */
        uint16_t x = bios10_vbe_reg_read(cpu, VBE_DISPI_INDEX_XRES);
        uint16_t y = bios10_vbe_reg_read(cpu, VBE_DISPI_INDEX_YRES);
        uint16_t bpp = bios10_vbe_reg_read(cpu, VBE_DISPI_INDEX_BPP);
        uint8_t banks = BIOS10_VBE_TOTAL_64K_BLOCKS;
        for (uint8_t i = 0; i < sizeof(bios10_vbe_modes) / sizeof(bios10_vbe_modes[0]); ++i) {
            const Bios10VbeMode *m = &bios10_vbe_modes[i];
            if (m->xres == x && m->yres == y && m->bpp == bpp) {
#ifdef MURM_EXT_HOST
                /* Packed modes may access off-screen VRAM through all
                 * eight banks. Planar addressing keeps its single window. */
                banks = m->planes == 1 ? BIOS10_VBE_TOTAL_64K_BLOCKS : m->banks;
#else
                banks = m->banks;
#endif
                break;
            }
        }
        if (CPU_DX >= banks) {
            bios10_vbe_fail(cpu);
            return true;
        }
        bios10_vbe_reg_write(cpu, VBE_DISPI_INDEX_BANK, CPU_DX);
        break;
    }
    case 0x01: /* get window */
        CPU_DX = bios10_vbe_reg_read(cpu, VBE_DISPI_INDEX_BANK);
        break;
    default:
        bios10_vbe_fail(cpu);
        return true;
    }

    bios10_vbe_ok(cpu);
    return true;
}

static bool bios_10h_4Fh(CPU *cpu)
{
    switch (CPU_AL) {
    case 0x00: return bios_10h_4F00h(cpu);
    case 0x01: return bios_10h_4F01h(cpu);
    case 0x02: return bios_10h_4F02h(cpu);
    case 0x03: return bios_10h_4F03h(cpu);
    case 0x05: return bios_10h_4F05h(cpu);
    default:
        bios10_vbe_fail(cpu);
        return true;
    }
}


/*
VIDEO - SET TEXT-MODE CURSOR SHAPE
AH = 01h
CH = cursor start scan line (bits 0-4) + options (bits 5-6)
     bit 5: 0 = normal, 1 = cursor invisible (CGA/EGA/VGA)
     bit 6: reserved
CL = cursor end scan line (bits 0-4)

BDA: 0x460 = cursor shape word (CH<<8 | CL), as stored and returned by AH=03h
CRTC: reg 0Ah = start scan / cursor disable, reg 0Bh = end scan
*/

static bool bios_10h_01h(CPU* cpu)
{
    /* SeaBIOS stores the caller's unmodified CX in BDA cursor_type. */
    writew86(0x460, CPU_CX);
    bios_10h_program_cursor_shape(cpu, CPU_CX);
    return true;
}

/*
VIDEO - SET CURSOR POSITION
AH = 02h
BH = page number
0-3 in modes 2&3
0-7 in modes 0&1
0 in graphics modes
DH = row (00h is top)
DL = column (00h is left)

Return:
Nothing
*/
static bool bios_10h_02h(CPU* cpu) {
    uint8_t page = CPU_BH;
    if (page > 7) return true;
    uint8_t row = CPU_DH;
    uint8_t col = CPU_DL;
    uint16_t cur;
    /*
     * BDA:
     * 40:50..5F = cursor positions for pages
     * high byte = row
     * low byte  = column
     */
    cur = ((uint16_t)row << 8) | col;
    writew86(0x450 + ((uint16_t)page * 2), cur);
    bios_10h_set_crtc_cursor(cpu, page, row, col);
    return true;
}

/*
VIDEO - GET CURSOR POSITION AND SIZE
AH = 03h
BH = page number
0-3 in modes 2&3
0-7 in modes 0&1
0 in graphics modes

Return:
AX = 0000h (Phoenix BIOS)
CH = start scan line
CL = end scan line
DH = row (00h is top)
DL = column (00h is left)

Notes: A separate cursor is maintained for each of up to 8 display pages. Many ROM BIOSes incorrectly return the default size for a
color display (start 06h, end 07h) when a monochrome display is attached. With PhysTechSoft's PTS ROM-DOS the BH value is ignored on entry.
*/
static bool bios_10h_03h(CPU* cpu) {
    uint8_t page = CPU_BH;
    if (page > 7) { CPU_AX = 0; CPU_CX = 0; CPU_DX = 0; return true; }
    uint16_t shape = readw86(0x460);
    uint16_t cur   = readw86(0x450 + ((uint16_t)page * 2));
    CPU_AX = 0;
    CPU_CH = (uint8_t)(shape >> 8);   /* cursor start scan line */
    CPU_CL = (uint8_t)(shape & 0xFF); /* cursor end scan line   */
    CPU_DH = (uint8_t)(cur >> 8);     /* row */
    CPU_DL = (uint8_t)(cur & 0xFF);   /* column */
    return true;
}

/*
VIDEO - READ LIGHT PEN POSITION

No light pen hardware is present.

Return:
AH = 00h (not triggered)
*/
static bool bios_10h_04h(CPU* cpu)
{
    CPU_AH = 0x00;
    CPU_BX = 0x0000;
    CPU_CX = 0x0000;
    CPU_DX = 0x0000;
    cf = 0;
    return true;
}

/*
VIDEO - SELECT ACTIVE DISPLAY PAGE
AH = 05h
AL = page number

Return:
Nothing

Desc:
Selects which page is displayed.  Cursor coordinates for every page are
still stored independently in BDA 40:50..5F.  Text modes have eight pages;
of the graphics modes only the planar ones with a page size (0Dh, 0Eh, 0Fh,
10h) have more than one.

Tandy: AL = 80h reads the page register, 81h sets the page at B800h from BL,
82h the page shown from BH, 83h both; BH and BL return them.
*/
static bool bios_10h_05h(CPU* cpu)
{
    uint8_t page = CPU_AL;
    uint8_t mode = read86(0x449);

    if (video_profile_is_tga() && page >= 0x80 && page <= 0x83) {
        uint8_t pages = read86(0x48A);
        if (page & 1)
            pages = (pages & ~0x38u) | (CPU_BL & 7u) << 3;
        if (page & 2)
            pages = (pages & ~0x07u) | (CPU_BH & 7u);
        bios10_tga_pages(cpu, pages);
        CPU_BL = (pages >> 3) & 7u;
        CPU_BH = pages & 7u;
        cf = 0;
        return true;
    }

    if (page > 7) {
        cf = 1;
        return true;
    }

    /* A graphics mode accepts only the pages it has. */
    if (!bios_10h_is_text_mode(mode) && page != 0) {
        Bios10Gfx g;

        if (!bios10_gfx_get(cpu, &g, page) || g.page != page) {
            cf = 1;
            return true;
        }
    }

    bios_10h_set_display_page(cpu, page);

    uint16_t cur = readw86(0x450 + (uint16_t)page * 2);
    bios_10h_set_crtc_cursor(cpu, page, cur >> 8, cur & 0xFF);

    cf = 0;
    return true;
}

/* Scroll disjoint text rows. Copy the FRANK tags after the character
 * writes have invalidated the destination, on both local and EXT paths. */
static void bios_text_copy_row(CPU *cpu, uint32_t dst, uint32_t src, unsigned bytes)
{
#ifdef MURM_EXT_HOST
    PC *machine = cpu->cb.io;
    if (!ext_host_vga_text_copy(machine->vga, dst - 0xa0000u, src - 0xa0000u, bytes))
#else
    if (!vga_text_row(((PC *)cpu->cb.io)->vga, dst - 0xa0000u, src - 0xa0000u, 0, bytes / 2u))
#endif
    {
        for (unsigned i = 0; i < bytes; ++i) write86(dst + i, read86(src + i));
    }
    frank_overlay_copy(dst, src, bytes);
}

/*
 * Common implementation for INT 10h/AH=06h and AH=07h.
 *
 * AH=06h scrolls a rectangular text window up.
 * AH=07h scrolls it down.
 *
 * AL = number of lines to scroll.
 *      AL=00h means clear the whole window.
 * BH = attribute used for newly blanked lines.
 * CH,CL = upper-left row/column.
 * DH,DL = lower-right row/column.
 *
 * In graphics modes the window is in character cells of the active page.
 * BH is then the raw fill byte in the CGA modes 04h/05h/06h and the color
 * of the blanked rows in the EGA/VGA modes.
 */
static bool bios_10h_scroll_window(CPU* cpu, bool down)
{
    uint8_t mode = read86(0x449);
    const bool text = bios_10h_is_text_mode(mode);
    uint8_t page = read86(0x462);
    Bios10Gfx g = { 0 };

    if (!text && !bios10_gfx_get(cpu, &g, page)) {
        cf = 1;
        return true;
    }

    uint16_t cols = readw86(0x44A);
    uint8_t rows_minus_1 = read86(0x484);

    if (!text) {
        /* The grid the surface can really show. */
        cols = g.cols;
        rows_minus_1 = g.rows - 1;
    }
    uint8_t lines = CPU_AL;
    uint8_t attr = CPU_BH;

    if (cols == 0)
        cols = 80;
    if (rows_minus_1 == 0)
        rows_minus_1 = 24;

    uint8_t max_row = rows_minus_1;
    uint8_t max_col = cols - 1;

    uint8_t top = CPU_CH;
    uint8_t left = CPU_CL;
    uint8_t bottom = CPU_DH;
    uint8_t right = CPU_DL;

    if (top > max_row)
        top = max_row;
    if (bottom > max_row)
        bottom = max_row;
    if (left > max_col)
        left = max_col;
    if (right > max_col)
        right = max_col;

    if (top > bottom || left > right) {
        cf = 0;
        return true;
    }

    uint8_t height = bottom - top + 1;

    /*
     * IBM BIOS convention:
     *   AL=0 or AL>=window height clears the entire window.
     */
    if (lines == 0 || lines >= height)
        lines = height;

    if (!text) {
        bios10_gfx_scroll(cpu, &g, top, left, bottom, right, lines, down, attr);
        cf = 0;
        return true;
    }

    unsigned bytes = ((unsigned)right - left + 1u) * 2u;
    int step = down ? -1 : 1;
    for (int r = down ? bottom : top; r >= top && r <= bottom; r += step) {
        int src_r = r + step * lines;
        uint32_t dst = bios_10h_text_cell(mode, page, r, left);
        if (src_r >= top && src_r <= bottom) {
            bios_text_copy_row(cpu, dst, bios_10h_text_cell(mode, page, src_r, left), bytes);
            continue;
        }
        bios_text_fill(cpu, dst, bytes, ' ', attr);
    }

    cf = 0;
    return true;
}

/*
VIDEO - READ CHARACTER AND ATTRIBUTE AT CURSOR POSITION
AH = 08h
BH = page number

Return:
AH = attribute
AL = character

In graphics modes the cell is matched against the current font: AL is the
character found (00h when nothing matches), AH its foreground color.
*/
static bool bios_10h_08h(CPU* cpu)
{
    uint8_t mode = read86(0x449);
    uint8_t page = CPU_BH;

    if (!bios_10h_is_text_mode(mode)) {
        Bios10Gfx g;
        uint8_t ch, attr;

        if (!bios10_gfx_get(cpu, &g, page)) {
            cf = 1;
            return true;
        }
        const uint16_t cur = readw86(0x450u + g.page * 2u);
        bios10_gfx_read_char(cpu, &g, cur >> 8, cur & 0xffu, &ch, &attr);
        CPU_AL = ch;
        CPU_AH = attr;
        cf = 0;
        return true;
    }

    if (page > 7) {
        cf = 1;
        return true;
    }

    uint16_t cur = readw86(0x450 + (uint16_t)page * 2);
    uint32_t cell = bios_10h_text_cell(mode, page, cur >> 8, cur & 0xFF);

    CPU_AL = read86(cell + 0);
    CPU_AH = read86(cell + 1);
    cf = 0;
    return true;
}

/*
VIDEO - WRITE CHARACTER ONLY AT CURSOR POSITION
AH = 0Ah
AL = character
BH = page
BL = foreground color in graphics modes; ignored in text modes
CX = repeat count

Return:
Nothing

Desc:
Writes only character bytes, preserving existing attributes.
Cursor position is not advanced.

In graphics modes there are no attributes to preserve: the call draws the
glyph in color BL exactly as AH=09h does.
*/
static bool bios_10h_0Ah(CPU* cpu)
{
    uint8_t mode = read86(0x449);
    uint8_t page = CPU_BH;
    uint16_t cnt = CPU_CX;

    if (cnt == 0) {
        cf = 0;
        return true;
    }

    if (!bios_10h_is_text_mode(mode)) {
        Bios10Gfx g;

        if (!bios10_gfx_get(cpu, &g, page)) {
            cf = 1;
            return true;
        }
        const uint16_t cur = readw86(0x450u + g.page * 2u);
        bios10_gfx_write_chars(cpu, &g, cur >> 8, cur & 0xffu,
                               CPU_AL, CPU_BL, cnt);
        cf = 0;
        return true;
    }

    if (page > 7) {
        cf = 1;
        return true;
    }

    uint16_t cols = readw86(0x44A);
    uint8_t rows_minus_1 = read86(0x484);

    if (cols == 0)
        cols = 80;
    if (rows_minus_1 == 0)
        rows_minus_1 = 24;

    uint16_t cur = readw86(0x450 + (uint16_t)page * 2);
    uint8_t row = cur >> 8;
    uint8_t col = cur & 0xFF;

    uint32_t pos = (uint32_t)row * cols + col;
    uint32_t max_cells = (uint32_t)(rows_minus_1 + 1) * cols;

    while (cnt-- && pos < max_cells) {
        uint8_t r = pos / cols;
        uint8_t c = pos % cols;
        uint32_t cell = bios_10h_text_cell(mode, page, r, c);

        write86(cell + 0, CPU_AL);
        pos++;
    }

    cf = 0;
    return true;
}

/*
VIDEO - WRITE GRAPHICS PIXEL
AH = 0Ch
AL = pixel color
     bit 7 = XOR color, except in 256-color mode 13h
BH = display page
CX = column / X
DX = row / Y

Return:
Nothing

Desc:
Writes one pixel using the current BIOS video mode.  Text modes are rejected:
this is a graphics-only BIOS function.  BH selects the page in the planar
modes that have several and is ignored elsewhere.
*/
static bool bios_10h_0Ch(CPU* cpu)
{
    Bios10Gfx g;

    if (!bios10_gfx_get(cpu, &g, CPU_BH)) {
        cf = 1;
        return true;
    }

    bios10_gfx_put_pixel(cpu, &g, CPU_CX, CPU_DX, CPU_AL);
    cf = 0;
    return true;
}

/*
VIDEO - READ GRAPHICS PIXEL
AH = 0Dh
BH = display page
CX = column / X
DX = row / Y

Return:
AL = pixel color

Desc:
Reads one pixel from the current graphics mode through the same surface
description as INT 10h/AH=0Ch.  Text modes are not graphics modes; for them
this native BIOS reports failure instead of returning a meaningless
character-cell byte.
*/
static bool bios_10h_0Dh(CPU* cpu)
{
    Bios10Gfx g;

    if (!bios10_gfx_get(cpu, &g, CPU_BH)) {
        cf = 1;
        return true;
    }

    CPU_AL = bios10_gfx_get_pixel(cpu, &g, CPU_CX, CPU_DX);
    cf = 0;
    return true;
}


/*
 * Store one text character cell and optionally update its attribute.
 *
 * Used by INT 10h/AH=13h.  Kept separate because AH=13h has two string
 * formats:
 *
 *   AL bit1 = 0: string contains characters only, BL supplies attribute
 *   AL bit1 = 1: string contains character/attribute pairs
 */
static void bios_10h_store_string_cell(uint8_t mode,
                                       uint8_t page,
                                       uint8_t row,
                                       uint8_t col,
                                       uint8_t ch,
                                       uint8_t attr,
                                       bool write_attr)
{
    uint32_t cell = bios_10h_text_cell(mode, page, row, col);

    write86(cell + 0, ch);

    if (write_attr)
        write86(cell + 1, attr);
}

/*
VIDEO - WRITE STRING
AH = 13h
AL = write mode
     bit 0: update cursor after writing
     bit 1: string contains character/attribute pairs
BH = page
BL = attribute if AL bit 1 is clear
CX = string length in characters
DH = row
DL = column
ES:BP -> string

Return:
Nothing

Desc:
Writes a string directly at DH:DL.  This is a common DOS/application BIOS
call for faster text output than repeated AH=0Eh calls.

Important:
When AL bit 1 is set, CX is still the number of CHARACTERS, not the number
of bytes.  The source then consumes two bytes per character:

    char, attr, char, attr, ...

This implementation does not scroll.  Real BIOS behavior for wrapping and
scrolling varies between adapters/BIOSes; clipping at the visible text page
is safer for this native BIOS layer.

In graphics modes the characters are drawn as glyphs; the attribute byte is
the color (bit 7 = XOR, except in 256-color mode 13h).
*/
static bool bios_10h_13h(CPU* cpu)
{
    uint8_t mode = read86(0x449);
    uint8_t page = CPU_BH;
    const bool text = bios_10h_is_text_mode(mode);
    Bios10Gfx g = { 0 };

    if (text ? page > 7 : !bios10_gfx_get(cpu, &g, page)) {
        cf = 1;
        return true;
    }

    uint16_t cols = readw86(0x44A);
    uint8_t rows_minus_1 = read86(0x484);

    if (cols == 0)
        cols = 80;
    if (rows_minus_1 == 0)
        rows_minus_1 = 24;

    if (!text) {
        /* Graphics: the grid and page of the surface; the attribute byte
         * is the glyph color (bit 7 = XOR), as for AH=09h. */
        cols = g.cols;
        rows_minus_1 = g.rows - 1;
        page = g.page;
    }

    uint8_t row = CPU_DH;
    uint8_t col = CPU_DL;

    if (row > rows_minus_1 || col >= cols) {
        cf = 0;
        return true;
    }

    bool update_cursor = (CPU_AL & BIOS10_WRITE_STRING_UPDATE_CURSOR) != 0;
    bool has_attrs = (CPU_AL & BIOS10_WRITE_STRING_HAS_ATTRS) != 0;
    uint8_t default_attr = CPU_BL;

    uint32_t src = ((uint32_t)CPU_ES << 4) + CPU_BP;
    uint16_t count = CPU_CX;

    while (count--) {
        uint8_t ch = read86(src++);
        uint8_t attr = default_attr;

        if (has_attrs)
            attr = read86(src++);

        if (text)
            bios_10h_store_string_cell(mode, page, row, col, ch, attr, true);
        else
            bios10_gfx_write_chars(cpu, &g, row, col, ch, attr, 1);

        col++;
        if (col >= cols) {
            col = 0;
            row++;
            if (row > rows_minus_1)
                break;
        }
    }

    if (update_cursor) {
        uint16_t cur = ((uint16_t)row << 8) | col;

        writew86(0x450 + (uint16_t)page * 2, cur);
        bios_10h_set_crtc_cursor(cpu, page, row, col);
    }

    cf = 0;
    return true;
}

/*
VIDEO - GET CURRENT VIDEO MODE
AH = 0Fh

Return:
AH = number of character columns
AL = current video mode
BH = active display page
*/
static bool bios_10h_0Fh(CPU* cpu)
{
    uint16_t cols = readw86(0x44A);

    if (cols == 0)
        cols = 80;

    CPU_AH = cols & 0xFF;
    CPU_AL = read86(0x449);
    CPU_BH = read86(0x462);
    cf = 0;
    return true;
}

/*
VIDEO - WRITE CHARACTER AND ATTRIBUTE AT CURSOR POSITION
AH = 09h
AL = character
BH = page
BL = attribute / color
CX = repeat count

Text modes:
  writes AL+BL at cursor position CX times.
  Cursor is NOT advanced.

Graphics modes:
  writes character using font bitmap, BL = color (bit 7 = XOR, except in
  256-color mode 13h).  Cursor is NOT advanced.
*/
static bool bios_10h_09h(CPU* cpu)
{
    uint8_t ch   = CPU_AL;
    uint8_t page = CPU_BH;
    uint8_t attr = CPU_BL;
    uint16_t cnt = CPU_CX;

    if (cnt == 0)
        return true;

    uint8_t mode = read86(0x449);
    uint16_t cols = readw86(0x44A);
    uint16_t page_size = readw86(0x44C);
    uint8_t rows_minus_1 = read86(0x484);

    if (cols == 0) cols = 80;
    if (page_size == 0) page_size = 0x1000;
    if (rows_minus_1 == 0) rows_minus_1 = 24;

    if (!bios_10h_is_text_mode(mode)) {
        /* CX counts characters; the BIOS cursor itself is unchanged. */
        Bios10Gfx g;

        if (!bios10_gfx_get(cpu, &g, page)) {
            cf = 1;
            return true;
        }
        const uint16_t cur = readw86(0x450u + g.page * 2u);
        bios10_gfx_write_chars(cpu, &g, cur >> 8, cur & 0xffu, ch, attr, cnt);
        cf = 0;
        return true;
    }

    /* AH=09h in text modes writes at cursor but does not move cursor. */

    uint32_t vram_base = (mode == 0x07) ? 0xB0000u : 0xB8000u;
    uint16_t page_off = (uint16_t)page * page_size;

    uint16_t cur = readw86(0x450 + ((uint16_t)page * 2));
    uint8_t row = (uint8_t)(cur >> 8);
    uint8_t col = (uint8_t)(cur & 0xFF);

    uint8_t rows = rows_minus_1 + 1;
    uint32_t pos = (uint32_t)row * cols + col;
    uint32_t max_cells = (uint32_t)rows * cols;

    while (cnt-- && pos < max_cells) {
        uint32_t cell = vram_base + page_off + pos * 2u;
        write86(cell + 0, ch);
        write86(cell + 1, attr);
        pos++;
    }

    cf = 0;
    return true;
}

/* Teletype output; COLOR is the BL of AH=0Eh, used in graphics modes only. */
static bool bios10_teletype(CPU* cpu, uint8_t ch, uint8_t page, uint8_t color) {
    uint8_t mode = read86(0x449);
    if (!bios_10h_is_text_mode(mode)) {
        /* Graphics output goes to the active page whatever BH says (SeaBIOS
         * handle_100e).  A surface the BDA does not describe - a VBE mode,
         * the native framebuffer lease - gets no output at all. */
        Bios10Gfx g;

        if (bios10_gfx_get(cpu, &g, read86(0x462)))
            bios10_gfx_teletype(cpu, &g, ch, color);
        return true;
    }

    uint16_t cols = readw86(0x44A);
    uint16_t page_size = readw86(0x44C);
    uint8_t active_page = read86(0x462);
    uint8_t rows_minus_1 = read86(0x484);
    if (cols == 0)
        cols = 80;
    if (rows_minus_1 == 0)
        rows_minus_1 = 24;
    if (page_size == 0)
        page_size = 0x1000;

    /*
     * IBM PC ROM 1981 требовал BH == active page.
     * Для DOS boot/debug output безопаснее игнорировать вывод
     * в неактивную страницу, но не падать.
     */
    if (page != active_page)
        return true;
    /*
     * Текстовые режимы (графические обработаны выше).
     * mode 7 = MDA, остальное типично B800.
     */
    uint32_t vram_base = (mode == 7) ? 0xB0000u : 0xB8000u;
    uint16_t page_off = (uint16_t)page * page_size;

    uint16_t cur = readw86(0x450 + ((uint16_t)page * 2));
    uint8_t row = (uint8_t)(cur >> 8);
    uint8_t col = (uint8_t)(cur & 0xFF);

    uint8_t rows = rows_minus_1 + 1;
    /*
     * AH=0Eh — TTY output. IBM BIOS всегда использует атрибут 0x07
     * (светло-серый на чёрном) для скролла и вывода символов.
     * Чтение атрибута из vram ненадёжно: при LF/CR курсор уже
     * сдвинут и ячейка может содержать мусор от предыдущего контента.
     */
    uint8_t attr = 0x07;

    switch (ch) {
        case 0x07: /* BEL */
        // TODO: Pc speaker beep should be there
            return true;

        case 0x08: /* BS */
            if (col > 0) {
                --col;
            }
            break;

        case 0x0D: /* CR */
            col = 0;
            break;

        case 0x0A: /* LF */
            row++;
            break;

        default: {
            uint32_t cell = vram_base + page_off + ((uint32_t)row * cols + col) * 2u;
            write86(cell + 0, ch);
            write86(cell + 1, attr);

            col++;
            if (col >= cols) {
                col = 0;
                row++;
            }
            break;
        }
    }

    if (row >= rows) {
        uint32_t page_base = vram_base + page_off;
        uint16_t line_bytes = cols * 2;

        for (uint16_t r = 1; r < rows; r++) {
            uint32_t src = page_base + (uint32_t)r * line_bytes;
            bios_text_copy_row(cpu, src - line_bytes, src, line_bytes);
        }

        bios_text_fill(cpu, page_base + (uint32_t)(rows - 1) * line_bytes, line_bytes, ' ', attr);

        row = rows - 1;
    }

    cur = ((uint16_t)row << 8) | col;
    writew86(0x450 + ((uint16_t)page * 2), cur);
    bios_10h_set_crtc_cursor(cpu, page, row, col);
    return true;
}

/* Native console entry (DOS CON, BIOS messages): no BL to pass, so use the
 * color the DOS console driver puts there - 07h (color 3 in modes 04h/05h,
 * color 1 in modes 06h/11h, light gray in the EGA/VGA modes). */
bool bios_teletype(CPU* cpu, uint8_t ch, uint8_t page) {
    return bios10_teletype(cpu, ch, page, 0x07);
}

/* TELETYPE OUTPUT
AH = 0Eh
AL = character to write
BH = page number
BL = foreground color (graphics modes only)

Return:
Nothing

Desc: Display a character on the screen, advancing the cursor and scrolling the screen as necessary

Notes: Characters 07h (BEL), 08h (BS), 0Ah (LF), and 0Dh (CR) are interpreted and do the expected things.
 IBM PC ROMs dated 1981/4/24 and 1981/10/19 require that BH be the same as the current active page
*/
static bool bios_10h_0Eh(CPU* cpu) {
    return bios10_teletype(cpu, CPU_AL, CPU_BH, CPU_BL);
}

/*
 * Read one VGA Attribute Controller register.
 *
 * The Attribute Controller has an internal index/data flip-flop.  Reading
 * input-status register 3DAh resets it to index state before writing the
 * register number to 3C0h.
 */
static uint8_t bios_10h_attr_read(CPU* cpu, uint8_t reg)
{
    (void)cpu_portin8(VGA_INPUT_STATUS_1_COLOR_PORT);
    cpu_portout8(VGA_ATTR_INDEX_DATA_PORT, reg & 0x1F);
    return cpu_portin8(VGA_ATTR_DATA_READ_PORT);
}

/*
 * Write one VGA Attribute Controller register and re-enable display output.
 *
 * After Attribute Controller access, bit 5 must be written to 3C0h to leave
 * the controller in normal display-enabled state.
 */
static void bios_10h_attr_write(CPU* cpu, uint8_t reg, uint8_t value)
{
    (void)cpu_portin8(VGA_INPUT_STATUS_1_COLOR_PORT);
    cpu_portout8(VGA_ATTR_INDEX_DATA_PORT, reg & 0x1F);
    cpu_portout8(VGA_ATTR_INDEX_DATA_PORT, value);
    cpu_portout8(VGA_ATTR_INDEX_DATA_PORT, VGA_ATTR_ENABLE_DISPLAY);
}

/*
 * Apply classic CGA 320x200 4-color palette selection to VGA Attribute
 * Controller palette registers 1..3.
 *
 * This matters mainly for BIOS modes 04h/05h.  Other modes may legally call
 * AH=0Bh/BH=01h too; for them this write is harmless on a VGA-compatible
 * adapter and keeps the BIOS state consistent with the requested CGA palette.
 */
static void bios_10h_apply_cga_palette(CPU* cpu, uint8_t selector)
{
    const uint8_t mode = read86(0x449);
    if (mode == 0x04 || mode == 0x05) {
        /* VGA compatibility: palette selection changes bit 0 only.
         * Preserve intensity and the other programmed AC bits. */
        for (uint8_t i = 1; i <= 3; ++i) {
            uint8_t color = bios_10h_attr_read(cpu, i);
            bios_10h_attr_write(cpu, i, (color & ~1u) | (selector & 1u));
        }
        return;
    }
    bool alt = (selector & BIOS10_CGA_PALETTE_ALT) != 0;
    bool intense = (selector & BIOS10_CGA_PALETTE_INTENSE) != 0;
    uint8_t intensity = 0;
    if (intense)
        intensity = bios_10h_uses_cga_dac(mode) ? 0x10 : 0x08;

    uint8_t c1 = alt ? BIOS10_CGA_PAL1_COLOR1 : BIOS10_CGA_PAL0_COLOR1;
    uint8_t c2 = alt ? BIOS10_CGA_PAL1_COLOR2 : BIOS10_CGA_PAL0_COLOR2;
    uint8_t c3 = alt ? BIOS10_CGA_PAL1_COLOR3 : BIOS10_CGA_PAL0_COLOR3;

    bios_10h_attr_write(cpu, 0x01, c1 | intensity);
    bios_10h_attr_write(cpu, 0x02, c2 | intensity);
    bios_10h_attr_write(cpu, 0x03, c3 | intensity);
}

/*
VIDEO - SET BACKGROUND/BORDER COLOR OR CGA PALETTE
AH = 0Bh

BH = 00h
BL = border/background color

BH = 01h
BL = CGA 320x200 4-color palette selector

Return:
Nothing

Desc:
BH=00h controls the VGA overscan/border color through Attribute Controller
register 11h.  This is the VGA-compatible equivalent of the old CGA border
color BIOS call.

BH=01h selects the classic CGA 4-color palette.  On VGA this is represented
by Attribute Controller palette registers 1..3.
*/
static bool bios_10h_0Bh(CPU* cpu)
{
    /* The register itself, and the shadow that the VGA has of it. */
    if (video_profile_is_tga() && CPU_BH <= 1) {
        const uint8_t select = CPU_BH ?
            (read86(0x466) & 0xDFu) | ((CPU_BL & 1u) << 5) :
            (read86(0x466) & 0xE0u) | (CPU_BL & 0x1Fu);
        write86(0x466, select);
        cpu_portout8(0x3D9, select);
        cf = 0;
        return true;
    }
    switch (CPU_BH) {
    case 0x00: {
        const uint8_t mode = read86(0x449);
        if (mode == 0x04 || mode == 0x05) {
            unsigned rgb = CPU_BL & 0x0fu;
            bios_10h_attr_write(cpu, 0, (rgb & 7u) | ((rgb & 8u) << 1));
            for (uint8_t i = 1; i <= 3; ++i) {
                uint8_t color = bios_10h_attr_read(cpu, i);
                bios_10h_attr_write(cpu, i, (color & ~0x10u) | (CPU_BL & 0x10u));
            }
        } else if (mode == 0x06) {
            unsigned rgb = CPU_BL & 0x0fu;
            bios_10h_attr_write(cpu, 1, (rgb & 7u) | ((rgb & 8u) << 1));
        } else {
            bios_10h_attr_write(cpu, VGA_ATTR_OVERSCAN_COLOR_REG, CPU_BL & 0x3F);
        }
        /* 40:66 shadows the CGA color-select register 3D9h: bits 4-0 are
         * border/background and intensity, bit 5 is the palette chosen
         * by BH=01h and must survive this call (IBM BIOS SET_COLOR). */
        write86(0x466, (read86(0x466) & 0xE0u) | (CPU_BL & 0x1Fu));
        cf = 0;
        return true;
    }

    case 0x01:
        bios_10h_apply_cga_palette(cpu, CPU_BL);
        /* Palette select is bit 5 of the same shadow byte, not 40:67. */
        write86(0x466, (read86(0x466) & 0xDFu) | ((CPU_BL & 1u) << 5));
        cf = 0;
        return true;

    default:
        cf = 1;
        return true;
    }
}

/*
VIDEO - SET SINGLE PALETTE REGISTER
AX = 1000h
BL = Attribute Controller palette register (00h..0Fh)
BH = palette value (00h..3Fh)

Return:
Nothing

Desc:
Writes one VGA Attribute Controller palette register.

Registers 00h..0Fh map logical EGA/VGA colors to DAC entries.
This is one of the most commonly used VGA palette BIOS services.
*/
static bool bios_10h_1000h(CPU* cpu)
{
    if (CPU_BL > 0x0F) {
        cf = 1;
        return true;
    }
    if (video_profile_is_tga())
        bios10_tga_register(cpu, 0x10 + CPU_BL, CPU_BH);
    else
        bios_10h_attr_write(cpu, CPU_BL, CPU_BH & 0x3F);
    cf = 0;
    return true;
}

/*
VIDEO - SET BORDER / OVERSCAN COLOR
AX = 1001h
BH = border / overscan color value, 00h..3Fh

Return:
Nothing

Desc:
Writes VGA Attribute Controller register 11h, the overscan color register.
This is the VGA palette-family equivalent of INT 10h/AH=0Bh/BH=00h.

The value is masked to 6 bits because standard VGA Attribute Controller
palette indexes select one of 64 DAC entries.
*/
static bool bios_10h_1001h(CPU* cpu)
{
    if (video_profile_is_tga())
        bios10_tga_register(cpu, 0x02, CPU_BH);
    else
        bios_10h_attr_write(cpu, VGA_ATTR_OVERSCAN_COLOR_REG, CPU_BH & 0x3F);
    cf = 0;
    return true;
}

/*
VIDEO - SET ALL PALETTE REGISTERS
AX = 1002h
ES:DX -> 17-byte palette table

Table format:
  bytes 00h..0Fh = Attribute Controller palette registers 00h..0Fh
  byte  10h      = overscan / border color register 11h

Return:
Nothing

Desc:
Loads the complete VGA Attribute Controller logical palette and border color.
This does not program DAC RGB values; it only maps logical attribute colors
to existing DAC indexes.
*/
static bool bios_10h_1002h(CPU* cpu)
{
    uint32_t table = ((uint32_t)CPU_ES << 4) + CPU_DX;
    if (video_profile_is_tga()) {
        for (uint8_t i = 0; i < 16; i++)
            bios10_tga_register(cpu, 0x10 + i, read86(table + i));
        bios10_tga_register(cpu, 0x02, read86(table + 16));
        cf = 0;
        return true;
    }
    for (uint8_t i = 0; i < 16; i++) {
        bios_10h_attr_write(cpu, i, read86(table + i) & 0x3F);
    }
    bios_10h_attr_write(cpu, VGA_ATTR_OVERSCAN_COLOR_REG, read86(table + 16) & 0x3F);
    cf = 0;
    return true;
}

/*
VIDEO - TOGGLE INTENSITY / BLINKING BIT
AX = 1003h
BL = 00h enable intensive background colors
BL = 01h enable blinking
BH = 00h recommended for compatibility; ignored here as in SeaBIOS

VGA Attribute Controller register 10h:
  bit 3 = blink enable.

This controls interpretation of text attribute bit 7:
  blink enabled  -> bit 7 means blink
  blink disabled -> bit 7 becomes high background intensity
*/
static bool bios_10h_1003h(CPU* cpu)
{
    uint8_t enable_blink = CPU_BL & 0x01;

    uint8_t mode_ctl = bios_10h_attr_read(cpu, VGA_ATTR_MODE_CONTROL_REG);

    if (enable_blink)
        mode_ctl |= 0x08;
    else
        mode_ctl &= ~0x08;

    bios_10h_attr_write(cpu, VGA_ATTR_MODE_CONTROL_REG, mode_ctl);
    /* Keep the legacy BIOS mode-control shadow consistent for software
     * that queries 0040:0065 instead of VGA state information. */
    uint8_t msr = read86(BIOS10_BDA_VIDEO_MSR);
    write86(BIOS10_BDA_VIDEO_MSR, (msr & ~0x20u) | (enable_blink << 5));

    cf = 0;
    return true;
}

/*
VIDEO - READ SINGLE PALETTE REGISTER
AX = 1007h
BL = Attribute Controller palette register (00h..0Fh)

Return:
BH = palette value

Desc:
Reads one VGA Attribute Controller logical palette register.

Registers 00h..0Fh map logical EGA/VGA attribute colors to DAC indexes.
Only the low 6 bits are meaningful on standard VGA.
*/
static bool bios_10h_1007h(CPU* cpu)
{
    if (CPU_BL > 0x0F) {
        cf = 1;
        return true;
    }
    CPU_BH = bios_10h_attr_read(cpu, CPU_BL) & 0x3F;
    cf = 0;
    return true;
}

/*
VIDEO - READ BORDER / OVERSCAN COLOR
AX = 1008h

Return:
BH = border / overscan color value

Desc:
Reads VGA Attribute Controller register 11h, the overscan color register.
This is the read counterpart of AX=1001h and INT 10h/AH=0Bh/BH=00h.

Only the low 6 bits are meaningful on standard VGA.
*/
static bool bios_10h_1008h(CPU* cpu)
{
    CPU_BH = bios_10h_attr_read(cpu, VGA_ATTR_OVERSCAN_COLOR_REG) & 0x3F;
    cf = 0;
    return true;
}

/*
VIDEO - READ ALL PALETTE REGISTERS
AX = 1009h
ES:DX -> 17-byte palette table

Table format:
  bytes 00h..0Fh = Attribute Controller palette registers 00h..0Fh
  byte  10h      = overscan / border color register 11h

Return:
Nothing

Desc:
Reads the complete VGA Attribute Controller logical palette and border color.
This is the read counterpart of AX=1002h.
*/
static bool bios_10h_1009h(CPU* cpu)
{
    uint32_t table = ((uint32_t)CPU_ES << 4) + CPU_DX;
    for (uint8_t i = 0; i < 16; i++) {
        write86(table + i, bios_10h_attr_read(cpu, i) & 0x3F);
    }
    write86(table + 16, bios_10h_attr_read(cpu, VGA_ATTR_OVERSCAN_COLOR_REG) & 0x3F);
    cf = 0;
    return true;
}

/*
VIDEO - SET INDIVIDUAL DAC REGISTER
AX = 1010h
BX = DAC register index
DH = red value,   00h..3Fh
CH = green value, 00h..3Fh
CL = blue value,  00h..3Fh

Return:
Nothing

Desc:
Programs one standard VGA DAC color entry.  Each RGB component is 6 bits.
The DAC auto-increments internally after the third component write.
*/
static bool bios_10h_1010h(CPU* cpu)
{
    cpu_portout8(VGA_DAC_WRITE_INDEX_PORT, CPU_BL);
    cpu_portout8(VGA_DAC_DATA_PORT, CPU_DH & 0x3F);
    cpu_portout8(VGA_DAC_DATA_PORT, CPU_CH & 0x3F);
    cpu_portout8(VGA_DAC_DATA_PORT, CPU_CL & 0x3F);
    cf = 0;
    return true;
}

/*
VIDEO - GET DISPLAY COMBINATION CODE
AX = 1A00h

Return if supported:
AL = 1Ah
BL = active display combination code
BH = alternate display combination code

Desc:
This is the standard VGA/EGA detection call.  Programs usually call it and
check only AL==1Ah to decide that the BIOS supports display-combination
reporting.

For this native BIOS there is only one built-in VGA-compatible adapter and
no second physical display.
*/
static bool bios_10h_1A00h(CPU* cpu)
{
    CPU_AL = 0x1A;
    CPU_BL = video_profile_is_mcga() ? BIOS10_DCC_MCGA_COLOR_ANALOG : BIOS10_DCC_VGA_COLOR_ANALOG;
    CPU_BH = 0;
    cf = 0;
    return true;
}

/*
VIDEO - GET FUNCTIONALITY/STATE INFORMATION
AX = 1B00h
ES:DI -> 64-byte information buffer

Return if supported:
AL = 1Bh

Desc:
This is the VGA function/state information call.  DOS software mostly uses it
as a richer VGA capability probe after AX=1A00h.
*/
static bool bios_10h_1B00h(CPU* cpu)
{
    uint32_t info = ((uint32_t)CPU_ES << 4) + CPU_DI;
    uint32_t stat = ((uint32_t)BIOS10_FUNC_STATIC_SEG << 4) + BIOS10_FUNC_STATIC_OFF;
    for (uint8_t i = 0; i < BIOS10_FUNC_INFO_SIZE; i++)
        write86(info + i, 0x00);
    /*
     * struct video_func_static, 16 bytes:
     *   +00 dword supported mode bitmap
     *   +07 scanline support flags: 200/350/400
     *   +08 max visible character blocks
     *   +09 total character blocks
     *   +0A misc flags
     *   +0E save/restore flags
     */
    writedw86(stat + 0x00, bios10_func_modes_bitmap());
    write86  (stat + 0x04, 0x00);
    write86  (stat + 0x05, 0x00);
    write86  (stat + 0x06, 0x00);
    write86  (stat + 0x07, 0x07);
    write86  (stat + 0x08, 0x02);
    write86  (stat + 0x09, BIOS10_FONT_BLOCK_COUNT);
    writew86 (stat + 0x0A, 0x0CE7);
    write86  (stat + 0x0C, 0x00);
    write86  (stat + 0x0D, 0x00);
    write86  (stat + 0x0E, 0x00);
    write86  (stat + 0x0F, 0x00);
    /*
     * struct video_func_info, 64 bytes.
     */
    writew86(info + 0x00, BIOS10_FUNC_STATIC_OFF);
    writew86(info + 0x02, BIOS10_FUNC_STATIC_SEG);
    for (uint8_t i = 0; i < 30; i++)
        write86(info + 0x04 + i, read86(0x449 + i));
    for (uint8_t i = 0; i < 3; i++)
        write86(info + 0x22 + i, read86(0x484 + i));
    write86 (info + 0x25, video_profile_is_mcga() ? BIOS10_DCC_MCGA_COLOR_ANALOG :
                            (video_profile_is_ega() ? BIOS10_DCC_EGA_COLOR : BIOS10_DCC_VGA_COLOR_ANALOG));
    write86 (info + 0x26, 0x00);
    writew86(info + 0x27, 16);
    write86 (info + 0x29, 8);
    write86 (info + 0x2A, 2);
    write86 (info + 0x2B, 0);
    write86 (info + 0x2C, 0);
    /* VGA functionality/state byte: bit 5 is the actual AC blink state.
     * Read the register mirror without changing the AC index/flip-flop. */
    const PC *pc = cpu->cb.io;
    write86 (info + 0x2D, (pc->vga->ar[0x10] & 8u) << 2);
    write86 (info + 0x2E, 0);
    write86 (info + 0x31, video_profile_is_mcga() ? BIOS10_EGA_INFO_MEM_64K :
                            (video_profile_has_256k_vram() ? BIOS10_EGA_INFO_MEM_256K : BIOS10_EGA_INFO_MEM_128K));
    write86 (info + 0x32, 0x00);
    write86 (info + 0x33, read86(BIOS10_BDA_MODESET_CTL));
    CPU_AL = 0x1B;
    cf = 0;
    return true;
}

static uint8_t bios_10h_indexed_read(CPU* cpu, uint16_t index_port, uint8_t reg)
{
    cpu_portout8(index_port, reg);
    return cpu_portin8(index_port + 1);
}

static void bios_10h_indexed_write(CPU* cpu, uint16_t index_port, uint8_t reg, uint8_t val)
{
    cpu_portout8(index_port, reg);
    cpu_portout8(index_port + 1, val);
}

static uint16_t bios_10h_save_bda(uint32_t dst)
{
    for (uint8_t i = 0; i < 28; i++)
        write86(dst++, read86(0x449 + i));

    for (uint8_t i = 0; i < 6; i++)
        write86(dst++, read86(0x484 + i));

    writew86(dst + 0, readw86(0x1F * 4 + 0));
    writew86(dst + 2, readw86(0x1F * 4 + 2));
    writew86(dst + 4, readw86(0x43 * 4 + 0));
    writew86(dst + 6, readw86(0x43 * 4 + 2));

    return 28 + 6 + 8;
}

static uint16_t bios_10h_restore_bda(uint32_t src)
{
    for (uint8_t i = 0; i < 28; i++)
        write86(0x449 + i, read86(src++));

    for (uint8_t i = 0; i < 6; i++)
        write86(0x484 + i, read86(src++));

    writew86(0x1F * 4 + 0, readw86(src + 0));
    writew86(0x1F * 4 + 2, readw86(src + 2));
    writew86(0x43 * 4 + 0, readw86(src + 4));
    writew86(0x43 * 4 + 2, readw86(src + 6));

    return 28 + 6 + 8;
}

static uint16_t bios_10h_save_hw(CPU* cpu, uint32_t dst)
{
    const uint8_t misc = cpu_portin8(VGA_MISC_OUTPUT_READ_PORT);
    const uint16_t crtc = (misc & MSR_COLOR_EMULATION) ? 0x3D4 : 0x3B4;

    write86(dst++, misc);

    for (uint8_t i = 0; i < 5; i++)
        write86(dst++, bios_10h_indexed_read(cpu, VGA_SEQ_INDEX_PORT, i));

    for (uint8_t i = 0; i < 25; i++)
        write86(dst++, bios_10h_indexed_read(cpu, crtc, i));

    for (uint8_t i = 0; i < 9; i++)
        write86(dst++, bios_10h_indexed_read(cpu, VGA_GFX_INDEX_PORT, i));

    for (uint8_t i = 0; i < 21; i++)
        write86(dst++, bios_10h_attr_read(cpu, i));

    return 1 + 5 + 25 + 9 + 21;
}

static uint16_t bios_10h_restore_hw(CPU* cpu, uint32_t src)
{
    /* As saved, not as set now: 07h has the CRTC at the other address. */
    const uint8_t misc = read86(src++);
    const uint16_t crtc = (misc & MSR_COLOR_EMULATION) ? 0x3D4 : 0x3B4;

    cpu_portout8(VGA_MISC_OUTPUT_WRITE_PORT, misc);

    for (uint8_t i = 0; i < 5; i++)
        bios_10h_indexed_write(cpu, VGA_SEQ_INDEX_PORT, i, read86(src++));

    for (uint8_t i = 0; i < 25; i++)
        bios_10h_indexed_write(cpu, crtc, i, read86(src++));

    for (uint8_t i = 0; i < 9; i++)
        bios_10h_indexed_write(cpu, VGA_GFX_INDEX_PORT, i, read86(src++));

    for (uint8_t i = 0; i < 21; i++)
        bios_10h_attr_write(cpu, i, read86(src++));

    return 1 + 5 + 25 + 9 + 21;
}

static uint16_t bios_10h_save_dac(CPU* cpu, uint32_t dst)
{
    write86(dst++, cpu_portin8(VGA_PEL_MASK_PORT));

    cpu_portout8(VGA_DAC_READ_INDEX_PORT, 0);
    for (uint16_t i = 0; i < 256 * 3; i++)
        write86(dst++, cpu_portin8(VGA_DAC_DATA_PORT) & 0x3F);

    return 1 + 256 * 3;
}

static uint16_t bios_10h_restore_dac(CPU* cpu, uint32_t src)
{
    cpu_portout8(VGA_PEL_MASK_PORT, read86(src++));

    cpu_portout8(VGA_DAC_WRITE_INDEX_PORT, 0);
    for (uint16_t i = 0; i < 256 * 3; i++)
        cpu_portout8(VGA_DAC_DATA_PORT, read86(src++) & 0x3F);

    return 1 + 256 * 3;
}

static uint16_t bios_10h_state_size(uint16_t states)
{
    uint16_t size = 0;

    if (states & 0x01)
        size += 1 + 5 + 25 + 9 + 21;
    if (states & 0x02)
        size += 28 + 6 + 8;
    if (states & 0x04)
        size += 1 + 256 * 3;

    return size;
}

/*
VIDEO - SAVE/RESTORE VIDEO STATE
AH = 1Ch
AL = 00h get buffer size
AL = 01h save state
AL = 02h restore state
CX = requested state bits:
     bit 0 = hardware registers
     bit 1 = BIOS data area / font vectors
     bit 2 = DAC state
ES:BX -> buffer for AL=01h/02h

Return if supported:
AL = 1Ch
BX = required 64-byte blocks, for AL=00h only
*/
static bool bios_10h_1Ch(CPU* cpu)
{
    uint8_t cmd = CPU_AL;
    uint16_t states = CPU_CX;
    uint32_t pos = ((uint32_t)CPU_ES << 4) + CPU_BX;

    if (cmd > 2 || (states & ~0x0007)) {
        cf = 1;
        return true;
    }

    switch (cmd) {
    case 0x00:
        CPU_BX = (bios_10h_state_size(states) + BIOS10_STATE_BLOCK - 1) / BIOS10_STATE_BLOCK;
        break;
    case 0x01:
        if (states & 0x01) pos += bios_10h_save_hw(cpu, pos);
        if (states & 0x02) pos += bios_10h_save_bda(pos);
        if (states & 0x04) pos += bios_10h_save_dac(cpu, pos);
        break;
    case 0x02:
        if (states & 0x01) pos += bios_10h_restore_hw(cpu, pos);
        if (states & 0x02) pos += bios_10h_restore_bda(pos);
        if (states & 0x04) pos += bios_10h_restore_dac(cpu, pos);
        break;
    default:
        cf = 1;
        return true;
    }

    CPU_AL = 0x1C;
    cf = 0;
    return true;
}

/*
VIDEO - ALTERNATE FUNCTION SELECT - GET EGA INFORMATION
AH = 12h
BL = 10h

Return:
BH = video state
     00h color mode in effect, CRTC base 3Dxh
     01h mono mode in effect,  CRTC base 3Bxh
BL = installed adapter memory
     03h = 256 KiB
CH = feature connector bits
CL = switch settings

Desc:
This is an old EGA/VGA detection call. Programs use it to distinguish
CGA-only BIOSes from EGA/VGA BIOSes and to determine adapter RAM size.
The MCGA profile deliberately does not dispatch BL=10h.  Software such as
Thexder uses an unchanged EGA-information probe as part of MCGA detection.

BDA 40:88 stores the EGA/VGA switch byte: the high nibble holds the feature
connector bits (returned in CH), the low nibble the switch settings
(returned in CL, 00h..0Bh).  CL is the low nibble only - SeaBIOS
vgabios.c handle_101210: cx = video_switches & 0x0f.  Detection code
indexes a display-type table with CL (CL >> 1), so the unmasked byte F9h
reads far outside that table.
If the BDA field was not initialized yet, use the standard color enhanced
fallback value.
*/
static bool bios_10h_1210h(CPU* cpu)
{
    uint16_t crtc = readw86(0x463);
    uint8_t switches = read86(0x488);

    if (crtc == 0)
        crtc = 0x3D4;

    if (switches == 0)
        switches = BIOS10_EGA_SWITCHES_COLOR_ENH;

    CPU_BH = (crtc == 0x3B4) ?
        BIOS10_EGA_INFO_MONO_IO :
        BIOS10_EGA_INFO_COLOR_IO;

    CPU_BL = video_profile_is_mcga() ? BIOS10_EGA_INFO_MEM_64K :
             (video_profile_has_256k_vram() ? BIOS10_EGA_INFO_MEM_256K : BIOS10_EGA_INFO_MEM_128K);
    CPU_CH = switches >> 4;
    CPU_CL = switches & 0x0F;

    cf = 0;
    return true;
}

/*
VIDEO - ALTERNATE FUNCTION SELECT - ALTERNATE PRINT SCREEN
AH = 12h
BL = 20h

Return:
Nothing

Desc:
Installs a video-BIOS Print Screen handler able to handle EGA/VGA text
heights other than 25 rows.

The native BIOS currently has no full INT 05h Print Screen renderer, so this
is accepted as a compatibility no-op.  Keep the TODO because a later INT 05h
implementation should consume this state.
*/
static bool bios_10h_1220h(CPU* cpu)
{
    ///TODO: integrate with native INT 05h Print Screen implementation
    CPU_AL = 0x12;
    return true;
}

/*
VIDEO - ALTERNATE FUNCTION SELECT - SELECT TEXT SCAN LINES
AH = 12h
BL = 30h
AL = vertical resolution
     00h 200 scan lines
     01h 350 scan lines
     02h 400 scan lines

Return:
AL = 12h if function supported

Desc:
Stores the requested text-mode scan-line policy.  VGA applies it on the next
mode set, not immediately.
*/
static bool bios_10h_1230h(CPU* cpu)
{
    uint8_t data = read86(BIOS10_BDA_MODESET_CTL) & ~BIOS10_MC_SCANLINE_MASK;
    data |= BIOS10_MC_SCANLINE_SELECTED;
    switch (CPU_AL) {
    case 0x00:
        data |= BIOS10_MC_SCANLINE_200;
        break;
    case 0x01:
        data |= BIOS10_MC_SCANLINE_350;
        break;
    case 0x02:
        data |= BIOS10_MC_SCANLINE_400;
        break;
    default:
        cf = 1;
        return true;
    }
    write86(BIOS10_BDA_MODESET_CTL, data);
    CPU_AL = 0x12;
    cf = 0;
    return true;
}

/*
VIDEO - ALTERNATE FUNCTION SELECT - DEFAULT PALETTE LOADING
AH = 12h
BL = 31h
AL = 00h enable default palette loading
AL = 01h disable default palette loading

SeaBIOS stores this in BDA 40:65 bit 3.
*/
static bool bios_10h_1231h(CPU* cpu)
{
    uint8_t ctl = read86(BIOS10_BDA_VIDEO_CTL);
    ctl &= ~BIOS10_CTL_NO_DEFAULT_PALETTE;
    if (CPU_AL & 1u)
        ctl |= BIOS10_CTL_NO_DEFAULT_PALETTE;
    write86(BIOS10_BDA_VIDEO_CTL, ctl);
    CPU_AL = 0x12;
    cf = 0;
    return true;
}

/*
VIDEO - ALTERNATE FUNCTION SELECT - VIDEO ADDRESSING
AH = 12h
BL = 32h
AL bit 0: 0 = enable CPU access to video memory, 1 = disable
*/
static bool bios_10h_1232h(CPU* cpu)
{
    uint8_t misc = cpu_portin8(VGA_MISC_OUTPUT_READ_PORT);
    if (CPU_AL & 0x01)
        misc &= ~0x02;
    else
        misc |= 0x02;
    cpu_portout8(VGA_MISC_OUTPUT_WRITE_PORT, misc);
    CPU_AL = 0x12;
    cf = 0;
    return true;
}

/*
VIDEO - ALTERNATE FUNCTION SELECT - GRAYSCALE SUMMING
AH = 12h
BL = 33h
AL = 00h enable grayscale summing
AL = 01h disable grayscale summing

SeaBIOS stores this in BDA 40:89 (modeset_ctl) bit 1 - vgabios.c:930.
*/
static bool bios_10h_1233h(CPU* cpu)
{
    uint8_t mctl = read86(BIOS10_BDA_MODESET_CTL);
    if (CPU_AL & 0x01)
        mctl &= ~BIOS10_MC_GRAYSCALE_SUMMING;
    else
        mctl |= BIOS10_MC_GRAYSCALE_SUMMING;
    write86(BIOS10_BDA_MODESET_CTL, mctl);
    CPU_AL = 0x12;
    cf = 0;
    return true;
}

/*
VIDEO - ALTERNATE FUNCTION SELECT - CURSOR EMULATION
AH = 12h
BL = 34h
AL = new state
     00h enable alphanumeric cursor emulation
     01h disable alphanumeric cursor emulation

Return:
AL = 12h if function supported

Desc:
Controls whether AH=01h remaps old 8-scan-line cursor shapes to the current
VGA character-cell height.
*/
static bool bios_10h_1234h(CPU* cpu)
{
    if (CPU_AL > 0x01) {
        cf = 1;
        return true;
    }
    uint8_t video_ctl = read86(BIOS10_BDA_VIDEO_CTL);
    write86(BIOS10_BDA_VIDEO_CTL, (video_ctl & ~0x01) | (CPU_AL & 0x01));
    CPU_AL = 0x12;
    cf = 0;
    return true;
}
 
/*
VIDEO - SET BLOCK OF DAC REGISTERS
AX = 1012h
BX = starting DAC register index
CX = number of DAC registers to set
ES:DX -> RGB table

Table format:
  byte 0 = red
  byte 1 = green
  byte 2 = blue
  repeated CX times

Return:
Nothing

Desc:
Programs a consecutive block of standard VGA DAC entries.  Each component is
6 bits; values are masked to 00h..3Fh.  The VGA DAC auto-increments after
each complete RGB triplet.
*/
static bool bios_10h_1012h(CPU* cpu)
{
    uint32_t table = ((uint32_t)CPU_ES << 4) + CPU_DX;
    uint16_t count = CPU_CX;
    cpu_portout8(VGA_DAC_WRITE_INDEX_PORT, CPU_BL);
    while (count--) {
        cpu_portout8(VGA_DAC_DATA_PORT, read86(table++) & 0x3F);
        cpu_portout8(VGA_DAC_DATA_PORT, read86(table++) & 0x3F);
        cpu_portout8(VGA_DAC_DATA_PORT, read86(table++) & 0x3F);
    }
    cf = 0;
    return true;
}


/*
VIDEO - SELECT VIDEO DAC COLOR PAGE
AX = 1013h
BL = function
     00h set paging mode
     01h select page
BH = value

Paging mode:
  BH=00h -> 4 pages of 64 colors
  BH=01h -> 16 pages of 16 colors

Desc:
Uses VGA Attribute Controller state directly:
  AC register 10h bit 7 = page mode selector
  AC register 14h       = Color Select register
*/
static bool bios_10h_1013h(CPU* cpu)
{
    uint8_t mode_ctl = bios_10h_attr_read(cpu, VGA_ATTR_MODE_CONTROL_REG);
    uint8_t color_select = bios_10h_attr_read(cpu, VGA_ATTR_COLOR_SELECT_REG);

    switch (CPU_BL) {
    case 0x00:
        if (CPU_BH & 0x01)
            mode_ctl |= VGA_ATTR_MODE_P54S;
        else
            mode_ctl &= ~VGA_ATTR_MODE_P54S;
        bios_10h_attr_write(cpu, VGA_ATTR_MODE_CONTROL_REG, mode_ctl);
        cf = 0;
        return true;
    case 0x01:
        if (mode_ctl & VGA_ATTR_MODE_P54S) {
            color_select = (color_select & ~0x0F) | (CPU_BH & 0x0F);
        } else {
            color_select = (color_select & ~0x0C) | ((CPU_BH & 0x03) << 2);
        }
        bios_10h_attr_write(cpu, VGA_ATTR_COLOR_SELECT_REG, color_select);
        cf = 0;
        return true;
    default:
        cf = 1;
        return true;
    }
}
 
/*
VIDEO - READ INDIVIDUAL DAC REGISTER
AX = 1015h
BX = DAC index

Return:
DH = red
CH = green
CL = blue
*/
static bool bios_10h_1015h(CPU* cpu)
{
    cpu_portout8(VGA_DAC_READ_INDEX_PORT, CPU_BL);
    CPU_DH = cpu_portin8(VGA_DAC_DATA_PORT) & 0x3F;
    CPU_CH = cpu_portin8(VGA_DAC_DATA_PORT) & 0x3F;
    CPU_CL = cpu_portin8(VGA_DAC_DATA_PORT) & 0x3F;
    cf = 0;
    return true;
}

/*
VIDEO - READ BLOCK OF DAC REGISTERS
AX = 1017h
BX = starting DAC index
CX = count
ES:DX -> RGB table
*/
static bool bios_10h_1017h(CPU* cpu)
{
    uint32_t table = ((uint32_t)CPU_ES << 4) + CPU_DX;
    uint16_t count = CPU_CX;
    cpu_portout8(VGA_DAC_READ_INDEX_PORT, CPU_BL);
    while (count--) {
        write86(table++, cpu_portin8(VGA_DAC_DATA_PORT) & 0x3F);
        write86(table++, cpu_portin8(VGA_DAC_DATA_PORT) & 0x3F);
        write86(table++, cpu_portin8(VGA_DAC_DATA_PORT) & 0x3F);
    }
    cf = 0;
    return true;
}

/*
VIDEO - SET PEL MASK
AX = 1018h
BL = mask
*/
static bool bios_10h_1018h(CPU* cpu)
{
    cpu_portout8(VGA_PEL_MASK_PORT, CPU_BL);
    cf = 0;
    return true;
}
 
/*
VIDEO - READ PEL MASK
AX = 1019h

Return:
BL = current mask
*/
static bool bios_10h_1019h(CPU* cpu)
{
    CPU_BL = cpu_portin8(VGA_PEL_MASK_PORT);
    cf = 0;
    return true;
}

/*
VIDEO - GET VIDEO DAC COLOR PAGE STATE
AX = 101Ah

Return:
BL = paging mode
     00h = 4 pages of 64 colors
     01h = 16 pages of 16 colors
BH = current active page

Desc:
Reads the state from VGA Attribute Controller registers instead of duplicating
it in BIOS-private variables.
*/
static bool bios_10h_101Ah(CPU* cpu)
{
    uint8_t mode_ctl = bios_10h_attr_read(cpu, VGA_ATTR_MODE_CONTROL_REG);
    uint8_t color_select = bios_10h_attr_read(cpu, VGA_ATTR_COLOR_SELECT_REG);
    if (mode_ctl & VGA_ATTR_MODE_P54S) {
        CPU_BL = 0x01;
        CPU_BH = color_select & 0x0F;
    } else {
        CPU_BL = 0x00;
        CPU_BH = (color_select >> 2) & 0x03;
    }
    cf = 0;
    return true;
}

/*
VIDEO - PERFORM GRAY-SCALE SUMMING
AX = 101Bh
BX = starting DAC register
CX = number of DAC registers

Desc:
Converts selected DAC entries to grayscale in-place.

IBM/VGA grayscale summing uses weighted RGB:
  gray = (77*R + 151*G + 28*B + 128) >> 8

R/G/B are VGA DAC 6-bit components, so gray is also clamped to 00h..3Fh.
*/
static bool bios_10h_101Bh(CPU* cpu)
{
    uint16_t first = CPU_BX;
    uint16_t count = CPU_CX;

    if (first >= 256) {
        cf = 1;
        return true;
    }
    if (count > 256 - first)
        count = 256 - first;
    for (uint16_t i = 0; i < count; i++) {
        uint8_t r, g, b, gray;
        cpu_portout8(VGA_DAC_READ_INDEX_PORT, (uint8_t)(first + i));
        r = cpu_portin8(VGA_DAC_DATA_PORT) & 0x3F;
        g = cpu_portin8(VGA_DAC_DATA_PORT) & 0x3F;
        b = cpu_portin8(VGA_DAC_DATA_PORT) & 0x3F;
        gray = (uint8_t)(((uint16_t)77 * r + (uint16_t)151 * g + (uint16_t)28 * b + 128) >> 8);
        if (gray > 0x3F) {
            gray = 0x3F;
        }
        cpu_portout8(VGA_DAC_WRITE_INDEX_PORT, (uint8_t)(first + i));
        cpu_portout8(VGA_DAC_DATA_PORT, gray);
        cpu_portout8(VGA_DAC_DATA_PORT, gray);
        cpu_portout8(VGA_DAC_DATA_PORT, gray);
    }
    cf = 0;
    return true;
}

/*
 * Return physical address of one byte in VGA character-generator RAM.
 *
 * This follows the layout expected by vga_text_refresh()/vga_get_font_ptr():
 * character glyphs are stored in plane 2, with four bytes per VGA memory
 * address because the emulator keeps planes interleaved.
 */
/*
 * Гостевой адрес байта шрифта в plane 2 - ЛИНЕЙНЫЙ (A0000 + block*2000h +
 * ch*20h + row): в планарном режиме каждая плоскость адресуется гостем
 * плоско, плоскость выбирает map mask секвенсора. Interleave x4 (+2) - это
 * host-раскладка vga_ram, её формирует обработчик записи (стандартная
 * ветка vga_mem_write кладёт ((uint32_t*)vga_ram)[addr] с plane-маской).
 * Запись обязана идти при запрограммированном plane-2 доступе - см.
 * bios_10h_font_access_begin()/_end() ниже.
 */
static uint32_t bios_10h_font_plane_addr(uint8_t block,
                                         uint8_t ch,
                                         uint8_t row)
{
    uint32_t off =
        (uint32_t)(block & 0x07) * BIOS10_FONT_BLOCK_BYTES +
        (uint32_t)ch * BIOS10_FONT_MAX_HEIGHT +
        (uint32_t)row;
    return VGA_MEM_BASE_GFX + off;
}

/*
 * Программирование доступа к знакогенератору - зеркально SeaBIOS stdvga
 * get_font_access()/release_font_access(): plane 2, линейная планарная
 * адресация, окно A0000 64K; восстановление - штатные значения текстового
 * режима (odd/even, окно B8000). Без этого записи в A0000 при текстовом
 * GC6 (карта B8000) отбрасываются обработчиком, и шрифт не грузится -
 * именно так терялся знакогенератор после планарных игр (Wolf3D, Mode Y):
 * их записи легально стирают plane 2, а mode-set обязан перезалить шрифт.
 */
static void bios_10h_font_access_begin(CPU* cpu)
{
    cpu_portout8(0x3C4, 0x00); cpu_portout8(0x3C5, 0x01); /* sync reset */
    cpu_portout8(0x3C4, 0x02); cpu_portout8(0x3C5, 0x04); /* map mask: plane 2 */
    cpu_portout8(0x3C4, 0x04); cpu_portout8(0x3C5, 0x07); /* ext, flat, no chain4 */
    cpu_portout8(0x3C4, 0x00); cpu_portout8(0x3C5, 0x03); /* reset off */
    cpu_portout8(0x3CE, 0x04); cpu_portout8(0x3CF, 0x02); /* read map: plane 2 */
    cpu_portout8(0x3CE, 0x05); cpu_portout8(0x3CF, 0x00); /* write mode 0, flat */
    cpu_portout8(0x3CE, 0x06); cpu_portout8(0x3CF, 0x04); /* map A0000/64K, gfx */
}

static void bios_10h_font_access_end(CPU* cpu)
{
    cpu_portout8(0x3C4, 0x00); cpu_portout8(0x3C5, 0x01);
    cpu_portout8(0x3C4, 0x02); cpu_portout8(0x3C5, 0x03); /* planes 0+1 */
    cpu_portout8(0x3C4, 0x04); cpu_portout8(0x3C5, 0x03); /* ext, odd/even */
    cpu_portout8(0x3C4, 0x00); cpu_portout8(0x3C5, 0x03);
    cpu_portout8(0x3CE, 0x04); cpu_portout8(0x3CF, 0x00);
    cpu_portout8(0x3CE, 0x05); cpu_portout8(0x3CF, 0x10); /* odd/even write */
    /* text, map B8000/32K; mode 07h: B0000/32K */
    const PC *pc = cpu->cb.io;
    cpu_portout8(0x3CE, 0x06);
    cpu_portout8(0x3CF, (pc->vga->msr & MSR_COLOR_EMULATION) ? 0x0E : 0x0A);
}

/*
 * Update active text character height.
 *
 * INT 10h AX=11xx font-loading services also define the character-cell
 * height used by text rendering.  For standard VGA text modes this is done
 * through CRTC register 09h, low 5 bits = max scan line.
 *
 * BDA fields:
 *   40:84 = rows minus one
 *   40:85 = character height
 */
static void bios_10h_set_text_char_height(CPU* cpu, uint8_t height)
{
    if (height == 0 || height > BIOS10_FONT_MAX_HEIGHT)
        return;

    uint16_t crtc = readw86(0x463);
    if (crtc == 0)
        crtc = 0x3D4;

    cpu_portout8(crtc, 0x09);
    uint8_t reg09 = cpu_portin8(crtc + 1);
    reg09 = (reg09 & 0xE0) | ((height - 1) & 0x1F);
    cpu_portout8(crtc, 0x09);
    cpu_portout8(crtc + 1, reg09);
    bios_10h_program_mono_underline(cpu, height);
    writew86(0x485, height);
    /*
     * Current native BIOS standard text modes are 400 scan-line VGA modes.
     * With 8x8 font they become 50 rows; with 8x14/8x16 they remain 25 rows.
     */
    if (height <= 8)
        write86(0x484, 49);
    else
        write86(0x484, 24);
}

/*
 * Load a font table into VGA character-generator RAM.
 *
 * src points to a compact table:
 *   char0 row0..rowN, char1 row0..rowN, ...
 *
 * destination is the selected VGA font block in plane 2.
 * Rows above bytes_per_char are cleared up to 32 bytes so switching from a
 * taller font to a shorter one cannot leave stale glyph scanlines visible.
 */
static void bios_10h_load_font_block(CPU* cpu,
                                     uint8_t block,
                                     uint32_t src,
                                     uint16_t first_char,
                                     uint16_t count,
                                     uint8_t bytes_per_char)
{
    if (bytes_per_char == 0 || bytes_per_char > BIOS10_FONT_MAX_HEIGHT)
        return;

    if (first_char >= BIOS10_FONT_CHARS_PER_BLOCK)
        return;

    if (count > BIOS10_FONT_CHARS_PER_BLOCK - first_char)
        count = BIOS10_FONT_CHARS_PER_BLOCK - first_char;

    block &= 0x07;

    bios_10h_font_access_begin(cpu);

#ifdef MURM_EXT_HOST
    /* ROM/RAM source cannot alias the destination VGA planes. For a user
     * font in VRAM or outside this conservative range, keep byte ordering. */
    uint32_t source_bytes = (uint32_t)count * bytes_per_char;
    if ((src < 0xa0000u && source_bytes <= 0xa0000u - src) ||
        (src >= 0xc0000u && src < 0x100000u && source_bytes <= 0x100000u - src)) {
        PC *pc = cpu->cb.io;
        uint8_t glyphs[3 * BIOS10_FONT_MAX_HEIGHT];
        for (uint16_t i = 0; i < count;) {
            unsigned n = count - i > 3 ? 3 : count - i;
            for (unsigned j = 0; j < n; ++j) {
                unsigned row = 0;
                for (; row < bytes_per_char; ++row)
                    glyphs[j * BIOS10_FONT_MAX_HEIGHT + row] =
                        read86(src + (uint32_t)(i + j) * bytes_per_char + row);
                for (; row < BIOS10_FONT_MAX_HEIGHT; ++row)
                    glyphs[j * BIOS10_FONT_MAX_HEIGHT + row] = 0;
            }
            uint32_t dst = bios_10h_font_plane_addr(block, (uint8_t)(first_char + i), 0);
            ext_host_vga_write_bytes(pc->vga, dst - 0xa0000u,
                                     glyphs, n * BIOS10_FONT_MAX_HEIGHT);
            i += n;
        }
        bios_10h_font_access_end(cpu);
        return;
    }
#endif

    for (uint16_t i = 0; i < count; i++) {
        uint8_t ch = (uint8_t)(first_char + i);

        for (uint8_t row = 0; row < bytes_per_char; row++) {
            write86(bios_10h_font_plane_addr(block, ch, row),
                    read86(src + (uint32_t)i * bytes_per_char + row));
        }

        for (uint8_t row = bytes_per_char; row < BIOS10_FONT_MAX_HEIGHT; row++) {
            write86(bios_10h_font_plane_addr(block, ch, row), 0x00);
        }
    }

    bios_10h_font_access_end(cpu);
}

/*
VIDEO - LOAD USER-SPECIFIED TEXT-MODE FONT
AX = 1100h
ES:BP -> user font table
CX = number of characters
DX = first character code
BL = font block
BH = bytes per character

Return:
Nothing
*/
static bool bios_10h_1100h(CPU* cpu)
{
    uint32_t src = ((uint32_t)CPU_ES << 4) + CPU_BP;

    bios_10h_load_font_block(cpu, CPU_BL, src, CPU_DX, CPU_CX, CPU_BH);
    bios_10h_set_text_char_height(cpu, CPU_BH);
    cf = 0;
    return true;
}

/*
VIDEO - LOAD 8x14 ROM TEXT-MODE FONT
AX = 1101h
BL = font block

Return:
Nothing
*/
static bool bios_10h_1101h(CPU* cpu)
{
    uint32_t src = ((uint32_t)BIOS_FONT_SEG << 4) + BIOS_FONT8X14_OFF;
    bios_10h_load_font_block(cpu, CPU_BL, src, 0, 256, 14);
    bios_10h_set_text_char_height(cpu, 14);
    cf = 0;
    return true;
}

/*
VIDEO - LOAD 8x8 ROM TEXT-MODE FONT
AX = 1102h
BL = font block

Return:
Nothing
*/
static bool bios_10h_1102h(CPU* cpu)
{
    uint32_t src = ((uint32_t)BIOS_FONT_SEG << 4) + BIOS_FONT8X8_OFF;
    bios_10h_load_font_block(cpu, CPU_BL, src, 0, 256, 8);
    bios_10h_set_text_char_height(cpu, 8);
    cf = 0;
    return true;
}

/*
VIDEO - LOAD 8x16 ROM TEXT-MODE FONT
AX = 1104h
BL = font block

Return:
Nothing
*/
static bool bios_10h_1104h(CPU* cpu)
{
    uint32_t src = ((uint32_t)BIOS_FONT_SEG << 4) + BIOS_FONT8X16_OFF;
    bios_10h_load_font_block(cpu, CPU_BL, src, 0, 256, 16);
    bios_10h_set_text_char_height(cpu, 16);
    cf = 0;
    return true;
}

/*
VIDEO - LOAD USER-SPECIFIED GRAPHICS FONT
AX = 1110h
ES:BP -> user font table
CX = number of characters
DX = first character code
BL = font block
BH = bytes per character

Desc:
VGA stores text/graphics character generator data in the same plane-2 font
RAM.  The 1110h service is therefore implemented through the same loader as
1100h, but kept as a separate BIOS entry point because DOS software may call
the graphics-font variant explicitly.
*/
static bool bios_10h_1110h(CPU* cpu)
{
    uint32_t src = ((uint32_t)CPU_ES << 4) + CPU_BP;
    bios_10h_load_font_block(cpu, CPU_BL, src, CPU_DX, CPU_CX, CPU_BH);
    bios_10h_set_text_char_height(cpu, CPU_BH);
    cf = 0;
    return true;
}

/*
VIDEO - LOAD ROM 8x14 GRAPHICS FONT
AX = 1111h
BL = font block

Desc:
Loads the BIOS ROM 8x14 font into VGA character-generator RAM.
*/
static bool bios_10h_1111h(CPU* cpu)
{
    uint32_t src = ((uint32_t)BIOS_FONT_SEG << 4) + BIOS_FONT8X14_OFF;
    bios_10h_load_font_block(cpu, CPU_BL, src, 0, 256, 14);
    bios_10h_set_text_char_height(cpu, 14);
    cf = 0;
    return true;
}

/*
VIDEO - LOAD ROM 8x8 GRAPHICS FONT
AX = 1112h
BL = font block

Desc:
Loads the BIOS ROM 8x8 font into VGA character-generator RAM.
*/
static bool bios_10h_1112h(CPU* cpu)
{
    uint32_t src = ((uint32_t)BIOS_FONT_SEG << 4) + BIOS_FONT8X8_OFF;
    bios_10h_load_font_block(cpu, CPU_BL, src, 0, 256, 8);
    bios_10h_set_text_char_height(cpu, 8);
    cf = 0;
    return true;
}

/*
VIDEO - LOAD ROM 8x16 GRAPHICS FONT
AX = 1114h
BL = font block

Desc:
Loads the BIOS ROM 8x16 font into VGA character-generator RAM.
*/
static bool bios_10h_1114h(CPU* cpu)
{
    uint32_t src = ((uint32_t)BIOS_FONT_SEG << 4) + BIOS_FONT8X16_OFF;
    bios_10h_load_font_block(cpu, CPU_BL, src, 0, 256, 16);
    bios_10h_set_text_char_height(cpu, 16);
    cf = 0;
    return true;
}

/*
VIDEO - SET USER 8x8 GRAPHICS CHARACTERS (INT 1Fh)
AX = 1120h
ES:BP -> user table for characters 80h..FFh

Desc:
Stores ES:BP in interrupt vector 1Fh.  Graphics-mode text with 8-line cells
takes the upper 128 characters from this table.
*/
static bool bios_10h_1120h(CPU* cpu)
{
    writew86(0x0001F * 4 + 0, CPU_BP);
    writew86(0x0001F * 4 + 2, CPU_ES);
    cf = 0;
    return true;
}

/*
 * AX=1121h..1124h: select the character table for text output in graphics
 * modes (SeaBIOS load_gfx_font).
 *
 * These calls set INT 43h, the BDA row count and the BDA character height.
 * They do not load font RAM and do not touch the CRTC: plane 2 holds pixel
 * data in a graphics mode, and CRTC register 09h is the scanline doubling
 * of the mode, not a text cell height.
 *
 * BL = row specifier: 00h rows in DL, 01h 14 rows, 02h 25 rows, 03h 43 rows.
 */
static void bios10_load_gfx_font(uint16_t seg, uint16_t off, uint8_t height,
                                 uint8_t row_spec, uint8_t user_rows)
{
    uint8_t rows;

    switch (row_spec) {
    case 0x00: rows = user_rows; break;
    case 0x01: rows = 14; break;
    case 0x03: rows = 43; break;
    default:   rows = 25; break;
    }

    writew86(0x43 * 4 + 0, off);
    writew86(0x43 * 4 + 2, seg);
    if (rows)
        write86(0x484, rows - 1);
    writew86(0x485, height);
}

/*
VIDEO - SET USER GRAPHICS CHARACTERS
AX = 1121h
ES:BP -> user font table
CX = bytes per character
BL = row specifier
DL = number of rows if BL = 00h
*/
static bool bios_10h_1121h(CPU* cpu)
{
    bios10_load_gfx_font(CPU_ES, CPU_BP, CPU_CL, CPU_BL, CPU_DL);
    cf = 0;
    return true;
}

/*
VIDEO - SET ROM 8x14 GRAPHICS CHARACTERS
AX = 1122h
BL = row specifier
DL = number of rows if BL = 00h
*/
static bool bios_10h_1122h(CPU* cpu)
{
    bios10_load_gfx_font(BIOS_FONT_SEG, BIOS_FONT8X14_OFF, 14, CPU_BL, CPU_DL);
    cf = 0;
    return true;
}

/*
VIDEO - SET ROM 8x8 DOUBLE-DOT GRAPHICS CHARACTERS
AX = 1123h
BL = row specifier
DL = number of rows if BL = 00h

"Double-dot" is adapter terminology for 8x8 graphics character cells.
*/
static bool bios_10h_1123h(CPU* cpu)
{
    bios10_load_gfx_font(BIOS_FONT_SEG, BIOS_FONT8X8_OFF, 8, CPU_BL, CPU_DL);
    cf = 0;
    return true;
}

/*
VIDEO - SET ROM 8x16 GRAPHICS CHARACTERS
AX = 1124h
BL = row specifier
DL = number of rows if BL = 00h
*/
static bool bios_10h_1124h(CPU* cpu)
{
    bios10_load_gfx_font(BIOS_FONT_SEG, BIOS_FONT8X16_OFF, 16, CPU_BL, CPU_DL);
    cf = 0;
    return true;
}

/*
VIDEO - ALTERNATE FUNCTION SELECT - DISPLAY SWITCH INTERFACE
AH = 12h
BL = 35h

No real display switch hardware exists here.  SeaBIOS accepts this as a stub.
*/
static bool bios_10h_1235h(CPU* cpu)
{
    CPU_AL = 0x12;
    cf = 0;
    return true;
}

/*
VIDEO - ALTERNATE FUNCTION SELECT - VIDEO REFRESH CONTROL
AH = 12h
BL = 36h

No real refresh-disable path exists here.  SeaBIOS accepts this as a stub.
*/
static bool bios_10h_1236h(CPU* cpu)
{
    CPU_AL = 0x12;
    cf = 0;
    return true;
}

/*
VIDEO - GET FONT INFORMATION (EGA, MCGA, VGA)
AX = 1130h
BH = pointer specifier
00h INT 1Fh pointer
01h INT 43h pointer
02h ROM 8x14 character font pointer
03h ROM 8x8 double dot font pointer
04h ROM 8x8 double dot font (high 128 characters)
05h ROM alpha alternate (9 by 14) pointer (EGA,VGA)
06h ROM 8x16 font (MCGA, VGA)
07h ROM alternate 9x16 font (VGA only) (see #00021)

Return:
ES:BP = specified pointer
CX    = bytes/character of on-screen font (not the requested font!)
DL    = highest character row on screen
*/
static bool bios_10h_1130h(CPU* cpu) {
    uint8_t spec = CPU_BH;
    uint16_t off;

    /*
     * CX = bytes/character of current on-screen font,
     * not necessarily of requested BH font.
     *
     * In your BDA init 40:85 = 16, so normal mode 03h reports 16.
     */
    CPU_CX = readw86(0x485);
    if (CPU_CX == 0)
        CPU_CX = 16;

    /*
     * DL = highest character row on screen.
     * In normal 80x25 text mode this is 24.
     */
    CPU_DL = read86(0x484);
    if (CPU_DL == 0)
        CPU_DL = 24;

    switch (spec) {
        case 0x00: /* INT 1Fh pointer */
        case 0x01: /* INT 43h pointer */
        {
            /* The vectors themselves: programs draw from the table the
             * BIOS is currently using, user tables included. */
            const unsigned vec = spec ? 0x43u : 0x1Fu;

            CPU_BP = readw86(vec * 4u);
            SET_ES(readw86(vec * 4u + 2u));
            cf = 0;
            return true;
        }

        case 0x02: /* ROM 8x14 */
        case 0x05: /* alternate 9x14: return same 8x14 raster */
            off = BIOS_FONT8X14_OFF;
            break;

        case 0x03: /* ROM 8x8 */
            off = BIOS_FONT8X8_OFF;
            break;

        case 0x04: /* ROM 8x8 high 128 characters */
            off = BIOS_FONT8X8_OFF + 128u * 8u;
            break;

        case 0x06: /* ROM 8x16 */
        case 0x07: /* alternate 9x16: return same 8x16 raster */
        default:
            off = BIOS_FONT8X16_OFF;
            break;
    }

    SET_ES(BIOS_FONT_SEG);
    CPU_BP = off;
    cf = 0;
    return true;
}

bool bios_10h(CPU* cpu) {
    uint16_t flags_on_stack = readw86((CPU_SS << 4) + CPU_SP + 4);
    /* The functions of the EGA BIOS and later. AH=13h is in the AT BIOS, the
     * first three of AH=10h are in the one of the Tandy 1000. */
    if (video_profile_has_6845() && CPU_AH >= 0x10 && CPU_AH != 0x13 &&
        !(video_profile_is_tga() && CPU_AH == 0x10 && CPU_AL <= 2))
        goto err;
    switch(CPU_AH) {
        case 0x00:
            bios_10h_00h(cpu); // SET VIDEO MODE
            break;
        case 0x01:
            bios_10h_01h(cpu); // SET CURSOR SHAPE
            break;
        case 0x02:
            bios_10h_02h(cpu); // SET CURSOR POSITION
            break;
        case 0x03:
            bios_10h_03h(cpu); // GET CURSOR POSITION AND SIZE
            break;
        case 0x04:
            bios_10h_04h(cpu); // READ LIGHT PEN POSITION
            break;
        case 0x05:
            bios_10h_05h(cpu); // SELECT ACTIVE DISPLAY PAGE
            break;
        case 0x06:
            bios_10h_scroll_window(cpu, false); // SCROLL WINDOW UP
            break;
        case 0x07:
            bios_10h_scroll_window(cpu, true); // SCROLL WINDOW DOWN
            break;
        case 0x08:
            bios_10h_08h(cpu); // READ CHARACTER AND ATTRIBUTE
            break;
        case 0x09:
            bios_10h_09h(cpu); // WRITE CHARACTER AND ATTRIBUTE
            break;
        case 0x0A:
            bios_10h_0Ah(cpu); // WRITE CHARACTER ONLY
            break;
        case 0x0B:
            bios_10h_0Bh(cpu); // SET BORDER/BACKGROUND OR CGA PALETTE
            break;
        case 0x0C:
            bios_10h_0Ch(cpu); // WRITE GRAPHICS PIXEL
            break;
        case 0x0D:
            bios_10h_0Dh(cpu); // READ GRAPHICS PIXEL
            break;
        case 0x0E:
            bios_10h_0Eh(cpu); // TELETYPE OUTPUT
            break;
        case 0x0F:
            bios_10h_0Fh(cpu); // GET CURRENT VIDEO MODE
            break;
        case 0x10:
            switch(CPU_AL) {
            case 0: bios_10h_1000h(cpu); // SET SINGLE PALETTE REGISTER
                break;
            case 1: bios_10h_1001h(cpu); // SET BORDER / OVERSCAN COLOR
                break;
            case 2: bios_10h_1002h(cpu); // SET ALL PALETTE REGISTERS
                break;
            case 3: bios_10h_1003h(cpu); // TOGGLE BLINK / BACKGROUND INTENSITY
                break;
            case 7: bios_10h_1007h(cpu); // READ SINGLE PALETTE REGISTER
                break;
            case 8: bios_10h_1008h(cpu); // READ BORDER / OVERSCAN COLOR
                break;
            case 9: bios_10h_1009h(cpu); // READ ALL PALETTE REGISTERS
                break;
            case 0x10: if (video_profile_is_ega()) goto err; bios_10h_1010h(cpu); // SET INDIVIDUAL DAC REGISTER
                break;
            case 0x12: if (video_profile_is_ega()) goto err; bios_10h_1012h(cpu); // SET BLOCK OF DAC REGISTERS
                break;
            case 0x13: if (video_profile_is_mcga() || video_profile_is_ega()) goto err; bios_10h_1013h(cpu); // SELECT VIDEO DAC COLOR PAGE (VGA)
                break;
            case 0x15: if (video_profile_is_ega()) goto err; bios_10h_1015h(cpu); // READ INDIVIDUAL DAC REGISTER
                break;
            case 0x17: if (video_profile_is_ega()) goto err; bios_10h_1017h(cpu); // READ BLOCK OF DAC REGISTERS
                break;
            case 0x18: if (video_profile_is_ega()) goto err; bios_10h_1018h(cpu); // SET PEL MASK
                break;
            case 0x19: if (video_profile_is_ega()) goto err; bios_10h_1019h(cpu); // READ PEL MASK
                break;
            case 0x1A: if (video_profile_is_mcga() || video_profile_is_ega()) goto err; bios_10h_101Ah(cpu); // GET VIDEO DAC COLOR PAGE STATE (VGA)
                break;
            case 0x1B: if (video_profile_is_ega()) goto err; bios_10h_101Bh(cpu); // PERFORM GRAY-SCALE SUMMING
                break;
            default:
                goto err;
            }
            break;
        case 0x11:
            switch(CPU_AL) {
            case 0: bios_10h_1100h(cpu); // LOAD USER TEXT-MODE FONT
                break;
            case 1: bios_10h_1101h(cpu); // LOAD 8x14 ROM FONT
                break;
            case 2: bios_10h_1102h(cpu); // LOAD 8x8 ROM FONT
                break;
            case 4: bios_10h_1104h(cpu); // LOAD 8x16 ROM FONT
                break;
            case 0x10: bios_10h_1110h(cpu); // LOAD USER GRAPHICS FONT
                break;
            case 0x11: bios_10h_1111h(cpu); // LOAD ROM 8x14 GRAPHICS FONT
                break;
            case 0x12: bios_10h_1112h(cpu); // LOAD ROM 8x8 GRAPHICS FONT
                break;
            case 0x14: bios_10h_1114h(cpu); // LOAD ROM 8x16 GRAPHICS FONT
                break;
            case 0x20: bios_10h_1120h(cpu); // SET ALTERNATE PRINT-SCREEN CHARS
                break;
            case 0x21: bios_10h_1121h(cpu); // SET USER GRAPHICS CHARS
                break;
            case 0x22: bios_10h_1122h(cpu); // SET GRAPHICS 8x14
                break;
            case 0x23: bios_10h_1123h(cpu); // SET GRAPHICS 8x8 DOUBLE-DOT
                break;
            case 0x24: bios_10h_1124h(cpu); // SET GRAPHICS 8x16
                break;
            case 0x30: bios_10h_1130h(cpu); // GET FONT INFORMATION (EGA, MCGA, VGA)
                break;
            default:
                goto err;
            }
            break;
        case 0x12:
            switch(CPU_BL) {
            case 0x10: if (video_profile_is_mcga()) goto err; bios_10h_1210h(cpu); // GET EGA/VGA INFORMATION
                break;
            case 0x20: bios_10h_1220h(cpu); // ALTERNATE PRINT SCREEN
                break;
            case 0x30: if (video_profile_is_mcga() || video_profile_is_ega()) goto err; bios_10h_1230h(cpu); // SELECT TEXT SCAN LINES
                break;
            case 0x31: if (video_profile_is_ega()) goto err; bios_10h_1231h(cpu); // DEFAULT PALETTE LOADING
                break;
            case 0x32: if (video_profile_is_ega()) goto err; bios_10h_1232h(cpu); // VIDEO ADDRESSING
                break;
            case 0x33: if (video_profile_is_ega()) goto err; bios_10h_1233h(cpu); // GRAYSCALE SUMMING
                break;
            case 0x35: if (video_profile_is_ega()) goto err; bios_10h_1235h(cpu); // DISPLAY SWITCH INTERFACE
                break;
            case 0x34: if (video_profile_is_mcga() || video_profile_is_ega()) goto err; bios_10h_1234h(cpu); // CURSOR EMULATION
                break;
            case 0x36: if (video_profile_is_mcga() || video_profile_is_ega()) goto err; bios_10h_1236h(cpu); // VIDEO REFRESH CONTROL
                break;
            default:
                goto err;
            }
            break;
        case 0x13:
            bios_10h_13h(cpu); // WRITE STRING
            break;
        case 0x1A:
            if (video_profile_is_ega()) goto err;
            if (CPU_AL == 0x00)
                bios_10h_1A00h(cpu); // GET DISPLAY COMBINATION CODE
            else
                goto err;
            break;
        case 0x1B:
            if (video_profile_is_ega()) goto err;
            if (CPU_AL == 0x00)
                bios_10h_1B00h(cpu); // GET FUNCTIONALITY/STATE INFORMATION
            else
                goto err;
            break;
        case 0x1C:
            if (video_profile_is_mcga() || video_profile_is_ega()) goto err;
            bios_10h_1Ch(cpu); // SAVE/RESTORE VIDEO STATE
            break;
        case 0x4F:
            if (!video_profile_has_vbe()) goto err;
            if (!bios_10h_4Fh(cpu))
                goto err;
            break;
        default:
            // unsupported
            goto err;
    }
    goto ok;
err:
    cf = 1; // unsuported unknown function
    flags_on_stack = (flags_on_stack & ~0x0041) // reset ZF, CF
                   | (cpu_getflags(cpu) & 0x0041); // set them back from CPU
    writew86((CPU_SS << 4) + CPU_SP + 4, flags_on_stack);
ok:
    return true;
}

#include "font8x8.h"
#include "font8x14.h"
#include "font8x16.h"

static inline uint8_t bios_10h_bitrev8(uint8_t b)
{
    b = (uint8_t)(((b & 0xF0u) >> 4) | ((b & 0x0Fu) << 4));
    b = (uint8_t)(((b & 0xCCu) >> 2) | ((b & 0x33u) << 2));
    b = (uint8_t)(((b & 0xAAu) >> 1) | ((b & 0x55u) << 1));
    return b;
}

void bios_10h_install_rom_fonts(CPU* cpu) // calling from load_bios_and_reset
{
    /* POST-значения видео-полей BDA (SeaBIOS vgainit.c): modeset_ctl -
       базовые опции 0x51, dcc_index - VGA color 0x08. Читаются
       библиотеками определения адаптера напрямую из BDA. */
    write86(BIOS10_BDA_MODESET_CTL, 0x51);
    write86(0x48A, video_profile_is_ega() ? BIOS10_DCC_EGA_COLOR :
                   (video_profile_is_mcga() ? BIOS10_DCC_MCGA_COLOR_ANALOG : BIOS10_DCC_VGA_COLOR_ANALOG));

    /*
     * INT 10h/AX=1130h must return a guest-visible ES:BP pointer.
     * Host pointers to font arrays are useless for DOS code,
     * so copy compact ROM font tables into emulated F000:xxxx area.
     */
    /*
     * The built-in font tables are not all stored in the same bit order.
     * font_8x8 is already in the order expected by the current text renderer,
     * while font_8x16 is the bit-reversed form of the legacy vgafont16 table
     * used by the working 25-line path.  Normalize only the 8x16 ROM image
     * here; do not reverse the 8x8 image used by the working 50-line mode.
     */
    for (uint32_t ch = 0; ch < 256; ch++) {
        for (uint32_t y = 0; y < 16; y++)
            pstore8(((uint32_t)BIOS_FONT_SEG << 4) + BIOS_FONT8X16_OFF + ch * 16 + y,
                    bios_10h_bitrev8(font_8x16[ch * 16 + y]));

        for (uint8_t y = 0; y < 14; y++)
            pstore8(((uint32_t)BIOS_FONT_SEG << 4) + BIOS_FONT8X14_OFF + ch * 14 + y,
                    font_8x14[ch * 14 + y]);

        for (uint8_t y = 0; y < 8; y++)
            pstore8(((uint32_t)BIOS_FONT_SEG << 4) + BIOS_FONT8X8_OFF + ch * 8 + y,
                    font_8x8[ch * 8 + y]);
    }

    /*
     * INT 1Fh and INT 43h are data pointers, not handlers: graphics-mode
     * text reads its glyphs through them.  The generic native entry stubs
     * installed for every vector would be read as font bytes.  INT 1Fh ->
     * upper half of the ROM 8x8 font, set once here so that a resident
     * table (GRAFTABL) survives mode sets; INT 43h -> font of the POST
     * text mode, then every mode set re-points it.
     */
    writew86(0x1F * 4 + 0, BIOS_FONT8X8_OFF + 128u * 8u);
    writew86(0x1F * 4 + 2, BIOS_FONT_SEG);
    bios10_set_int43_rom_font(16);

    if (video_profile_has_6845()) {
        write86(BIOS10_BDA_MODESET_CTL, 0);
        write86(0x48A, 0);
    }
    if (video_profile_is_tga()) {
        /* FC000h identifies the Tandy 1000, and the 8x8 font lies there. It
         * takes the place of the 8x14 one, which nothing can ask for, and its
         * first half stands also where the PC BIOS has it. */
        static const char id[] = "!BIOS ROM version 02.00.00\r\nTandy 1000 compatible, MURM-386";
        for (unsigned i = 0; i < 256u * 8u; ++i) {
            pstore8(((uint32_t)BIOS_FONT_SEG << 4) + BIOS_FONT8X14_OFF + i, font_8x8[i]);
            pstore8(((uint32_t)BIOS_FONT_SEG << 4) + BIOS_FONT8X8_OFF + i, 0);
            if (i < 128u * 8u)
                pstore8(0xFFA6Eu + i, font_8x8[i]);
        }
        for (unsigned i = 0; id[i]; ++i)
            pstore8(0xFC000u + i, (uint8_t)id[i]);
        writew86(0x1F * 4 + 0, BIOS_FONT8X14_OFF + 128u * 8u);
        writew86(0x44 * 4 + 0, 0xFA6E);
        writew86(0x44 * 4 + 2, 0xF000);
    }
}

void vga_bios_baner(CPU* cpu)
{
    char banner[80];
    unsigned mhz = (unsigned)(clock_get_hz(clk_sys) / 1000000u);
    unsigned mv = current_vreg_mv;
#if I386_MODE
    const char *core = "PC em386 BIOS";
#else
    const char *core = "PC em286 BIOS";
#endif
    if (mv)
        snprintf(banner, sizeof(banner), "RP2350%c %u MHz %u.%02uV %s",
                 get_rp2350_package_letter(), mhz, mv / 1000u, (mv % 1000u) / 10u, core);
    else
        snprintf(banner, sizeof(banner), "RP2350%c %u MHz %s",
                 get_rp2350_package_letter(), mhz, core);

    // bg=yellow(6), fg=blue(1); reversed on a monochrome adapter
    const uint8_t attr = video_profile_is_hercules() ? 0x70 : 0x61;
    const uint8_t row  = 0;
    const uint8_t cols = 80;
    uint8_t len = (uint8_t)strlen(banner);
    if (len > cols) len = cols;
    uint8_t col = (uint8_t)((cols - len) / 2);

    // Set 80x25 color text mode
    CPU_AH = 0x00; CPU_AL = 0x03;
    bios_10h(cpu);

    // Hide cursor while drawing the BIOS banner.
    // Otherwise the first cursor position 0:0 can be rendered over
    // the colored banner before we move the cursor to the final line.
    CPU_AH = 0x01; CPU_CH = 0x20; CPU_CL = 0x00;
    bios_10h(cpu);

#ifdef MURM_EXT_HOST
    /* The cursor is hidden and mode 03h/page zero was just selected.
     * Draw the complete banner row in two block RPCs, not four CRTC
     * writes plus a VRAM transaction per character. */
    uint8_t cells[160];
    for (unsigned i = 0; i < cols; ++i) {
        cells[2u*i] = i >= col && i < (unsigned)col + len ? banner[i-col] : ' ';
        cells[2u*i+1] = attr;
    }
    PC *pc = cpu->cb.io;
    ext_host_vga_write_bytes(pc->vga, 0x18000u + (unsigned)row * cols * 2u,
                             cells, sizeof cells);
#else
    // Fill full row 0 with spaces using banner attribute
    CPU_AH = 0x02; CPU_BH = 0x00; CPU_DH = row; CPU_DL = 0x00;
    bios_10h(cpu);

    CPU_AH = 0x09; CPU_AL = ' '; CPU_BH = 0x00; CPU_BL = attr; CPU_CX = cols;
    bios_10h(cpu);

    // Move cursor to centered banner position
    CPU_AH = 0x02; CPU_BH = 0x00; CPU_DH = row; CPU_DL = col; bios_10h(cpu);

    // Print banner via INT 10h-style BIOS service.
    // AH=09h does not advance cursor, so set position explicitly.
    for (uint8_t i = 0; banner[i]; ++i) {
        CPU_AH = 0x02; CPU_BH = 0x00; CPU_DH = row; CPU_DL = col + i;
        bios_10h(cpu);

        CPU_AH = 0x09; CPU_AL = (uint8_t)banner[i]; CPU_BH = 0x00; CPU_BL = attr; CPU_CX = 1;
        bios_10h(cpu);
    }

#endif
    // Move cursor to row 1, col 0
    CPU_AH = 0x02; CPU_BH = 0x00; CPU_DH = 0x01; CPU_DL = 0x00;
    bios_10h(cpu);

    // Restore normal 80x25 cursor shape.
    CPU_AH = 0x01;
    CPU_CX = video_profile_is_hercules() ? 0x0B0C :
             video_profile_is_tga() ? 0x0607 : 0x0E0F;
    bios_10h(cpu);
}

#if defined(PICO_RP2350) && PICO_RP2350
/* Native Frank text calls share the BIOS page and CRTC, without modifying
 * guest CPU registers or invoking an emulated INT 10h. */
#include "../compat/frank/frank_text.h"
extern PC *pc;

bool frank_bios_text_surface(FrankTextSurface *s)
{
    if (!pc || !pc->cpu || !s) return false;
    unsigned mode = read86(0x449), page = read86(0x462);
    if (!bios_10h_is_text_mode(mode) || page > 7) return false;
    unsigned cols = readw86(0x44A), rows = read86(0x484) + 1u;
    unsigned size = readw86(0x44C);
    if (!cols) cols = 80;
    if (rows == 1) rows = 25;
    if (!size) size = 0x1000;
    if (cols > 160 || rows > 100) return false;
    unsigned off = page * size, bytes = cols * rows * 2u;
    if (off >= 0x8000u || bytes > 0x8000u - off || (page && bytes > size)) return false;
    uint16_t cur = readw86(0x450 + 2u * page);
    *s = (FrankTextSurface){cols, rows, page, mode, cur & 255u, cur >> 8,
                            bios_10h_text_base(mode) + off, readw86(0x460)};
    return true;
}

void frank_bios_text_span(const FrankTextSurface *s, int x, int y, int n,
                          uint8_t glyph, uint8_t attr)
{
    if (x < 0 || y < 0 || (unsigned)x >= s->cols || (unsigned)y >= s->rows ||
        n <= 0 || (unsigned)n > s->cols - (unsigned)x) return;
    uint32_t dst = s->base + ((uint32_t)y * s->cols + x) * 2u;
    bios_text_fill(pc->cpu, dst, (unsigned)n * 2u, glyph, attr);
}

void frank_bios_text_scroll(const FrankTextSurface *s, int x, int y, int w, int h, uint8_t attr)
{
    if (x < 0 || y < 0 || (unsigned)x >= s->cols || (unsigned)y >= s->rows ||
        w <= 0 || h <= 0 || (unsigned)w > s->cols - (unsigned)x ||
        (unsigned)h > s->rows - (unsigned)y) return;
    unsigned bytes = (unsigned)w * 2u, stride = s->cols * 2u;
    uint32_t dst = s->base + ((uint32_t)y * s->cols + x) * 2u;
    for (int r = 1; r < h; ++r, dst += stride) {
        bios_text_copy_row(pc->cpu, dst, dst + stride, bytes);
    }
    frank_bios_text_span(s, x, y + h - 1, w, ' ', attr);
}

void frank_bios_text_cursor(const FrankTextSurface *s, int x, int y)
{
    if (!pc || !pc->cpu || x < 0 || y < 0 || (unsigned)x >= s->cols || (unsigned)y >= s->rows) return;
    writew86(0x450 + 2u * s->page, ((uint16_t)y << 8) | (uint16_t)x);
    bios_10h_set_crtc_cursor(pc->cpu, (uint8_t)s->page, (uint8_t)y, (uint8_t)x);
}

void frank_bios_text_shape(uint16_t shape)
{
    if (!pc || !pc->cpu) return;
    writew86(0x460, shape);
    bios_10h_program_cursor_shape(pc->cpu, shape);
}

bool frank_bios_text_color(unsigned index, unsigned rgb, uint32_t *saved)
{
    if (!pc || !pc->cpu || index >= 16 || !saved || video_profile_has_6845()) return false;
    CPU *cpu = pc->cpu;
    /* Resolve the logical color just like the VGA renderer (including
     * Attribute Controller color-select and PEL mask). */
    unsigned v = bios_10h_attr_read(cpu, (uint8_t)index);
    unsigned ctl = bios_10h_attr_read(cpu, 0x10);
    unsigned sel = bios_10h_attr_read(cpu, 0x14);
    (void)cpu_portin8(VGA_INPUT_STATUS_1_COLOR_PORT);
    cpu_portout8(VGA_ATTR_INDEX_DATA_PORT, VGA_ATTR_ENABLE_DISPLAY);
    v = (ctl & 0x80) ? ((sel & 15u) << 4) | (v & 15u)
                     : ((sel & 12u) << 4) | (v & 63u);
    v &= cpu_portin8(VGA_PEL_MASK_PORT);
    cpu_portout8(VGA_DAC_READ_INDEX_PORT, v);
    unsigned r = cpu_portin8(VGA_DAC_DATA_PORT) & 63u;
    unsigned g = cpu_portin8(VGA_DAC_DATA_PORT) & 63u;
    unsigned b = cpu_portin8(VGA_DAC_DATA_PORT) & 63u;
    *saved = (v << 24) | (r << 16) | (g << 8) | b;
    cpu_portout8(VGA_DAC_WRITE_INDEX_PORT, v);
    cpu_portout8(VGA_DAC_DATA_PORT, (rgb >> 18) & 63u);
    cpu_portout8(VGA_DAC_DATA_PORT, (rgb >> 10) & 63u);
    cpu_portout8(VGA_DAC_DATA_PORT, (rgb >> 2) & 63u);
    return true;
}

void frank_bios_text_restore_color(uint32_t saved)
{
    if (!pc || !pc->cpu) return;
    CPU *cpu = pc->cpu;
    cpu_portout8(VGA_DAC_WRITE_INDEX_PORT, saved >> 24);
    cpu_portout8(VGA_DAC_DATA_PORT, (saved >> 16) & 63u);
    cpu_portout8(VGA_DAC_DATA_PORT, (saved >> 8) & 63u);
    cpu_portout8(VGA_DAC_DATA_PORT, saved & 63u);
}
#endif

#if defined(PICO_RP2350) && PICO_RP2350
#include "../compat/frank/frank_gfx.h"
#include <string.h>
#include "../compat/frank/scanout.h"

#ifndef MURM_EXT_HOST
volatile uint32_t frank_scanout_format;
const uint8_t *frank_scanout_bands;
uint32_t frank_scanout_reader;
uint32_t frank_scanout_next;
uint32_t frank_scanout_ready;
uint32_t frank_scanout_tags[FRANK_GFX_RING_ROWS];
void frank_bios_gfx_set_bands(const uint8_t *bands)
{
    __atomic_store_n(&frank_scanout_bands, NULL, __ATOMIC_SEQ_CST);
    /* Producer is ordinary core 1 code; wait only from core 0. */
    while (__atomic_load_n(&frank_scanout_reader, __ATOMIC_SEQ_CST))
        tight_loop_contents();
    for (unsigned i = 0; i < FRANK_GFX_RING_ROWS; ++i)
        __atomic_store_n(&frank_scanout_tags[i], 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&frank_scanout_ready,0u,__ATOMIC_RELEASE);
    __atomic_store_n(&frank_scanout_bands, bands, __ATOMIC_SEQ_CST);
}
/* Bounded batch of up to eight line copies per core1 iteration. IRQ never waits
 * for PSRAM or a cache miss. A late row is replaced by the row above it. */
void frank_bios_gfx_prefetch(void)
{
    if (frank_scanout_mode()!=8u) return;
    frank_indexed_prefetch((uint8_t *)pc->vga_mem);
}
#endif

uint8_t *frank_bios_gfx_buffer(size_t *capacity)
{
    *capacity = 0;
#ifdef MURM_EXT_HOST
    /* Never return the local text mirror. All supported modes fit in
     * the SLAVE's 500 KiB of SRAM VRAM. */
    if (pc && pc->cpu && pc->vga && !video_profile_is_ega() &&
        !video_profile_is_mcga() && (ext_host_ready_capabilities() & EXT_CAP_SVGA))
        *capacity = 500u * 1024u; /* all supported modes fit in SLAVE SRAM */
    return NULL;
#else
    if (!pc || !pc->cpu || !pc->vga || !pc->vga_mem || video_profile_has_6845() ||
        video_profile_is_ega() || video_profile_is_mcga() ||
        pc->vga_mem_size < FRANK_GFX_BYTES) return NULL;
    vga_whole(false);
    *capacity = (size_t)pc->vga_mem_size;
    return (uint8_t *)pc->vga_mem;
#endif
}

bool frank_bios_gfx_enter(FrankGfxVideo *saved, int w, int h, int bpp)
{
    const bool direct = w == FRANK_GFX_W && h == FRANK_GFX_H && bpp == 8;
    const bool rgb = w == FRANK_GFX_W && h == FRANK_GFX_H && bpp == 16;
    const bool indexed = w == 640 && h == 480 && bpp == 8;
    const bool svga = w == 800 && h == 600;
    const bool planar = (svga || (w == 640 && h == 480)) &&
                        (bpp == 1 || bpp == 2 || bpp == 4);
    if (!direct && !planar && !rgb && !indexed) return false;
    if (svga && !bios10_vbe_mode_available(BIOS10_VBE_MODE_800x600x4)) return false;
    size_t capacity;
    (void)frank_bios_gfx_buffer(&capacity);
    size_t required = planar ? (size_t)w * h / 2u : (size_t)w * h * bpp / 8u;
#ifndef MURM_EXT_HOST
    if (indexed) required = FRANK_GFX_INDEXED_SRAM;
#endif
    if (!saved || capacity < required) return false;
    VGAState *s = pc->vga;
    /* Only borrow a standard VGA text surface. Do not try to reconstruct
     * arbitrary guest VGA/VBE graphics, legacy 6845 or 8-bit DAC state. */
    if (!bios_10h_is_text_mode(read86(0x449)) || vga_get_mode(s) != 1 ||
        s->cga_text_cols || s->dac_8bit ||
        (s->vbe_regs[VBE_DISPI_INDEX_ENABLE] & VBE_DISPI_ENABLED)) return false;
#ifdef MURM_EXT_HOST
    saved->dispi_used = rgb || indexed || svga;
#else
    saved->dispi_used = svga;
#endif
    if (saved->dispi_used) {
        memcpy(saved->dispi, s->vbe_regs, sizeof saved->dispi);
        saved->dispi_index = s->vbe_index;
#ifndef MURM_EXT_HOST
        saved->dispi_start = s->vbe_start_addr;
        saved->dispi_stride = s->vbe_line_offset;
        saved->dispi_bank_offset = s->bank_offset;
#endif
    }
    saved->misc = s->msr;
    memcpy(saved->seq, s->sr, sizeof saved->seq);
    memcpy(saved->crtc, s->cr, sizeof saved->crtc);
    memcpy(saved->gc, s->gr, sizeof saved->gc);
    memcpy(saved->ac, s->ar, sizeof saved->ac);
    memcpy(saved->palette, s->palette, sizeof saved->palette);
    saved->pel_mask = s->pel_mask;
    for (unsigned i = 0; i < sizeof saved->bda; ++i)
        saved->bda[i] = read86(0x449u + i);
    uint8_t text_palette[48];
    vga_get_palette16(s, text_palette);

    /* Mode 13h base, unchained planar 256-color addressing, 480 physical
     * scanlines with two scanlines per row. Four adjacent pixels in each
     * plane word are already the ABI's linear byte layout. */
    VgaRegs r;
    if (svga) {
        /* Same mode-13h register baseline as VBE 102h / VGA800.DRV.
         * Do not call INT 10h mode 13h: its other side effects (including
         * clearing VRAM) are inappropriate for a temporary native lease. */
        r = vga_320x200x256;
    } else if (direct || rgb || indexed) {
        r = vga_320x200x256;
        r.misc = 0xe3;
        r.seq[4] = 0x06;
        r.crtc[0x06] = 0x0d; r.crtc[0x07] = 0x3e;
        r.crtc[0x09] = 0x41;
        r.crtc[0x10] = 0xea; r.crtc[0x11] = 0xac;
        r.crtc[0x12] = 0xdf; r.crtc[0x13] = 0x28;
        r.crtc[0x14] = 0x00; r.crtc[0x15] = 0xe7;
        r.crtc[0x16] = 0x06; r.crtc[0x17] = 0xe3;
    } else {
        /* All packed 1/2/4bpp surfaces expand into standard VGA planes.
         * Identity AC mapping keeps Frank palette indices equal to DAC indices. */
        r = vga_640x480x16;
        for (unsigned i = 0; i < 16; ++i) r.ac[i] = (uint8_t)i;
    }
    vga_program_regs(pc->cpu, &r, 0x3d4);
    if (saved->dispi_used) {
        CPU *cpu = pc->cpu;
        /* Never clear on either the disable or enable write: the app owns
         * only its backed-up region, not the entire VGA aperture. */
        bios10_vbe_reg_write(cpu, VBE_DISPI_INDEX_ENABLE, VBE_DISPI_NOCLEARMEM);
        bios10_vbe_program_mode(cpu, w, h, svga ? 4 : rgb ? 16 : 8, true);
    }
    /* The native text layer must not mistake this surface for VGA text. */
    write86(0x449, planar ? 0x12 : 0x13);
    s->pel_mask = 0xff;
    memcpy(s->palette, text_palette, sizeof text_palette);
    for (unsigned i = 16; i < 256; ++i) {
        unsigned v = i >> 3;
        uint8_t q = (uint8_t)((v << 1) | (v >> 4));
        s->palette[i*3] = s->palette[i*3+1] = s->palette[i*3+2] = q;
    }
#ifndef MURM_EXT_HOST
    if (rgb) {
        /* PIO HDMI has a 252-entry TMDS palette, not a direct RGB shifter.
         * Use a fixed RGB332 cube, with the usual control-index remap. */
        for (unsigned i = 0; i < 256; ++i) {
            unsigned r3 = i >> 5, g3 = (i >> 2) & 7u, b2 = i & 3u;
            s->palette[i*3] = (r3 << 3) | r3;
            s->palette[i*3+1] = (g3 << 3) | g3;
            s->palette[i*3+2] = b2 * 21u;
        }
    }
    __atomic_store_n(&frank_scanout_format, rgb ? 16u : indexed ? 8u : 0u, __ATOMIC_RELEASE);
#endif
    s->palette_dirty = 1;
#ifdef MURM_EXT_HOST
    /* Publish the initial palette via ordered VGA RPC, not only the mirror. */
    CPU *cpu = pc->cpu;
    cpu_portout8(VGA_PEL_MASK_PORT, 0xff);
    cpu_portout8(VGA_DAC_WRITE_INDEX_PORT, 0);
    for (unsigned i = 0; i < sizeof s->palette; ++i)
        cpu_portout8(VGA_DAC_DATA_PORT, s->palette[i]);
#endif
    return true;
}

void frank_bios_gfx_leave(const FrankGfxVideo *saved)
{
    if (!pc || !pc->cpu || !pc->vga || !saved) return;
    VGAState *s = pc->vga;
#ifdef MURM_EXT_HOST
    if (saved->dispi_used) {
        CPU *cpu = pc->cpu;
        bios10_vbe_reg_write(cpu, VBE_DISPI_INDEX_ENABLE, VBE_DISPI_NOCLEARMEM);
        for (unsigned i = 1; i < sizeof saved->dispi / sizeof saved->dispi[0]; ++i)
            if (i != VBE_DISPI_INDEX_ENABLE) bios10_vbe_reg_write(cpu, i, saved->dispi[i]);
        /* Disabled ENABLE writes never clear display memory. */
        bios10_vbe_reg_write(cpu, VBE_DISPI_INDEX_ENABLE, saved->dispi[VBE_DISPI_INDEX_ENABLE]);
        cpu_portout16(0x1CE, saved->dispi_index);
    }
#else
    __atomic_store_n(&frank_scanout_format, 0u, __ATOMIC_RELEASE);
    if (saved->dispi_used) {
        /* Restore the local DISPI snapshot, including derived fields.
         * The saved ENABLE is disabled. Do not use a plain DISPI disable
         * write here: vbe_write() can clear the already restored VRAM. */
        memcpy(s->vbe_regs, saved->dispi, sizeof saved->dispi);
        s->vbe_index = saved->dispi_index;
        s->vbe_start_addr = saved->dispi_start;
        s->vbe_line_offset = saved->dispi_stride;
        s->bank_offset = saved->dispi_bank_offset;
    }
#endif
    VgaRegs r;
    r.misc = saved->misc;
    memcpy(r.seq, saved->seq, sizeof r.seq);
    memcpy(r.crtc, saved->crtc, sizeof r.crtc);
    memcpy(r.gc, saved->gc, sizeof r.gc);
    memcpy(r.ac, saved->ac, sizeof r.ac);
    vga_program_regs(pc->cpu, &r, (r.misc & MSR_COLOR_EMULATION) ? 0x3d4 : 0x3b4);
    memcpy(s->palette, saved->palette, sizeof saved->palette);
    s->pel_mask = saved->pel_mask;
    s->palette_dirty = 1;
    for (unsigned i = 0; i < sizeof saved->bda; ++i)
        write86(0x449u + i, saved->bda[i]);
#ifdef MURM_EXT_HOST
    CPU *cpu = pc->cpu;
    cpu_portout8(VGA_PEL_MASK_PORT, saved->pel_mask);
    cpu_portout8(VGA_DAC_WRITE_INDEX_PORT, 0);
    for (unsigned i = 0; i < sizeof saved->palette; ++i)
        cpu_portout8(VGA_DAC_DATA_PORT, saved->palette[i]);
    /* Synchronous existing I/O read drains raw restoration and DAC writes. */
    (void)frank_bios_gfx_remote_status();
#endif
}

void frank_bios_gfx_page(unsigned page)
{
    if (!pc || !pc->cpu || !pc->vga || page > 1) return;
    /* 76800 bytes = 19200 plane words = 0x4b00. Both pages have a
     * zero low byte; changing only CR0C cannot produce a torn address. */
    _Static_assert(FRANK_GFX_BYTES / 4 == 0x4b00, "Mode X page alignment");
    CPU *cpu = pc->cpu;
    cpu_portout8(0x3d4, 0x0c);
    cpu_portout8(0x3d5, page ? 0x4b : 0);
}

void frank_bios_gfx_palette(unsigned index, unsigned rgb)
{
    if (!pc || !pc->cpu || !pc->vga || index >= 256) return;
    unsigned r = (rgb >> 19) & 31u, g = (rgb >> 11) & 31u, b = (rgb >> 3) & 31u;
#ifdef MURM_EXT_HOST
    CPU *cpu = pc->cpu;
    cpu_portout8(VGA_DAC_WRITE_INDEX_PORT, index);
    cpu_portout8(VGA_DAC_DATA_PORT, (r << 1) | (r >> 4));
    cpu_portout8(VGA_DAC_DATA_PORT, (g << 1) | (g >> 4));
    cpu_portout8(VGA_DAC_DATA_PORT, (b << 1) | (b >> 4));
#else
    VGAState *s = pc->vga;
    s->palette[index*3] = (r << 1) | (r >> 4);
    s->palette[index*3+1] = (g << 1) | (g >> 4);
    s->palette[index*3+2] = (b << 1) | (b >> 4);
    s->palette_dirty = 1;
#endif
}

unsigned frank_bios_gfx_palette_get(unsigned index)
{
    if (!pc || !pc->vga || index >= 256) return 0;
    const uint8_t *p = pc->vga->palette + index*3;
    unsigned r = (p[0] >> 1) & 31u, g = (p[1] >> 1) & 31u, b = (p[2] >> 1) & 31u;
    return ((r << 3 | r >> 2) << 16) | ((g << 3 | g >> 2) << 8) | (b << 3 | b >> 2);
}

#ifdef MURM_EXT_HOST
bool frank_bios_gfx_remote_read(size_t offset, void *dst, size_t n)
{
    return ext_host_vram_read((uint32_t)offset, dst, n);
}

bool frank_bios_gfx_remote_write(size_t offset, const void *src, size_t n)
{
    return ext_host_vram_write((uint32_t)offset, src, n);
}

unsigned frank_bios_gfx_remote_status(void)
{
    /* Ordinary guest IN 3DAh deliberately reads HOST timing. Frank page
     * flips need the actual SLAVE blanking interval instead. Reuse the
     * existing synchronous IO_READ8 command; no new wire protocol. */
    uint8_t port = 0x3da - EXT_VGA_PORT_BASE, status;
    ext_host_sync(EXT_FN_VGA_IO_READ8, &port, 1, &status, 1);
    (void)vga_ioport_read(pc->vga, 0x3da);
    return status;
}
#endif
#endif
