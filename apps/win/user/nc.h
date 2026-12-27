/*
 * nc.h - the parts of a window's frame (nc.c), for what paints them as
 * Windows 95 does (nc95.c).
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#ifndef MURM_NC_H
#define MURM_NC_H

#include "user.h"

/* Rectangles in window coordinates (relative to w->rc). */
typedef struct {
    int  f;                 /* frame width */
    RECT caption;           /* caption bar, empty if none */
    RECT sysbox, minbox, maxbox;
    RECT closebox;          /* the Windows 95 look only */
    RECT menu;              /* menu bar, black line below it */
    RECT vbar, hbar, corner;
} ncgeo;

/* Scroll bar parts in window coordinates. */
typedef struct {
    RECT bar, up, down, track, thumb;
    int  vert, len, tpos;
    int  tlen;              /* the thumb's length */
} sbgeo;

/* nc95.c */
void user_caption95(HDC dc, wwnd *w, const ncgeo *g, int pressed);
void user_frame95(HDC dc, wwnd *w, const ncgeo *g);
void user_scrollbar95(HDC dc, const sbgeo *s, int pressed_part, UINT off);
void user_caption_boxes95(const wwnd *w, ncgeo *g);

#endif /* MURM_NC_H */
