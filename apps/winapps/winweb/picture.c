/*
 * picture.c - GIF, PNG and JPEG for WINWEB.EXE.
 *
 * Each reader gives rows of 24-bit colours from the first to the last. They
 * are made smaller on the way, if the page wants that, and kept in 8 bits a
 * pixel: the 6 x 6 x 6 cube and greys in a palette, or the display's 16
 * colours, dithered both.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "winweb.h"

#define MAX_SIDE    16000
#define MAX_PIXELS  40000000u
#define STRIDE(p)   (((uint32_t)(p)->bits_w + 3) & ~3u)     /* the rows of a DIB */

/* ------------------------------------------------------------ the colours */

#define CUBE        216
#define GREYS       15          /* between those of the cube */
#define OWN         13          /* the rest, without those that Windows has: colours of the page */

static struct {
    HPALETTE palette;
    bool sixteen;
    COLORREF own[OWN];
    int own_count;
    uint8_t nearest[4096];      /* of the 16 colours, for 4 bits of each part */
    struct {
        BITMAPINFOHEADER head;
        union { WORD index[256]; RGBQUAD rgb[256]; } c;
    } info;
} colours;

static void colour_of(int i, uint8_t rgb[3])
{
    static const uint8_t vga[16][3] = {
        { 0, 0, 0 }, { 128, 0, 0 }, { 0, 128, 0 }, { 128, 128, 0 }, { 0, 0, 128 },
        { 128, 0, 128 }, { 0, 128, 128 }, { 128, 128, 128 }, { 192, 192, 192 }, { 255, 0, 0 },
        { 0, 255, 0 }, { 255, 255, 0 }, { 0, 0, 255 }, { 255, 0, 255 }, { 0, 255, 255 },
        { 255, 255, 255 }
    };
    if (colours.sixteen) {
        memcpy(rgb, vga[i & 15], 3);
    } else if (i < CUBE) {
        rgb[0] = (uint8_t)(i / 36 * 51);
        rgb[1] = (uint8_t)(i / 6 % 6 * 51);
        rgb[2] = (uint8_t)(i % 6 * 51);
    } else {
        i -= CUBE;                      /* 1, 2, 3, 5, 6, 7, 9 ... of 20 */
        rgb[0] = rgb[1] = rgb[2] = (uint8_t)((i + i / 3 + 1) * 255 / 20);
    }
}

void colours_make(HDC dc)
{
    BITMAPINFOHEADER *h = &colours.info.head;
    const bool palette = (GetDeviceCaps(dc, RASTERCAPS) & RC_PALETTE) != 0;
    colours.sixteen = !palette && GetDeviceCaps(dc, BITSPIXEL) * GetDeviceCaps(dc, PLANES) <= 4;
    memset(h, 0, sizeof(*h));
    h->biSize = sizeof(*h);
    h->biPlanes = 1;
    h->biBitCount = 8;
    if (palette && !colours.palette) {
        LOGPALETTE *lp = (LOGPALETTE *)malloc(sizeof(LOGPALETTE) + (CUBE + GREYS + OWN) * sizeof(PALETTEENTRY));
        if (lp) {
            lp->palVersion = 0x300;
            lp->palNumEntries = CUBE + GREYS + OWN;
            for (int i = 0; i < CUBE + GREYS + OWN; i++) {
                uint8_t rgb[3];
                colour_of(i < CUBE + GREYS ? i : 0, rgb);       /* black takes no place */
                lp->palPalEntry[i].peRed = rgb[0];
                lp->palPalEntry[i].peGreen = rgb[1];
                lp->palPalEntry[i].peBlue = rgb[2];
                lp->palPalEntry[i].peFlags = 0;
            }
            colours.palette = CreatePalette(lp);
            free(lp);
        }
    }
    for (int i = 0; i < 256; i++) {
        uint8_t rgb[3] = { 0, 0, 0 };
        if (colours.palette) {
            colours.info.c.index[i] = (WORD)i;
            continue;
        }
        if (i < (colours.sixteen ? 16 : CUBE + GREYS))
            colour_of(i, rgb);
        colours.info.c.rgb[i].rgbRed = rgb[0];
        colours.info.c.rgb[i].rgbGreen = rgb[1];
        colours.info.c.rgb[i].rgbBlue = rgb[2];
        colours.info.c.rgb[i].rgbReserved = 0;
    }
    if (colours.sixteen)
        for (int i = 0; i < 4096; i++) {
            const int r = (i >> 8) * 17, g = (i >> 4 & 15) * 17, b = (i & 15) * 17;
            int best = 0x7fffffff;
            for (int k = 0; k < 16; k++) {
                uint8_t c[3];
                colour_of(k, c);
                const int d = (r - c[0]) * (r - c[0]) * 3 + (g - c[1]) * (g - c[1]) * 6 +
                              (b - c[2]) * (b - c[2]);
                if (d < best) {
                    best = d;
                    colours.nearest[i] = (uint8_t)k;
                }
            }
        }
}

HPALETTE colours_palette(void) { return colours.palette; }

/* How far away the nearest colour is that is always there: 0..255 */
int colours_miss(COLORREF c)
{
    const int rgb[3] = { GetRValue(c), GetGValue(c), GetBValue(c) };
    int cube = 0, grey = 0;
    if (!colours.palette)
        return 0;
    const int v = ((rgb[0] * 3 + rgb[1] * 6 + rgb[2] + 5) / 10 * 20 + 127) / 255 * 255 / 20;
    for (int i = 0; i < 3; i++) {
        const int d = abs(rgb[i] - (rgb[i] + 25) / 51 * 51), e = abs(rgb[i] - v);
        cube = d > cube ? d : cube;
        grey = e > grey ? e : grey;
    }
    return cube < grey ? cube : grey;
}

/* The page wants these, the most important one first. True: there are others
 * now, and what is on the screen has to be drawn again. */
bool colours_own(const COLORREF *want, int n)
{
    bool keep[OWN] = { false }, others = false;
    if (!colours.palette)
        return false;
    n = n > OWN ? OWN : n;
    for (int i = 0; i < n; i++)
        for (int k = 0; k < colours.own_count; k++)
            keep[k] = keep[k] || colours.own[k] == want[i];
    for (int i = 0; i < n; i++) {
        int k = 0;
        while (k < colours.own_count && colours.own[k] != want[i])
            k++;
        if (k < colours.own_count)
            continue;
        for (k = 0; k < colours.own_count && keep[k]; k++) {}
        if (k == colours.own_count && k < OWN)
            colours.own_count++;
        if (k == OWN)
            break;
        const PALETTEENTRY e = { GetRValue(want[i]), GetGValue(want[i]), GetBValue(want[i]), 0 };
        SetPaletteEntries(colours.palette, (UINT)(CUBE + GREYS + k), 1, &e);
        colours.own[k] = want[i];
        keep[k] = others = true;
    }
    return others;
}

/* How much is added to a pixel by where it is: 0..63 */
static const uint8_t bayer[8][8] = {
    { 0, 32, 8, 40, 2, 34, 10, 42 }, { 48, 16, 56, 24, 50, 18, 58, 26 },
    { 12, 44, 4, 36, 14, 46, 6, 38 }, { 60, 28, 52, 20, 62, 30, 54, 22 },
    { 3, 35, 11, 43, 1, 33, 9, 41 }, { 51, 19, 59, 27, 49, 17, 57, 25 },
    { 15, 47, 7, 39, 13, 45, 5, 37 }, { 63, 31, 55, 23, 61, 29, 53, 21 }
};

/* No eye sees the colour in it, but dots of other colours would be seen */
static bool nearly_grey(int r, int g, int b)
{
    return abs(r - g) <= 6 && abs(g - b) <= 6 && abs(r - b) <= 6;
}

/* What fills an area in the colour c best: of all colours, the nearest to a
 * light grey is the cream one that Windows has. */
COLORREF colours_solid(COLORREF c)
{
    const int r = GetRValue(c), g = GetGValue(c), b = GetBValue(c);
    if (!colours.palette || (r == g && g == b) || !nearly_grey(r, g, b))
        return c;
    for (int i = 0; i < colours.own_count; i++)
        if (colours.own[i] == c)
            return c;
    const int v = ((r * 3 + g * 6 + b + 5) / 10 * 20 + 127) / 255 * 255 / 20;
    return RGB(v, v, v);
}

/* a row of colours, dithered */
static void to_indices(uint8_t *to, const uint8_t *rgb, int n, int y)
{
    const uint8_t *const level = bayer[y & 7];
    for (int x = 0; x < n; x++, rgb += 3) {
        const int d = level[x & 7];
        if (colours.sixteen) {
            /* half a step of the 4 levels 0, 128, 192, 255 up or down */
            int v = 0;
            for (int k = 0; k < 3; k++) {
                int c = rgb[k] + d - 32;
                c = c < 0 ? 0 : c > 255 ? 255 : c;
                v = v << 4 | c >> 4;
            }
            to[x] = colours.nearest[v];
        } else if (nearly_grey(rgb[0], rgb[1], rgb[2])) {
            const int g = (rgb[1] * 1286 + d * 256) >> 14;     /* 0..20 */
            to[x] = (uint8_t)(g % 4 ? CUBE + g / 4 * 3 + g % 4 - 1 : g / 4 * 43);
        } else {
            const int r = (rgb[0] * 1286 + d * 1024) >> 16, g = (rgb[1] * 1286 + d * 1024) >> 16,
                      b = (rgb[2] * 1286 + d * 1024) >> 16;     /* 0..5 */
            to[x] = (uint8_t)(r * 36 + g * 6 + b);
        }
    }
}

/* ------------------------------------------------- from rows to a picture */

typedef struct rows {
    picture *p;
    int w, h;                   /* of the rows that come */
    int y, out;
    uint32_t *sum;              /* of the pixels that become one: red, green, blue, how opaque */
    uint16_t *count;            /* how many, of a row */
    uint8_t *line;
    int rows_in_sum;
} rows;

/* The size to keep: the page's or its own, and never larger than that */
static void kept_size(const picture *p, int w, int h, int *to_w, int *to_h)
{
    int64_t x = p->want_w, y = p->want_h;
    if (x <= 0 && y <= 0) {
        x = w;
        y = h;
    } else if (p->fit && x > 0 && y > 0) {
        const bool wide = y * w > x * h;        /* as high as that, it is wider */
        if (wide == (p->fit == FIT_COVER))
            x = y * w / h;
        else
            y = x * h / w;
    } else if (y <= 0) {
        y = x * h / w;
    } else if (x <= 0) {
        x = y * w / h;
    }
    if (p->most_w > 0 && x > p->most_w && !p->fit) {
        y = y * p->most_w / x;
        x = p->most_w;
    }
    *to_w = x < 1 ? 1 : x < w ? (int)x : w;
    *to_h = y < 1 ? 1 : y < h ? (int)y : h;
}

static bool rows_open(rows *r, picture *p, int w, int h)
{
    memset(r, 0, sizeof(*r));
    if (w <= 0 || h <= 0)
        return false;
    r->p = p;
    r->w = w;
    r->h = h;
    kept_size(p, w, h, &p->bits_w, &p->bits_h);
    p->bits = (uint8_t *)calloc(STRIDE(p), (uint32_t)p->bits_h);
    r->sum = (uint32_t *)calloc((uint32_t)p->bits_w * 4, sizeof(uint32_t));
    r->count = (uint16_t *)calloc((uint32_t)p->bits_w, sizeof(uint16_t));
    r->line = (uint8_t *)malloc((uint32_t)p->bits_w * 3);
    if (!p->bits || !r->sum || !r->count || !r->line)
        return false;
    uint8_t under[3] = { GetRValue(p->under), GetGValue(p->under), GetBValue(p->under) };
    for (int x = 0; x < p->bits_w; x++)
        memcpy(r->line + x * 3, under, 3);
    for (int y = 0; y < p->bits_h; y++)         /* until it is there */
        to_indices(p->bits + (p->bits_h - 1 - y) * STRIDE(p), r->line, p->bits_w, y);
    for (int x = 0; x < w; x++)
        r->count[x * p->bits_w / w]++;
    return true;
}

static void rows_close(rows *r)
{
    free(r->sum);
    free(r->count);
    free(r->line);
}

#define MASK_STRIDE(p)  ((((uint32_t)(p)->bits_w + 31) >> 5) * 4)

/* Pixels of the row y from the top that one can see through. The mask is made
 * when there is one. */
static void see_through(picture *p, int x, int y)
{
    if (!p->mask && !(p->mask = (uint8_t *)calloc(MASK_STRIDE(p), (uint32_t)p->bits_h)))
        return;
    p->mask[(uint32_t)(p->bits_h - 1 - y) * MASK_STRIDE(p) + (x >> 3)] |= (uint8_t)(0x80 >> (x & 7));
    p->bits[(uint32_t)(p->bits_h - 1 - y) * STRIDE(p) + x] = 0;    /* black */
}

#define CLEAR   40              /* of 255: less than that is nothing at all */

/* opaque: 0..255 for each, or NULL; the colours are mixed with what is behind */
static void rows_put(rows *r, const uint8_t *rgb, const uint8_t *opaque)
{
    picture *p = r->p;
    const uint8_t *from = rgb;
    if (r->y >= r->h)
        return;
    const int y = r->y++;
    const bool same = p->bits_w == r->w && p->bits_h == r->h;
    if (!same) {
        uint32_t *s = r->sum;
        int at = 0;
        for (int x = 0; x < p->bits_w; x++, s += 4)
            for (int n = r->count[x]; n; n--, at++, rgb += 3) {
                s[0] += rgb[0];
                s[1] += rgb[1];
                s[2] += rgb[2];
                s[3] += opaque ? opaque[at] : 255;
            }
        r->rows_in_sum++;
        if (r->y < r->h && (int)((uint32_t)r->y * p->bits_h / r->h) == r->out)
            return;
        s = r->sum;
        for (int x = 0; x < p->bits_w; x++, s += 4) {
            const uint32_t n = (uint32_t)r->count[x] * r->rows_in_sum;
            for (int k = 0; k < 3; k++)
                r->line[x * 3 + k] = (uint8_t)((s[k] + n / 2) / n);
        }
        from = r->line;
    } else {
        r->out = y;
    }
    if (r->out < p->bits_h) {
        to_indices(p->bits + (p->bits_h - 1 - r->out) * STRIDE(p), from, p->bits_w, r->out);
        for (int x = 0; x < p->bits_w; x++)
            if (same ? opaque && opaque[x] < CLEAR :
                r->sum[x * 4 + 3] < (uint32_t)CLEAR * r->count[x] * r->rows_in_sum)
                see_through(p, x, r->out);
    }
    if (!same)
        memset(r->sum, 0, (uint32_t)p->bits_w * 4 * sizeof(uint32_t));
    r->rows_in_sum = 0;
    r->out++;
}

/* After a row. rows: 0, how many there will be is not known. */
static bool give_up(int row, int rows)
{
    if (rows && work_shows)
        work_shows((int)((int64_t)row * 100 / rows));
    return (row & 15) == 15 && work_goes_on && work_goes_on();
}

static bool good_size(uint32_t w, uint32_t h)
{
    return w && h && w <= MAX_SIDE && h <= MAX_SIDE && w * h <= MAX_PIXELS;
}

/* -------------------------------------------------------------------- GIF */

typedef struct gif {
    const uint8_t *p, *end;
    uint32_t bits;
    int have, block;            /* bits; bytes left in the block */
} gif;

static int gif_code(gif *g, int size)
{
    while (g->have < size) {
        if (!g->block) {
            if (g->p >= g->end || !*g->p)
                return -1;
            g->block = *g->p++;
        }
        if (g->p >= g->end)
            return -1;
        g->bits |= (uint32_t)*g->p++ << g->have;
        g->have += 8;
        g->block--;
    }
    const int v = (int)(g->bits & ((1u << size) - 1u));
    g->bits >>= size;
    g->have -= size;
    return v;
}

typedef struct lzw { uint16_t prefix[4096]; uint8_t suffix[4096], stack[4097]; } lzw;

/* the first picture of the file; it stops where the data does */
static bool gif_unpack(gif *g, uint8_t *to, int stride, int w, int h, bool interlaced)
{
    static const uint8_t first[4] = { 0, 4, 2, 1 }, step[4] = { 8, 8, 4, 2 };
    lzw *z = (lzw *)malloc(sizeof(lzw));
    if (!z || g->p >= g->end || *g->p < 1 || *g->p > 11) {
        free(z);
        return false;
    }
    const int root = *g->p++, clear = 1 << root;
    int size = root + 1, next = clear + 2, old = -1, last = 0, x = 0, y = 0, pass = 0;
    for (int i = 0; i < clear; i++) {
        z->prefix[i] = 0;
        z->suffix[i] = (uint8_t)i;
    }
    for (;;) {
        int c = gif_code(g, size);
        if (c < 0 || c == clear + 1)
            break;
        if (c == clear) {
            size = root + 1;
            next = clear + 2;
            old = -1;
            continue;
        }
        int n = 0, v = c;
        if (c >= next || old < 0) {
            if (old < 0 ? c >= clear : c > next)
                break;
            if (old >= 0) {
                z->stack[n++] = (uint8_t)last;
                v = old;
            }
        }
        while (v >= clear && n < 4096) {
            z->stack[n++] = z->suffix[v];
            v = z->prefix[v];
        }
        last = v & 255;
        z->stack[n++] = (uint8_t)last;
        if (old >= 0 && next < 4096) {
            z->prefix[next] = (uint16_t)old;
            z->suffix[next++] = (uint8_t)last;
            if (next == 1 << size && size < 12)
                size++;
        }
        old = c;
        while (n) {
            const uint8_t pixel = z->stack[--n];
            if (y < h)
                to[(uint32_t)y * stride + x] = pixel;
            if (++x < w)
                continue;
            x = 0;
            if (!interlaced) {
                y++;
                continue;
            }
            for (y += step[pass]; y >= h && pass < 3; )
                y = first[++pass];
        }
        if (y >= h)
            break;
    }
    free(z);
    return true;
}

static bool gif_read(picture *p, const uint8_t *data, uint32_t len)
{
    gif g = { data + 13, data + len, 0, 0, 0 };
    const uint8_t *colour_map = NULL;
    int map_size = 0, clear = -1;
    if (len < 14)
        return false;
    int w = data[6] | data[7] << 8, h = data[8] | data[9] << 8;
    if (data[10] & 0x80) {
        colour_map = g.p;
        map_size = 2 << (data[10] & 7);
        g.p += map_size * 3;
    }
    while (g.p < g.end && *g.p != ',') {
        if (*g.p++ != '!' || g.end - g.p < 7)
            return false;
        if (*g.p == 0xF9 && g.p[2] & 1)
            clear = g.p[5];
        for (g.p++; g.p < g.end && *g.p; )
            g.p += *g.p + 1;
        g.p++;
    }
    if (g.end - g.p < 11)
        return false;
    const int left = g.p[1] | g.p[2] << 8, top = g.p[3] | g.p[4] << 8,
              fw = g.p[5] | g.p[6] << 8, fh = g.p[7] | g.p[8] << 8;
    const int flags = g.p[9];
    g.p += 10;
    if (flags & 0x80) {
        colour_map = g.p;
        map_size = 2 << (flags & 7);
        g.p += map_size * 3;
    }
    if (w < left + fw)
        w = left + fw;
    if (h < top + fh)
        h = top + fh;
    if (!good_size((uint32_t)w, (uint32_t)h) || !fw || !fh || g.p >= g.end || !colour_map)
        return false;
    p->w = w;
    p->h = h;
    uint8_t *pixels = (uint8_t *)malloc((uint32_t)w * h), *line = (uint8_t *)malloc((uint32_t)w * 4);
    uint8_t rgb[256][3];
    for (int i = 0; i < 256; i++) {
        if (i < map_size)
            memcpy(rgb[i], colour_map + i * 3, 3);
        else
            memset(rgb[i], 0, 3);
        if (i == clear) {
            rgb[i][0] = GetRValue(p->under);
            rgb[i][1] = GetGValue(p->under);
            rgb[i][2] = GetBValue(p->under);
        }
    }
    rows r = { 0 };
    bool good = pixels && line && rows_open(&r, p, w, h);
    if (good) {
        memset(pixels, clear >= 0 ? clear : 0, (uint32_t)w * h);
        good = gif_unpack(&g, pixels + (uint32_t)top * w + left, w, fw, fh, (flags & 0x40) != 0);
    }
    for (int y = 0; good && y < h; y++) {
        const uint8_t *from = pixels + (uint32_t)y * w;
        for (int x = 0; x < w; x++) {
            memcpy(line + x * 3, rgb[from[x]], 3);
            line[w * 3 + x] = from[x] == clear ? 0 : 255;
        }
        rows_put(&r, line, clear >= 0 ? line + w * 3 : NULL);
        good = !give_up(y, h);
    }
    rows_close(&r);
    free(line);
    free(pixels);
    return good;
}

/* -------------------------------------------------------------------- PNG */

typedef struct png {
    picture *p;
    rows r;
    int w, h, depth, type, channels;
    uint8_t under[3];
    uint8_t map[256][4];                /* red, green, blue, how opaque */
    int clear[3];                       /* the transparent colour, or -1 */
    bool interlaced, failed, done;
    int pass, pass_w, pass_h, y;        /* 0..6 when it is interlaced */
    uint32_t row_bytes, have;
    uint8_t *row, *above;               /* each with its filter */
    uint8_t *line;                      /* 24 bits a pixel; then 8 bits each: how opaque */
    uint8_t *all;                       /* of an interlaced picture, in the same way */
} png;

static const uint8_t adam_x[7] = { 0, 4, 0, 2, 0, 1, 0 }, adam_y[7] = { 0, 0, 4, 0, 2, 0, 1 },
                     adam_dx[7] = { 8, 8, 4, 4, 2, 2, 1 }, adam_dy[7] = { 8, 8, 8, 4, 4, 2, 2 };

/* the next pass that has pixels */
static void png_pass(png *g)
{
    for (; g->pass < 7; g->pass++) {
        const int i = g->pass;
        g->pass_w = (g->w - adam_x[i] + adam_dx[i] - 1) / adam_dx[i];
        g->pass_h = (g->h - adam_y[i] + adam_dy[i] - 1) / adam_dy[i];
        if (g->pass_w > 0 && g->pass_h > 0)
            break;
    }
    g->done = g->pass == 7;
    g->y = 0;
    g->have = 0;
    g->row_bytes = ((uint32_t)g->pass_w * g->channels * g->depth + 7) / 8;
    memset(g->above, 0, g->row_bytes + 1);
}

static void png_unfilter(png *g)
{
    const uint32_t bpp = (uint32_t)(g->channels * g->depth + 7) / 8;
    uint8_t *c = g->row + 1;
    const uint8_t *b = g->above + 1;
    for (uint32_t i = 0; i < g->row_bytes; i++) {
        const int left = i >= bpp ? c[i - bpp] : 0, up = b[i], corner = i >= bpp ? b[i - bpp] : 0;
        switch (g->row[0]) {
        case 1:
            c[i] = (uint8_t)(c[i] + left);
            break;
        case 2:
            c[i] = (uint8_t)(c[i] + up);
            break;
        case 3:
            c[i] = (uint8_t)(c[i] + (left + up) / 2);
            break;
        case 4: {
            const int guess = left + up - corner;
            const int dl = abs(guess - left), du = abs(guess - up), dc = abs(guess - corner);
            c[i] = (uint8_t)(c[i] + (dl <= du && dl <= dc ? left : du <= dc ? up : corner));
            break;
        }
        default:
            break;
        }
    }
}

/* pixel x of the row, 16 bits a sample as they are */
static int png_sample(const png *g, int i)
{
    const uint8_t *c = g->row + 1;
    if (g->depth == 8)
        return c[i];
    if (g->depth == 16)
        return c[i * 2] << 8 | c[i * 2 + 1];
    return c[i * g->depth / 8] >> (8 - g->depth - i * g->depth % 8) & ((1 << g->depth) - 1);
}

static void png_pixel(const png *g, int x, uint8_t *to, uint8_t *how)
{
    const int i = x * g->channels, v = png_sample(g, i);
    uint8_t c[3];
    int opaque = 255;
    if (g->type == 3) {
        memcpy(c, g->map[v & 255], 3);
        opaque = g->map[v & 255][3];
    } else if (g->type & 2) {
        const int v1 = png_sample(g, i + 1), v2 = png_sample(g, i + 2);
        if (v == g->clear[0] && v1 == g->clear[1] && v2 == g->clear[2])
            opaque = 0;
        c[0] = (uint8_t)(g->depth == 16 ? v >> 8 : v);
        c[1] = (uint8_t)(g->depth == 16 ? v1 >> 8 : v1);
        c[2] = (uint8_t)(g->depth == 16 ? v2 >> 8 : v2);
    } else {
        if (v == g->clear[0])
            opaque = 0;
        c[0] = c[1] = c[2] = (uint8_t)(g->depth == 16 ? v >> 8 : v * 255 / ((1 << g->depth) - 1));
    }
    if (g->type & 4) {
        opaque = png_sample(g, i + g->channels - 1);
        if (g->depth == 16)
            opaque >>= 8;
    }
    *how = (uint8_t)opaque;
    for (int k = 0; k < 3; k++)
        to[k] = opaque == 255 ? c[k] :
                (uint8_t)((c[k] * opaque + g->under[k] * (255 - opaque) + 127) / 255);
}

static int png_data(void *context, const uint8_t *data, uint32_t len)
{
    png *g = (png *)context;
    while (len && !g->done) {
        uint32_t n = g->row_bytes + 1 - g->have;
        if (n > len)
            n = len;
        memcpy(g->row + g->have, data, n);
        g->have += n;
        data += n;
        len -= n;
        if (g->have <= g->row_bytes)
            break;
        png_unfilter(g);
        g->have = 0;
        if (g->interlaced) {
            const int i = g->pass;
            const uint32_t at = (uint32_t)(adam_y[i] + g->y * adam_dy[i]) * g->w + adam_x[i];
            uint8_t *to = g->all + at * 3, *how = g->all + (uint32_t)g->w * g->h * 3 + at;
            for (int x = 0; x < g->pass_w; x++)
                png_pixel(g, x, to + x * adam_dx[i] * 3, how + x * adam_dx[i]);
        } else {
            for (int x = 0; x < g->pass_w; x++)
                png_pixel(g, x, g->line + x * 3, g->line + g->w * 3 + x);
            rows_put(&g->r, g->line, g->line + g->w * 3);
        }
        uint8_t *swap = g->above;
        g->above = g->row;
        g->row = swap;
        if (++g->y == g->pass_h) {
            if (g->interlaced) {
                g->pass++;
                png_pass(g);
            } else {
                g->done = true;
            }
        }
        if (give_up(g->y, g->interlaced ? 0 : g->h)) {
            g->failed = true;
            return 0;
        }
    }
    return 1;
}

static uint32_t big32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static bool png_read(picture *p, const uint8_t *data, uint32_t len)
{
    static const uint8_t channels[7] = { 1, 0, 3, 1, 2, 0, 4 };
    if (len < 45 || memcmp(data + 12, "IHDR", 4) || !good_size(big32(data + 16), big32(data + 20)))
        return false;
    png *g = (png *)calloc(1, sizeof(png));
    if (!g)
        return false;
    g->p = p;
    g->w = (int)big32(data + 16);
    g->h = (int)big32(data + 20);
    g->depth = data[24];
    g->type = data[25];
    g->interlaced = data[28] != 0;
    g->channels = g->type < 7 ? channels[g->type] : 0;
    g->under[0] = GetRValue(p->under);
    g->under[1] = GetGValue(p->under);
    g->under[2] = GetBValue(p->under);
    g->clear[0] = -1;
    const bool sane = g->channels && (g->depth == 8 || (g->depth == 16 && g->type != 3) ||
                                      ((g->depth == 1 || g->depth == 2 || g->depth == 4) &&
                                       g->channels == 1));
    dos_net_inflate *z = sane ? (dos_net_inflate *)malloc(net->inflate_size()) : NULL;
    const uint32_t row = ((uint32_t)g->w * g->channels * g->depth + 7) / 8 + 1;
    g->row = sane ? (uint8_t *)malloc(row) : NULL;
    g->above = sane ? (uint8_t *)calloc(1, row) : NULL;
    g->line = (uint8_t *)malloc((uint32_t)g->w * 4);
    if (g->interlaced && sane)
        g->all = (uint8_t *)calloc((uint32_t)g->w * g->h, 4);
    bool good = z && g->row && g->above && g->line && (!g->interlaced || g->all);
    if (good) {
        p->w = g->w;
        p->h = g->h;
        good = rows_open(&g->r, p, g->w, g->h);
    }
    if (good) {
        if (g->interlaced) {
            png_pass(g);
        } else {
            g->pass_w = g->w;
            g->pass_h = g->h;
            g->row_bytes = row - 1;
        }
        net->inflate_start(z, DOS_NET_ZLIB, png_data, g);
        for (uint32_t at = 33; at + 12 <= len; ) {
            uint32_t n = big32(data + at);
            const uint8_t *chunk = data + at + 8, *name = data + at + 4;
            if (n > len - at - 8)
                n = len - at - 8;               /* cut off */
            if (!memcmp(name, "PLTE", 4)) {
                for (uint32_t i = 0; i < n / 3 && i < 256; i++) {
                    memcpy(g->map[i], chunk + i * 3, 3);
                    g->map[i][3] = 255;
                }
            } else if (!memcmp(name, "tRNS", 4)) {
                if (g->type == 3)
                    for (uint32_t i = 0; i < n && i < 256; i++)
                        g->map[i][3] = chunk[i];
                else
                    for (uint32_t i = 0; i < n / 2 && i < 3; i++)
                        g->clear[i] = chunk[i * 2] << 8 | chunk[i * 2 + 1];
            } else if (!memcmp(name, "IDAT", 4)) {
                if (net->inflate_feed(z, chunk, n) || g->done)
                    break;
            } else if (!memcmp(name, "IEND", 4)) {
                break;
            }
            at += n + 12;
        }
        good = !g->failed && (g->y || g->pass || g->done);
        if (g->interlaced)
            for (int y = 0; good && y < g->h; y++)
                rows_put(&g->r, g->all + (uint32_t)y * g->w * 3, g->all + (uint32_t)(3 * g->h + y) * g->w);
    }
    rows_close(&g->r);
    free(z);
    free(g->row);
    free(g->above);
    free(g->line);
    free(g->all);
    free(g);
    return good;
}

/* ------------------------------------------------------------------- JPEG */

/* A picture that is shown much smaller than it is does not need all of its
 * coefficients: `n` of 8 in each direction give a block of n x n pixels. The
 * others are only counted, for the progressive pictures, whose later parts
 * depend on which of them are not 0. */

typedef struct huffman {
    uint8_t size[256], value[256];      /* of the codes, in their order */
    int32_t last[18];                   /* the first code that is longer than k bits */
    int32_t delta[17];
    uint8_t fast[512];                  /* codes up to 9 bits: the place + 1 */
    bool set;
} huffman;

typedef struct component {
    int id, h, v, quant, dc_table, ac_table;
    int blocks_w, blocks_h;             /* in the picture, with those that fill up an MCU */
    int own_w, own_h;                   /* without */
    int dc;
    int16_t *coefs;                     /* n x n a block: progressive */
    uint32_t *not_zero;                 /* 2 a block */
    uint8_t *samples;                   /* a row of MCUs */
    int stride;
} component;

typedef struct jpeg {
    const uint8_t *p, *end;
    uint32_t bits;
    int have;
    bool stop;                          /* a marker, or the end */
    int w, h, n;
    bool progressive, adobe;
    int transform;
    uint16_t quant[4][64];
    huffman dc[4], ac[4];
    int count, h_max, v_max, mcu_w, mcu_h;
    component c[4];
    int restart, first, last, high, low;        /* of the scan */
    int eob;
    int32_t wave[8][8];
    rows r;
    uint8_t *line;
} jpeg;

static const uint8_t zigzag[64] = {
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20,
    13, 6, 7, 14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59,
    52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63
};

static void jpeg_fill(jpeg *j)
{
    while (j->have <= 24) {
        uint32_t c = 0;
        if (!j->stop && j->p < j->end) {
            c = *j->p;
            if (c != 0xFF) {
                j->p++;
            } else if (j->p + 1 < j->end && !j->p[1]) {
                j->p += 2;
            } else {
                j->stop = true;
                c = 0;
            }
        } else {
            j->stop = true;
        }
        j->bits |= c << (24 - j->have);
        j->have += 8;
    }
}

static int jpeg_bits(jpeg *j, int n)
{
    if (!n)
        return 0;
    if (j->have < n)
        jpeg_fill(j);
    const int v = (int)(j->bits >> (32 - n));
    j->bits <<= n;
    j->have -= n;
    return v;
}

/* a number of n bits: the lower half of them are the negative ones */
static int jpeg_number(jpeg *j, int n)
{
    const int v = jpeg_bits(j, n);
    return n && v < 1 << (n - 1) ? v - (1 << n) + 1 : v;
}

static bool huffman_make(huffman *h, const uint8_t *counts, const uint8_t *values, int n)
{
    int k = 0, code = 0;
    memset(h, 0, sizeof(*h));
    for (int i = 0; i < 16; i++)
        for (int m = counts[i]; m && k < 256; m--)
            h->size[k++] = (uint8_t)(i + 1);
    if (k != n)
        return false;
    memcpy(h->value, values, (size_t)n);
    k = 0;
    for (int i = 1; i <= 16; i++) {
        h->delta[i] = k - code;
        while (k < n && h->size[k] == i) {
            if (i <= 9)
                for (int m = 0; m < 1 << (9 - i); m++) {
                    const int at = code << (9 - i) | m;
                    if (at < 512 && k < 255)
                        h->fast[at] = (uint8_t)(k + 1);
                }
            k++;
            code++;
        }
        if (code > 1 << i)
            return false;
        h->last[i] = code << (16 - i);
        code <<= 1;
    }
    h->last[17] = 0x7fffffff;
    h->set = true;
    return true;
}

static int jpeg_symbol(jpeg *j, const huffman *h)
{
    if (j->have < 16)
        jpeg_fill(j);
    const int fast = h->fast[j->bits >> 23];
    if (fast) {
        const int n = h->size[fast - 1];
        j->bits <<= n;
        j->have -= n;
        return h->value[fast - 1];
    }
    if (!h->set) {                      /* the file has no such table */
        j->stop = true;
        return 0;
    }
    const int32_t code = (int32_t)(j->bits >> 16);
    int n = 1;
    while (code >= h->last[n])
        n++;
    if (n > 16) {
        j->stop = true;
        return 0;
    }
    const int at = (code >> (16 - n)) + h->delta[n];
    j->bits <<= n;
    j->have -= n;
    return h->value[at & 255];
}

/* where coefficient k is kept, or -1 */
static int jpeg_place(const jpeg *j, int k)
{
    const int at = zigzag[k], x = at & 7, y = at >> 3;
    return x < j->n && y < j->n ? y * j->n + x : -1;
}

static void jpeg_dc(jpeg *j, component *c, int16_t *to)
{
    if (j->high) {
        if (jpeg_bits(j, 1))
            to[0] = (int16_t)(to[0] | 1 << j->low);
        return;
    }
    const int n = jpeg_symbol(j, &j->dc[c->dc_table]);
    c->dc += jpeg_number(j, n & 15);
    to[0] = (int16_t)(c->dc * (1 << j->low));
}

/* a block of a baseline picture; its coefficients are 0 before that */
static void jpeg_block(jpeg *j, component *c, int16_t *to)
{
    jpeg_dc(j, c, to);
    for (int k = 1; k < 64; k++) {
        const int rs = jpeg_symbol(j, &j->ac[c->ac_table]), s = rs & 15;
        if (!s) {
            if (rs != 0xF0)
                break;
            k += 15;
            continue;
        }
        k += rs >> 4;
        const int v = jpeg_number(j, s);
        if (k > 63)
            break;
        const int at = jpeg_place(j, k);
        if (at >= 0)
            to[at] = (int16_t)v;
    }
}

static void jpeg_ac_first(jpeg *j, const component *c, int16_t *to, uint32_t *not_zero)
{
    if (j->eob) {
        j->eob--;
        return;
    }
    for (int k = j->first; k <= j->last; k++) {
        const int rs = jpeg_symbol(j, &j->ac[c->ac_table]), s = rs & 15, r = rs >> 4;
        if (!s) {
            if (r < 15) {
                j->eob = (1 << r) - 1 + jpeg_bits(j, r);
                break;
            }
            k += 15;
            continue;
        }
        k += r;
        const int v = jpeg_number(j, s);
        if (k > 63)
            break;
        const int at = jpeg_place(j, k);
        not_zero[k >> 5] |= 1u << (k & 31);
        if (at >= 0)
            to[at] = (int16_t)(v * (1 << j->low));
    }
}

/* one more bit of a coefficient that has been there before */
static void jpeg_correct(jpeg *j, int k, int16_t *to)
{
    const int at = jpeg_place(j, k), bit = 1 << j->low;
    if (jpeg_bits(j, 1) && at >= 0 && !(abs(to[at]) & bit))
        to[at] = (int16_t)(to[at] + (to[at] < 0 ? -bit : bit));
}

static void jpeg_ac_again(jpeg *j, const component *c, int16_t *to, uint32_t *not_zero)
{
    int k = j->first;
    if (!j->eob)
        for (; k <= j->last && !j->stop; k++) {
            const int rs = jpeg_symbol(j, &j->ac[c->ac_table]);
            int r = rs >> 4, v = 0;
            if (rs & 15) {
                v = jpeg_bits(j, 1) ? 1 << j->low : -(1 << j->low);
            } else if (r < 15) {
                j->eob = (1 << r) + jpeg_bits(j, r);
                break;
            }
            for (; k <= j->last; k++) {
                if (not_zero[k >> 5] >> (k & 31) & 1)
                    jpeg_correct(j, k, to);
                else if (!r--)
                    break;
            }
            if (v && k <= j->last) {
                const int at = jpeg_place(j, k);
                not_zero[k >> 5] |= 1u << (k & 31);
                if (at >= 0)
                    to[at] = (int16_t)v;
            }
        }
    if (j->eob) {
        for (; k <= j->last; k++)
            if (not_zero[k >> 5] >> (k & 31) & 1)
                jpeg_correct(j, k, to);
        j->eob--;
    }
}

/* no more than sane data has: the sums stay in 32 bits */
static int32_t limit(int32_t v) { return v < -32767 ? -32767 : v > 32767 ? 32767 : v; }

/* the block's pixels */
static void jpeg_pixels(const jpeg *j, const component *c, const int16_t *from, uint8_t *to)
{
    const uint16_t *q = j->quant[c->quant];
    const int n = j->n;
    int32_t half[64];
    for (int x = 0; x < n; x++) {               /* the columns */
        int32_t v[8];
        int used = 0;
        for (int y = 0; y < n; y++)
            if ((v[y] = limit(from[y * n + x] * (q[y * 8 + x] & 0x7fff))) != 0)
                used = y + 1;
        for (int y = 0; y < n; y++) {
            int32_t s = 0;
            for (int k = 0; k < used; k++)
                s += v[k] * j->wave[y][k];
            half[y * n + x] = limit((s + 128) >> 8);
        }
    }
    for (int y = 0; y < n; y++, to += c->stride)
        for (int x = 0; x < n; x++) {
            int32_t s = (128 << 18) + (1 << 17);
            for (int k = 0; k < n; k++)
                s += half[y * n + k] * j->wave[x][k];
            s >>= 18;
            to[x] = (uint8_t)(s < 0 ? 0 : s > 255 ? 255 : s);
        }
}

static uint8_t clip8(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }

/* a row of MCUs is in the components' samples */
static void jpeg_rows(jpeg *j, int mcu_y)
{
    const int w = j->r.w, height = j->v_max * j->n;
    for (int y = 0; y < height && mcu_y * height + y < j->r.h; y++) {
        const uint8_t *s[4] = { 0 };
        uint8_t *to = j->line;
        for (int i = 0; i < j->count; i++)
            s[i] = j->c[i].samples + y * j->c[i].v / j->v_max * j->c[i].stride;
        for (int x = 0; x < w; x++, to += 3) {
            int v[4] = { 0 };
            for (int i = 0; i < j->count; i++)
                v[i] = s[i][j->c[i].h == j->h_max ? x : x * j->c[i].h / j->h_max];
            if (j->count < 3) {
                to[0] = to[1] = to[2] = (uint8_t)v[0];
                continue;
            }
            int r = v[0], g = v[1], b = v[2];
            if (j->transform) {
                const int cb = v[1] - 128, cr = v[2] - 128;
                r = clip8(v[0] + ((cr * 91881 + 32768) >> 16));
                g = clip8(v[0] - ((cb * 22554 + cr * 46802 - 32768) >> 16));
                b = clip8(v[0] + ((cb * 116130 + 32768) >> 16));
            }
            if (j->count == 4) {                /* Adobe's: 255 is no ink */
                const int k = j->adobe ? v[3] : 255 - v[3];
                r = (j->adobe ? r : 255 - r) * k / 255;
                g = (j->adobe ? g : 255 - g) * k / 255;
                b = (j->adobe ? b : 255 - b) * k / 255;
            }
            to[0] = (uint8_t)r;
            to[1] = (uint8_t)g;
            to[2] = (uint8_t)b;
        }
        rows_put(&j->r, j->line, NULL);
    }
}

static void jpeg_restart(jpeg *j)
{
    j->bits = 0;
    j->have = 0;
    j->eob = 0;
    for (int i = 0; i < j->count; i++)
        j->c[i].dc = 0;
    /* to the marker, whatever is before it */
    while (j->p + 1 < j->end && (j->p[0] != 0xFF || !j->p[1] || j->p[1] == 0xFF))
        j->p++;
    if (j->p + 1 < j->end && j->p[1] >= 0xD0 && j->p[1] <= 0xD7) {
        j->p += 2;
        j->stop = false;
    }
}

static int64_t block_at(const component *c, int x, int y) { return (int64_t)y * c->blocks_w + x; }

/* the data after SOS. sos: the components, for a scan of only one */
static bool jpeg_scan(jpeg *j, const uint8_t *in_scan, int n)
{
    const bool one = n == 1, store = j->c[0].coefs != NULL;
    component *const only = &j->c[in_scan[0]];
    const int wide = one ? only->own_w : j->mcu_w, high = one ? only->own_h : j->mcu_h;
    int left = j->restart;
    j->bits = 0;
    j->have = 0;
    j->stop = false;
    j->eob = 0;
    for (int i = 0; i < j->count; i++)
        j->c[i].dc = 0;
    for (int y = 0; y < high; y++) {
        for (int x = 0; x < wide; x++) {
            if (j->restart && !left--) {
                jpeg_restart(j);
                left = j->restart - 1;
            }
            for (int i = 0; i < n; i++) {
                component *c = &j->c[in_scan[i]];
                const int h = one ? 1 : c->h, v = one ? 1 : c->v;
                for (int k = 0; k < h * v; k++) {
                    const int bx = x * h + k % h, by = y * v + k / h;
                    if (!store) {
                        int16_t block[64];
                        memset(block, 0, sizeof(block));
                        jpeg_block(j, c, block);
                        /* a picture of one component has blocks in rows of their own */
                        jpeg_pixels(j, c, block, c->samples + (one ? 0 : k / h) * j->n * c->stride +
                                    bx * j->n);
                        continue;
                    }
                    const int64_t at = block_at(c, bx, by);
                    int16_t *to = c->coefs + at * j->n * j->n;
                    if (!j->progressive)
                        jpeg_block(j, c, to);
                    else if (!j->first)
                        jpeg_dc(j, c, to);
                    else if (!j->high)
                        jpeg_ac_first(j, c, to, c->not_zero + at * 2);
                    else
                        jpeg_ac_again(j, c, to, c->not_zero + at * 2);
                }
            }
        }
        if (!store)
            jpeg_rows(j, y);
        if (give_up(y, store ? 0 : j->mcu_h))
            return false;
        if (j->stop && !j->restart && j->p + 2 >= j->end)
            break;                      /* cut off: the rest stays as it is */
    }
    return true;
}

/* n of 8 pixels are enough for what the page wants */
static bool jpeg_frame(jpeg *j, picture *p, const uint8_t *s, uint32_t len)
{
    if (len < 6 || s[0] != 8)
        return false;
    j->h = s[1] << 8 | s[2];
    j->w = s[3] << 8 | s[4];
    j->count = s[5];
    if (!good_size((uint32_t)j->w, (uint32_t)j->h) || len < 6u + 3u * j->count ||
        (j->count != 1 && j->count != 3 && j->count != 4))
        return false;
    p->w = j->w;
    p->h = j->h;
    for (int i = 0; i < j->count; i++) {
        component *c = &j->c[i];
        c->id = s[6 + i * 3];
        c->h = s[7 + i * 3] >> 4;
        c->v = s[7 + i * 3] & 15;
        c->quant = s[8 + i * 3] & 3;
        if (!c->h || !c->v || c->h > 4 || c->v > 4)
            return false;
        if (j->count == 1)
            c->h = c->v = 1;
        if (c->h > j->h_max)
            j->h_max = c->h;
        if (c->v > j->v_max)
            j->v_max = c->v;
    }
    int keep_w, keep_h;
    kept_size(p, j->w, j->h, &keep_w, &keep_h);
    for (j->n = 8; j->n > 1; j->n /= 2)
        if (j->w * (j->n / 2) / 8 < keep_w || j->h * (j->n / 2) / 8 < keep_h)
            break;
    j->mcu_w = (j->w + j->h_max * 8 - 1) / (j->h_max * 8);
    j->mcu_h = (j->h + j->v_max * 8 - 1) / (j->v_max * 8);
    for (int i = 0; i < j->count; i++) {
        component *c = &j->c[i];
        c->blocks_w = j->mcu_w * c->h;
        c->blocks_h = j->mcu_h * c->v;
        c->own_w = ((j->w * c->h + j->h_max - 1) / j->h_max + 7) / 8;
        c->own_h = ((j->h * c->v + j->v_max - 1) / j->v_max + 7) / 8;
    }
    return true;
}

/* room for the coefficients: of fewer of them, if there is not enough memory */
static bool jpeg_store(jpeg *j)
{
    for (;; j->n /= 2) {
        bool good = true;
        for (int i = 0; i < j->count; i++) {
            component *c = &j->c[i];
            const uint32_t blocks = (uint32_t)c->blocks_w * c->blocks_h;
            c->coefs = (int16_t *)calloc(blocks, (uint32_t)(j->n * j->n) * sizeof(int16_t));
            c->not_zero = j->progressive ? (uint32_t *)calloc(blocks, 8) : NULL;
            good = good && c->coefs && (c->not_zero || !j->progressive);
        }
        if (good)
            return true;
        for (int i = 0; i < j->count; i++) {
            free(j->c[i].coefs);
            free(j->c[i].not_zero);
            j->c[i].coefs = NULL;
            j->c[i].not_zero = NULL;
        }
        if (j->n == 1)
            return false;
    }
}

/* the sample buffers, when n is known */
static bool jpeg_open(jpeg *j, picture *p)
{
    /* cos((2x + 1) k pi / 16) / 2, and 1 / sqrt(8) for k = 0, times 8192 */
    static const int16_t quarter[9] = { 4096, 4017, 3784, 3406, 2896, 2276, 1567, 799, 0 };
    for (int x = 0; x < j->n; x++)
        for (int k = 0; k < j->n; k++) {
            int a = (2 * x + 1) * k * (8 / j->n) % 32;      /* of 32 in the circle */
            a = a > 16 ? 32 - a : a;
            j->wave[x][k] = k ? a > 8 ? -quarter[16 - a] : quarter[a] : 2896;
        }
    for (int i = 0; i < j->count; i++) {
        component *c = &j->c[i];
        c->stride = c->blocks_w * j->n;
        c->samples = (uint8_t *)calloc((uint32_t)c->stride * c->v, (uint32_t)j->n);
        if (!c->samples)
            return false;
    }
    /* where the smaller blocks end */
    const int w = (j->w * j->n + 7) / 8, h = (j->h * j->n + 7) / 8;
    j->line = (uint8_t *)malloc((uint32_t)w * 3);
    return j->line && rows_open(&j->r, p, w, h);
}

static bool jpeg_tables(jpeg *j, int marker, const uint8_t *s, uint32_t len)
{
    while (len > 0) {
        const int which = *s++, id = which & 3;
        len--;
        if (marker == 0xDB) {
            const uint32_t n = which >> 4 ? 128 : 64;
            if (len < n)
                return false;
            for (int i = 0; i < 64; i++)
                j->quant[id][zigzag[i]] = n == 128 ? (uint16_t)(s[i * 2] << 8 | s[i * 2 + 1]) : s[i];
            s += n;
            len -= n;
        } else {
            uint32_t n = 0;
            if (len < 16)
                return false;
            for (int i = 0; i < 16; i++)
                n += s[i];
            if (len < 16 + n || n > 256 ||
                !huffman_make(which >> 4 ? &j->ac[id] : &j->dc[id], s, s + 16, (int)n))
                return false;
            s += 16 + n;
            len -= 16 + n;
        }
    }
    return true;
}

static bool jpeg_read(picture *p, const uint8_t *data, uint32_t len)
{
    jpeg *j = (jpeg *)calloc(1, sizeof(jpeg));
    bool good = j != NULL, any = false;
    if (!j)
        return false;
    j->p = data + 2;
    j->end = data + len;
    j->transform = -1;
    while (good) {
        while (j->p + 1 < j->end && (j->p[0] != 0xFF || !j->p[1] || j->p[1] == 0xFF ||
                                     (j->p[1] >= 0xD0 && j->p[1] <= 0xD7)))
            j->p++;                     /* what is left of a scan */
        if (j->end - j->p < 4 || j->p[1] == 0xD9)
            break;
        const int marker = j->p[1];
        const uint32_t n = (uint32_t)(j->p[2] << 8 | j->p[3]);
        const uint8_t *s = j->p + 4;
        if (n < 2 || n > (uint32_t)(j->end - j->p) - 2)
            break;
        j->p += n + 2;
        if (marker == 0xC0 || marker == 0xC1 || marker == 0xC2) {
            good = !j->count && jpeg_frame(j, p, s, n - 2);
            j->progressive = marker == 0xC2;
        } else if (marker == 0xC4 || marker == 0xDB) {
            good = jpeg_tables(j, marker, s, n - 2);
        } else if (marker == 0xDD && n >= 4) {
            j->restart = s[0] << 8 | s[1];
        } else if (marker == 0xEE && n >= 14 && !memcmp(s, "Adobe", 5)) {
            j->adobe = true;
            j->transform = s[11];
        } else if (marker > 0xC4 && marker < 0xD0 && marker != 0xCC) {
            good = false;               /* arithmetic coding, lossless */
        } else if (marker == 0xDA) {
            const int count = n > 2 ? s[0] : 0;
            uint8_t in_scan[4];
            good = j->count && count >= 1 && count <= j->count && n >= 6u + 2u * count;
            for (int i = 0; good && i < count; i++) {
                int k = 0;
                while (k < j->count && j->c[k].id != s[1 + i * 2])
                    k++;
                good = k < j->count;
                if (!good)
                    break;
                in_scan[i] = (uint8_t)k;
                j->c[k].dc_table = s[2 + i * 2] >> 4 & 3;
                j->c[k].ac_table = s[2 + i * 2] & 3;
            }
            if (!good)
                break;
            const uint8_t *t = s + 1 + count * 2;
            j->first = j->progressive ? t[0] & 63 : 0;
            j->last = j->progressive ? t[1] & 63 : 63;
            j->high = j->progressive ? t[2] >> 4 : 0;
            j->low = j->progressive ? t[2] & 15 : 0;
            if (j->low > 13 || (j->first && count > 1)) {
                good = false;
                break;
            }
            if (!any) {
                if (j->transform < 0)
                    j->transform = j->count == 3 &&
                                   !(j->c[0].id == 'R' && j->c[1].id == 'G' && j->c[2].id == 'B');
                /* Baseline with all in one scan needs no memory for that */
                good = ((!j->progressive && count == j->count) || jpeg_store(j)) && jpeg_open(j, p);
            }
            any = true;
            good = good && jpeg_scan(j, in_scan, count);
            if (!j->c[0].coefs)
                break;
        } else if (marker == 0xD8) {
            j->p -= n;                  /* once more: no length */
        }
    }
    good = good && any;
    if (good && j->c[0].coefs)
        for (int y = 0; good && y < j->mcu_h; y++) {
            for (int i = 0; i < j->count; i++) {
                component *c = &j->c[i];
                for (int by = 0; by < c->v; by++)
                    for (int bx = 0; bx < c->blocks_w; bx++)
                        jpeg_pixels(j, c, c->coefs + block_at(c, bx, y * c->v + by) * j->n * j->n,
                                    c->samples + by * j->n * c->stride + bx * j->n);
            }
            jpeg_rows(j, y);
            good = !give_up(y, j->mcu_h);
        }
    for (int i = 0; i < 4; i++) {
        free(j->c[i].coefs);
        free(j->c[i].not_zero);
        free(j->c[i].samples);
    }
    rows_close(&j->r);
    free(j->line);
    free(j);
    return good;
}

/* --------------------------------------------------------------- drawings */

/* A drawing (svg.c) is kept as its text. What is on the screen is made for
 * the size, the colour of the text and what is behind it, when they are known;
 * the last few of them are kept, as pictures that belong to it. A small
 * picture that is repeated all over the page gets a larger one in the same way. */

#define MOST_OTHERS 6
#define MOST_DRAWN  600000      /* pixels; what is larger is drawn smaller */

static picture *other_find(picture *p, int w, int h, COLORREF colour, COLORREF under)
{
    static uint32_t clock;
    for (picture *o = p->others; o; o = o->next)
        if (o->w == w && o->h == h && o->colour == colour && o->under == under) {
            o->used = ++clock;
            return o;
        }
    int count = 0;
    picture **oldest = &p->others;
    for (picture **o = &p->others; *o; o = &(*o)->next, count++)
        if ((*o)->used < (*oldest)->used)
            oldest = o;
    if (count >= MOST_OTHERS) {
        picture *gone = *oldest;
        *oldest = gone->next;
        picture_free(gone);
    }
    picture *o = (picture *)calloc(1, sizeof(picture));
    if (!o)
        return NULL;
    o->w = w;
    o->h = h;
    o->colour = colour;
    o->under = under;
    o->used = ++clock;
    o->next = p->others;
    p->others = o;
    return o;
}

/* o->w x o->h of the drawing p. It is PIC_BAD without memory, or if the user has stopped it. */
static void drawing_make(const picture *p, picture *o)
{
    int w = o->w, h = o->h;
    while ((int64_t)w * h > MOST_DRAWN) {
        w = (w + 1) / 2;
        h = (h + 1) / 2;
    }
    o->bits_w = w;
    o->bits_h = h;
    uint8_t *rgba = (uint8_t *)calloc((uint32_t)w * h, 4), *line = (uint8_t *)malloc((uint32_t)w * 3);
    o->bits = (uint8_t *)calloc(STRIDE(o), (uint32_t)h);
    bool good = rgba && line && o->bits && svg_draw(p->text, p->text_len, w, h, o->colour, rgba);
    const uint8_t under[3] = { GetRValue(o->under), GetGValue(o->under), GetBValue(o->under) };
    const int seen = 255 - (int)(o->under >> 24);
    for (int y = 0; good && y < h; y++) {
        const uint8_t *from = rgba + (uint32_t)y * w * 4;
        for (int x = 0; x < w; x++) {
            const int alpha = from[x * 4 + 3] * seen / 255;
            for (int k = 0; k < 3; k++) {
                const int c = o->colour & PICTURE_TINT ? (int)(o->colour >> (8 * k) & 255) : from[x * 4 + k];
                line[x * 3 + k] = (uint8_t)((c * alpha + under[k] * (255 - alpha) + 127) / 255);
            }
        }
        to_indices(o->bits + (uint32_t)(h - 1 - y) * STRIDE(o), line, w, y);
        for (int x = 0; x < w; x++)
            if (from[x * 4 + 3] < CLEAR)
                see_through(o, x, y);
    }
    free(rgba);
    free(line);
    if (!good) {
        free(o->bits);
        o->bits = NULL;
    }
    o->state = good ? PIC_GOOD : PIC_BAD;
}

static bool drawing_read(picture *p, const uint8_t *data, uint32_t len)
{
    char *text = (char *)malloc(len + 1);
    if (!text)
        return false;
    memcpy(text, data, len);
    text[len] = 0;
    free(p->own_text);
    p->text = p->own_text = text;
    p->text_len = len;
    return svg_size(text, len, &p->w, &p->h, &p->ratio);
}

/* text stays where it is as long as the picture */
void picture_of_text(picture *p, const char *text)
{
    p->text = text;
    p->text_len = (uint32_t)strlen(text);
    p->state = svg_size(text, p->text_len, &p->w, &p->h, &p->ratio) ? PIC_GOOD : PIC_BAD;
}

/* Now, or later, by picture_finish(), if it takes long */
static picture *drawing_of(picture *p, int w, int h, COLORREF colour, COLORREF under)
{
    picture *o = other_find(p, w, h, colour, under);
    if (!o || o->state != PIC_WAITS)
        return o;
    if (p->text_len > 30000 || (int64_t)w * h > 200000) {
        p->unfinished = true;
        return NULL;
    }
    int (*const was)(void) = work_goes_on;
    work_goes_on = NULL;                /* not while the window is painted */
    drawing_make(p, o);
    work_goes_on = was;
    return o;
}

bool picture_finish(picture *p)
{
    bool any = false;
    p->unfinished = false;
    for (picture *o = p->others; o; o = o->next)
        if (o->state == PIC_WAITS) {
            /* The window may be painted meanwhile, and the list change */
            picture own = *o;
            drawing_make(p, &own);
            picture *there = p->others;
            while (there && !(there->w == own.w && there->h == own.h && there->colour == own.colour &&
                              there->under == own.under))
                there = there->next;
            if (there && there->state == PIC_WAITS) {
                there->bits = own.bits;
                there->mask = own.mask;
                there->bits_w = own.bits_w;
                there->bits_h = own.bits_h;
                there->state = own.state;
            } else {
                free(own.bits);
                free(own.mask);
            }
            any = true;
            p->finished++;
            break;
        }
    for (const picture *o = p->others; o; o = o->next)
        p->unfinished = p->unfinished || o->state == PIC_WAITS;
    return any;
}

/* ------------------------------------------------------------- all of them */

void picture_clear(picture *p)
{
    while (p->others) {
        picture *o = p->others;
        p->others = o->next;
        picture_free(o);
    }
    free(p->bits);
    free(p->mask);
    free(p->own_text);
    p->bits = p->mask = NULL;
    p->text = p->own_text = NULL;
    p->text_len = 0;
}

void picture_free(picture *p)
{
    if (!p)
        return;
    picture_clear(p);
    free(p->url);
    free(p);
}

bool picture_read(picture *p, const uint8_t *data, uint32_t len)
{
    bool good = false;
    picture_clear(p);
    if (len > 14 && !memcmp(data, "GIF8", 4))
        good = gif_read(p, data, len);
    else if (len > 45 && !memcmp(data, "\x89PNG\r\n\x1A\n", 8))
        good = png_read(p, data, len);
    else if (len > 4 && data[0] == 0xFF && data[1] == 0xD8)
        good = jpeg_read(p, data, len);
    else if (len > 10 && svg_is(data, len))
        good = drawing_read(p, data, len);
    if (!good)
        picture_clear(p);
    p->state = good ? PIC_GOOD : PIC_BAD;
    return good;
}

uint32_t picture_bytes(const picture *p)
{
    uint32_t n = p->text_len;
    for (const picture *o = p->others; o; o = o->next)
        n += picture_bytes(o);
    return n + (p->bits ? STRIDE(p) * p->bits_h : 0) + (p->mask ? MASK_STRIDE(p) * p->bits_h : 0);
}

uint32_t picture_sum(const picture *p)
{
    return ((p->hash ^ (uint32_t)(uintptr_t)p->bits ^ (uint32_t)(uintptr_t)p->text) * 31 ^
            (uint32_t)p->bits_w << 16 ^ (uint32_t)p->bits_h) * 31 + p->finished * 8 + p->state;
}

static void bits_draw(HDC dc, const picture *p, int x, int y, int w, int h)
{
    BITMAPINFO *info = (BITMAPINFO *)&colours.info;
    const UINT use = colours.palette ? DIB_PAL_COLORS : DIB_RGB_COLORS;
    if (!p->bits)
        return;
    if (p->mask) {                      /* black where the picture comes, the rest stays */
        struct { BITMAPINFOHEADER head; RGBQUAD rgb[2]; } two = { .rgb = { { 0, 0, 0, 0 }, { 255, 255, 255, 0 } } };
        two.head = colours.info.head;
        two.head.biWidth = p->bits_w;
        two.head.biHeight = p->bits_h;
        two.head.biBitCount = 1;
        StretchDIBits(dc, x, y, w, h, 0, 0, p->bits_w, p->bits_h, p->mask, (BITMAPINFO *)&two, DIB_RGB_COLORS,
                      SRCAND);
    }
    info->bmiHeader.biWidth = p->bits_w;
    info->bmiHeader.biHeight = p->bits_h;
    if (w == p->bits_w && h == p->bits_h && !p->mask)
        SetDIBitsToDevice(dc, x, y, w, h, 0, 0, 0, (UINT)h, p->bits, info, use);
    else
        StretchDIBits(dc, x, y, w, h, 0, 0, p->bits_w, p->bits_h, p->bits, info, use, p->mask ? SRCPAINT : SRCCOPY);
}

void picture_draw(HDC dc, picture *p, int x, int y, int w, int h, COLORREF colour, COLORREF under)
{
    if (w <= 0 || h <= 0 || w > 16000 || h > 16000)
        return;
    const picture *o = p->text ? drawing_of(p, w, h, colour, under) : p;
    if (o)
        bits_draw(dc, o, x, y, w, h);
    if (o && !p->text && under >> 24) {
        const RECT r = { x, y, x + w, y + h };
        RECT seen;
        if (GetClipBox(dc, &seen) != NULLREGION && IntersectRect(&seen, &seen, &r))
            veil_draw(dc, (255 - (under >> 24)) << 24 | (under & 0xFFFFFFu), &r, &seen);
    }
}

/* a x b of them in one */
static const picture *tiles_of(picture *p, int a, int b)
{
    picture *o = other_find(p, p->bits_w * a, p->bits_h * b, 0, 0);
    if (!o || o->state != PIC_WAITS)
        return o;
    o->bits_w = o->w;
    o->bits_h = o->h;
    o->state = PIC_BAD;
    o->bits = (uint8_t *)malloc(STRIDE(o) * (uint32_t)o->h);
    o->mask = p->mask ? (uint8_t *)calloc(MASK_STRIDE(o), (uint32_t)o->h) : NULL;
    if (!o->bits || (p->mask && !o->mask)) {
        free(o->bits);
        free(o->mask);
        o->bits = o->mask = NULL;
        return o;
    }
    for (int y = 0; y < o->h; y++) {
        const uint32_t from = (uint32_t)(y % p->bits_h);
        for (int i = 0; i < a; i++)
            memcpy(o->bits + (uint32_t)y * STRIDE(o) + i * p->bits_w, p->bits + from * STRIDE(p), (uint32_t)p->bits_w);
        for (int x = 0; o->mask && x < o->w; x++) {
            const int k = x % p->bits_w;
            if (p->mask[from * MASK_STRIDE(p) + (k >> 3)] & 0x80 >> (k & 7))
                o->mask[(uint32_t)y * MASK_STRIDE(o) + (x >> 3)] |= (uint8_t)(0x80 >> (x & 7));
        }
    }
    o->state = PIC_GOOD;
    return o;
}

/* Again and again over `area`; one of them is at x, y */
void picture_tile(HDC dc, picture *p, const RECT *area, int x, int y, int w, int h, bool across, bool down,
                  COLORREF colour, COLORREF under)
{
    if (w <= 0 || h <= 0 || w > 16000 || h > 16000)
        return;
    const picture *o = p->text ? drawing_of(p, w, h, colour, under) : p;
    if (!o || !o->bits)
        return;
    if (across && x > area->left)
        x -= (x - area->left + w - 1) / w * w;
    if (across && x + w <= area->left)
        x += (area->left - x) / w * w;
    if (down && y > area->top)
        y -= (y - area->top + h - 1) / h * h;
    if (down && y + h <= area->top)
        y += (area->top - y) / h * h;
    if (w == o->bits_w && h == o->bits_h && !p->text && w * h < 64 * 64) {
        const int a = across && w < 96 ? (127 + w) / w : 1, b = down && h < 96 ? (127 + h) / h : 1;
        const picture *more = a * b > 1 ? tiles_of(p, a, b) : NULL;
        if (more && more->bits) {
            o = more;
            w *= a;
            h *= b;
        }
    }
    for (int ty = y; ty < area->bottom; ty += h) {
        for (int tx = x; tx < area->right; tx += w) {
            bits_draw(dc, o, tx, ty, w, h);
            if (!across)
                break;
        }
        if (!down)
            break;
    }
}

/* --------------------------------------------------- gradients and veils */

#define SHADES  256             /* from one end to the other */
#define STRIP   16              /* rows at a time */

void gradient_draw(HDC dc, const gradient *g, const RECT *area, const RECT *clip)
{
    /* Where the dots are does not depend on what is drawn */
    const int left = area->left + ((clip->left - area->left) & ~7), top = area->top + ((clip->top - area->top) & ~7),
              w = clip->right - left, h = clip->bottom - top;
    if (w <= 0 || h <= 0 || w > MAX_SIDE)
        return;
    uint8_t (*shade)[4] = (uint8_t (*)[4])malloc(SHADES * 4);
    uint8_t *line = (uint8_t *)malloc((uint32_t)w * 3), *opaque = (uint8_t *)malloc((uint32_t)w);
    picture strip;
    memset(&strip, 0, sizeof(strip));
    strip.bits_w = w;
    strip.bits_h = STRIP;
    strip.bits = (uint8_t *)malloc(STRIDE(&strip) * STRIP);
    if (shade && line && opaque && strip.bits) {
        bool clear = false;
        int k = 0;
        for (int i = 0; i < SHADES; i++) {
            const float t = (float)i / (SHADES - 1);
            while (k + 1 < g->count && g->stop[k + 1].at <= t)
                k++;
            const uint32_t a = g->stop[k].colour, b = g->stop[k + 1 < g->count && t > g->stop[k].at ? k + 1 : k].colour;
            const float far_off = k + 1 < g->count ? g->stop[k + 1].at - g->stop[k].at : 0;
            const float part = far_off > 0 && t > g->stop[k].at ? (t - g->stop[k].at) / far_off : 0;
            for (int j = 0; j < 4; j++) {
                const float from = (float)(a >> (8 * j) & 255), to = (float)(b >> (8 * j) & 255);
                shade[i][j] = (uint8_t)(from + (to - from) * part + 0.5f);
            }
            clear = clear || shade[i][3] > 3;
        }
        if (clear)
            strip.mask = (uint8_t *)malloc(MASK_STRIDE(&strip) * STRIP);
        for (int y = 0; y < h; y += STRIP) {
            if (strip.mask)
                memset(strip.mask, 0, MASK_STRIDE(&strip) * STRIP);
            for (int row = 0; row < STRIP; row++) {
                const float py = (float)(top - area->top + y + row) + 0.5f - g->y,
                            px = (float)(left - area->left) + 0.5f - g->x;
                /* 16 bits after the point: they only add from here on */
                float u = px * g->dx + (g->radial ? 0 : py * g->dy);
                const float v = g->radial ? py * g->dy : 0;
                if (g->radial) {
                    for (int x = 0; x < w; x++, u += g->dx) {
                        const float d = u * u + v * v;
                        const int i = d >= 1 ? SHADES - 1 : (int)((float)sqrt((double)d) * (SHADES - 1) + 0.5f);
                        memcpy(line + x * 3, shade[i], 3);
                        opaque[x] = (uint8_t)(255 - shade[i][3]);
                    }
                } else {
                    const float most = 16000;
                    int32_t at = (int32_t)((u < -most ? -most : u > most ? most : u) * 65536);
                    const int32_t step = (int32_t)(g->dx * 65536);
                    for (int x = 0; x < w; x++, at += step) {
                        const int i = at <= 0 ? 0 : at >= 65536 ? SHADES - 1 : at * (SHADES - 1) >> 16;
                        memcpy(line + x * 3, shade[i], 3);
                        opaque[x] = (uint8_t)(255 - shade[i][3]);
                    }
                }
                to_indices(strip.bits + (uint32_t)(STRIP - 1 - row) * STRIDE(&strip), line, w, y + row);
                for (int x = 0; clear && strip.mask && x < w; x++)
                    if (opaque[x] < 252 && bayer[row & 7][(x + 3) & 7] * 4 >= opaque[x])
                        see_through(&strip, x, row);
            }
            bits_draw(dc, &strip, left, top + y, w, STRIP);
        }
    }
    free(strip.bits);
    free(strip.mask);
    free(shade);
    free(line);
    free(opaque);
}

/* Dots of the colour, so many as it is opaque: colours do not mix here */
void veil_draw(HDC dc, uint32_t colour, const RECT *area, const RECT *clip)
{
    enum { SIDE = 64 };
    const COLORREF c = colours_solid(colour & 0xFFFFFFu);
    const uint8_t two[6] = { GetRValue(c), GetGValue(c), GetBValue(c), GetRValue(c), GetGValue(c), GetBValue(c) };
    const int opaque = 255 - (int)(colour >> 24);
    uint8_t index[2];
    picture tile;
    memset(&tile, 0, sizeof(tile));
    tile.bits_w = tile.bits_h = SIDE;
    tile.bits = (uint8_t *)malloc(SIDE * SIDE);
    if (!tile.bits)
        return;
    to_indices(index, two, 2, 0);       /* the second has the middle of the pattern: the nearest colour */
    memset(tile.bits, index[1], SIDE * SIDE);
    for (int y = 0; y < SIDE; y++)
        for (int x = 0; x < SIDE; x++)
            if (bayer[y & 7][x & 7] * 4 >= opaque)
                see_through(&tile, x, y);
    const int left = area->left + (clip->left - area->left) / SIDE * SIDE,
              top = area->top + (clip->top - area->top) / SIDE * SIDE;
    const int saved = SaveDC(dc);
    IntersectClipRect(dc, clip->left, clip->top, clip->right, clip->bottom);
    for (int y = top; y < clip->bottom; y += SIDE)
        for (int x = left; x < clip->right; x += SIDE)
            bits_draw(dc, &tile, x, y, SIDE, SIDE);
    RestoreDC(dc, saved);
    free(tile.bits);
    free(tile.mask);
}
