#ifndef VIDEO_PROFILE_H
#define VIDEO_PROFILE_H

#include <stdint.h>

/* The adapter the guest sees: video= in config.ini, applied at boot.
 * The values index the name tables in video_profile.c. */
typedef enum VideoAdapterProfile {
    /* Monochrome: MDA text and Hercules graphics, 720 dots wide. No colour
     * adapter answers: B8000 is its second graphics page. */
    VIDEO_ADAPTER_HERCULES = 0,
    /* Tandy 1000: CGA plus 16 colours in 160x200 and 320x200, a palette and
     * 16 KiB pages. The machine presents itself as that computer. */
    VIDEO_ADAPTER_TGA,
    VIDEO_ADAPTER_MCGA,
    VIDEO_ADAPTER_EGA128,
    VIDEO_ADAPTER_EGA256,
    VIDEO_ADAPTER_VGA128,
    VIDEO_ADAPTER_VGA256,
    /* VGA256 plus VBE 101h. The VRAM past 256 KiB is QSPI PSRAM
     * (vbe_indexed.h); all other modes stay in the 256 KiB of SRAM. */
    VIDEO_ADAPTER_VGA512,
    VIDEO_ADAPTER_COUNT
} VideoAdapterProfile;

#define VIDEO_ADAPTER_DEFAULT VIDEO_ADAPTER_VGA256

#if defined(MURM_EXT_HOST) || defined(MURM_EXT_SLAVE)
/* EXT HOST and SLAVE have one fixed adapter: let the compiler drop the rest. */
#define video_adapter_profile VIDEO_ADAPTER_VGA256
#else
extern VideoAdapterProfile video_adapter_profile;
#endif
/* Offset mask of the VRAM in SRAM: 256 KiB for VGA512, too. */
extern uint32_t video_vram_mask;

/* Code that only the Hercules or only the TGA profile runs takes no SRAM of
 * the others. It stays in flash, and video_profile_set() copies it into
 * gfx_buffer, behind the 128 KiB of VRAM of these profiles, before the profile
 * is in effect. Call it only behind video_profile_is_hercules() and
 * video_profile_is_tga(). */
#define VIDEO_PROFILE_CODE_BYTES (8u << 10)  /* checked in memmap.ld.in */
#define HERCULES_CODE(name) __attribute__((noinline, section(".hercules_code." #name))) name
#define TGA_CODE(name) __attribute__((noinline, section(".tga_code." #name))) name
#define TGA_DATA(name) __attribute__((section(".tga_code.data." #name))) name

void video_profile_set(VideoAdapterProfile profile);
uint32_t video_profile_vram_size(void);
/* The rest of gfx_buffer, behind the VRAM and the code of the profile. */
uint32_t video_profile_tail_offset(void);
#if !defined(NO_PAGING)
uint32_t video_profile_page_cache_size(void);
uint32_t video_profile_page_cache_count(void);
#endif
void video_profile_configure_memory(void);
const char *video_profile_name(void);
/* Names of any profile; an invalid number gives the default one. */
const char *video_profile_menu_name(int profile);
const char *video_profile_config_value(int profile);
int video_profile_parse(const char *value, VideoAdapterProfile *profile);
int video_profile_supports_mode(uint8_t mode);
/* The adapter to choose for a mode the current one refused (bit 14: VBE with
 * a linear frame buffer), or -1. */
int video_profile_for_mode(uint16_t mode);
/* VGA512 needs guest RAM in QSPI PSRAM. Valid once PSRAM was detected. */
int video_profile_vga512_available(void);

static inline int video_profile_is_hercules(void) { return video_adapter_profile == VIDEO_ADAPTER_HERCULES; }
static inline int video_profile_is_tga(void)    { return video_adapter_profile == VIDEO_ADAPTER_TGA; }
/* Hercules and TGA: a bare 6845, no EGA/VGA registers and no BIOS of theirs.
 * One comparison keeps the others at the cost of one adapter. */
static inline int video_profile_has_6845(void)  { return video_adapter_profile <= VIDEO_ADAPTER_TGA; }
static inline int video_profile_is_mcga(void)   { return video_adapter_profile == VIDEO_ADAPTER_MCGA; }
static inline int video_profile_is_ega128(void) { return video_adapter_profile == VIDEO_ADAPTER_EGA128; }
static inline int video_profile_is_ega256(void) { return video_adapter_profile == VIDEO_ADAPTER_EGA256; }
static inline int video_profile_is_ega(void)    { return video_profile_is_ega128() || video_profile_is_ega256(); }
static inline int video_profile_is_vga128(void) { return video_adapter_profile == VIDEO_ADAPTER_VGA128; }
static inline int video_profile_is_vga512(void) { return video_adapter_profile == VIDEO_ADAPTER_VGA512; }
/* VGA256 and VGA512: the full register set and VBE. */
static inline int video_profile_has_vbe(void)   { return video_adapter_profile >= VIDEO_ADAPTER_VGA256; }
static inline int video_profile_has_256k_vram(void) { return video_profile_is_ega256() || video_profile_has_vbe(); }

#endif
