/* The firmware's display (src/vga.c) for dos_run.c and fast16_test.c with
 * -DVGA_C, and what it needs of the rest */
#define __scratch_x(x)
#define __not_in_flash(x)
#define __not_in_flash_func(x) x
#define __time_critical_func(x) x
#include "../../src/vga.c"

uint32_t get_uticks() { return 0; }
/* (as in the firmware, by words: the clock model does not see what NEON loads) */
#include "native_mem.h"
void *dos_api_memcpy(void *d, const void *s, size_t n) { return murm_native_memcpy(d, s, n); }
void *dos_api_memcpy_block(void *d, const void *s, size_t n) { return murm_native_memcpy(d, s, n); }
void frank_text_cell_written(uint32_t cell) { (void)cell; }
PCIDevice *pci_register_device(PCIBus *b, const char *n, int d, uint16_t v, uint16_t i, uint8_t r, uint16_t c) { return NULL; }
void pci_register_bar(PCIDevice *d, unsigned n, uint32_t size, int type, void *o, PCIBarSetFunc *f) { }
size_t psram_usable_size(void) { return 8u << 20; }

/* The display of an adapter: VIDEO=MCGA, as video= in config.ini */
static uint32_t size(void) { return video_profile_vram_size(); }
VGAState *display_init(uint8_t *memory)
{
    VideoAdapterProfile profile = VIDEO_ADAPTER_VGA512;
    if (getenv("VIDEO") && !video_profile_parse(getenv("VIDEO"), &profile)) { fprintf(stderr, "no adapter %s\n", getenv("VIDEO")); exit(2); }
    video_profile_set(profile);
    return vga_init((char *)memory, (int)size(), NULL, 0, 0);
}
/* All of the display as the guest sees it, lent or not (fast16_test.c) */
const uint32_t display_state = sizeof(VGAState);
static uint32_t near(void) { return vga_near < size() ? vga_near : size(); }
void display_get(void *state, uint8_t *memory)
{
    memcpy(state, vga_lender, sizeof(VGAState));
    memcpy(memory, vga_lender->vga_ram, near());
    if (near() < size()) memcpy(memory + vga_near, vga_far + vga_near, 0x40000u - vga_near);
}
void display_put(const void *state, const uint8_t *memory)
{
    memcpy(vga_lender, state, sizeof(VGAState));
    memcpy(vga_lender->vga_ram, memory, near());
    if (near() < size()) memcpy(vga_far + vga_near, memory + vga_near, 0x40000u - vga_near);
    vga_direct_update(vga_lender);
}
bool display_lent(void) { return vga_near < 0x40000u; }
/* The registers that make up its modes, by chance: chain 4, planes with every
 * kind of write, or as text */
void display_random(uint32_t (*rnd)(void))
{
    VGAState *const s = vga_lender;
    const uint32_t r = rnd(), v = rnd();
    const unsigned kind = r & 7u;
    s->bank_offset = 0;
    s->msr |= MSR_COLOR_EMULATION;
    s->sr[VGA_SEQ_MEMORY_MODE] = kind < 3u ? 0x0E : 6;
    s->sr[VGA_SEQ_PLANE_WRITE] = kind < 3u && r >> 3 & 7u ? 15 : r >> 6 & 1u ? 1u << (r >> 7 & 3u) : r >> 9 & 1u ? 15 : r >> 10 & 15u;
    s->gr[VGA_GFX_MISC] = r >> 14 & 15u ? 5 : r >> 18 & 15u;
    s->gr[VGA_GFX_MODE] = r >> 22 & 1u ? 0 : r >> 23 & 3u ? r >> 25 & 3u : r >> 25 & 0x1Bu;
    s->gr[VGA_GFX_PLANE_READ] = v & 3u;
    s->gr[VGA_GFX_BIT_MASK] = v >> 2 & 3u ? 0xFF : v >> 8;
    s->gr[VGA_GFX_DATA_ROTATE] = v >> 4 & 3u ? 0 : v >> 16 & 31u;
    s->gr[VGA_GFX_SR_ENABLE] = v >> 6 & 3u ? 0 : v >> 24 & 15u;
    s->gr[VGA_GFX_SR_VALUE] = v >> 28;
    s->latch = rnd();
    vga_direct_update(s);
#if VGA_LENDS
    vga_lent_look = true;
#endif
}
