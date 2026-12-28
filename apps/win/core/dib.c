/*
 * dib.c - raster engine for 1 bpp (MSB = left) and 8 bpp surfaces.
 *
 * Every operation takes the destination area in surface coordinates and a
 * list of disjoint clip rectangles. Raster operations work bit by bit on
 * pixel values (palette indices), as on a Windows palette device; the
 * system palette is laid out so that ~index is the inverse colour.
 *
 * ROP3 bit k is the result for (P << 2) | (S << 1) | D.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include <string.h>
#include "wincore.h"
#include "past.h"

/* ---------------------------------------------------------------- ROPs */

static uint32_t rop3_generic(int rop, uint32_t p, uint32_t s, uint32_t d)
{
    uint32_t r = 0;
    for (int k = 0; k < 8; k++) {
        if (!(rop & (1 << k)))
            continue;
        r |= ((k & 4) ? p : ~p) & ((k & 2) ? s : ~s) & ((k & 1) ? d : ~d);
    }
    return r;
}

/* On as many bits as there are: four pixels of 8 bits as well. */
static inline uint32_t rop3_bits(int rop, uint32_t p, uint32_t s, uint32_t d)
{
    switch (rop) {
    case 0x00: return 0;
    case 0xFF: return 0xFFFFFFFFu;
    case 0xCC: return s;
    case 0x33: return ~s;
    case 0xF0: return p;
    case 0x0F: return ~p;
    case 0xAA: return d;
    case 0x55: return ~d;
    case 0x5A: return p ^ d;
    case 0x66: return s ^ d;
    case 0x88: return s & d;
    case 0xEE: return s | d;
    case 0xC0: return p & s;
    case 0xBB: return ~s | d;
    case 0x44: return s & ~d;
    case 0x11: return ~(s | d);
    case 0xE2: return (s & p) | (~s & d);   /* DSPDxax */
    case 0xB8: return (s & d) | (~s & p);   /* PSDPxax */
    default:   return rop3_generic(rop, p, s, d);
    }
}

static inline uint8_t rop3_px(int rop, uint8_t p, uint8_t s, uint8_t d)
{
    return (uint8_t)rop3_bits(rop, p, s, d);
}

/* ROP2 (pen P, dest D) as the equivalent ROP3 that ignores S. */
int dib_rop2_to_rop3(int rop2)
{
    int t = (rop2 - 1) & 15, r = 0;
    for (int k = 0; k < 8; k++) {
        int p = (k >> 2) & 1, d = k & 1;
        if (t & (1 << ((p << 1) | d)))
            r |= 1 << k;
    }
    return r;
}

static inline int rop_uses_dst(int rop) { return ((rop >> 1) & 0x55) != (rop & 0x55); }
static inline int rop_uses_src(int rop) { return ((rop >> 2) & 0x33) != (rop & 0x33); }
static inline int rop_uses_pat(int rop) { return ((rop >> 4) & 0x0F) != (rop & 0x0F); }

/* ---------------------------------------------------------------- pixels */

static inline uint8_t px_get(const wsurf *s, int x, int y)
{
    const uint8_t *row = s->bits + y * s->pitch;
    if (s->bpp == 8)
        return row[x];
    return (uint8_t)((row[x >> 3] >> (7 - (x & 7))) & 1);
}

static inline void px_put(wsurf *s, int x, int y, uint8_t v)
{
    uint8_t *row = s->bits + y * s->pitch;
    if (s->bpp == 8) {
        row[x] = v;
        return;
    }
    uint8_t m = (uint8_t)(0x80 >> (x & 7));
    if (v & 1)
        row[x >> 3] |= m;
    else
        row[x >> 3] &= (uint8_t)~m;
}

static inline uint8_t fill_px(const wfill *f, int x, int y, int *draw)
{
    *draw = 1;
    if (f->kind == WFILL_SOLID)
        return f->solid;
    if (f->kind == WFILL_PATTERN) {
        int i = (((y - f->org_y) & 7) << 3) | ((x - f->org_x) & 7);
        if (f->masked && !f->pat_mask[i])
            *draw = 0;
        return f->pat[i];
    }
    return 0;
}

uint8_t dib_get_pixel(const wsurf *s, int x, int y)
{
    if (x < 0 || y < 0 || x >= s->width || y >= s->height)
        return 0;
    return px_get(s, x, y);
}

/* IntersectRect, without the way there: for every glyph and line */
static inline int common(RECT *out, const RECT *a, const RECT *b)
{
    out->left = a->left > b->left ? a->left : b->left;
    out->top = a->top > b->top ? a->top : b->top;
    out->right = a->right < b->right ? a->right : b->right;
    out->bottom = a->bottom < b->bottom ? a->bottom : b->bottom;
    return out->left < out->right && out->top < out->bottom;
}

/* Surface bounds and clip list intersected with rc, one rect at a time. */
static int clip_next(const wsurf *s, const wclip *c, int *i, const RECT *rc, RECT *out)
{
    RECT surf = { 0, 0, s->width, s->height }, a;
    if (!common(&a, rc, &surf))
        return 0;
    if (!c) {
        if (*i)
            return 0;
        (*i)++;
        *out = a;
        return 1;
    }
    while (*i < c->n) {
        if (common(out, &a, &c->r[(*i)++]))
            return 1;
    }
    return 0;
}

static int clip_has(const wsurf *s, const wclip *c, int x, int y)
{
    if (x < 0 || y < 0 || x >= s->width || y >= s->height)
        return 0;
    if (!c)
        return 1;
    POINT p = { x, y };
    for (int i = 0; i < c->n; i++)
        if (PtInRect(&c->r[i], p))
            return 1;
    return 0;
}

void dib_set_pixel(wsurf *s, const wclip *c, int x, int y, uint8_t color, int rop2)
{
    if (!clip_has(s, c, x, y))
        return;
    int rop = dib_rop2_to_rop3(rop2);
    uint8_t v = rop3_px(rop, color, 0, px_get(s, x, y));
    px_put(s, x, y, s->bpp == 1 ? (v & 1) : v);
}

/* ---------------------------------------------------------------- the screen */

/* The display driver that shows each part of the screen as soon as it is
 * drawn, while its pixels are at hand. Its flush, afterwards, would read all
 * of them back from the surface in PSRAM. */
static const win_display_driver *showing;

void dib_show(const wsurf *s)
{
    const win_display_driver *d = win_sys.disp;
    showing = s == &win_sys.screen && !win_sys.screen_real && d && d->ddi_version >= 4 && d->fill && d->put ? d : NULL;
}

int dib_show_end(void)
{
    int was = showing != NULL;
    showing = NULL;
    return was;
}

/* ---------------------------------------------------------------- rows of 8 bpp */

#define PAST_WORTH 8192         /* pixels: more than stays in the cache */

/* n pixels: v[k] where the address ends in k */
static void row_fill(uint8_t *d, int n, const uint32_t v[2], int past)
{
    const uint8_t *b = (const uint8_t *)v;
    for (; n && ((uintptr_t)d & 7u); n--, d++)
        *d = b[(uintptr_t)d & 7u];
    int k = past ? (int)past_pattern(d, v, (uint32_t)n) : 0;
    for (d += k, n -= k; n >= 8; n -= 8, d += 8)
        memcpy(d, v, 8);
    for (; n; n--, d++)
        *d = b[(uintptr_t)d & 7u];
}

/* (The rows may overlap.) */
static void row_copy(uint8_t *d, const uint8_t *s, int n, int past)
{
    if (past && n >= 16 && (s + n <= d || d + n <= s)) {
        int k = (int)(-(uintptr_t)d & 7u);
        for (int i = 0; i < k; i++)
            d[i] = s[i];
        k += (int)past_copy(d + k, s + k, (uint32_t)(n - k));
        d += k;
        s += k;
        n -= k;
    }
    memmove(d, s, (size_t)n);
}

/* d = rop(p, s, d), rows that do not overlap; s NULL: the rop has no S */
static void row_rop(uint8_t *d, const uint8_t *s, int n, uint32_t p, int rop)
{
    static const uint8_t none[4];
    const int step = s ? 4 : 0;
    if (!s)
        s = none;
#define ROW(expr) \
    do { \
        for (; n >= 4; n -= 4, d += 4, s += step) { \
            uint32_t S, D; \
            memcpy(&S, s, 4); \
            memcpy(&D, d, 4); \
            D = (expr); \
            memcpy(d, &D, 4); \
        } \
    } while (0)
    switch (rop) {
    case 0x88: ROW(S & D); break;
    case 0xEE: ROW(S | D); break;
    case 0x66: ROW(S ^ D); break;
    case 0xBB: ROW(~S | D); break;
    case 0x55: ROW(~D); break;
    case 0x5A: ROW(p ^ D); break;
    default:   ROW(rop3_bits(rop, p, S, D)); break;
    }
#undef ROW
    for (int i = 0; i < n; i++)
        d[i] = rop3_px(rop, (uint8_t)p, step ? s[i] : 0, d[i]);
}

/* n pixels (at most 64) of a 1 bpp row from x on in two colours; out has
 * room for 8 more */
static void row_expand(const uint8_t *row, int x, int n, uint8_t one, uint8_t zero, uint8_t *out)
{
    const uint32_t all = zero * 0x01010101u, diff = (uint32_t)(one ^ zero) * 0x01010101u;
    static const uint32_t nibble[16] = {        /* bit 3: the first byte */
        0x00000000u, 0xFF000000u, 0x00FF0000u, 0xFFFF0000u, 0x0000FF00u, 0xFF00FF00u, 0x00FFFF00u, 0xFFFFFF00u,
        0x000000FFu, 0xFF0000FFu, 0x00FF00FFu, 0xFFFF00FFu, 0x0000FFFFu, 0xFF00FFFFu, 0x00FFFFFFu, 0xFFFFFFFFu,
    };
    const int shift = x & 7, last = (x + n - 1) >> 3;
    for (int k = x >> 3; n > 0; k++, n -= 8, out += 8) {
        unsigned b = (unsigned)row[k] << 8 | (shift && k < last ? row[k + 1] : 0u);
        b = b >> (8 - shift) & 0xFFu;
        const uint32_t v[2] = { (nibble[b >> 4] & diff) ^ all, (nibble[b & 15u] & diff) ^ all };
        memcpy(out, v, 8);
    }
}

/* ---------------------------------------------------------------- fills */

static void fill_span(wsurf *s, int y, int x0, int x1, const wfill *f, int rop)
{
    if (x0 >= x1)
        return;
    int up = rop_uses_pat(rop), ud = rop_uses_dst(rop);
    int solid = !up || (f->kind == WFILL_SOLID);
    uint8_t p = up && f->kind == WFILL_SOLID ? f->solid : 0;

    if (s->bpp == 8 && solid) {
        uint8_t *row = s->bits + y * s->pitch + x0;
        if (!ud)
            memset(row, rop3_px(rop, p, 0, 0), (size_t)(x1 - x0));
        else
            row_rop(row, NULL, x1 - x0, p * 0x01010101u, rop);
        return;
    }
    for (int x = x0; x < x1; x++) {
        int draw = 1;
        uint8_t pv = up ? fill_px(f, x, y, &draw) : 0;
        if (!draw)
            continue;
        uint8_t d = ud ? px_get(s, x, y) : 0;
        uint8_t v = rop3_px(rop, pv, 0, d);
        px_put(s, x, y, v);
    }
}

void dib_fill_rect(wsurf *s, const wclip *c, const RECT *rc, const wfill *f, int rop3)
{
    static const wfill none = { WFILL_NONE };
    if (!f)
        f = &none;
    if (f->kind == WFILL_NONE && rop_uses_pat(rop3))
        return;
    /* what is there does not matter: one colour, or 8 pixels over and over */
    int up = rop_uses_pat(rop3);
    int whole = s->bpp == 8 && !rop_uses_dst(rop3) &&
                (!up || f->kind == WFILL_SOLID || (f->kind == WFILL_PATTERN && !f->masked));
    int one = !up || f->kind == WFILL_SOLID;
    uint8_t v = whole && one ? rop3_px(rop3, up ? f->solid : 0, 0, 0) : 0;
    RECT r;
    int i = 0;
    while (clip_next(s, c, &i, rc, &r)) {
        int past = showing || (r.right - r.left) * (r.bottom - r.top) >= PAST_WORTH;
        uint32_t w[2] = { v * 0x01010101u, v * 0x01010101u };
        for (int y = r.top; y < r.bottom; y++) {
            uint8_t *row = s->bits + y * s->pitch;
            if (whole) {
                if (!one)
                    for (int x = 0; x < 8; x++) {
                        int draw;
                        ((uint8_t *)w)[(uintptr_t)(row + x) & 7u] = rop3_px(rop3, fill_px(f, x, y, &draw), 0, 0);
                    }
                row_fill(row + r.left, r.right - r.left, w, past);
            } else {
                fill_span(s, y, r.left, r.right, f, rop3);
            }
            if (showing && !(whole && one))
                showing->put(r.left, y, r.right - r.left, row + r.left);
        }
        if (showing && whole && one)
            showing->fill(r.left, r.top, r.right, r.bottom, v);
    }
}

void dib_hline(wsurf *s, const wclip *c, int x0, int x1, int y, uint8_t color, int rop2)
{
    if (x0 > x1) { int t = x0; x0 = x1; x1 = t; }
    RECT rc = { x0, y, x1, y + 1 }, r;
    wfill f;
    f.kind = WFILL_SOLID;
    f.solid = color;
    int rop = dib_rop2_to_rop3(rop2), i = 0;
    while (clip_next(s, c, &i, &rc, &r))
        fill_span(s, y, r.left, r.right, &f, rop);
}

/* ---------------------------------------------------------------- lines */

/* On/off run lengths in pixels for PS_DASH..PS_DASHDOTDOT. */
static const uint8_t line_styles[4][6] = {
    { 18, 6, 0 },
    { 3, 3, 0 },
    { 9, 6, 3, 6, 0 },
    { 9, 3, 3, 3, 3, 3 },
};

void dib_line(wsurf *s, const wclip *c, int x0, int y0, int x1, int y1,
              uint8_t color, int rop2, int style, int skip_last)
{
    if (style == PS_NULL)
        return;
    int rop = dib_rop2_to_rop3(rop2);
    int mono = s->bpp == 1;

    /* Pick the clip rects that can contain any part of the line. */
    RECT bb = { x0 < x1 ? x0 : x1, y0 < y1 ? y0 : y1,
                (x0 > x1 ? x0 : x1) + 1, (y0 > y1 ? y0 : y1) + 1 };
    RECT local[16];
    wclip lc = { local, 0 };
    const wclip *cc = c;
    if (c && c->n <= 16) {
        for (int i = 0; i < c->n; i++)
            if (IntersectRect(&local[lc.n], &c->r[i], &bb))
                lc.n++;
        if (!lc.n)
            return;
        cc = &lc;
    }

    const uint8_t *pat = (style >= PS_DASH && style <= PS_DASHDOTDOT) ? line_styles[style - 1] : NULL;
    int seg = 0, left = pat ? pat[0] : 0;

    int dx = x1 - x0, dy = y1 - y0;
    int sx = dx < 0 ? -1 : 1, sy = dy < 0 ? -1 : 1;
    dx = dx < 0 ? -dx : dx;
    dy = dy < 0 ? -dy : dy;
    int steps = dx > dy ? dx : dy;
    if (!skip_last)
        steps++;
    int err = (dx > dy ? dx : -dy) / 2;
    int x = x0, y = y0;
    for (int n = 0; n < steps; n++) {
        int on = !pat || !(seg & 1);
        if (on && clip_has(s, cc, x, y)) {
            uint8_t v = rop3_px(rop, color, 0, px_get(s, x, y));
            px_put(s, x, y, mono ? (v & 1) : v);
        }
        if (pat && --left <= 0) {
            seg++;
            if (seg >= 6 || !pat[seg])
                seg = 0;
            left = pat[seg];
        }
        int e2 = err;
        if (e2 > -dx) { err -= dy; x += sx; }
        if (e2 < dy) { err += dx; y += sy; }
    }
}

/* ---------------------------------------------------------------- blits */

typedef struct {
    const wsurf *s;
    int conv;          /* 0 same depth, 1 mono->color, 2 color->mono */
    uint8_t fg, bk;
} srcmap;

/* A large blit takes a good part of the time a screen is shown for, some
 * raster operations several times that: the pointer goes on meanwhile (it
 * is not drawn over what the blit changes, cursor_exclude). */
static inline void pointer_time(int row)
{
    if (!(row & 15))
        (void)win_busy();
}

static inline uint8_t src_px(const srcmap *m, int x, int y)
{
    uint8_t v = px_get(m->s, x, y);
    switch (m->conv) {
    case 1: return v ? m->bk : m->fg;
    case 2: return v == m->bk ? 1 : 0;
    default: return v;
    }
}

static void blit_span(wsurf *d, int y, int x0, int x1, const srcmap *m, int ox, int oy,
                      const wfill *pat, int rop, int backwards, int past)
{
    int up = rop_uses_pat(rop), ud = rop_uses_dst(rop), us = rop_uses_src(rop);
    int mono = d->bpp == 1;
    int same_row = !oy && m->s->bits == d->bits;
    uint8_t *row = d->bits + y * d->pitch + x0;

    if (d->bpp == 8 && m->conv != 2 && (!same_row || rop == 0xCC) && (!up || pat->kind == WFILL_SOLID)) {
        const uint8_t *src = m->s->bits + (y + oy) * m->s->pitch;
        const uint32_t p = up ? pat->solid * 0x01010101u : 0u;
        if (!m->conv) {
            src += x0 + ox;
            if (rop == 0xCC)
                row_copy(row, src, x1 - x0, past);
            else
                row_rop(row, src, x1 - x0, p, rop);
            if (showing)
                showing->put(x0, y, x1 - x0, rop == 0xCC && !same_row ? src : row);
            return;
        }
        for (int n; x0 < x1; x0 += n, row += n) {       /* (to whole groups of 8 on the screen) */
            uint8_t px[64 + 8];
            n = 64 - (x0 & 7);
            if (n > x1 - x0)
                n = x1 - x0;
            row_expand(src, x0 + ox, n, m->bk, m->fg, px);
            if (rop == 0xCC)
                row_copy(row, px, n, past);
            else
                row_rop(row, px, n, p, rop);
            if (showing)
                showing->put(x0, y, n, rop == 0xCC ? px : row);
        }
        return;
    }
    int step = backwards ? -1 : 1;
    int xs = backwards ? x1 - 1 : x0, xe = backwards ? x0 - 1 : x1;
    for (int x = xs; x != xe; x += step) {
        int draw = 1;
        uint8_t pv = up ? fill_px(pat, x, y, &draw) : 0;
        if (!draw)
            continue;
        uint8_t sv = us ? src_px(m, x + ox, y + oy) : 0;
        uint8_t dv = ud ? px_get(d, x, y) : 0;
        uint8_t v = rop3_px(rop, pv, sv, dv);
        px_put(d, x, y, mono ? (v & 1) : v);
    }
    if (showing)
        showing->put(x0, y, x1 - x0, row);
}

void dib_blit(wsurf *d, const wclip *c, int dx, int dy, int w, int h,
              const wsurf *s, int sx, int sy, const wfill *pat, int rop3,
              uint8_t fg, uint8_t bk)
{
    static const wfill none = { WFILL_NONE };
    if (!pat)
        pat = &none;
    if (pat->kind == WFILL_NONE && rop_uses_pat(rop3))
        return;
    if (!s || !rop_uses_src(rop3)) {
        RECT rc = { dx, dy, dx + w, dy + h };
        dib_fill_rect(d, c, &rc, pat, rop3);
        return;
    }

    /* Clip the source rectangle to the source surface first. */
    if (sx < 0) { dx -= sx; w += sx; sx = 0; }
    if (sy < 0) { dy -= sy; h += sy; sy = 0; }
    if (sx + w > s->width) w = s->width - sx;
    if (sy + h > s->height) h = s->height - sy;
    if (w <= 0 || h <= 0)
        return;

    srcmap m = { s, 0, fg, bk };
    if (s->bpp == 1 && d->bpp == 8)
        m.conv = 1;
    else if (s->bpp == 8 && d->bpp == 1)
        m.conv = 2;

    int ox = sx - dx, oy = sy - dy;
    RECT rc = { dx, dy, dx + w, dy + h }, r;
    int same = s->bits == d->bits;
    int past = showing || w * h >= PAST_WORTH;

    if (!same) {
        int i = 0;
        while (clip_next(d, c, &i, &rc, &r))
            for (int y = r.top; y < r.bottom; y++) {
                pointer_time(y);
                blit_span(d, y, r.left, r.right, &m, ox, oy, pat, rop3, 0, past);
            }
        return;
    }

    /* Same surface: walk rows in the direction that never reads a pixel
     * already written, and the spans of one row from the far side. */
    RECT parts[64];
    int n = 0, i = 0;
    while (n < 64 && clip_next(d, c, &i, &rc, &parts[n]))
        n++;
    int bottom_up = oy < 0, right_left = oy == 0 && ox < 0;
    for (int k = 0; k < n; k++)             /* sort by left edge */
        for (int j = k + 1; j < n; j++)
            if (right_left ? parts[j].left > parts[k].left : parts[j].left < parts[k].left) {
                RECT t = parts[k]; parts[k] = parts[j]; parts[j] = t;
            }
    for (int yy = 0; yy < h; yy++) {
        int y = bottom_up ? dy + h - 1 - yy : dy + yy;
        pointer_time(yy);
        for (int k = 0; k < n; k++) {
            if (y < parts[k].top || y >= parts[k].bottom)
                continue;
            blit_span(d, y, parts[k].left, parts[k].right, &m, ox, oy, pat, rop3, right_left, past);
        }
    }
}

void dib_stretch(wsurf *d, const wclip *c, int dx, int dy, int dw, int dh,
                 const wsurf *s, int sx, int sy, int sw, int sh,
                 const wfill *pat, int rop3, uint8_t fg, uint8_t bk)
{
    if (dw == sw && dh == sh) {
        dib_blit(d, c, dx, dy, dw, dh, s, sx, sy, pat, rop3, fg, bk);
        return;
    }
    static const wfill none = { WFILL_NONE };
    if (!pat)
        pat = &none;
    if (!dw || !dh || !sw || !sh || (pat->kind == WFILL_NONE && rop_uses_pat(rop3)))
        return;
    /* Mirroring: negative extents flip. */
    int fx = 0, fy = 0;
    if (dw < 0) { dx += dw + 1; dw = -dw; fx ^= 1; }
    if (dh < 0) { dy += dh + 1; dh = -dh; fy ^= 1; }
    if (sw < 0) { sx += sw + 1; sw = -sw; fx ^= 1; }
    if (sh < 0) { sy += sh + 1; sh = -sh; fy ^= 1; }

    srcmap m = { s, 0, fg, bk };
    if (s->bpp == 1 && d->bpp == 8)
        m.conv = 1;
    else if (s->bpp == 8 && d->bpp == 1)
        m.conv = 2;
    int up = rop_uses_pat(rop3), ud = rop_uses_dst(rop3), mono = d->bpp == 1;

    RECT rc = { dx, dy, dx + dw, dy + dh }, r;
    int i = 0;
    while (clip_next(d, c, &i, &rc, &r)) {
        for (int y = r.top; y < r.bottom; y++) {
            pointer_time(y);
            int ry = y - dy;
            int syy = sy + (int)(((long)(fy ? dh - 1 - ry : ry) * sh) / dh);
            if (syy < 0 || syy >= s->height)
                continue;
            for (int x = r.left; x < r.right; x++) {
                int rx = x - dx;
                int sxx = sx + (int)(((long)(fx ? dw - 1 - rx : rx) * sw) / dw);
                if (sxx < 0 || sxx >= s->width)
                    continue;
                int draw = 1;
                uint8_t pv = up ? fill_px(pat, x, y, &draw) : 0;
                if (!draw)
                    continue;
                uint8_t v = rop3_px(rop3, pv, src_px(&m, sxx, syy), ud ? px_get(d, x, y) : 0);
                px_put(d, x, y, mono ? (v & 1) : v);
            }
            if (showing)
                showing->put(r.left, y, r.right - r.left, d->bits + y * d->pitch + r.left);
        }
    }
}

/* ---------------------------------------------------------------- glyphs */

/* A glyph of w x h pixels, its bytes (the leftmost pixel bit 7) next apart
 * in a row, the rows pitch, each pixel scale x scale on the surface, at
 * (x, y); slanted (base >
 * y: italic) the rows above the base line moved right a pixel for every
 * three up, those below it left. */
void dib_glyph(wsurf *s, const wclip *c, int x, int y, const uint8_t *rows, int pitch, int next,
               int w, int h, int scale, int base, uint8_t color)
{
    int W = w * scale, H = h * scale, lean = base > y ? H / 3 + 1 : 0;
    RECT rc = { x - lean, y, x + W + lean, y + H }, r;
    int i = 0;
    uint8_t v = s->bpp == 1 ? (color & 1) : color;
    while (clip_next(s, c, &i, &rc, &r)) {
        for (int yy = r.top; yy < r.bottom; yy++) {
            const uint8_t *row = rows + (yy - y) / scale * pitch;
            int shift = lean ? (base - yy) / 3 : 0;
            if (scale == 1 && s->bpp == 8) {    /* its bits, not all pixels of the cell */
                uint8_t *px = s->bits + yy * s->pitch + x + shift;
                int from = r.left - x - shift, to = r.right - x - shift;
                if (from < 0) from = 0;
                if (to > w) to = w;
                for (int k = from >> 3; k << 3 < to; k++) {
                    unsigned b = row[k * next];
                    if (from > k << 3) b &= 0xFFu >> (from & 7);
                    if (to < (k + 1) << 3) b &= 0xFF00u >> (to & 7);
                    for (b <<= 24; b; b &= 0x7FFFFFFFu >> __builtin_clz(b))
                        px[(k << 3) + __builtin_clz(b)] = v;
                }
                continue;
            }
            for (int xx = r.left; xx < r.right; xx++) {
                int sx = xx - x - shift;
                if (sx < 0 || sx >= W)
                    continue;
                sx /= scale;
                if (row[(sx >> 3) * next] & (0x80u >> (sx & 7)))
                    px_put(s, xx, yy, v);
            }
        }
    }
}

void dib_glyph8(wsurf *s, const wclip *c, int x, int y, const uint8_t *rows,
                int h, int w, int skip_left, uint8_t color, int bold)
{
    RECT rc = { x, y, x + w + (bold ? 1 : 0), y + h }, r;
    int i = 0;
    uint8_t v = s->bpp == 1 ? (color & 1) : color;
    while (clip_next(s, c, &i, &rc, &r)) {
        for (int yy = r.top; yy < r.bottom; yy++) {
            unsigned bits = (unsigned)(rows[yy - y] >> skip_left) & ((1u << w) - 1u);
            if (bold)
                bits |= bits << 1;
            if (r.left > x)
                bits &= ~0u << (r.left - x);
            if (r.right - x < 32)
                bits &= (1u << (r.right - x)) - 1u;
            if (!bits)
                continue;
            if (s->bpp == 8) {
                uint8_t *px = s->bits + yy * s->pitch + x;
                for (; bits; bits &= bits - 1u)
                    px[__builtin_ctz(bits)] = v;
                continue;
            }
            for (int xx = r.left; xx < r.right; xx++)
                if (bits & (1u << (xx - x)))
                    px_put(s, xx, yy, v);
        }
    }
}
