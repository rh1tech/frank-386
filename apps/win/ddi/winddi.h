/*
 * winddi.h - driver interface of the native Windows core.
 *
 * The core (KERNEL/GDI/USER) knows nothing about video modes or input
 * hardware. A display driver hands it a framebuffer described as a DIB
 * surface (pointer, size, pitch, bits per pixel) and takes palette and
 * cursor requests; an input driver feeds keyboard and mouse events and the
 * time base. Drivers are tables of functions selected by name, so a mode or
 * device change is a driver change, not a core change.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#ifndef MURM_WINDDI_H
#define MURM_WINDDI_H

#include <stdint.h>

/* 2 added description and colors to the display driver,
 * 3 track to the input driver, 4 fill and put to the display driver */
#define WINDDI_VERSION 4

/* A framebuffer or memory bitmap. bpp: 1 (MSB = leftmost pixel) or 8
 * (palette index). pitch is in bytes. */
typedef struct win_surface {
    uint8_t *bits;
    int      width, height;
    int      pitch;
    int      bpp;
} win_surface;

typedef struct win_display_driver {
    uint32_t    ddi_version;          /* WINDDI_VERSION */
    const char *name;                 /* e.g. "VBE8" */

    /* Switch the display on. want_* are hints (0 = driver default).
     * Returns 0 on success; the surface is valid afterwards. */
    int  (*enable)(int want_w, int want_h, int want_bpp);
    /* Back to the mode the display had before enable(). */
    void (*disable)(void);
    /* The visible framebuffer. */
    const win_surface *(*surface)(void);
    /* Hardware palette, 8 bits per component, rgb[3 * count]. */
    void (*set_palette)(int first, int count, const uint8_t *rgb);
    /* Called after the core changed pixels inside the rectangle
     * (right/bottom exclusive). Drivers that scan the framebuffer directly
     * ignore it; a shadow-buffer driver copies the area out. */
    void (*flush)(int left, int top, int right, int bottom);
    /* version 2 */
    const char *description;          /* e.g. "VGA 800x600 16 colours" */
    int         colors;               /* colours the device shows (16, 256) */
    /* version 4, both or none: what the core has just written into the
     * surface, inside of it, to be shown as by flush. A rectangle of one
     * colour, and n pixels from (x, y) on, which are at px, too. A driver
     * with a shadow copy need not read that back from its slow memory. */
    void (*fill)(int left, int top, int right, int bottom, uint8_t color);
    void (*put)(int x, int y, int n, const uint8_t *px);
} win_display_driver;

/* Key and mouse events go into the core through these calls. */
void win_ddi_key_event(int vk, int scancode, int down);
/* Absolute position in screen pixels; buttons: bit0 left, bit1 right,
 * bit2 middle. */
void win_ddi_mouse_event(int x, int y, unsigned buttons);
/* The cursor where the mouse is now, nothing else: no message, the
 * windows learn of the move at the next win_ddi_mouse_event. */
void win_ddi_mouse_track(int x, int y);

typedef struct win_input_driver {
    uint32_t    ddi_version;
    const char *name;
    int      (*enable)(int screen_w, int screen_h);
    void     (*disable)(void);
    /* Collect pending device events and pass them to win_ddi_*_event(). */
    void     (*poll)(void);
    /* Milliseconds since some fixed point, as they pass also between the
     * calls of poll, idle and track: the core times its busy work by them.
     * Asked often: cheap. */
    uint32_t (*ticks_ms)(void);
    /* Nothing to do: give the platform a service point (may sleep). */
    void     (*idle)(void);
    /* version 3: the core is busy (loading a program, a long run of
     * calls): only the mouse's position, to win_ddi_mouse_track(), and the
     * time (ticks_ms) brought up to date; keys and buttons wait for poll.
     * NULL: the cursor stays until the next poll. */
    void     (*track)(void);
} win_input_driver;

/* A sound device of one voice (the PC speaker): a tone of hz, 0 for
 * silence; the core times the notes. */
typedef struct win_sound_driver {
    uint32_t    ddi_version;
    const char *name;
    int      (*enable)(void);           /* 0 if it is there */
    void     (*disable)(void);          /* silent again */
    void     (*tone)(unsigned hz);
} win_sound_driver;

/* Driver registry: drivers register themselves, the core picks them by
 * name (from configuration) or takes the first one. */
void win_register_display_driver(const win_display_driver *drv);
void win_register_input_driver(const win_input_driver *drv);
void win_register_sound_driver(const win_sound_driver *drv);

#endif /* MURM_WINDDI_H */
