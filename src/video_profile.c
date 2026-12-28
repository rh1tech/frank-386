#include "video_profile.h"
#include "mem.h"
#include "ega128_paging.h"
#include "psram_init.h"
#ifndef MURM_EXT_HOST
#include "fdos/psram_layout.h"
#include "vbe_indexed.h"
#endif
#include <string.h>
#include <strings.h>

uint32_t video_vram_mask = 0x3ffffu;    /* VIDEO_ADAPTER_DEFAULT */

#ifdef MURM_EXT_HOST
void video_profile_set(VideoAdapterProfile profile)
{
    (void)profile;
}
#else
VideoAdapterProfile video_adapter_profile = VIDEO_ADAPTER_DEFAULT;

#ifdef RP2350_BUILD
static void load_profile_code(VideoAdapterProfile profile)
{
    extern uint8_t __hercules_code_start__[], __hercules_code_end__[];
    extern const uint8_t __hercules_code_source__[];
    extern uint8_t __tga_code_start__[], __tga_code_end__[];
    extern const uint8_t __tga_code_source__[];
    if (profile == VIDEO_ADAPTER_HERCULES)
        memcpy(__hercules_code_start__, __hercules_code_source__,
               (size_t)(__hercules_code_end__ - __hercules_code_start__));
    else if (profile == VIDEO_ADAPTER_TGA)
        memcpy(__tga_code_start__, __tga_code_source__,
               (size_t)(__tga_code_end__ - __tga_code_start__));
    /* Core 1 may call it as soon as it sees the profile. */
    __asm volatile ("dsb\n\tisb" ::: "memory");
}
#else
static void load_profile_code(VideoAdapterProfile profile) { (void)profile; }
#endif

void video_profile_set(VideoAdapterProfile profile)
{
    if ((unsigned)profile >= VIDEO_ADAPTER_COUNT)
        profile = VIDEO_ADAPTER_DEFAULT;
    if (profile != video_adapter_profile)
        load_profile_code(profile);
    video_adapter_profile = profile;
    video_vram_mask = video_profile_is_mcga() ? 0x0ffffu :
                      video_profile_has_256k_vram() ? 0x3ffffu : 0x1ffffu;
}
#endif

int video_profile_vga512_available(void)
{
#ifdef MURM_EXT_HOST
    return 0;
#else
#if !defined(NO_PAGING)
    if (ega128_paging_active()) return 0;
#endif
    return psram_usable_size() >= FDOS_XMS_EMB_BASE_PHYS +
           ARM_ELF_NATIVE_STACK_ARENA_SIZE + VBE_BANDED101_PSRAM;
#endif
}

uint32_t video_profile_vram_size(void)
{
    return video_vram_mask + 1u;
}

uint32_t video_profile_tail_offset(void)
{
    return video_profile_vram_size() +
           (video_profile_has_6845() ? VIDEO_PROFILE_CODE_BYTES : 0u);
}

#if !defined(NO_PAGING)
uint32_t video_profile_page_cache_size(void)
{
    switch (video_adapter_profile) {
    case VIDEO_ADAPTER_MCGA:   return 192u << 10;
    case VIDEO_ADAPTER_HERCULES:
    case VIDEO_ADAPTER_TGA:    return (128u << 10) - VIDEO_PROFILE_CODE_BYTES;
    case VIDEO_ADAPTER_EGA128:
    case VIDEO_ADAPTER_VGA128: return 128u << 10;
    case VIDEO_ADAPTER_EGA256:
    default:                   return 40u << 10;
    }
}

uint32_t video_profile_page_cache_count(void)
{
    return video_profile_page_cache_size() / EGA128_PAGE_SIZE;
}
#endif

const char *video_profile_name(void)
{
#ifdef MURM_EXT_HOST
    return "SVGA VBE 1.2 512 KB";
#endif
    switch (video_adapter_profile) {
    case VIDEO_ADAPTER_HERCULES: return "Hercules 64 KB";
    case VIDEO_ADAPTER_TGA:    return "Tandy TGA 128 KB";
    case VIDEO_ADAPTER_MCGA:   return "MCGA 64 KB";
    case VIDEO_ADAPTER_EGA128: return "EGA 128 KB";
    case VIDEO_ADAPTER_EGA256: return "EGA 256 KB";
    case VIDEO_ADAPTER_VGA128: return "VGA 128 KB";
    case VIDEO_ADAPTER_VGA512: return "VGA VBE 1.2 512 KB";
    default:                   return "VGA VBE 1.2 256 KB";
    }
}

static const struct { const char *menu, *config; } profile_names[VIDEO_ADAPTER_COUNT] = {
    [VIDEO_ADAPTER_HERCULES] = { "Hercules", "HERCULES" },
    [VIDEO_ADAPTER_TGA]    = { "Tandy TGA", "TGA"   },
    [VIDEO_ADAPTER_MCGA]   = { "MCGA 64K", "MCGA"   },
    [VIDEO_ADAPTER_EGA128] = { "EGA 128K", "EGA128" },
    [VIDEO_ADAPTER_EGA256] = { "EGA 256K", "EGA256" },
    [VIDEO_ADAPTER_VGA128] = { "VGA 128K", "VGA128" },
    [VIDEO_ADAPTER_VGA256] = { "VGA 256K", "VGA256" },
    [VIDEO_ADAPTER_VGA512] = { "VGA 512K", "VGA512" },
};

const char *video_profile_menu_name(int profile)
{
    return profile_names[(unsigned)profile < VIDEO_ADAPTER_COUNT
                         ? profile : VIDEO_ADAPTER_DEFAULT].menu;
}

const char *video_profile_config_value(int profile)
{
    return profile_names[(unsigned)profile < VIDEO_ADAPTER_COUNT
                         ? profile : VIDEO_ADAPTER_DEFAULT].config;
}

int video_profile_parse(const char *value, VideoAdapterProfile *profile)
{
    if (!value || !profile) return 0;
    if (!strcasecmp(value, "EGA")) value = "EGA128";
    else if (!strcasecmp(value, "VGA")) value = "VGA256";
    else if (!strcasecmp(value, "HGC") || !strcasecmp(value, "MDA")) value = "HERCULES";
    else if (!strcasecmp(value, "TANDY")) value = "TGA";
    for (int i = 0; i < VIDEO_ADAPTER_COUNT; ++i) {
        if (!strcasecmp(value, profile_names[i].config)) {
            *profile = (VideoAdapterProfile)i;
            return 1;
        }
    }
    return 0;
}

int video_profile_supports_mode(uint8_t mode)
{
    if (video_profile_is_hercules()) return mode == 0x07;
    if (video_profile_is_tga()) return mode <= 0x0A && mode != 0x07;
    if (mode <= 0x07) return 1;
    switch (video_adapter_profile) {
    case VIDEO_ADAPTER_MCGA:
        return mode == 0x11 || mode == 0x13;
    case VIDEO_ADAPTER_EGA128:
    case VIDEO_ADAPTER_EGA256:
        return mode >= 0x0D && mode <= 0x10;
    case VIDEO_ADAPTER_VGA128:
        return (mode >= 0x0D && mode <= 0x11) || mode == 0x13;
    default:
        return mode >= 0x0D && mode <= 0x13;
    }
}

int video_profile_for_mode(uint16_t mode)
{
#ifndef MURM_EXT_HOST
    if (mode == 0x101u)
        return !video_profile_is_vga512() && video_profile_vga512_available()
            ? VIDEO_ADAPTER_VGA512 : -1;
    if ((mode <= 0x07u || (mode >= 0x0Du && mode <= 0x13u)) &&
        !video_profile_supports_mode((uint8_t)mode))
        return VIDEO_ADAPTER_VGA256;
    if (mode >= 0x08u && mode <= 0x0Au && !video_profile_is_tga())
        return VIDEO_ADAPTER_TGA;
#endif
    (void)mode;
    return -1;
}

#if !defined(NO_PAGING)
void video_profile_configure_memory(void)
{
    extern uint8_t gfx_buffer[];
    extern uint8_t __ram_4_ext_region_start__;

    ram_pages_size = video_profile_page_cache_size();
    if (video_profile_has_256k_vram())
        ram_pages = &__ram_4_ext_region_start__;
    else
        ram_pages = gfx_buffer + video_profile_tail_offset();
}
#else
void video_profile_configure_memory(void)
{
}
#endif
