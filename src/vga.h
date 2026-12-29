#ifndef VGA_H
#define VGA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef MURM_EXT_HOST
/* Local service display only; guest VGA capacity is independent. */
#define HOST_TEXT_BYTES (32u * 1024u)
#define HOST_FONT_BYTES (64u * 1024u)
#define HOST_LOCAL_VIDEO_BYTES (HOST_TEXT_BYTES + HOST_FONT_BYTES)
/* Logical DISPI address space; the local text backing is not its size. */
#define HOST_REMOTE_VRAM_BYTES (512u * 1024u)
#define VGA_FONT_ROW_STRIDE 1u
#else
#define VGA_FONT_ROW_STRIDE 4u
#endif

typedef struct FBDevice FBDevice;

typedef void SimpleFBDrawFunc(void *opaque,
                              int x, int y, int w, int h);

typedef struct VGAState VGAState;
VGAState *vga_init(char *vga_ram, int vga_ram_size,
                   uint8_t *fb, int width, int height);
void vga_set_force_8dm(VGAState *s, int v);

int vga_step(VGAState *vga);
void vga_refresh(VGAState *s,
                 SimpleFBDrawFunc *redraw_func, void *opaque, int full_update);

void vga_ioport_write(VGAState *s, uint32_t addr, uint32_t val);
uint32_t vga_ioport_read(VGAState *s, uint32_t addr);

void vbe_write(VGAState *s, uint32_t offset, uint32_t val);
uint32_t vbe_read(VGAState *s, uint32_t offset);

/* Single board, VGA512: VBE 101h with the VRAM that does not fit 256 KiB
 * of SRAM in PSRAM (layout in vbe_indexed.h). */
#if defined(RP2350_BUILD) && !defined(MURM_EXT_HOST) && !defined(MURM_EXT_SLAVE)
#define VGA_VBE101_BANDED 1
/* Call with 640x480x8 already enabled in DISPI. psram: VBE_BANDED101_PSRAM
 * bytes, cleared here. Leaving the mode through DISPI detaches it. */
void vga_vbe101_attach(VGAState *s, uint8_t *psram);
bool vga_vbe101_attached(void);
/* Linear 512 KiB VRAM of the attached mode; off + len within it. */
void vga_vbe101_read(VGAState *s, uint32_t off, void *data, size_t len);
void vga_vbe101_write(VGAState *s, uint32_t off, const void *data, size_t len);
/* vga_chain4_write_span() for a block that is not contiguous in 101h: cuts
 * *len to the part that is. NULL if 101h is not attached. */
uint8_t *vga_vbe101_write_span(VGAState *s, uint32_t addr, uint32_t *len);
#endif

/* The last part of the display memory (planes: from C400h on, behind three
 * pages of 320x200 or Wolfenstein's; in mode 13h, which has 64 KB, much more)
 * is lent to the traces of fast16 or fast32 (xlat_cache.c) while nothing of it is
 * shown. What the guest has there is in PSRAM then; the accesses in vga.c
 * go there. Of an adapter with less memory (MCGA: 64 KB) nothing is lent, but
 * all of the buffer that it leaves. */
#if FAST16_JIT && FAST32 && !defined(MURM_EXT_HOST) && !defined(MURM_EXT_SLAVE)
#define VGA_LENDS 1
#define VGA_LENT_FROM 0x31000u
#ifndef VGA_LENT_CHAINED
#define VGA_LENT_CHAINED 0x10000u       /* (a copy of it is in TRACES_BLOCK) */
#endif
#define VGA_LENT_BYTES (0x40000u - VGA_LENT_CHAINED)    /* at most */
/* From where on it can be lent now, or 0 */
uint32_t vga_can_lend(void);
/* NULL if it cannot be. copy: VGA_LENT_BYTES in PSRAM */
uint8_t *vga_lend(uint8_t *copy, uint32_t *size);
void vga_take_back(void);
extern uint32_t vga_lent_accesses;      /* since vga_lend() */
extern volatile bool vga_lent_look;     /* vga_can_lend() may have changed: traces_room() */
/* For who uses the memory past vga.c: all is in its place. for_good: and
 * stays there until the next start. */
void vga_make_whole(bool for_good);
#include "video_profile.h"
static inline void vga_whole(bool for_good)
{
    if (video_vram_mask == 0x3ffffu) vga_make_whole(for_good);  /* (else it always is) */
}
#else
#define VGA_LENDS 0
#define vga_whole(for_good) ((void)0)
#endif

void vga_mem_write(VGAState *s, uint32_t addr, uint8_t val);
uint8_t vga_mem_read(VGAState *s, uint32_t addr);
void vga_mem_write16(VGAState *s, uint32_t addr, uint16_t val);
void vga_mem_write32(VGAState *s, uint32_t addr, uint32_t val);
bool vga_mem_write_string(VGAState *s, uint32_t addr, uint8_t *buf, int len);
uint8_t *vga_chain4_write_span(VGAState *s, uint32_t addr, uint32_t len);
#ifdef MURM_EXT_HOST
bool vga_host_chain4_span(const VGAState *s, uint32_t addr, uint32_t len);
#endif
const uint8_t *vga_chain4_read_span(VGAState *s, uint32_t addr, uint32_t len);

typedef struct PCIDevice PCIDevice;
typedef struct PCIBus PCIBus;
PCIDevice *vga_pci_init(VGAState *s, PCIBus *bus,
                        void *o, void (*set_bar)(void *, int, uint32_t, bool));

// Accessor functions for hardware VGA driver integration
int vga_get_mode(VGAState *s);           // 0=blank, 1=text, 2=graphics
uint16_t vga_get_start_addr(VGAState *s); // Start address in VGA memory
uint8_t vga_get_panning(VGAState *s);    // Horizontal pixel panning (0-7)
int vga_get_text_cols(VGAState *s);      // Visible text columns (40/80)
void vga_get_cursor(VGAState *s, int *x, int *y, int *start, int *end);
void vga_get_cursor_info(VGAState *s, int *x, int *y, int *start, int *end, int *visible);
typedef enum {
    VGA_DEFAULT_PALETTE_EGA,
    VGA_DEFAULT_PALETTE_CGA,
    VGA_DEFAULT_PALETTE_MONO,
    VGA_DEFAULT_PALETTE_256,
} VGADefaultPalette;

void vga_load_default_palette(VGAState *s, VGADefaultPalette palette);
const uint8_t *vga_get_palette(VGAState *s);  // 768-byte RGB palette (256 x 3)
int vga_is_palette_dirty(VGAState *s);        // Check and clear palette dirty flag
void vga_get_palette16(VGAState *s, uint8_t *palette16);  // 48-byte EGA palette (16 x 3)
int vga_get_graphics_mode(VGAState *s, int *width, int *height);  // 0=text,1=CGA4,2=EGA,3=VGA256,4=CGA2,5=ModeX,7=VBE packed8,9=VBE planar4,11=Hercules
/* Hercules, machine reset. The character generator ROM has 256 characters of 14 lines,
 * bit 7 leftmost. */
void vga_hercules_reset(VGAState *s, const uint8_t *font);
/* The same for TGA. Its character generator is in vga_tga.c. */
void vga_tga_reset(VGAState *s);
int vga_get_line_offset(VGAState *s);    // Line offset in words
int vga_get_line_compare(VGAState *s);   // Scanline where address resets to 0
bool vga_in_retrace(VGAState *s);        // Check if in vertical retrace
int vga_get_cursor_blink_phase(VGAState *s);  // Cursor blink phase (1=visible, 0=hidden)
int vga_get_char_height(VGAState *s);         // Character cell height (typically 8 or 16)
const uint8_t* vga_get_font_ptr(VGAState *s, uint8_t ch, int attr_bit3);

#ifndef BPP
#define BPP 32
#endif

//#define DEBUG_VBE
//#define DEBUG_VGA_REG

#define MSR_COLOR_EMULATION 0x01
#define MSR_PAGE_SELECT     0x20

#define ST01_V_RETRACE      0x08
#define ST01_DISP_ENABLE    0x01

#define VBE_DISPI_INDEX_ID              0x0
#define VBE_DISPI_INDEX_XRES            0x1
#define VBE_DISPI_INDEX_YRES            0x2
#define VBE_DISPI_INDEX_BPP             0x3
#define VBE_DISPI_INDEX_ENABLE          0x4
#define VBE_DISPI_INDEX_BANK            0x5
#define VBE_DISPI_INDEX_VIRT_WIDTH      0x6
#define VBE_DISPI_INDEX_VIRT_HEIGHT     0x7
#define VBE_DISPI_INDEX_X_OFFSET        0x8
#define VBE_DISPI_INDEX_Y_OFFSET        0x9
#define VBE_DISPI_INDEX_VIDEO_MEMORY_64K 0xa
#define VBE_DISPI_INDEX_NB              0xb

#define VBE_DISPI_ID0                   0xB0C0
#define VBE_DISPI_ID1                   0xB0C1
#define VBE_DISPI_ID2                   0xB0C2
#define VBE_DISPI_ID3                   0xB0C3
#define VBE_DISPI_ID4                   0xB0C4
#define VBE_DISPI_ID5                   0xB0C5

#define VBE_DISPI_DISABLED              0x00
#define VBE_DISPI_ENABLED               0x01
#define VBE_DISPI_GETCAPS               0x02
#define VBE_DISPI_8BIT_DAC              0x20
#define VBE_DISPI_LFB_ENABLED           0x40
#define VBE_DISPI_NOCLEARMEM            0x80

#define FB_ALLOC_ALIGN (1 << 20)

#define MAX_TEXT_WIDTH 132
#define MAX_TEXT_HEIGHT 60

struct FBDevice {
    /* the following is set by the device */
    int width;
    int height;
    int stride; /* current stride in bytes */
    uint8_t *fb_data; /* current pointer to the pixel data */
};

struct VGAState {
    FBDevice *fb_dev;
    int graphic_mode;
    uint32_t cursor_blink_time;
    int cursor_visible_phase;
    uint32_t retrace_time;
    int retrace_phase;
    int force_8dm;

    uint8_t *vga_ram;
    int vga_ram_size;
    
    uint8_t sr_index;
    uint8_t sr[8];
    uint8_t gr_index;
    uint8_t gr[16];
    uint8_t ar_index;
    uint8_t ar[21];
    int ar_flip_flop;
    uint8_t cr_index;
    uint8_t cr[256]; /* CRT registers */
    uint8_t msr; /* Misc Output Register */
    uint8_t fcr; /* Feature Control Register */
    uint8_t st00; /* status 0 */
    volatile uint8_t st01; /* status 1 */
    uint8_t dac_state;
    uint8_t pel_mask;
    uint8_t dac_sub_index;
    uint8_t dac_read_index;
    uint8_t dac_write_index;
    uint8_t dac_8bit;
    uint8_t dac_cache[3]; /* used when writing */
    uint8_t palette[768];
    int palette_dirty;    /* set when palette is modified */
    int32_t bank_offset;

    uint32_t latch;
    
    /* text mode state */
    uint32_t last_palette[16];
#if !defined(RP2350_BUILD) && !defined(FULL_UPDATE)
    /* Only the software text renderer needs a previous frame to diff against. */
    uint16_t last_ch_attr[MAX_TEXT_WIDTH * MAX_TEXT_HEIGHT];
#endif
    uint32_t last_width;
    uint32_t last_height;
    uint16_t last_line_offset;
    uint16_t last_start_addr;
    uint16_t last_cursor_offset;
    uint8_t last_cursor_start;
    uint8_t last_cursor_end;

    /* VBE extension */
    uint16_t vbe_index;
    uint16_t vbe_regs[VBE_DISPI_INDEX_NB];
    uint32_t vbe_start_addr;
    uint32_t vbe_line_offset;

#if defined(SCALE_3_2) || defined(SWAPXY)
#ifndef LCD_WIDTH
#define LCD_WIDTH 2048
#endif
    uint8_t tmpbuf[(LCD_WIDTH > 720 ? LCD_WIDTH : 720) * 3 * 2];
#endif
    /* Raw 6845 geometry is independent of VGA CRTC write protection. */
    uint8_t cga_cr1, cga_cr6;
    uint8_t cga_text_cols, cga_text_rows; /* zero cols = VGA/EGA path */
    uint8_t cga_mode_control; /* 3D8h: legacy color-burst selection, all of it for TGA; 3B8h of Hercules */
    uint8_t cga_color_select; /* last explicit 3D9h write */
    uint8_t cga_color_select_valid;
    uint8_t hercules_config; /* 3BFh: 1 = allow graphics, 2 = allow page 1 (B8000) */
    uint8_t tga_mode;  /* TGA register 3, see below */
    uint8_t tga_pages; /* 3DFh of TGA */
};

/* Hercules only. Characters or 16-dot words of a row, which is also the
 * distance between rows, and the first cell of the graphics page shown. */
#define HERC_MODE_PAGE1 0x80    /* 3B8h */

static inline int vga_hercules_columns(const VGAState *s)
{
    return s->cr[0x01];
}

static inline uint32_t vga_hercules_page(const VGAState *s)
{
    return s->cga_mode_control & HERC_MODE_PAGE1 ? 0x4000u : 0u;
}

/* Where the bare 6845 of Hercules and TGA has the cursor; false for a hidden one. */
static inline __attribute__((always_inline)) bool vga_6845_cursor_info(
        const VGAState *s, int *x, int *y, int *start, int *end)
{
    const int offset = (s->cr[0x0e] << 8 | s->cr[0x0f]) - (s->cr[0x0c] << 8 | s->cr[0x0d]);
    const int width = s->cr[0x01] ? s->cr[0x01] : 80;
    *x = offset % width;
    *y = offset / width;
    *start = s->cr[0x0a] & 0x1f;
    *end = s->cr[0x0b] & 0x1f;
    /* Bits 5-6 of register 10: 1 is a hidden cursor, 3 a blinking one. */
    return (s->cr[0x0a] & 0x60) != 0x20 && *start <= *end;
}

/* TGA only. The registers of its video array are kept where the same ones of
 * the VGA are: palette in ar[0-15], border in ar[11h], palette mask in ar[12h],
 * index in ar_index. */
#define TGA_MODE_FAST       0x01    /* 3D8h: 80 columns, or 160 bytes a line */
#define TGA_MODE_GRAPHICS   0x02
#define TGA_MODE_NO_BURST   0x04
#define TGA_MODE_VIDEO      0x08
#define TGA_MODE_640        0x10
#define TGA_MODE_BLINK      0x20
#define TGA_MODE2_HIRES_4   0x08    /* register 3: 640x200, 4 colours */
#define TGA_MODE2_16_COLORS 0x10

/* 3DFh: bits 0-2 are the page shown, 3-5 the page at B8000, in 16 KiB. With
 * bit 7 pages have 32 KiB, and bit 0 of the number does not count. Offset of
 * the page in the low three bits of PAGE. */
static inline uint32_t vga_tga_page(const VGAState *s, unsigned page)
{
    return (uint32_t)(page & (s->tga_pages & 0x80 ? 6u : 7u)) << 14;
}

uint32_t get_uticks();

#if FAST32
/* A byte written to A0000-AFFFF is one store, at base + (offset << shift),
 * when there is a base (fast32_m33.S). The same less A0000 << shift for the
 * traces, each made for one shift: linear for 0, planar for 2, or 0.
 * reads: 0, or a byte read is that of the word reads + (address << 2) at bit
 * read_shift, and the word goes to *latch; below VGA_LENT_FROM, too.
 * planes: 0, or a byte written goes to these planes, one byte each (FF where),
 * as it is or, latched, from the latch. plane_read: a byte read is that of the
 * plane read_shift / 8, and sets the latch. For what is below VGA_LENT_FROM. */
typedef struct {
    uint8_t *base; uint32_t shift; uintptr_t linear, planar, reads; uint32_t *latch;
    uint32_t planes; uint8_t latched, plane_read, read_shift;
    uint8_t near, plain;        /* for vga.c: planes that are not lent; write mode 0 without logic */
} vga_direct_t;
extern vga_direct_t vga_direct;
bool vga_plane_write(uint32_t port, uint32_t value, uint32_t size);     /* OUT: only the planes to write to? */
#if VGA_LENDS
/* The display of the guest, for who has an address of A0000-AFFFF or one of
 * its ports and need not look any further. */
extern VGAState *vga_lender;
/* REP STOS (from is NULL: the bytes of value again and again) or MOVS from RAM
 * to A0000 + at in planes: so many of n bytes were written; 0: one by one. */
uint32_t vga_planes_run(uint32_t at, const uint8_t *from, uint32_t value, uint32_t n);
/* REP MOVSB from there to there */
uint32_t vga_planes_move(uint32_t to, uint32_t from, uint32_t n);
#endif
#endif

/* n cells of text at A0000 + to: those of A0000 + from (from is not between),
 * or this one n times (from: VGA_TEXT_FILL; low byte: the character). False, and
 * nothing done, in any mode but text: then it goes byte by byte. */
#define VGA_TEXT_FILL 0xFFFFFFFFu
bool vga_text_row(VGAState *s, uint32_t to, uint32_t from, uint16_t cell, uint32_t n);

#endif /* VGA_H */
