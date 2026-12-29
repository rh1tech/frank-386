/*
 * gdi_text.c - fonts and text output.
 *
 * The faces of Windows' raster font files WIN.INI's [fonts] names or
 * AddFontResource adds (fontfile.c), at their sizes, made larger by whole
 * numbers; else the 8x16 VGA glyphs (CP866), larger the same way. ANSI
 * text is Windows-1251 and is mapped to those glyphs; OEM_CHARSET fonts
 * take bytes as CP866. The proportional "System" face is made by trimming
 * each glyph's empty columns; the fixed faces use the full 8-pixel cell.
 * Bold is synthesized by a second pass one pixel to the right, italic by
 * slanting the rows.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include <string.h>
#include "wincore.h"
#include "fontfile.h"
#include "truetype.h"

extern const uint8_t win_font8x16[4096];

#define CELL_H   16
#define ASCENT   13
#define DESCENT  3

/* Windows-1251 0x80..0xFF -> CP866 glyph. */
static const uint8_t ansi_to_oem[128] = {
    /* 80 */ '?', '?', '\'', '?', '"', 0xFA, '+', '+', '?', '%', '?', '<', '?', '?', '?', '?',
    /* 90 */ '?', '\'', '\'', '"', '"', 0xF9, '-', '-', '?', 'T', '?', '>', '?', '?', '?', '?',
    /* A0 */ 0xFF, 0xF6, 0xF7, 'J', 0xFD, '?', '|', 0x15, 0xF0, 'c', 0xF2, '<', 0xAA, '-', 'R', 0xF4,
    /* B0 */ 0xF8, '+', 'I', 'i', '?', 0xE6, 0x14, 0xFA, 0xF1, 0xFC, 0xF3, '>', 'j', 'S', 's', 0xF5,
    /* C0 */ 0x80, 0x81, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8A, 0x8B, 0x8C, 0x8D, 0x8E, 0x8F,
    /* D0 */ 0x90, 0x91, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9A, 0x9B, 0x9C, 0x9D, 0x9E, 0x9F,
    /* E0 */ 0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7, 0xA8, 0xA9, 0xAA, 0xAB, 0xAC, 0xAD, 0xAE, 0xAF,
    /* F0 */ 0xE0, 0xE1, 0xE2, 0xE3, 0xE4, 0xE5, 0xE6, 0xE7, 0xE8, 0xE9, 0xEA, 0xEB, 0xEC, 0xED, 0xEE, 0xEF,
};

uint8_t win_ansi_to_oem(uint8_t c)
{
    return c < 0x80 ? c : ansi_to_oem[c - 0x80];
}

/* the first ANSI character drawn with the glyph; '?' for those none is */
uint8_t win_oem_to_ansi(uint8_t c)
{
    if (c < 0x80)
        return c;
    for (int i = 0; i < 128; i++)
        if (ansi_to_oem[i] == c)
            return (uint8_t)(0x80 + i);
    return '?';
}

/* Per glyph: first used column and used width (proportional face). */
static uint8_t glyph_left[256], glyph_width[256];

void gdi_text_init(void)
{
    for (int c = 0; c < 256; c++) {
        unsigned bits = 0;
        for (int y = 0; y < CELL_H; y++)
            bits |= win_font8x16[c * CELL_H + y];
        if (!bits) {
            glyph_left[c] = 0;
            glyph_width[c] = 4;         /* blank: space-sized */
            continue;
        }
        int l = 0, r = 7;
        while (!(bits & (1u << l))) l++;
        while (!(bits & (1u << r))) r--;
        glyph_left[c] = (uint8_t)l;
        glyph_width[c] = (uint8_t)(r - l + 1);
    }

    static const struct { int idx; int fixed; int oem; const char *face; } faces[] = {
        { SYSTEM_FONT, 0, 0, "System" },
        { ANSI_VAR_FONT, 0, 0, "MS Sans Serif" },
        { DEVICE_DEFAULT_FONT, 0, 0, "System" },
        { SYSTEM_FIXED_FONT, 1, 0, "Fixedsys" },
        { ANSI_FIXED_FONT, 1, 0, "Courier" },
        { OEM_FIXED_FONT, 1, 1, "Terminal" },
    };
    for (unsigned i = 0; i < sizeof(faces) / sizeof(faces[0]); i++) {
        LOGFONT lf;
        memset(&lf, 0, sizeof(lf));
        lf.lfHeight = CELL_H;
        lf.lfWeight = FW_NORMAL;
        lf.lfCharSet = faces[i].oem ? OEM_CHARSET : ANSI_CHARSET;
        lf.lfPitchAndFamily = faces[i].fixed ? FIXED_PITCH : VARIABLE_PITCH;
        lstrcpyn(lf.lfFaceName, faces[i].face, LF_FACESIZE);
        HFONT h = CreateFontIndirect(&lf);
        win_sys.stock[faces[i].idx] = h;
        win_handle_set_stock(h);
    }
}

/* the icons' titles' font (SystemParametersInfo's SPI_GETICONTITLELOGFONT),
 * made once */
HFONT WINAPI GetSystemIconFont(void)
{
    static HFONT f;
    if (!f) {
        LOGFONT lf;
        memset(&lf, 0, sizeof(lf));
        lf.lfHeight = -8;
        lf.lfWeight = FW_NORMAL;
        lf.lfCharSet = ANSI_CHARSET;
        lf.lfPitchAndFamily = VARIABLE_PITCH | FF_SWISS;
        lstrcpy(lf.lfFaceName, "MS Sans Serif");
        f = CreateFontIndirect(&lf);
    }
    return f;
}

/* the extent of the first count characters, how many of them fit in max
 * (fit NULL: none asked), where each ends (dx NULL: none asked) */
BOOL WINAPI GetTextExtentEx(HDC h, LPCSTR s, int count, int max, LPINT fit, LPINT dx, LPSIZE size)
{
    SIZE sz = { 0, 0 };
    int n = 0;
    if (!s || count < 0)
        return FALSE;
    for (int i = 1; i <= count; i++) {
        if (!GetTextExtentPoint(h, s, i, &sz))
            return FALSE;
        if (dx)
            dx[i - 1] = sz.cx;
        if (sz.cx <= max)
            n = i;
    }
    if (!count && !GetTextExtentPoint(h, s, 0, &sz))
        return FALSE;
    if (fit)
        *fit = n;
    if (size)
        *size = sz;
    return TRUE;
}

HFONT WINAPI CreateFontIndirect(const LOGFONT *lf)
{
    wfont *f = (wfont *)win_alloc(sizeof(*f));
    if (!f)
        return 0;
    HFONT h = win_handle_alloc(WOBJ_FONT, f);
    if (!h) {
        win_free(f);
        return 0;
    }
    f->lf = *lf;
    const char *n = lf->lfFaceName;
    f->fixed = (lf->lfPitchAndFamily & 3) == FIXED_PITCH ||
               !lstrcmpi(n, "Courier") || !lstrcmpi(n, "Courier New") ||
               !lstrcmpi(n, "Fixedsys") || !lstrcmpi(n, "Terminal");
    f->bold = lf->lfWeight >= 600;
    f->height = CELL_H;
    memset(&f->real, 0, sizeof(f->real));
    return h;
}

HFONT WINAPI CreateFont(int h, int w, int esc, int orient, int weight,
                        BYTE italic, BYTE underline, BYTE strike, BYTE charset,
                        BYTE outprec, BYTE clipprec, BYTE quality, BYTE pitch,
                        LPCSTR face)
{
    LOGFONT lf;
    memset(&lf, 0, sizeof(lf));
    lf.lfHeight = h; lf.lfWidth = w; lf.lfEscapement = esc; lf.lfOrientation = orient;
    lf.lfWeight = weight; lf.lfItalic = italic; lf.lfUnderline = underline;
    lf.lfStrikeOut = strike; lf.lfCharSet = charset; lf.lfOutPrecision = outprec;
    lf.lfClipPrecision = clipprec; lf.lfQuality = quality; lf.lfPitchAndFamily = pitch;
    if (face)
        lstrcpyn(lf.lfFaceName, face, LF_FACESIZE);
    return CreateFontIndirect(&lf);
}

const wfont *gdi_font(HFONT h)
{
    const wfont *f = (const wfont *)win_handle_get(h, WOBJ_FONT);
    return f ? f : (const wfont *)win_handle_get(win_sys.stock[SYSTEM_FONT], WOBJ_FONT);
}

static inline unsigned glyph_of(const wfont *f, unsigned char ch)
{
    if (ch < 0x80 || f->lf.lfCharSet == OEM_CHARSET)
        return ch;
    /* the VGA glyphs have signs where CP866 has these two letters */
    if (ch == 0xA8 || ch == 0xB8)               /* Cyrillic IO: IE, without the dots */
        return ch == 0xA8 ? 0x85 : 0xA5;
    return ansi_to_oem[ch - 0x80];
}

/* ---------------------------------------------------------------- realizing */

/* face names that stand for each other: the first the second */
static const char *const alias[][2] = {
    { "Helv", "MS Sans Serif" }, { "Helvetica", "MS Sans Serif" },
    { "Arial", "MS Sans Serif" }, { "Tms Rmn", "MS Serif" }, { "Times", "MS Serif" },
    { "Times New Roman", "MS Serif" }, { "Courier New", "Courier" },
};

/* a face's name without " Cyr" (a Cyrillic face's family's: "Arial Cyr"
 * is "Arial"), and that as an alias's face ("Arial": "MS Sans Serif") */
static void base_name(const char *name, char out[LF_FACESIZE])
{
    int n = lstrlen(name);
    lstrcpyn(out, name, LF_FACESIZE);
    if (n > 4 && n < LF_FACESIZE && !lstrcmpi(name + n - 4, " Cyr"))
        out[n - 4] = 0;
}

static void canonical(const char *name, char out[LF_FACESIZE])
{
    base_name(name, out);
    for (unsigned i = 0; i < sizeof(alias) / sizeof(alias[0]); i++)
        if (!lstrcmpi(out, alias[i][0])) {
            lstrcpyn(out, alias[i][1], LF_FACESIZE);
            return;
        }
}

/* 2 the same face (" Cyr" or not), 1 one standing for the other, 0 not */
static int same_face(const char *a, const char *b)
{
    char ca[LF_FACESIZE], cb[LF_FACESIZE];
    base_name(a, ca);
    base_name(b, cb);
    if (!lstrcmpi(ca, cb))
        return 2;
    canonical(a, ca);
    canonical(b, cb);
    return !lstrcmpi(ca, cb);
}

/* the VGA glyphs' own names: theirs unless a font file has the face */
static int vga_name(const char *n)
{
    return !*n || !lstrcmpi(n, "System") || !lstrcmpi(n, "Fixedsys") || !lstrcmpi(n, "Terminal");
}

/* the font files' face nearest the font asked for at height key (pixels;
 * < 0 the characters' height, > 0 the cell's, 0 the default, 8 points),
 * and the whole number it is made larger by; NULL: the VGA glyphs' */
static wface *pick(const LOGFONT *lf, int key, int *scale)
{
    wface *const *list;
    int n = font_faces(&list);
    int target = key < 0 ? -key : key, cell = key >= 0;
    if (!target)
        target = 13;
    int fam = lf->lfPitchAndFamily & 0xf0, fixed = (lf->lfPitchAndFamily & 3) == FIXED_PITCH;
    int oem = lf->lfCharSet == OEM_CHARSET;
    wface *best = NULL;
    long best_score = 0;
    for (int pass = 0; pass < 2 && !best; pass++) {
        if (pass && (vga_name(lf->lfFaceName) || (!fam && !fixed)))
            break;                      /* no face by its name: the family's */
        for (int i = 0; i < n; i++) {
            wface *f = list[i];
            int same = pass ? 0 : same_face(lf->lfFaceName, f->name);
            if (!pass && !same)
                continue;
            if (pass && ((fam && (f->pitch_family & 0xf0) != fam) ||
                         (fixed && (f->pitch_family & 1)) || oem != (f->charset == OEM_CHARSET)))
                continue;
            long score;
            int s = 1;
            if (f->tt) {                /* TrueType: the very size (an exact raster one first) */
                score = 1;
            } else {
                int h = cell ? f->height : f->height - f->ileading;
                if (h <= 0)
                    continue;
                s = target >= 2 * h ? target / h : 1;
                if (s > 8)
                    s = 8;
                int got = h * s;
                score = got <= target ? (long)(target - got) * 4 : (long)(got - target) * 6 + 2;
                /* made larger: only when no face's own size is near, as
                 * Windows' mapper does (a 3-pixel face five times over is
                 * blocks, not letters) */
                score += s > 1 ? 30L * (s - 1) : 0;
            }
            score += same == 1 ? 40 : 0;    /* the face itself before one for it */
            /* of a family's faces ("Arial", "Arial Cyr"): one with the
             * Windows-1251 letters first (the text is), then the very name */
            if (same == 2 && !f->cyrillic && lf->lfCharSet != SYMBOL_CHARSET)
                score += 5;
            if (same == 2 && lstrcmpi(lf->lfFaceName, f->name))
                score += 1;
            score += (lf->lfWeight >= 600) != (f->weight >= 600) ? 3 : 0;
            score += !lf->lfItalic && f->italic ? 100 : lf->lfItalic && !f->italic ? 3 : 0;
            if (!best || score < best_score) {
                best = f;
                best_score = score;
                *scale = s;
            }
        }
    }
    return best;
}

/* the font as the DC has it: its height in the DC's units on the device */
static const wreal *realize(const wdc *dc, const wfont *cf)
{
    wfont *f = (wfont *)cf;
    int key = f->lf.lfHeight;
    if (dc && dc->mapmode != MM_TEXT && key) {
        int d = gdi_ly_to_dy((wdc *)dc, key < 0 ? -key : key);
        d = d < 0 ? -d : d;
        key = key < 0 ? -(d ? d : 1) : (d ? d : 1);
    }
    if (f->real.height && f->real.key == key)
        return &f->real;
    wreal r;
    memset(&r, 0, sizeof(r));
    r.key = key;
    int scale = 1;
    wface *face = pick(&f->lf, key, &scale);
    const wttsize *tt = face && face->tt ? font_tt_size(face, key) : NULL;
    if (tt) {                           /* TrueType, at its size */
        face->used = 1;
        r.face = face;
        r.scale = 1;
        r.bold = f->lf.lfWeight >= 600 && face->weight < 600;
        r.italic = f->lf.lfItalic && !face->italic;
        r.fixed = !(face->pitch_family & 1);
        r.height = tt->height;
        r.ascent = tt->ascent;
        r.ileading = tt->ileading;
        r.eleading = tt->eleading;
        r.avgw = tt->avgw + r.bold;
        r.maxw = tt->maxw + r.bold;
    } else if (face && !face->tt && font_data(face)) {
        face->used = 1;
        r.face = face;
        r.scale = scale;
        r.bold = f->lf.lfWeight >= 600 && face->weight < 600;
        r.italic = f->lf.lfItalic && !face->italic;
        r.fixed = !(face->pitch_family & 1);
        r.height = face->height * scale;
        r.ascent = face->ascent * scale;
        r.ileading = face->ileading * scale;
        r.eleading = face->eleading * scale;
        r.avgw = face->avgw * scale + r.bold;
        r.maxw = face->maxw * scale + r.bold;
    } else {
        int c = key > 0 ? key : key < 0 ? -key + 2 : CELL_H;
        scale = c >= 2 * CELL_H ? c / CELL_H : 1;
        if (scale > 8)
            scale = 8;
        r.scale = scale;
        r.bold = f->bold;
        r.italic = f->lf.lfItalic != 0;
        r.fixed = f->fixed;
        r.height = CELL_H * scale;
        r.ascent = ASCENT * scale;
        r.ileading = 2 * scale;
        r.avgw = (f->fixed ? 8 : glyph_width[glyph_of(f, 'x')] + 1) * scale + r.bold;
        r.maxw = (8 + (f->fixed ? 0 : 1)) * scale + r.bold;
    }
    f->real = r;
    return &f->real;
}

static int char_width(const wreal *r, const wfont *f, unsigned char ch)
{
    int w;
    if (!r->face) {
        w = r->fixed ? 8 : glyph_width[glyph_of(f, ch)] + 1;
    } else if (r->face->tt) {
        w = font_tt_width(r->face, r->key, ch);
    } else {
        const uint8_t *cols;
        if (!font_glyph(r->face, ch, &cols, &w))
            w = r->face->avgw;
    }
    return w * r->scale + r->bold;
}

/* the font a font file's face (not the VGA glyphs) at its own height */
BOOL gdi_font_filed(HFONT h)
{
    const wfont *f = (const wfont *)win_handle_get(h, WOBJ_FONT);
    return f && realize(NULL, f)->face != NULL;
}

int gdi_char_width(const wfont *f, unsigned char ch)
{
    return char_width(realize(NULL, f), f, ch);
}

static int text_width(const wreal *r, const wfont *f, LPCSTR s, int n)
{
    int w = 0;
    for (int i = 0; i < n; i++)
        w += char_width(r, f, (unsigned char)s[i]);
    return w;
}

/* the DC, its font, and that realized for it */
static wdc *text_dc(HDC h, const wfont **f, const wreal **r)
{
    wdc *dc = gdi_dc(h);
    if (dc) {
        *f = gdi_font(dc->font);
        *r = realize(dc, *f);
    }
    return dc;
}

BOOL WINAPI GetTextExtentPoint(HDC h, LPCSTR s, int n, LPSIZE sz)
{
    const wfont *f;
    const wreal *r;
    wdc *dc = text_dc(h, &f, &r);
    if (!dc || !sz)
        return FALSE;
    if (n < 0)
        n = lstrlen(s);
    sz->cx = text_width(r, f, s, n) + dc->char_extra * n;
    sz->cy = r->height;
    if (dc->mapmode != MM_TEXT) {       /* in logical units */
        sz->cx = gdi_dx_to_lx(dc, sz->cx);
        sz->cy = gdi_dy_to_ly(dc, sz->cy);
        if (sz->cx < 0) sz->cx = -sz->cx;
        if (sz->cy < 0) sz->cy = -sz->cy;
    }
    return TRUE;
}

DWORD WINAPI GetTextExtent(HDC h, LPCSTR s, int n)
{
    SIZE sz = { 0, 0 };
    GetTextExtentPoint(h, s, n, &sz);
    return (DWORD)(WORD)sz.cx | ((DWORD)(WORD)sz.cy << 16);
}

/* a font's metrics, in pixels */
static void font_metrics(const wreal *r, const wfont *f, LPTEXTMETRIC tm)
{
    const wface *face = r->face;
    memset(tm, 0, sizeof(*tm));
    tm->tmHeight = r->height;
    tm->tmAscent = r->ascent;
    tm->tmDescent = r->height - r->ascent;
    tm->tmInternalLeading = r->ileading;
    tm->tmExternalLeading = r->eleading;
    tm->tmAveCharWidth = r->avgw;
    tm->tmMaxCharWidth = r->maxw;
    tm->tmWeight = r->bold || (!face && f->bold) ? FW_BOLD : face ? face->weight : FW_NORMAL;
    tm->tmItalic = (BYTE)(face ? face->italic || r->italic : f->lf.lfItalic);
    tm->tmUnderlined = f->lf.lfUnderline;
    tm->tmStruckOut = f->lf.lfStrikeOut;
    tm->tmFirstChar = (BYTE)(face ? face->first : 0x20);
    tm->tmLastChar = (BYTE)(face ? face->last : 0xFF);
    tm->tmDefaultChar = (BYTE)(face ? face->defchar : '?');
    tm->tmBreakChar = (BYTE)(face ? face->breakchar : ' ');
    /* bit 0 set means VARIABLE pitch (sic, Windows) */
    tm->tmPitchAndFamily = (BYTE)(face ? face->pitch_family : r->fixed ? 0 : 1);
    tm->tmCharSet = (BYTE)(face ? face->charset : f->lf.lfCharSet);
    tm->tmOverhang = r->bold;
    tm->tmDigitizedAspectX = tm->tmDigitizedAspectY = 96;
}

BOOL WINAPI GetTextMetrics(HDC h, LPTEXTMETRIC tm)
{
    const wfont *f;
    const wreal *r;
    wdc *dc = text_dc(h, &f, &r);
    if (!dc || !tm)
        return FALSE;
    font_metrics(r, f, tm);
    if (dc->mapmode != MM_TEXT) {       /* in logical units */
        int *v[] = { &tm->tmHeight, &tm->tmAscent, &tm->tmDescent, &tm->tmInternalLeading,
                     &tm->tmExternalLeading, &tm->tmAveCharWidth, &tm->tmMaxCharWidth,
                     &tm->tmOverhang };
        for (unsigned i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
            int l = i >= 5 ? gdi_dx_to_lx(dc, *v[i]) : gdi_dy_to_ly(dc, *v[i]);
            *v[i] = l < 0 ? -l : l;
        }
    }
    return TRUE;
}

/* the widths of the characters first..last (logical units) */
BOOL WINAPI GetCharWidth(HDC h, UINT first, UINT last, int *widths)
{
    const wfont *f;
    const wreal *r;
    wdc *dc = text_dc(h, &f, &r);
    if (!dc || !widths || first > last || last > 255)
        return FALSE;
    for (UINT c = first; c <= last; c++) {
        int w = char_width(r, f, (unsigned char)c);
        if (dc->mapmode != MM_TEXT) {
            w = gdi_dx_to_lx(dc, w);
            w = w < 0 ? -w : w;
        }
        widths[c - first] = w;
    }
    return TRUE;
}

/* EnumFonts, EnumFontFamilies: the stock fonts' faces (all of one size) and
 * the font files' (each of their sizes when one is named, the first of
 * each face else), the stock ones a font file has left out; what proc
 * returned last (0 stops) */
static int enum_fonts(LPCSTR face, FONTENUMPROC proc, LPARAM lp)
{
    static const int stock[] = { SYSTEM_FONT, ANSI_VAR_FONT, SYSTEM_FIXED_FONT,
                                 ANSI_FIXED_FONT, OEM_FIXED_FONT };
    wface *const *list;
    int n = font_faces(&list), r = 1;
    for (unsigned i = 0; r && i < sizeof(stock) / sizeof(stock[0]); i++) {
        const wfont *f = gdi_font(win_sys.stock[stock[i]]);
        if (face && *face && lstrcmpi(face, f->lf.lfFaceName))
            continue;
        int filed = 0;
        for (int k = 0; k < n && !filed; k++)
            filed = !lstrcmpi(list[k]->name, f->lf.lfFaceName);
        if (filed)
            continue;
        TEXTMETRIC tm;
        wreal vga;                      /* the VGA glyphs at their size */
        memset(&vga, 0, sizeof(vga));
        vga.scale = 1;
        vga.bold = f->bold;
        vga.fixed = f->fixed;
        vga.height = CELL_H;
        vga.ascent = ASCENT;
        vga.ileading = 2;
        vga.avgw = (f->fixed ? 8 : glyph_width[glyph_of(f, 'x')] + 1) + f->bold;
        vga.maxw = 8 + (f->fixed ? 0 : 1) + f->bold;
        font_metrics(&vga, f, &tm);
        r = proc(&f->lf, &tm, RASTER_FONTTYPE, lp);
    }
    for (int i = 0; r && i < n; i++) {
        wface *w = list[i];
        int seen = 0;
        if (w->tt) {                    /* TrueType: once, at 12 points */
            if (face && *face && lstrcmpi(face, w->name))
                continue;
            for (int k = 0; k < i && !seen; k++)
                seen = list[k]->tt && !lstrcmpi(list[k]->name, w->name) &&
                       (!face || !*face || (list[k]->weight == w->weight &&
                                            list[k]->italic == w->italic));
            if (seen)
                continue;
            LOGFONT lf;
            memset(&lf, 0, sizeof(lf));
            lf.lfHeight = -16;
            lf.lfWeight = w->weight;
            lf.lfItalic = (BYTE)w->italic;
            lf.lfCharSet = (BYTE)w->charset;
            lf.lfOutPrecision = OUT_STROKE_PRECIS;
            lf.lfClipPrecision = CLIP_STROKE_PRECIS;
            lf.lfQuality = PROOF_QUALITY;
            lf.lfPitchAndFamily = (BYTE)((w->pitch_family & 0xf0) |
                                         ((w->pitch_family & 1) ? VARIABLE_PITCH : FIXED_PITCH));
            lstrcpyn(lf.lfFaceName, w->name, LF_FACESIZE);
            const wttsize *tt = font_tt_size(w, lf.lfHeight);
            if (!tt)
                continue;
            lf.lfHeight = tt->height;
            lf.lfWidth = tt->avgw;
            wfont tmp;
            memset(&tmp, 0, sizeof(tmp));
            tmp.lf = lf;
            wreal real;
            memset(&real, 0, sizeof(real));
            real.face = w;
            real.scale = 1;
            real.fixed = !(w->pitch_family & 1);
            real.height = tt->height;
            real.ascent = tt->ascent;
            real.ileading = tt->ileading;
            real.eleading = tt->eleading;
            real.avgw = tt->avgw;
            real.maxw = tt->maxw;
            TEXTMETRIC tm;
            font_metrics(&real, &tmp, &tm);
            r = proc(&lf, &tm, TRUETYPE_FONTTYPE, lp);
            continue;
        }
        if (face && *face) {
            if (lstrcmpi(face, w->name))
                continue;
        } else {
            for (int k = 0; k < i && !seen; k++)
                seen = !list[k]->tt && !lstrcmpi(list[k]->name, w->name);
            if (seen)
                continue;
        }
        LOGFONT lf;
        memset(&lf, 0, sizeof(lf));
        lf.lfHeight = w->height;
        lf.lfWidth = w->avgw;
        lf.lfWeight = w->weight;
        lf.lfItalic = (BYTE)w->italic;
        lf.lfCharSet = (BYTE)w->charset;
        lf.lfPitchAndFamily = (BYTE)((w->pitch_family & 0xf0) |
                                     ((w->pitch_family & 1) ? VARIABLE_PITCH : FIXED_PITCH));
        lstrcpyn(lf.lfFaceName, w->name, LF_FACESIZE);
        wfont tmp;
        memset(&tmp, 0, sizeof(tmp));
        tmp.lf = lf;
        wreal real;
        memset(&real, 0, sizeof(real));
        real.face = w;
        real.scale = 1;
        real.fixed = !(w->pitch_family & 1);
        real.height = w->height;
        real.ascent = w->ascent;
        real.ileading = w->ileading;
        real.eleading = w->eleading;
        real.avgw = w->avgw;
        real.maxw = w->maxw;
        TEXTMETRIC tm;
        font_metrics(&real, &tmp, &tm);
        r = proc(&lf, &tm, RASTER_FONTTYPE, lp);
    }
    return r;
}

int WINAPI EnumFonts(HDC h, LPCSTR face, FONTENUMPROC proc, LPARAM lp)
{
    (void)h;
    return proc ? enum_fonts(face, proc, lp) : 0;
}

int WINAPI EnumFontFamilies(HDC h, LPCSTR family, FONTENUMPROC proc, LPARAM lp)
{
    (void)h;
    return proc ? enum_fonts(family, proc, lp) : 0;
}

/* the face's name: the font file's the font was realized with */
int WINAPI GetTextFace(HDC h, int n, LPSTR face)
{
    const wfont *f;
    const wreal *r;
    wdc *dc = text_dc(h, &f, &r);
    if (!dc)
        return 0;
    const char *name = r->face ? r->face->name : f->lf.lfFaceName;
    if (face && n > 0)
        lstrcpyn(face, name, n);
    return lstrlen(name);
}

/* one character's glyph at surface position (x, y = top of the cell) */
static void draw_char(wdc *dc, const wclip *c, const wreal *r, const wfont *f, int x, int y,
                      unsigned char ch, uint8_t color)
{
    int base = r->italic ? y + r->ascent : DIB_UPRIGHT;
    if (!r->face) {
        unsigned g = glyph_of(f, ch);
        const uint8_t *src = &win_font8x16[g * CELL_H];
        int w = r->fixed ? 8 : glyph_width[g], left = r->fixed ? 0 : glyph_left[g];
        if (r->scale == 1 && !r->italic) {
            dib_glyph8(dc->surf, c, x, y, src, CELL_H, w, left, color, r->bold);
            return;
        }
        uint8_t rows[CELL_H];
        for (int yy = 0; yy < CELL_H; yy++) {
            unsigned b = (unsigned)src[yy] >> left, o = 0;
            for (int i = 0; i < w; i++)
                if (b >> i & 1)
                    o |= 0x80u >> i;
            rows[yy] = (uint8_t)o;
        }
        dib_glyph(dc->surf, c, x, y, rows, 1, 1, w, CELL_H, r->scale, base, color);
        if (r->bold)
            dib_glyph(dc->surf, c, x + 1, y, rows, 1, 1, w, CELL_H, r->scale, base, color);
        return;
    }
    if (r->face->tt) {                  /* TrueType: its glyph at the size */
        const uint8_t *bits;
        int w, h, x0, top;
        if (!font_tt_glyph(r->face, r->key, ch, &bits, &w, &h, &x0, &top))
            return;
        int gx = x + x0, gy = y + r->ascent - top;
        dib_glyph(dc->surf, c, gx, gy, bits, (w + 7) / 8, 1, w, h, 1, base, color);
        if (r->bold)
            dib_glyph(dc->surf, c, gx + 1, gy, bits, (w + 7) / 8, 1, w, h, 1, base, color);
        return;
    }
    const uint8_t *cols;
    int w;
    if (!font_glyph(r->face, ch, &cols, &w) || !w)
        return;
    int h = r->face->height;            /* column by column in the font */
    dib_glyph(dc->surf, c, x, y, cols, 1, h, w, h, r->scale, base, color);
    if (r->bold)
        dib_glyph(dc->surf, c, x + 1, y, cols, 1, h, w, h, r->scale, base, color);
}

/* The lines of an underlined or struck out text, w wide. */
static void draw_rules(wdc *dc, const wclip *c, const wreal *r, const wfont *f, int x, int y, int w, uint8_t color)
{
    if (!f->lf.lfUnderline && !f->lf.lfStrikeOut)
        return;
    wfill fl;
    memset(&fl, 0, sizeof(fl));
    fl.kind = WFILL_SOLID;
    fl.solid = color;
    if (f->lf.lfUnderline) {
        RECT u = { x, y + r->ascent + r->scale, x + w, y + r->ascent + 2 * r->scale };
        dib_fill_rect(dc->surf, c, &u, &fl, 0xF0);
    }
    if (f->lf.lfStrikeOut) {
        int t = y + r->ascent - (r->ascent - r->ileading) / 2;
        RECT so = { x, t, x + w, t + r->scale };
        dib_fill_rect(dc->surf, c, &so, &fl, 0xF0);
    }
}

/*
 * Draw glyphs at surface position (x, y = top of the cell). dx: optional
 * advance per character.
 */
static void draw_glyphs(wdc *dc, const wclip *c, const wreal *r, const wfont *f, int x, int y,
                        LPCSTR s, int n, const int *dx, uint8_t color)
{
    int x0 = x;
    for (int i = 0; i < n; i++) {
        int adv = dx ? dx[i] : char_width(r, f, (unsigned char)s[i]) + dc->char_extra;
        draw_char(dc, c, r, f, x, y, (unsigned char)s[i], color);
        x += adv;
    }
    draw_rules(dc, c, r, f, x0, y, x - x0, color);
}

/*
 * Text on its background on the screen, tb: some characters at a time are
 * put together where the cache has them, then written once. The screen's
 * copy in PSRAM would come in and go out for each of background, glyphs and
 * display. No advance is less than its glyph's width.
 */
#define STRIP 1024                      /* bytes of the stack */
static void draw_strips(wdc *dc, const wclip *c, const wreal *r, const wfont *f, const RECT *tb,
                        LPCSTR s, int n, const int *dx, uint8_t bk, uint8_t color)
{
    uint32_t px[STRIP / 4];
    wsurf *to = dc->surf;
    RECT v = { 0, 0, 0, 0 }, part;
    for (int i = 0; i < c->n; i++)      /* what is to be seen of it */
        if (IntersectRect(&part, &c->r[i], tb))
            UnionRect(&v, &v, &part);
    if (IsRectEmpty(&v))
        return;
    int h = v.bottom - v.top, most = STRIP / h & ~7;
    int first = 0, at = tb->left;       /* the first character not done, and where */
    for (int left = v.left, right; left < v.right; left = right) {
        right = (left & ~7) + most;     /* (whole groups of 8: what the screen is written in) */
        if (right > v.right)
            right = v.right;
        wsurf strip = { (uint8_t *)px, right - left, h, right - left, 8 };
        memset(px, bk, (size_t)((right - left) * h));
        dc->surf = &strip;
        for (int i = first, x = at; i < n && x < right; i++) {
            int adv = dx ? dx[i] : char_width(r, f, (unsigned char)s[i]) + dc->char_extra;
            if (x + adv > left)
                draw_char(dc, NULL, r, f, x - left, tb->top - v.top, (unsigned char)s[i], color);
            x += adv;
            if (x <= right) {
                first = i + 1;
                at = x;
            }
        }
        draw_rules(dc, NULL, r, f, tb->left - left, tb->top - v.top, tb->right - tb->left - r->bold, color);
        dc->surf = to;
        dib_show(to);
        dib_blit(to, c, left, v.top, right - left, h, &strip, 0, 0, NULL, 0xCC, 0, 0);
        dib_show_end();
    }
}

BOOL WINAPI ExtTextOut(HDC h, int x, int y, UINT opts, const RECT *rc,
                       LPCSTR s, UINT n, const int *dx)
{
    const wfont *f;
    const wreal *r;
    wdc *dc = text_dc(h, &f, &r);
    if (!dc)
        return FALSE;
    if (!s)
        n = 0;
    if (dc->meta)
        return mf_text(dc, x, y, opts, rc, s, (int)n, dx, 1);
    if (dc->align & TA_UPDATECP) {
        x = dc->cur.x;
        y = dc->cur.y;
    }
    int w = 0, over = 0;                /* glyphs wider than their advance */
    if (dx)
        for (UINT i = 0; i < n; i++) {
            over |= dx[i] < char_width(r, f, (unsigned char)s[i]);
            w += dx[i];
        }
    else
        w = text_width(r, f, s, (int)n) + dc->char_extra * (int)n;

    /* the reference point on the device, the text placed from it in pixels
     * (the glyphs are the realized font's size) */
    int sx = x, sy = y;
    gdi_lp_to_dp(dc, &sx, &sy);
    switch (dc->align & TA_CENTER) {
    case TA_RIGHT:  sx -= w; break;
    case TA_CENTER: sx -= w / 2; break;
    default: break;
    }
    switch (dc->align & TA_BASELINE) {
    case TA_BOTTOM:   sy -= r->height; break;
    case TA_BASELINE: sy -= r->ascent; break;
    default: break;
    }
    if (dc->align & TA_UPDATECP) {
        int lw = dc->mapmode == MM_TEXT ? w : gdi_dx_to_lx(dc, w);
        if ((dc->align & TA_CENTER) == TA_RIGHT)
            dc->cur.x = x - lw;
        else if ((dc->align & TA_CENTER) != TA_CENTER)
            dc->cur.x = x + lw;
    }

    int lean = r->italic ? r->height / 3 + 1 : 0;
    RECT tb = { sx, sy, sx + w + r->bold, sy + r->height };
    RECT orc = { 0, 0, 0, 0 };
    if (rc && (opts & (ETO_OPAQUE | ETO_CLIPPED))) {
        orc = *rc;
        gdi_lp_to_dp(dc, &orc.left, &orc.top);
        gdi_lp_to_dp(dc, &orc.right, &orc.bottom);
    }
    RECT bounds = tb;
    bounds.left -= lean;
    bounds.right += lean;
    if (rc && (opts & ETO_OPAQUE))
        UnionRect(&bounds, &bounds, &orc);
    if (rc && (opts & ETO_CLIPPED))
        IntersectRect(&bounds, &bounds, &orc);
    /* clip list, optionally narrowed to rc */
    wclip cl;
    const wclip *c = gdi_dc_clip(dc, &cl);
    RECT local[32];
    wclip lc = { local, 0 };
    if (rc && (opts & ETO_CLIPPED)) {
        for (int i = 0; i < c->n && lc.n < 32; i++)
            if (IntersectRect(&local[lc.n], &c->r[i], &orc))
                lc.n++;
        c = &lc;
    }

    gdi_begin_draw(dc, &bounds);
    wfill bkf;
    memset(&bkf, 0, sizeof(bkf));
    bkf.kind = WFILL_SOLID;
    bkf.solid = gdi_color_index(dc, dc->bk);
    RECT on;
    int boxed = rc && (opts & ETO_OPAQUE);
    int strips = n && dc->is_screen && dc->surf->bpp == 8 && !r->italic && !(r->face && r->face->tt) &&
                 !over && dc->char_extra >= 0 && r->height <= STRIP / 16 &&
                 (dc->bkmode == OPAQUE ||
                  (boxed && IntersectRect(&on, &tb, &orc) && EqualRect(&on, &tb)));
    if (boxed) {
        wclip full;
        const wclip *fc = gdi_dc_clip(dc, &full);
        if (strips || !n)
            dib_show(dc->surf);
        if (strips && IntersectRect(&on, &tb, &orc)) {      /* around the text */
            RECT e[4] = {
                { orc.left, orc.top, orc.right, on.top },
                { orc.left, on.top, on.left, on.bottom },
                { on.right, on.top, orc.right, on.bottom },
                { orc.left, on.bottom, orc.right, orc.bottom },
            };
            for (int i = 0; i < 4; i++)
                dib_fill_rect(dc->surf, fc, &e[i], &bkf, 0xF0);
        } else {
            dib_fill_rect(dc->surf, fc, &orc, &bkf, 0xF0);
        }
        dib_show_end();
    }
    uint8_t color = gdi_color_index(dc, dc->text);
    if (strips) {
        draw_strips(dc, c, r, f, &tb, s, (int)n, dx, bkf.solid, color);
    } else if (n) {
        if (dc->bkmode == OPAQUE)
            dib_fill_rect(dc->surf, c, &tb, &bkf, 0xF0);
        draw_glyphs(dc, c, r, f, sx, sy, s, (int)n, dx, color);
    }
    if (strips || !n)                   /* (all shown already) */
        dib_show(dc->surf);
    gdi_end_draw(dc, &bounds);
    return TRUE;
}

BOOL WINAPI TextOut(HDC h, int x, int y, LPCSTR s, int n)
{
    if (n < 0)
        n = lstrlen(s);
    wdc *dc = gdi_dc(h);
    if (dc && dc->meta)
        return mf_text(dc, x, y, 0, NULL, s, n, NULL, 0);
    return ExtTextOut(h, x, y, 0, NULL, s, (UINT)n, NULL);
}

/* Tab stops: positions relative to origin; none = every 8 average chars;
 * one = that interval. Returns extent as MAKELONG(cx, cy). */
static int next_tab(int pos, int origin, int ntabs, const int *tabs, int avg)
{
    int rel = pos - origin;
    if (ntabs <= 0 || !tabs) {
        int step = 8 * avg;
        return origin + (rel / step + 1) * step;
    }
    if (ntabs == 1) {
        int step = tabs[0] > 0 ? tabs[0] : 8 * avg;
        return origin + (rel / step + 1) * step;
    }
    for (int i = 0; i < ntabs; i++)
        if (tabs[i] > rel)
            return origin + tabs[i];
    return pos + gdi_char_width(gdi_font(0), ' ');
}

static LONG tabbed(HDC h, int x, int y, LPCSTR s, int n, int ntabs,
                   const int *tabs, int origin, int draw)
{
    const wfont *f;
    const wreal *r;
    wdc *dc = text_dc(h, &f, &r);
    if (!dc)
        return 0;
    if (n < 0)
        n = lstrlen(s);
    int avg = r->fixed ? 8 * r->scale : char_width(r, f, 'x');
    int pos = x, start = 0;
    UINT align = dc->align;
    if (draw)
        dc->align &= ~(UINT)(TA_UPDATECP | TA_CENTER);
    for (int i = 0; i <= n; i++) {
        if (i == n || s[i] == '\t') {
            int len = i - start;
            if (len > 0) {
                if (draw)
                    ExtTextOut(h, pos, y, 0, NULL, s + start, (UINT)len, NULL);
                pos += text_width(r, f, s + start, len) + dc->char_extra * len;
            }
            if (i < n) {
                int nt = next_tab(pos, origin, ntabs, tabs, avg);
                if (draw && dc->bkmode == OPAQUE) {
                    RECT bk = { pos, y, nt, y + r->height };
                    HBRUSH br = CreateSolidBrush(dc->bk);
                    FillRect(h, &bk, br);
                    DeleteObject(br);
                }
                pos = nt;
            }
            start = i + 1;
        }
    }
    dc->align = align;
    return (LONG)((DWORD)(WORD)(pos - x) | ((DWORD)(WORD)r->height << 16));
}

LONG WINAPI TabbedTextOut(HDC h, int x, int y, LPCSTR s, int n,
                          int ntabs, const int *tabs, int origin)
{
    return tabbed(h, x, y, s, n, ntabs, tabs, origin, 1);
}

DWORD WINAPI GetTabbedTextExtent(HDC h, LPCSTR s, int n, int ntabs, const int *tabs)
{
    return (DWORD)tabbed(h, 0, 0, s, n, ntabs, tabs, 0, 0);
}

/* ---------------------------------------------------------------- TrueType's */

/* the DC's font when it is TrueType: its file, the size's scale */
static struct ttfont *tt_of(HDC h, const wfont **fp, const wreal **rp, float *scale)
{
    const wfont *f;
    const wreal *r;
    wdc *dc = text_dc(h, &f, &r);
    if (!dc || !r->face || !r->face->tt)
        return NULL;
    struct ttfont *t = font_tt(r->face);
    *scale = font_tt_scale(r->face, r->key);
    if (!t || *scale <= 0)
        return NULL;
    if (fp)
        *fp = f;
    *rp = r;
    return t;
}

static int round_i(float v) { return (int)(v < 0 ? v - 0.5f : v + 0.5f); }

static float fixed_f(FIXED v) { return (float)v.value + (float)v.fract / 65536.0f; }

/* GGO_NATIVE's records: a TTPOLYGONHEADER each contour, TTPOLYCURVEs */
typedef struct {
    uint8_t *b;
    uint32_t n, cap;
    uint32_t hdr, rec;          /* the open contour's, curve's (0: none) */
    int      contour;
    unsigned type;              /* the open curve's */
    float    px, py, kx, ky;    /* the pen, the last control point */
} native_out;

static int put(native_out *o, const void *p, uint32_t n)
{
    if (o->n + n > o->cap) {
        uint32_t cap = o->cap ? o->cap * 2 : 512;
        while (cap < o->n + n)
            cap *= 2;
        uint8_t *b = (uint8_t *)win_alloc(cap);
        if (!b)
            return 0;
        if (o->b) {
            memcpy(b, o->b, o->n);
            win_free(o->b);
        }
        o->b = b;
        o->cap = cap;
    }
    memcpy(o->b + o->n, p, n);
    o->n += n;
    return 1;
}

static void put_fx(native_out *o, float x, float y)
{
    int32_t v[2] = { (int32_t)round_i(x * 65536.0f), (int32_t)round_i(y * 65536.0f) };
    uint8_t b[8];
    for (int i = 0; i < 2; i++) {               /* fract, then value */
        b[4 * i] = (uint8_t)v[i];
        b[4 * i + 1] = (uint8_t)(v[i] >> 8);
        b[4 * i + 2] = (uint8_t)(v[i] >> 16);
        b[4 * i + 3] = (uint8_t)(v[i] >> 24);
    }
    put(o, b, 8);
}

static void wr16le(uint8_t *p, unsigned v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }

static void native_close(native_out *o)
{
    if (o->contour && o->b) {
        uint32_t cb = o->n - o->hdr;
        wr16le(o->b + o->hdr, cb & 0xffffu);
        wr16le(o->b + o->hdr + 2, cb >> 16);
    }
    o->contour = 0;
    o->rec = 0;
}

static void native_curve(native_out *o, unsigned type)
{
    uint8_t w[4] = { (uint8_t)type, 0, 0, 0 };
    o->rec = o->n;
    o->type = type;
    put(o, w, 4);
}

static void native_point(native_out *o, float x, float y)
{
    if (o->b && o->rec) {
        uint8_t *c = o->b + o->rec + 2;
        wr16le(c, (unsigned)(c[0] | c[1] << 8) + 1u);
    }
    put_fx(o, x, y);
}

static void native_sink(void *ctx, int op, float x0, float y0, float x1, float y1)
{
    native_out *o = (native_out *)ctx;
    switch (op) {
    case TT_MOVE: {
        native_close(o);
        uint8_t h[8] = { 0, 0, 0, 0, TT_POLYGON_TYPE, 0, 0, 0 };
        o->hdr = o->n;
        put(o, h, 8);
        put_fx(o, x0, y0);
        o->contour = 1;
        o->px = x0;
        o->py = y0;
        return;
    }
    case TT_LINE:
        if (x0 == o->px && y0 == o->py)
            return;
        if (!o->rec || o->type != TT_PRIM_LINE)
            native_curve(o, TT_PRIM_LINE);
        native_point(o, x0, y0);
        o->px = x0;
        o->py = y0;
        return;
    case TT_QUAD:
        /* on in the same curve when the pen is the controls' midpoint (a
         * QSPLINE's points between controls are) */
        if (o->rec && o->type == TT_PRIM_QSPLINE && o->b &&
            (o->kx + x0) / 2 == o->px && (o->ky + y0) / 2 == o->py) {
            o->n -= 8;                          /* that point: implied */
            put_fx(o, x0, y0);
        } else {
            native_curve(o, TT_PRIM_QSPLINE);
            native_point(o, x0, y0);
        }
        native_point(o, x1, y1);
        o->kx = x0;
        o->ky = y0;
        o->px = x1;
        o->py = y1;
        return;
    default:
        native_close(o);
    }
}

/* a character's glyph: its metrics (GGO_METRICS), its bitmap (GGO_BITMAP:
 * rows top down, each a whole number of DWORDs, MSB the leftmost pixel)
 * or its outline (GGO_NATIVE), in device pixels, through mat; without a
 * buffer, the bytes it takes */
DWORD WINAPI GetGlyphOutline(HDC h, UINT ch, UINT format, LPGLYPHMETRICS gm, DWORD size,
                             void *buffer, const MAT2 *mat)
{
    const wreal *r;
    float sc;
    struct ttfont *t = tt_of(h, NULL, &r, &sc);
    if (!t || ch > 255 || format > GGO_NATIVE)
        return GDI_ERROR;
    /* x' = x eM11 + y eM21, y' = x eM12 + y eM22 */
    float m[4] = { sc, 0, 0, sc };
    if (mat) {
        m[0] = sc * fixed_f(mat->eM11);
        m[1] = sc * fixed_f(mat->eM12);
        m[2] = sc * fixed_f(mat->eM21);
        m[3] = sc * fixed_f(mat->eM22);
    }
    unsigned gi = tt_glyph_index(t, (unsigned char)ch);
    int adv = tt_advance(t, gi), w, hh, x0, top, inc_x, inc_y;
    /* upright: hinted, as it is drawn */
    tthint *hint = m[1] == 0 && m[2] == 0 && m[0] == sc && m[3] == sc ?
                   font_tt_hint(r->face, r->key) : NULL;
    uint8_t *bits;
    if (hint) {
        bits = tt_render_hinted(hint, gi, &w, &hh, &x0, &top, &inc_x);
        inc_y = 0;
    } else {
        bits = tt_render_m(t, gi, m, &w, &hh, &x0, &top);
        inc_x = round_i((float)adv * m[0]);
        inc_y = round_i((float)adv * m[1]);
    }
    if (gm) {
        gm->gmBlackBoxX = bits ? (UINT)w : 1;
        gm->gmBlackBoxY = bits ? (UINT)hh : 1;
        gm->gmptGlyphOrigin.x = bits ? x0 : 0;
        gm->gmptGlyphOrigin.y = bits ? top : 0;
        gm->gmCellIncX = (short)(inc_x + r->bold);
        gm->gmCellIncY = (short)inc_y;
    }
    DWORD need = 1;
    if (format == GGO_BITMAP) {
        uint32_t pitch = ((uint32_t)w + 31u) / 32u * 4u, from = ((uint32_t)w + 7u) / 8u;
        need = bits ? pitch * (uint32_t)hh : 0;
        if (buffer && size) {
            if (size < need) {
                need = GDI_ERROR;
            } else if (bits) {
                memset(buffer, 0, need);
                for (int y = 0; y < hh; y++)
                    memcpy((uint8_t *)buffer + pitch * (uint32_t)y, bits + from * (uint32_t)y,
                           from);
            }
        }
    } else if (format == GGO_NATIVE) {
        native_out o;
        memset(&o, 0, sizeof(o));
        if (hint) {
            int a2, drop;
            tt_hint_glyph(hint, gi, native_sink, &o, &a2, &drop);
        } else {
            tt_outline(t, gi, m, native_sink, &o);
        }
        native_close(&o);
        need = o.n;
        if (buffer && size) {
            if (size < need)
                need = GDI_ERROR;
            else if (o.b)
                memcpy(buffer, o.b, o.n);
        }
        win_free(o.b);
    }
    win_free(bits);
    return need;
}

/* a table of the font file's (its tag as the bytes are in the file: "cmap"
 * the DWORD 'pamc'; 0: the whole file) from offset; without a buffer how
 * many bytes are there */
DWORD WINAPI GetFontData(HDC h, DWORD table, DWORD offset, void *buffer, DWORD size)
{
    const wreal *r;
    float sc;
    struct ttfont *t = tt_of(h, NULL, &r, &sc);
    if (!t)
        return GDI_ERROR;
    uint32_t tag = (table & 0xffu) << 24 | (table & 0xff00u) << 8 | (table >> 8 & 0xff00u) |
                   table >> 24;
    long n = tt_table(t, tag, offset, buffer, buffer ? size : 0);
    return n < 0 ? GDI_ERROR : (DWORD)n;
}

/* the characters' A (before the glyph), B (the glyph) and C (after it)
 * widths, TrueType's */
BOOL WINAPI GetCharABCWidths(HDC h, UINT first, UINT last, LPABC abc)
{
    const wreal *r;
    float sc;
    struct ttfont *t = tt_of(h, NULL, &r, &sc);
    wdc *dc = gdi_dc(h);
    if (!t || !dc || !abc || first > last || last > 255)
        return FALSE;
    for (UINT c = first; c <= last; c++) {
        const uint8_t *rows;
        int adv = font_tt_width(r->face, r->key, (unsigned char)c), w, hh, x0, top;
        ABC *a = &abc[c - first];
        if (font_tt_glyph(r->face, r->key, (unsigned char)c, &rows, &w, &hh, &x0, &top)) {
            a->abcA = x0;
            a->abcB = (UINT)w;
            a->abcC = adv - x0 - w + r->bold;
        } else {
            a->abcA = 0;
            a->abcB = 0;
            a->abcC = adv + r->bold;
        }
        if (dc->mapmode != MM_TEXT) {
            int v = gdi_dx_to_lx(dc, (int)a->abcB);
            a->abcA = gdi_dx_to_lx(dc, a->abcA);
            a->abcB = (UINT)(v < 0 ? -v : v);
            a->abcC = gdi_dx_to_lx(dc, a->abcC);
        }
    }
    return TRUE;
}

/* the kerning table's pairs of the characters it has (pixels) */
typedef struct {
    unsigned g[256];
    LPKERNINGPAIR out;
    int max, n;
    float scale;
} kern_ctx;

static void kern_pair(void *ctx, unsigned left, unsigned right, int value)
{
    kern_ctx *k = (kern_ctx *)ctx;
    int amount = round_i((float)value * k->scale);
    for (unsigned a = 0x20; a < 256; a++) {
        if (k->g[a] != left)
            continue;
        for (unsigned b = 0x20; b < 256; b++) {
            if (k->g[b] != right)
                continue;
            if (k->out && k->n < k->max) {
                k->out[k->n].wFirst = (WORD)a;
                k->out[k->n].wSecond = (WORD)b;
                k->out[k->n].iKernAmount = amount;
            }
            if (!k->out || k->n < k->max)
                k->n++;
        }
    }
}

int WINAPI GetKerningPairs(HDC h, int n, LPKERNINGPAIR pairs)
{
    const wreal *r;
    float sc;
    struct ttfont *t = tt_of(h, NULL, &r, &sc);
    if (!t)
        return 0;
    kern_ctx *k = (kern_ctx *)win_alloc(sizeof(*k));
    if (!k)
        return 0;
    memset(k, 0, sizeof(*k));
    for (unsigned c = 0x20; c < 256; c++)
        k->g[c] = tt_glyph_index(t, (unsigned char)c);
    for (unsigned c = 0x20; c < 256; c++)
        if (!k->g[c])
            k->g[c] = 0x10000u;                 /* none: never a pair's */
    k->out = pairs;
    k->max = n > 0 ? n : 0;
    k->scale = sc;
    tt_kern(t, kern_pair, k);
    int count = k->n;
    win_free(k);
    return count;
}

/* the TrueType font's metrics (pixels), its four names after them; its
 * size (without a buffer, the bytes it takes) */
WORD WINAPI GetOutlineTextMetrics(HDC h, UINT size, LPOUTLINETEXTMETRIC otm)
{
    const wfont *f;
    const wreal *r;
    float sc;
    struct ttfont *t = tt_of(h, &f, &r, &sc);
    if (!t)
        return 0;
    const ttinfo *in = tt_info(t);
    ttmetrics tm;
    tt_metrics(t, &tm);
    const char *names[4] = { in->family, in->full, in->style, in->unique };
    UINT total = sizeof(OUTLINETEXTMETRIC);
    for (int i = 0; i < 4; i++)
        total += (UINT)lstrlen(names[i]) + 1;
    if (!otm)
        return (WORD)total;
    uint8_t *b = (uint8_t *)win_alloc(total);
    if (!b)
        return 0;
    OUTLINETEXTMETRIC *o = (OUTLINETEXTMETRIC *)b;
    memset(o, 0, sizeof(*o));
#define S(v) round_i((float)(v) * sc)
    o->otmSize = total;
    font_metrics(r, f, &o->otmTextMetrics);
    memcpy(&o->otmPanoseNumber, tm.panose, 10);
    o->otmfsSelection = (UINT)(tm.fs_selection & ~0x12) | (f->lf.lfUnderline ? 2u : 0) |
                        (f->lf.lfStrikeOut ? 0x10u : 0);
    o->otmfsType = (UINT)tm.fs_type;
    o->otmsCharSlopeRise = tm.slope_rise;
    o->otmsCharSlopeRun = tm.slope_run;
    o->otmItalicAngle = tm.italic_angle;
    o->otmEMSquare = (UINT)in->em;
    o->otmAscent = S(tm.typo_ascender);
    o->otmDescent = S(tm.typo_descender);
    o->otmLineGap = (UINT)S(tm.typo_line_gap);
    o->otmsCapEmHeight = (UINT)S(tm.cap_height);
    o->otmsXHeight = (UINT)S(tm.x_height);
    o->otmrcFontBox.left = S(tm.xmin);
    o->otmrcFontBox.top = S(tm.ymax);
    o->otmrcFontBox.right = S(tm.xmax);
    o->otmrcFontBox.bottom = S(tm.ymin);
    o->otmMacAscent = S(tm.mac_ascent);
    o->otmMacDescent = S(tm.mac_descent);
    o->otmMacLineGap = (UINT)S(tm.mac_line_gap);
    o->otmusMinimumPPEM = (UINT)tm.min_ppem;
    o->otmptSubscriptSize.x = S(tm.sub_x);
    o->otmptSubscriptSize.y = S(tm.sub_y);
    o->otmptSubscriptOffset.x = S(tm.sub_xoff);
    o->otmptSubscriptOffset.y = S(tm.sub_yoff);
    o->otmptSuperscriptSize.x = S(tm.sup_x);
    o->otmptSuperscriptSize.y = S(tm.sup_y);
    o->otmptSuperscriptOffset.x = S(tm.sup_xoff);
    o->otmptSuperscriptOffset.y = S(tm.sup_yoff);
    o->otmsStrikeoutSize = (UINT)S(tm.strike_size);
    o->otmsStrikeoutPosition = S(tm.strike_pos);
    o->otmsUnderscorePosition = S(tm.under_pos);
    o->otmsUnderscoreSize = S(tm.under_size);
#undef S
    char **ptr[4] = { &o->otmpFamilyName, &o->otmpFaceName, &o->otmpStyleName, &o->otmpFullName };
    UINT at = sizeof(OUTLINETEXTMETRIC);
    for (int i = 0; i < 4; i++) {
        *ptr[i] = (char *)(uintptr_t)at;        /* from its start */
        lstrcpy((char *)b + at, names[i]);
        at += (UINT)lstrlen(names[i]) + 1;
    }
    memcpy(otm, b, size < total ? size : total);
    win_free(b);
    return (WORD)(size < total ? size : total);
}
