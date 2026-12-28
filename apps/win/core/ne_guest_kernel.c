/*
 * ne_guest_kernel.c - more of what Win16 programs call: KERNEL's modules
 * (GetModuleHandle, LoadLibrary and GetProcAddress for the modules WINN
 * has), resources (FindResource, LoadResource ...), temporary files, the
 * environment of the system (GetWinFlags, GetFreeSpace ...); USER's and
 * GDI's few left (the MM_TEXT mapping mode, palettes, CreateDC); SHELL's
 * ShellExecute, ShellAbout, ExtractIcon and the rest of it a program asks
 * for.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include <stdlib.h>
#include <string.h>
#include "wincore.h"
#include "windll.h"
#include "ne_guest_api.h"
#include "ne_guest_int.h"
#include "ne_boot.h"

#if defined(__arm__) || defined(__thumb__) || defined(WINN_NE_HOST)

/* the pseudo handles of the modules WINN has: 0xF000 + their number */
#define MODULE_HANDLE(m) ((uint16_t)(0xf000u + (m)))
#define RESOURCE_HANDLE(i) ((uint16_t)(0x5200u + (i)))

static int rd_(args *a, uint32_t far, void *dst, uint32_t n)
{
    if (!n)
        return 1;
    if (!win_ne_read(a->ctx, (uint16_t)(far >> 16), (uint16_t)far, dst, n))
        return a->bad = 1, 0;
    return 1;
}

static int wr_(args *a, uint32_t far, const void *src, uint32_t n)
{
    if (!n)
        return 1;
    if (!win_ne_write(a->ctx, (uint16_t)(far >> 16), (uint16_t)far, src, n))
        return a->bad = 1, 0;
    return 1;
}

/* a string at far (NULL far: ""), 0 if it cannot be read */
static int str_(args *a, uint32_t far, char *dst, uint32_t cap)
{
    dst[0] = 0;
    if (!far)
        return 1;
    if (!win_ne_string(a->ctx, (uint16_t)(far >> 16), (uint16_t)far, dst, cap))
        return a->bad = 1, 0;
    return 1;
}

/* a string out, cut to cap (with its NUL) */
static int str_out(args *a, uint32_t far, const char *s, uint32_t cap)
{
    if (!far || !cap)
        return 0;
    uint32_t n = (uint32_t)strlen(s);
    if (n >= cap)
        n = cap - 1;
    char z = 0;
    return wr_(a, far, s, n) && wr_(a, far + n, &z, 1);
}

/* a program's DEVMODE (its dmSize of it, the rest zeros): NULL for none,
 * or one that cannot be read */
static const DEVMODE *ne_devmode(args *a, uint32_t far, DEVMODE *m)
{
    uint8_t b[sizeof(DEVMODE)];
    uint16_t sel = (uint16_t)(far >> 16), off = (uint16_t)far;
    if (!sel || !win_ne_read(a->ctx, sel, off, b, 40))
        return NULL;
    unsigned n = (unsigned)(b[36] | b[37] << 8);
    if (n < 40)
        return NULL;
    if (n > sizeof(b))
        n = sizeof(b);
    memset(b + 40, 0, sizeof(b) - 40);
    if (!win_ne_read(a->ctx, sel, off, b, n))
        return NULL;
    memcpy(m, b, sizeof(*m));
    return m;
}

static uint16_t dgroup(win_ne_guest_api_context *c)
{
    const win_ne_guest_image *g = c->image;
    return g->segments[g->info.auto_data ? g->info.auto_data : g->info.ss_index].selector;
}

/* the program's entry ordinal (EntryAddrProc, GetProcAddress of its own
 * module): selector:offset, 0 if none */
static uint32_t own_entry(win_ne_guest_api_context *c, uint16_t ordinal)
{
    const win_ne_guest_image *g = c->image;
    uint8_t flags;
    uint16_t seg, off;
    if (!ordinal || win_ne_entry(c->path, ordinal, &flags, &seg, &off) != WIN_NE_OK ||
        !seg || seg > g->info.segment_count)
        return 0;
    return (uint32_t)g->segments[seg].selector << 16 | off;
}

/* a module's procedure (GetProcAddress, EntryAddrProc): WINN's modules',
 * a native DLL's, a DLL's, the program's own (its instance, its module
 * database); by ordinal or name; 0 if none, but for an import (a
 * self-loading program's loader's): one of WINN's modules' it has not, an
 * undefined call's thunk, as the NE loader resolves it */
static uint32_t module_proc(win_ne_guest_api_context *c, uint16_t h, uint16_t ordinal,
                            const char *name, int import)
{
    win_ne_guest_image *g = (win_ne_guest_image *)c->image;
    int d = win_ne_guest_dll_of(g, h), s = win_dll_of(h);
    const win_dll_export *e = s >= 0 ? win_dll_export_of(s, ordinal, name) : NULL;
    if (e)
        return win_ne_guest_thunk(g, win_ne_dll_service(s, e));
    if (s >= 0)
        return 0;
    if (d >= 0)
        return win_ne_guest_dll_proc(g, d, ordinal, name);
    if (h && ((h & ~3u) == (g->module_db & ~3u) || (h & ~3u) == (dgroup(c) & ~3u)))
        return own_entry(c, name ? win_ne_ordinal(c->path, name) : ordinal);
    uint16_t m = (uint16_t)(h - 0xf000u);
    if (!win_ne_guest_module_name(m))
        return 0;
    return import ? win_ne_guest_import_proc(g, m, ordinal, name) :
                    win_ne_guest_proc(g, m, ordinal, name);
}

/* ---------------------------------------------------------------- KERNEL */

/* the program's own module name: its file's without the extension */
static int own_module(args *a, const char *name)
{
    const char *p = a->ctx->path ? a->ctx->path : "", *base = p;
    char mine[16], theirs[16];
    for (; *p; p++)
        if (*p == '\\' || *p == '/' || *p == ':')
            base = p + 1;
    lstrcpyn(mine, base, sizeof(mine));
    lstrcpyn(theirs, name, sizeof(theirs));
    char *dot = strchr(mine, '.');
    if (dot)
        *dot = 0;
    if ((dot = strchr(theirs, '.')) != NULL)
        *dot = 0;
    return mine[0] && !lstrcmpi(mine, theirs);
}

static uint16_t selfload_modref(void *opaque, const char *module);
static uint16_t module_handle(args *a, uint32_t far)
{
    char name[64];
    if (!(far >> 16)) {                 /* of an instance (or a module), as Windows 3.1 */
        const uint16_t h = (uint16_t)far;
        win_ne_guest_image *g = (win_ne_guest_image *)a->ctx->image;
        if (h && (h & ~3u) == (dgroup(a->ctx) & ~3u)) {
            const uint16_t db = win_ne_guest_module_db(g, selfload_modref, a);
            return db ? db : h;
        }
        return h && ((h & ~3u) == (g->module_db & ~3u) || win_ne_guest_dll_of(g, h) >= 0 ||
                     win_dll_of(h) >= 0 || win_ne_guest_module_name((uint16_t)(h - 0xf000u))) ?
               h : 0;
    }
    if (!str_(a, far, name, sizeof(name)))
        return 0;
    int m = win_ne_guest_module(name);
    if (m >= 0)
        return MODULE_HANDLE(m);
    if ((m = win_dll_find(name)) >= 0)                  /* a native DLL loaded */
        return win_dll_handle(m);
    if (!lstrcmpi(name, "DISPLAY"))
        return NE_DISPLAY_HANDLE;
    if (own_module(a, name))
        return dgroup(a->ctx);
    const win_ne_guest_image *g = a->ctx->image;      /* a DLL it has loaded */
    char base[16];
    lstrcpyn(base, name, sizeof(base));
    char *dot = strchr(base, '.');
    if (dot)
        *dot = 0;
    for (int i = 0; i < g->dll_count; i++)
        if (g->dlls[i].count && !lstrcmpi(g->dlls[i].name, base))
            return win_ne_guest_dll_instance(g, i);
    /* another program: its task, as WinExec gives (a setup's stub waits for
     * the program it runs so); or this one, by the name in its file */
    const HTASK t = task_of_module(name);
    const ne_user *u = (const ne_user *)a->ctx->user;
    return t && u && t == u->task ? dgroup(a->ctx) : t;
}

/* a resource the program found: its type and its number or name */
static int resource_index(ne_user *u, uint16_t h)
{
    int i = h - RESOURCE_HANDLE(0);
    return i >= 0 && i < u->nres && (u->res[i].type || u->res[i].type_name[0]) ? i : -1;
}

static int resource_bytes(args *a, ne_user *u, int i, uint8_t **d, uint32_t *n)
{
    const char *path = win_ne_guest_path_of(a->ctx->image, u->res[i].inst, a->ctx->path);
    const char *name = u->res[i].name[0] ? u->res[i].name : NULL;
    return (u->res[i].type_name[0] ?
            win_ne_resource_named_type(path, u->res[i].type_name, u->res[i].id, name, d, n) :
            win_ne_resource(path, u->res[i].type, u->res[i].id, name, d, n)) == WIN_NE_OK;
}

/* Query the file offset and length without loading large embedded EXEs into
 * the native heap solely to check their existence or size. */
static int resource_place(args *a, ne_user *u, int i, uint32_t *place, uint32_t *size)
{
    const char *path = win_ne_guest_path_of(a->ctx->image, u->res[i].inst, a->ctx->path);
    const char *name = u->res[i].name[0] ? u->res[i].name : NULL;
    return (u->res[i].type_name[0] ?
            win_ne_resource_named_type_place(path, u->res[i].type_name, u->res[i].id,
                                             name, place, size) :
            win_ne_resource_place(path, u->res[i].type, u->res[i].id,
                                  name, place, size)) == WIN_NE_OK;
}

/* FindResource(HINSTANCE, LPCSTR name, LPCSTR type): numeric and named
 * resource types, each with numeric or named resource IDs. */
static uint16_t find_resource(args *a, ne_user *u)
{
    uint32_t type_far = dw(a, 4), name_far = dw(a, 8);
    uint16_t inst = w(a, 12);
    const char *path = win_ne_guest_path_of(a->ctx->image, inst, a->ctx->path);
    char name[32], type[16] = "";
    uint16_t t = (uint16_t)type_far, id = (uint16_t)name_far;
    if (a->bad)
        return 0;
    if (type_far >> 16) {
        if (!str_(a, type_far, type, sizeof(type)))
            return 0;
        if (type[0] == '#') {
            t = 0;
            for (const char *p = type + 1; *p >= '0' && *p <= '9'; p++)
                t = (uint16_t)(t * 10 + (*p - '0'));
        } else {
            t = 0;                     /* named type; kept in type_name */
        }
    }
    const char *type_name = type[0] && type[0] != '#' ? type : NULL;
    name[0] = 0;
    if ((name_far >> 16) && !str_(a, name_far, name, sizeof(name)))
        return 0;
    for (int i = 0; i < u->nres; i++) {
        if (u->res[i].type == t && u->res[i].id == (name[0] ? 0 : id) &&
                   !lstrcmpi(u->res[i].name, name) &&
                   !lstrcmpi(u->res[i].type_name, type_name ? type_name : "") &&
                   win_ne_guest_path_of(a->ctx->image, u->res[i].inst, a->ctx->path) == path) {
            return RESOURCE_HANDLE(i);
        }
    }
    uint32_t place, n;
    if ((type_name ? win_ne_resource_named_type_place(path, type_name, name[0] ? 0 : id,
                                                      name[0] ? name : NULL, &place, &n) :
                     win_ne_resource_place(path, t, name[0] ? 0 : id,
                                           name[0] ? name : NULL, &place, &n)) != WIN_NE_OK)
        return 0;
    /* a handle is good for as long as the program runs: every resource it
     * has found has its place in the table (an installer finds hundreds) */
    if (u->nres % 16 == 0) {
        int places = u->nres;
        void *more = ne_grow(u->res, &places, sizeof(u->res[0]), NE_RESOURCES);
        if (!more)
            return 0;
        u->res = more;
    }
    int free_slot = u->nres++;
    u->res[free_slot].type = t;
    u->res[free_slot].id = name[0] ? 0 : id;
    u->res[free_slot].inst = inst;
    lstrcpyn(u->res[free_slot].name, name, sizeof(u->res[free_slot].name));
    lstrcpyn(u->res[free_slot].type_name, type_name ? type_name : "",
             sizeof(u->res[free_slot].type_name));
    return RESOURCE_HANDLE(free_slot);
}

/* LoadResource: the bytes in a global block of the program's own */
static uint16_t load_resource(args *a, ne_user *u)
{
    int i = resource_index(u, w(a, 4));
    uint8_t *d;
    uint32_t n;
    if (i < 0 || !resource_bytes(a, u, i, &d, &n))
        return 0;
    win_ne_guest_image *g = (win_ne_guest_image *)a->ctx->image;
    uint16_t sel = win_ne_guest_global_alloc(g, n ? n : 1);
    win_ne_guest_segment *block = sel ? win_ne_guest_global(g, sel) : NULL;
    /* A resource may span several 64K descriptors. Copy into the single
     * backing allocation, not through a 16-bit far pointer's first tile. */
    if (sel && (!block || !g->io.write(g->opaque, block->linear, d, n))) {
        win_ne_guest_global_free(g, sel);
        sel = 0;
    }
    free(d);
    return sel;
}

/* GetTempFileName(BYTE drive, LPCSTR prefix, UINT unique, LPSTR) */
static uint16_t temp_file_name(args *a)
{
    char prefix[16], path[144];
    if (!str_(a, dw(a, 10), prefix, sizeof(prefix)))
        return 0;
    uint16_t num = (uint16_t)win_file_temp_name(w(a, 14), prefix, w(a, 8), path);
    return num && str_out(a, dw(a, 4), path, 144) ? num : 0;
}

/* ShellExecute's and WinExec's command: the program itself, or the one
 * WIN.INI's [Extensions] names for the document ("notepad.exe ^.txt") */
int win_shell_command(const char *file, const char *params, char *cmd, int cap)
{
    const char *dot = NULL;
    for (const char *p = file; *p; p++)     /* the extension's dot */
        if (*p == '.')
            dot = p;
        else if (*p == '\\' || *p == '/')
            dot = NULL;
    char ext[8], assoc[128];
    if (!dot || strlen(dot + 1) > 3)
        return 0;
    lstrcpyn(ext, dot + 1, sizeof(ext));
    if (!lstrcmpi(ext, "EXE") || !lstrcmpi(ext, "EZ") ||
        !lstrcmpi(ext, "COM") || !lstrcmpi(ext, "BAT")) {
        wsprintf(cmd, params && params[0] ? "%s %s" : "%s", file, params);
        return 1;
    }
    if (!GetProfileString("Extensions", ext, "", assoc, sizeof(assoc)) || !assoc[0])
        return 0;
    char *caret = strchr(assoc, '^');
    if (caret)
        *caret = 0;
    while (caret && caret > assoc && caret[-1] == ' ')
        *--caret = 0;
    if ((int)(strlen(assoc) + strlen(file) + 2) > cap)
        return 0;
    wsprintf(cmd, "%s %s", assoc, file);
    return 1;
}

/* ---------------------------------------------------------------- the services */

/* points of the program's (POINT FAR *, n of them) natively, at most 1024 */
static POINT *points_in(args *a, uint32_t far, int n)
{
    if (n <= 0 || n > 1024)
        return NULL;
    uint8_t *g = (uint8_t *)win_alloc(4u * (uint32_t)n);
    POINT *p = (POINT *)win_alloc(sizeof(POINT) * (size_t)n);
    if (g && p && rd_(a, far, g, 4u * (uint32_t)n)) {
        for (int i = 0; i < n; i++) {
            p[i].x = (int16_t)rd16(g + 4 * i);
            p[i].y = (int16_t)rd16(g + 4 * i + 2);
        }
        win_free(g);
        return p;
    }
    win_free(g);
    win_free(p);
    return NULL;
}

/* PolyPolygon, CreatePolyPolygonRgn: the points and their counts */
static __attribute__((noinline)) int poly_polygon(args *a, int region, uint32_t *v)
{
    int n = (int16_t)w(a, region ? 6 : 4);
    uint32_t counts = dw(a, region ? 8 : 6), pts = dw(a, region ? 12 : 10);
    if (n <= 0 || n > 64)
        return 1;
    uint8_t c16[128];
    int c[64], total = 0;
    if (!rd_(a, counts, c16, 2u * (uint32_t)n))
        return 1;
    for (int i = 0; i < n; i++)
        total += c[i] = (int16_t)rd16(c16 + 2 * i);
    POINT *p = points_in(a, pts, total);
    if (p)
        *v = region ? (uint32_t)CreatePolyPolygonRgn(p, c, n, (int16_t)w(a, 4))
                    : (uint32_t)PolyPolygon(w(a, 14), p, c, n);
    win_free(p);
    return 1;
}

/* EnumFonts, EnumFontFamilies(HDC, LPCSTR, proc, LPARAM): each font's
 * LOGFONT and TEXTMETRIC (NEWTEXTMETRIC's 10 bytes more, NEWLOGFONT's 96)
 * on the program's stack for its procedure */
typedef struct {
    win_ne_guest_api_context *c;
    uint32_t proc, lp;
    int family;
    int ex, charset;                    /* EnumFontFamiliesEx: ENUMLOGFONTEX, NEWTEXTMETRICEX;
                                         * the character set (DEFAULT_CHARSET: any) */
} font_enum;

/* a TEXTMETRIC the Win16 one (31 bytes) */
static void tm16(uint8_t *g, const TEXTMETRIC *tm)
{
    const int v16[] = { tm->tmHeight, tm->tmAscent, tm->tmDescent, tm->tmInternalLeading,
                        tm->tmExternalLeading, tm->tmAveCharWidth, tm->tmMaxCharWidth,
                        tm->tmWeight };
    for (int i = 0; i < 8; i++)
        wr16(g + 2 * i, (uint16_t)v16[i]);
    g[16] = tm->tmItalic; g[17] = tm->tmUnderlined; g[18] = tm->tmStruckOut;
    g[19] = tm->tmFirstChar; g[20] = tm->tmLastChar; g[21] = tm->tmDefaultChar;
    g[22] = tm->tmBreakChar; g[23] = tm->tmPitchAndFamily; g[24] = tm->tmCharSet;
    wr16(g + 25, (uint16_t)tm->tmOverhang); wr16(g + 27, (uint16_t)tm->tmDigitizedAspectX);
    wr16(g + 29, (uint16_t)tm->tmDigitizedAspectY);
}

static int CALLBACK ne_fontproc(const LOGFONT *lf, const TEXTMETRIC *tm, int type, LPARAM lp)
{
    const font_enum *e = (const font_enum *)(uintptr_t)lp;
    uint8_t blob[178 + 66];
    uint16_t lfn = e->ex ? 178 : e->family ? 146 : 50,
             tmn = e->ex ? 66 : e->family ? 42 : 32;   /* even */
    if (e->ex && e->charset != DEFAULT_CHARSET && lf->lfCharSet != e->charset)
        return 1;                       /* another character set's: on */
    memset(blob, 0, sizeof(blob));
    uint8_t *g = blob;
    wr16(g, (uint16_t)lf->lfHeight); wr16(g + 2, (uint16_t)lf->lfWidth);
    wr16(g + 4, (uint16_t)lf->lfEscapement); wr16(g + 6, (uint16_t)lf->lfOrientation);
    wr16(g + 8, (uint16_t)lf->lfWeight);
    g[10] = lf->lfItalic; g[11] = lf->lfUnderline; g[12] = lf->lfStrikeOut;
    g[13] = lf->lfCharSet; g[14] = lf->lfOutPrecision; g[15] = lf->lfClipPrecision;
    g[16] = lf->lfQuality; g[17] = lf->lfPitchAndFamily;
    memcpy(g + 18, lf->lfFaceName, LF_FACESIZE);
    if (e->family)                      /* NEWLOGFONT: its full name, its style */
        lstrcpyn((char *)g + 50, lf->lfFaceName, 64);
    if (e->ex)                          /* ENUMLOGFONTEX's script */
        lstrcpyn((char *)g + 146, lf->lfCharSet == 204 ? "Cyrillic" : lf->lfCharSet == 2 ?
                 "Symbol" : lf->lfCharSet == 255 ? "OEM/DOS" : "Western", 32);
    g = blob + lfn;
    tm16(g, tm);
    if (e->family && (type & TRUETYPE_FONTTYPE)) {  /* NEWTEXTMETRIC: regular, bold, italic */
        uint32_t flags = (tm->tmItalic ? 0x01u : 0) | (tm->tmWeight >= FW_BOLD ? 0x20u : 0);
        wr16(g + 31, (uint16_t)(flags ? flags : 0x40u));
        wr16(g + 35, (uint16_t)(tm->tmHeight - tm->tmInternalLeading));
        wr16(g + 37, (uint16_t)tm->tmHeight);
        wr16(g + 39, (uint16_t)tm->tmAveCharWidth);
    } else if (e->family) {             /* NEWTEXTMETRIC: flags, em, cell height, average */
        wr16(g + 35, (uint16_t)tm->tmHeight);
        wr16(g + 37, (uint16_t)tm->tmHeight);
        wr16(g + 39, (uint16_t)tm->tmAveCharWidth);
    }
    uint16_t len = (uint16_t)(lfn + tmn);
    uint32_t far = win_ne_blob_far(e->c, len);
    const uint16_t words[7] = { (uint16_t)(far >> 16), (uint16_t)far, (uint16_t)(far >> 16),
                                (uint16_t)(far + lfn), (uint16_t)type, (uint16_t)(e->lp >> 16),
                                (uint16_t)e->lp };
    return (int16_t)win_ne_call(e->c, e->proc, words, 7, blob, len);
}

/* TrueType's (GDI 307..311, 332): the native ones, their structures the
 * Win16 layouts (GLYPHMETRICS 12 bytes, ABC 6, KERNINGPAIR 6,
 * OUTLINETEXTMETRIC 114 and its names; GGO_NATIVE's records the same) */
#define OTM16 114u
#define TT_BUF_MAX 0xfff0u

static int gdi_tt(args *a, uint16_t service, uint32_t *v, int *dword)
{
    switch (service) {
    case 0x3135: {          /* GetGlyphOutline(HDC, ch, format, LPGLYPHMETRICS, cb, buf, LPMAT2) */
        uint32_t gmp = dw(a, 16), size = dw(a, 12), buf = dw(a, 8), matp = dw(a, 4);
        MAT2 mat;
        uint8_t m16[16];
        *dword = 1;
        *v = GDI_ERROR;
        if (matp) {
            if (!rd_(a, matp, m16, 16))
                return 1;
            FIXED *f[4] = { &mat.eM11, &mat.eM12, &mat.eM21, &mat.eM22 };
            for (int i = 0; i < 4; i++) {
                f[i]->fract = rd16(m16 + 4 * i);
                f[i]->value = (short)rd16(m16 + 4 * i + 2);
            }
        }
        if (!buf)
            size = 0;
        if (size > TT_BUF_MAX)
            size = TT_BUF_MAX;
        uint8_t *b = size ? (uint8_t *)win_alloc(size) : NULL;
        if (size && !b)
            return 1;
        GLYPHMETRICS gm;
        memset(&gm, 0, sizeof(gm));
        DWORD r = GetGlyphOutline(w(a, 24), w(a, 22), w(a, 20), &gm, size, b, matp ? &mat : NULL);
        if (r != GDI_ERROR) {
            uint8_t g[12];
            wr16(g, (uint16_t)gm.gmBlackBoxX);
            wr16(g + 2, (uint16_t)gm.gmBlackBoxY);
            wr16(g + 4, (uint16_t)gm.gmptGlyphOrigin.x);
            wr16(g + 6, (uint16_t)gm.gmptGlyphOrigin.y);
            wr16(g + 8, (uint16_t)gm.gmCellIncX);
            wr16(g + 10, (uint16_t)gm.gmCellIncY);
            if ((gmp && !wr_(a, gmp, g, 12)) ||
                (b && r <= size && w(a, 20) != 0 && !wr_(a, buf, b, r)))
                r = GDI_ERROR;
        }
        win_free(b);
        *v = r;
        return 1;
    }
    case 0x3137: {          /* GetFontData(HDC, table, offset, buf, cb) */
        uint32_t size = dw(a, 4), buf = dw(a, 8);
        *dword = 1;
        if (!buf)
            size = 0;
        if (size > TT_BUF_MAX)
            size = TT_BUF_MAX;
        uint8_t *b = size ? (uint8_t *)win_alloc(size) : NULL;
        if (size && !b) {
            *v = GDI_ERROR;
            return 1;
        }
        DWORD r = GetFontData(w(a, 20), dw(a, 16), dw(a, 12), b, size);
        if (b && r != GDI_ERROR && !wr_(a, buf, b, r))
            r = GDI_ERROR;
        win_free(b);
        *v = r;
        return 1;
    }
    case 0x3133: {          /* GetCharABCWidths(HDC, first, last, LPABC) */
        UINT first = w(a, 10), last = w(a, 8);
        ABC abc[256];
        *v = 0;
        if (first > last || last > 255 || !GetCharABCWidths(w(a, 12), first, last, abc))
            return 1;
        uint8_t g[6 * 256];
        for (UINT i = 0; i <= last - first; i++) {
            wr16(g + 6 * i, (uint16_t)abc[i].abcA);
            wr16(g + 6 * i + 2, (uint16_t)abc[i].abcB);
            wr16(g + 6 * i + 4, (uint16_t)abc[i].abcC);
        }
        *v = wr_(a, dw(a, 4), g, 6u * (last - first + 1));
        return 1;
    }
    case 0x314c: {          /* GetKerningPairs(HDC, n, LPKERNINGPAIR) */
        int n = (int16_t)w(a, 8);
        uint32_t out = dw(a, 4);
        *v = 0;
        if (!out) {
            *v = (uint16_t)GetKerningPairs(w(a, 10), 0, NULL);
            return 1;
        }
        if (n <= 0)
            return 1;
        if (n > 0x2000)
            n = 0x2000;
        KERNINGPAIR *k = (KERNINGPAIR *)win_alloc(sizeof(KERNINGPAIR) * (size_t)n);
        uint8_t *g = (uint8_t *)win_alloc(6u * (uint32_t)n);
        if (k && g) {
            int got = GetKerningPairs(w(a, 10), n, k);
            for (int i = 0; i < got; i++) {
                wr16(g + 6 * i, k[i].wFirst);
                wr16(g + 6 * i + 2, k[i].wSecond);
                wr16(g + 6 * i + 4, (uint16_t)k[i].iKernAmount);
            }
            if (wr_(a, out, g, 6u * (uint32_t)got))
                *v = (uint16_t)got;
        }
        win_free(k);
        win_free(g);
        return 1;
    }
    case 0x3134: {          /* GetOutlineTextMetrics(HDC, cb, LPOUTLINETEXTMETRIC) */
        UINT size = w(a, 8);
        uint32_t out = dw(a, 4);
        uint16_t h = w(a, 10);
        *v = 0;
        UINT native = GetOutlineTextMetrics(h, 0, NULL);
        if (!native)
            return 1;
        uint8_t *nb = (uint8_t *)win_alloc(native);
        if (!nb)
            return 1;
        GetOutlineTextMetrics(h, native, (LPOUTLINETEXTMETRIC)nb);
        const OUTLINETEXTMETRIC *o = (const OUTLINETEXTMETRIC *)nb;
        const char *base = (const char *)nb;
        const char *names[4] = {
            base + (uintptr_t)o->otmpFamilyName, base + (uintptr_t)o->otmpFaceName,
            base + (uintptr_t)o->otmpStyleName, base + (uintptr_t)o->otmpFullName,
        };
        uint32_t total = OTM16;
        for (int i = 0; i < 4; i++)
            total += (uint32_t)strlen(names[i]) + 1;
        uint8_t *g = (uint8_t *)win_alloc(total);
        if (!g) {
            win_free(nb);
            return 1;
        }
        memset(g, 0, total);
        wr16(g, (uint16_t)total);
        tm16(g + 2, &o->otmTextMetrics);
        memcpy(g + 34, &o->otmPanoseNumber, 10);
        const int words[] = {
            (int)o->otmfsSelection, (int)o->otmfsType, o->otmsCharSlopeRise, o->otmsCharSlopeRun,
            o->otmItalicAngle, (int)o->otmEMSquare, o->otmAscent, o->otmDescent,
            (int)o->otmLineGap, (int)o->otmsCapEmHeight, (int)o->otmsXHeight,
            o->otmrcFontBox.left, o->otmrcFontBox.top, o->otmrcFontBox.right,
            o->otmrcFontBox.bottom, o->otmMacAscent, o->otmMacDescent, (int)o->otmMacLineGap,
            (int)o->otmusMinimumPPEM, o->otmptSubscriptSize.x, o->otmptSubscriptSize.y,
            o->otmptSubscriptOffset.x, o->otmptSubscriptOffset.y, o->otmptSuperscriptSize.x,
            o->otmptSuperscriptSize.y, o->otmptSuperscriptOffset.x, o->otmptSuperscriptOffset.y,
            (int)o->otmsStrikeoutSize, o->otmsStrikeoutPosition, o->otmsUnderscorePosition,
            o->otmsUnderscoreSize,
        };
        uint32_t at = 44;
        for (unsigned i = 0; i < sizeof(words) / sizeof(words[0]); i++, at += 2)
            wr16(g + at, (uint16_t)words[i]);
        uint32_t str = OTM16;           /* at 106: the names' offsets */
        for (int i = 0; i < 4; i++, at += 2) {
            wr16(g + at, (uint16_t)str);
            memcpy(g + str, names[i], strlen(names[i]) + 1);
            str += (uint32_t)strlen(names[i]) + 1;
        }
        win_free(nb);
        if (!out) {
            *v = (uint16_t)total;
        } else {
            uint32_t n = size < total ? size : total;
            if (wr_(a, out, g, n))
                *v = (uint16_t)n;
        }
        win_free(g);
        return 1;
    }
    }
    return 0;
}

/* EnumObjects' LOGPEN (style, width's POINT, colour: 10 bytes) or
 * LOGBRUSH (style, colour, hatch: 8) on the program's stack for its
 * procedure (LPVOID, LPARAM) */
typedef struct {
    win_ne_guest_api_context *c;
    uint32_t proc, lp;
    int type;
} obj_enum;

static int CALLBACK ne_objproc(void *obj, LPARAM lp)
{
    const obj_enum *e = (const obj_enum *)(uintptr_t)lp;
    uint8_t g[10];
    uint16_t len;
    if (e->type == OBJ_PEN) {
        const LOGPEN *p = (const LOGPEN *)obj;
        wr16(g, (uint16_t)p->lopnStyle);
        wr16(g + 2, (uint16_t)p->lopnWidth.x);
        wr16(g + 4, (uint16_t)p->lopnWidth.y);
        wr32(g + 6, p->lopnColor);
        len = 10;
    } else {
        const LOGBRUSH *b = (const LOGBRUSH *)obj;
        wr16(g, (uint16_t)b->lbStyle);
        wr32(g + 2, b->lbColor);
        wr16(g + 6, (uint16_t)b->lbHatch);
        len = 8;
    }
    uint32_t far = win_ne_blob_far(e->c, len);
    const uint16_t words[4] = { (uint16_t)(far >> 16), (uint16_t)far, (uint16_t)(e->lp >> 16),
                                (uint16_t)e->lp };
    return (int16_t)win_ne_call(e->c, e->proc, words, 4, g, len);
}

/* the printers' AbortProcs of the programs: the DC's, called on its task
 * (EndPage, QueryAbort) as BOOL FAR PASCAL (HDC, int) */
#define NE_ABORTS 8

static struct {
    HDC dc;
    win_ne_guest_api_context *c;
    uint32_t proc;
} ne_aborts[NE_ABORTS];

static BOOL CALLBACK ne_abortproc(HDC dc, int code)
{
    for (int i = 0; i < NE_ABORTS; i++)
        if (ne_aborts[i].dc == dc && ne_aborts[i].proc) {
            const uint16_t words[2] = { (uint16_t)(uintptr_t)dc, (uint16_t)code };
            return (uint16_t)win_ne_call(ne_aborts[i].c, ne_aborts[i].proc, words, 2, NULL, 0) != 0;
        }
    return TRUE;
}

static int ne_set_abort(win_ne_guest_api_context *c, HDC dc, uint32_t proc)
{
    int slot = -1;
    for (int i = 0; i < NE_ABORTS; i++) {
        if (ne_aborts[i].dc == dc)
            ne_aborts[i].dc = 0;         /* its last one */
        if (!ne_aborts[i].dc && slot < 0)
            slot = i;
    }
    if (proc && slot < 0) {             /* full: the oldest goes */
        memmove(&ne_aborts[0], &ne_aborts[1], sizeof(ne_aborts[0]) * (NE_ABORTS - 1));
        slot = NE_ABORTS - 1;
    }
    if (proc) {
        ne_aborts[slot].dc = dc;
        ne_aborts[slot].c = c;
        ne_aborts[slot].proc = proc;
    }
    return SetAbortProc(dc, proc ? ne_abortproc : NULL);
}


/* Win16's DCB: 25 bytes, its flags two bytes of bits */
static void dcb_in(const uint8_t *b, DCB *d)
{
    d->Id = b[0];
    d->BaudRate = rd16(b + 1);
    d->ByteSize = b[3];
    d->Parity = b[4];
    d->StopBits = b[5];
    d->RlsTimeout = rd16(b + 6);
    d->CtsTimeout = rd16(b + 8);
    d->DsrTimeout = rd16(b + 10);
    d->fBinary = b[12] & 1;
    d->fRtsDisable = (b[12] >> 1) & 1;
    d->fParity = (b[12] >> 2) & 1;
    d->fOutxCtsFlow = (b[12] >> 3) & 1;
    d->fOutxDsrFlow = (b[12] >> 4) & 1;
    d->fDummy = (b[12] >> 5) & 3;
    d->fDtrDisable = (b[12] >> 7) & 1;
    d->fOutX = b[13] & 1;
    d->fInX = (b[13] >> 1) & 1;
    d->fPeChar = (b[13] >> 2) & 1;
    d->fNull = (b[13] >> 3) & 1;
    d->fChEvt = (b[13] >> 4) & 1;
    d->fDtrflow = (b[13] >> 5) & 1;
    d->fRtsflow = (b[13] >> 6) & 1;
    d->fDummy2 = (b[13] >> 7) & 1;
    d->XonChar = (char)b[14];
    d->XoffChar = (char)b[15];
    d->XonLim = rd16(b + 16);
    d->XoffLim = rd16(b + 18);
    d->PeChar = (char)b[20];
    d->EofChar = (char)b[21];
    d->EvtChar = (char)b[22];
    d->TxDelay = rd16(b + 23);
}

static void dcb_out(const DCB *d, uint8_t *b)
{
    b[0] = d->Id;
    wr16(b + 1, (uint16_t)d->BaudRate);
    b[3] = d->ByteSize;
    b[4] = d->Parity;
    b[5] = d->StopBits;
    wr16(b + 6, (uint16_t)d->RlsTimeout);
    wr16(b + 8, (uint16_t)d->CtsTimeout);
    wr16(b + 10, (uint16_t)d->DsrTimeout);
    b[12] = (uint8_t)(d->fBinary | d->fRtsDisable << 1 | d->fParity << 2 | d->fOutxCtsFlow << 3 |
                      d->fOutxDsrFlow << 4 | d->fDummy << 5 | d->fDtrDisable << 7);
    b[13] = (uint8_t)(d->fOutX | d->fInX << 1 | d->fPeChar << 2 | d->fNull << 3 |
                      d->fChEvt << 4 | d->fDtrflow << 5 | d->fRtsflow << 6 | d->fDummy2 << 7);
    b[14] = (uint8_t)d->XonChar;
    b[15] = (uint8_t)d->XoffChar;
    wr16(b + 16, (uint16_t)d->XonLim);
    wr16(b + 18, (uint16_t)d->XoffLim);
    b[20] = (uint8_t)d->PeChar;
    b[21] = (uint8_t)d->EofChar;
    b[22] = (uint8_t)d->EvtChar;
    wr16(b + 23, (uint16_t)d->TxDelay);
}

/* SetCommEventMask's word in the program's memory (a block of its own for
 * each port), kept as comm.c's changes */
#define NE_COMM_IDS 8                   /* COM1-4, LPT1-3 */

static struct {
    win_ne_guest_api_context *c;
    uint32_t far;
} ne_comm_word[NE_COMM_IDS];

static int comm_slot(int cid)
{
    int i = (cid & 0x80) ? 4 + (cid & 0x7f) : cid;
    return i >= 0 && i < NE_COMM_IDS ? i : -1;
}

static void ne_comm_event(int cid, UINT events)
{
    int i = comm_slot(cid);
    if (i >= 0 && ne_comm_word[i].c && ne_comm_word[i].far) {
        uint8_t b[2];
        wr16(b, (uint16_t)events);
        win_ne_write(ne_comm_word[i].c, (uint16_t)(ne_comm_word[i].far >> 16),
                     (uint16_t)ne_comm_word[i].far, b, 2);
    }
}

static uint32_t ne_comm_events(args *a, int cid, UINT mask)
{
    int i = comm_slot(cid);
    win_ne_guest_image *g = (win_ne_guest_image *)a->ctx->image;
    if (i < 0 || !g)
        return 0;
    if (ne_comm_word[i].c != a->ctx || !ne_comm_word[i].far) {
        uint16_t sel = win_ne_guest_global_alloc(g, 2);
        if (!sel)
            return 0;
        ne_comm_word[i].c = a->ctx;
        ne_comm_word[i].far = (uint32_t)sel << 16;
    }
    user_comm_event_hook(ne_comm_event);
    if (!SetCommEventMask(cid, mask))
        return 0;
    return ne_comm_word[i].far;
}

/* a task gone: its AbortProcs, its event words */
void win_ne_abort_task_gone(win_ne_guest_api_context *c)
{
    for (int i = 0; i < NE_ABORTS; i++)
        if (ne_aborts[i].c == c)
            ne_aborts[i].dc = 0, ne_aborts[i].proc = 0;
    for (int i = 0; i < NE_COMM_IDS; i++)
        if (ne_comm_word[i].c == c)
            ne_comm_word[i].c = NULL, ne_comm_word[i].far = 0;
}

/* LineDDA's points to the program's procedure (x, y, LPARAM) */
typedef struct {
    win_ne_guest_api_context *c;
    uint32_t proc, lp;
} dda_ctx;

static void CALLBACK ne_ddaproc(int x, int y, LPARAM lp)
{
    const dda_ctx *d = (const dda_ctx *)(uintptr_t)lp;
    const uint16_t words[4] = { (uint16_t)x, (uint16_t)y, (uint16_t)(d->lp >> 16),
                                (uint16_t)d->lp };
    win_ne_call(d->c, d->proc, words, 4, NULL, 0);
}

/* A DIB's header of the program's (BITMAPINFOHEADER or BITMAPCOREHEADER,
 * its colours after it: RGBQUADs, RGBTRIPLEs, DIB_PAL_COLORS' indices;
 * usage -1: the header alone) as a native one, room for 256 colours more;
 * its bytes a row, its rows */
static uint8_t *dib_info_in(args *a, uint32_t far, int usage, uint32_t *len, uint32_t *pitch,
                            uint32_t *rows)
{
    uint8_t h[40];
    if (!rd_(a, far, h, 4))
        return NULL;
    uint32_t hs = rd16(h) | (uint32_t)rd16(h + 2) << 16;
    if ((hs != 12 && hs != 40) || !rd_(a, far, h, hs))
        return NULL;
    uint32_t wd = hs == 12 ? rd16(h + 4) : rd16(h + 4) | (uint32_t)rd16(h + 6) << 16;
    int32_t ht = hs == 12 ? rd16(h + 6) : (int32_t)(rd16(h + 8) | (uint32_t)rd16(h + 10) << 16);
    uint32_t bpp = hs == 12 ? rd16(h + 10) : rd16(h + 14);
    uint32_t used = hs == 12 ? 0 : rd16(h + 32) | (uint32_t)rd16(h + 34) << 16;
    if (wd > 4096 || bpp > 32)
        return NULL;
    uint32_t colors = bpp <= 8 ? (used && used < (1u << bpp) ? used : 1u << bpp) : 0;
    uint32_t entry = usage == DIB_PAL_COLORS ? 2 : hs == 12 ? 3 : 4;
    *len = hs + (usage < 0 ? 0 : colors * entry);
    *pitch = (wd * bpp + 31u) / 32u * 4u;
    *rows = ht < 0 ? 0u - (uint32_t)ht : (uint32_t)ht;
    uint8_t *bi = (uint8_t *)win_alloc(hs + 256u * 4u);
    if (bi && !rd_(a, far, bi, *len)) {
        win_free(bi);
        bi = NULL;
    }
    return bi;
}

/* The selector bounds include the remainder of a tiled global block. */
static uint8_t *bytes_in(args *a, uint32_t far, uint64_t n)
{
    if (!n || !win_ne_buffer_fits(a->ctx, far, n, 0))
        return NULL;
    uint8_t *d = (uint8_t *)win_alloc(n);
    if (d && !rd_(a, far, d, n)) {
        win_free(d);
        d = NULL;
    }
    return d;
}

/* SetDIBitsToDevice, StretchDIBits, CreateDIBitmap, SetDIBits, GetDIBits,
 * CreateDIBPatternBrush */
static __attribute__((noinline)) int dib_service(args *a, uint16_t service, uint32_t *v)
{
    win_ne_guest_api_context *c = a->ctx;
    uint32_t len = 0, pitch = 0, rows = 0, bfar, bits_far, n;
    int usage;
    uint8_t *bi = NULL, *bits = NULL;
    switch (service) {
    case 0x31bb:                        /* SetDIBitsToDevice(HDC, x, y, w, h, sx, sy, start,
                                         * lines, bits, BITMAPINFO FAR *, usage) */
        usage = w(a, 4);
        bfar = dw(a, 6);
        bits_far = dw(a, 10);
        if ((bi = dib_info_in(a, bfar, usage, &len, &pitch, &rows)) &&
            (bits = bytes_in(a, bits_far, (uint64_t)pitch * w(a, 14))))
            *v = (uint16_t)SetDIBitsToDevice(w(a, 30), (int16_t)w(a, 28), (int16_t)w(a, 26),
                                             (int16_t)w(a, 24), (int16_t)w(a, 22),
                                             (int16_t)w(a, 20), (int16_t)w(a, 18), w(a, 16),
                                             w(a, 14), bits, (const BITMAPINFO *)bi, usage);
        break;
    case 0x31b7:                        /* StretchDIBits(HDC, x, y, w, h, sx, sy, sw, sh, bits,
                                         * BITMAPINFO FAR *, usage, rop) */
        usage = w(a, 8);
        bfar = dw(a, 10);
        bits_far = dw(a, 14);
        if ((bi = dib_info_in(a, bfar, usage, &len, &pitch, &rows)) &&
            (bits = bytes_in(a, bits_far, (uint64_t)pitch * rows)))
            *v = (uint16_t)StretchDIBits(w(a, 34), (int16_t)w(a, 32), (int16_t)w(a, 30),
                                         (int16_t)w(a, 28), (int16_t)w(a, 26),
                                         (int16_t)w(a, 24), (int16_t)w(a, 22),
                                         (int16_t)w(a, 20), (int16_t)w(a, 18), bits,
                                         (const BITMAPINFO *)bi, usage, dw(a, 4));
        break;
    case 0x31ba: {                      /* CreateDIBitmap(HDC, BITMAPINFOHEADER FAR *, init,
                                         * bits, BITMAPINFO FAR *, usage) */
        uint8_t *bih;
        uint32_t hl, hp, hr;
        usage = w(a, 4);
        if (!(bih = dib_info_in(a, dw(a, 18), -1, &hl, &hp, &hr)))
            break;
        if ((dw(a, 14) & CBM_INIT) && dw(a, 10) && dw(a, 6) &&
            (bi = dib_info_in(a, dw(a, 6), usage, &len, &pitch, &rows)))
            bits = bytes_in(a, dw(a, 10), (uint64_t)pitch * rows);
        *v = (uint16_t)CreateDIBitmap(w(a, 22), (const BITMAPINFOHEADER *)bih,
                                      bits ? dw(a, 14) : 0, bits, (const BITMAPINFO *)bi, usage);
        win_free(bih);
        break;
    }
    case 0x31b8:                        /* SetDIBits(HDC, HBITMAP, start, lines, bits,
                                         * BITMAPINFO FAR *, usage) */
        usage = w(a, 4);
        if ((bi = dib_info_in(a, dw(a, 6), usage, &len, &pitch, &rows)) &&
            (bits = bytes_in(a, dw(a, 10), (uint64_t)pitch * w(a, 14))))
            *v = (uint16_t)SetDIBits(w(a, 20), w(a, 18), w(a, 16), w(a, 14), bits,
                                     (const BITMAPINFO *)bi, usage);
        break;
    case 0x31b9: {                      /* GetDIBits(HDC, HBITMAP, start, lines, bits,
                                         * BITMAPINFO FAR *, usage) */
        BITMAP bm;
        usage = w(a, 4);
        bfar = dw(a, 6);
        bits_far = dw(a, 10);
        if (!GetObject(w(a, 18), sizeof(bm), &bm) ||
            !(bi = dib_info_in(a, bfar, -1, &len, &pitch, &rows)))
            break;
        n = w(a, 14);
        uint32_t want = ((const BITMAPINFOHEADER *)bi)->biBitCount, out = 0;
        uint32_t bpitch = ((uint32_t)bm.bmWidth * want + 31u) / 32u * 4u;
        uint64_t size = (uint64_t)bpitch * n;
        if (bits_far && want && !win_ne_buffer_fits(c, bits_far, size, 1))
            break;
        if (bits_far && want)
            bits = (uint8_t *)win_alloc(size ? size : 1u);
        if (bits_far && want && !bits)
            break;
        *v = (uint16_t)GetDIBits(w(a, 20), w(a, 18), w(a, 16), n, bits,
                                 (BITMAPINFO *)bi, usage);
        want = ((const BITMAPINFOHEADER *)bi)->biBitCount;
        out = 40u + (want && want <= 8 ? 4u << want : 0u);
        if (*v && (!wr_(a, bfar, bi, out) ||
                   (bits && !wr_(a, bits_far, bits, bpitch * *v))))
            *v = 0;
        break;
    }
    case 0x31bd: {                      /* CreateDIBPatternBrush(HGLOBAL, usage): its block */
        win_ne_guest_segment *s = win_ne_guest_global((win_ne_guest_image *)c->image, w(a, 6));
        uint8_t *d = s ? bytes_in(a, (uint32_t)w(a, 6) << 16, s->size) : NULL;
        HGLOBAL hg = d ? GlobalAlloc(GMEM_MOVEABLE, s->size) : 0;
        void *p = hg ? GlobalLock(hg) : NULL;
        if (p) {
            memcpy(p, d, s->size);
            GlobalUnlock(hg);
            *v = (uint16_t)CreateDIBPatternBrush(hg, w(a, 4));
        }
        if (hg)
            GlobalFree(hg);
        win_free(d);
        break;
    }
    default:
        return 0;
    }
    win_free(bi);
    win_free(bits);
    return 1;
}

/* GDI's calls with buffers of their own: apart, off gdi_more's frame */
static __attribute__((noinline)) int gdi_buffers(args *a, uint16_t service, uint32_t *v)
{
    switch (service) {
    case 0x315e: {                      /* GetCharWidth(HDC, first, last, int FAR *) */
        UINT first = w(a, 10), last = w(a, 8);
        int wd[256];
        uint8_t g[512];
        if (last > 255 || first > last || !GetCharWidth(w(a, 12), first, last, wd))
            return 1;
        for (UINT i = 0; i <= last - first; i++)
            wr16(g + 2 * i, (uint16_t)wd[i]);
        *v = wr_(a, dw(a, 4), g, 2u * (last - first + 1u));
        return 1;
    }
    case 0x316b: case 0x316c: case 0x3177: {  /* Get/SetPaletteEntries, GetSystemPaletteEntries */
        uint32_t pe = dw(a, 4);
        UINT n = w(a, 8), first = w(a, 10);
        HANDLE h = w(a, 12);
        PALETTEENTRY e[256];
        if (a->bad || n > 256)
            return 1;
        if (service == 0x316c) {
            if (rd_(a, pe, e, 4u * n))
                *v = SetPaletteEntries(h, first, n, e);
        } else {
            UINT got = service == 0x316b ? GetPaletteEntries(h, first, n, pe ? e : NULL)
                                         : GetSystemPaletteEntries(h, first, n, pe ? e : NULL);
            if (!pe || wr_(a, pe, e, 4u * (got < n ? got : n)))
                *v = got;
        }
        return 1;
    }
    }
    return 0;
}

/* EnumMetaFile's procedure of the program's: (HDC, HANDLETABLE FAR *,
 * METARECORD FAR *, int, LPARAM); the table on its stack (its changes
 * back), the record in a block of the program's, as large as the longest */
typedef struct {
    args *a;
    uint32_t proc, lp;
    uint16_t sel;                       /* the record's block */
    uint32_t size;
} mf_enum_ctx;

static int ne_mfproc(void *ctx, HDC h, HGDIOBJ *table, int n, const uint8_t *rec, uint32_t bytes)
{
    mf_enum_ctx *e = (mf_enum_ctx *)ctx;
    uint8_t t[2 * 256];
    if (n > 256 || bytes > e->size || !wr_(e->a, (uint32_t)e->sel << 16, rec, bytes))
        return 0;
    for (int i = 0; i < n; i++)
        wr16(t + 2 * i, table[i]);
    uint16_t len = (uint16_t)(2 * (n ? n : 1));
    uint32_t far = win_ne_blob_far(e->a->ctx, len);
    const uint16_t words[8] = { h, (uint16_t)(far >> 16), (uint16_t)far, e->sel, 0, (uint16_t)n,
                                (uint16_t)(e->lp >> 16), (uint16_t)e->lp };
    int r = (int16_t)win_ne_call(e->a->ctx, e->proc, words, 8, t, len);
    for (int i = 0; i < n; i++)                 /* PlayMetaFileRecord's objects */
        table[i] = rd16(t + 2 * i);
    return r;
}

/* the metafiles' bits in the program's global blocks, the records to its
 * procedure, one record of its played */
static __attribute__((noinline)) int metafile_service(args *a, uint16_t service, uint32_t *v)
{
    win_ne_guest_image *g = (win_ne_guest_image *)a->ctx->image;
    switch (service) {
    case 0x309f: {                      /* GetMetaFileBits(HMETAFILE): a block of its bits */
        uint32_t n = 0;
        const uint8_t *p = mf_bits(w(a, 4), &n);
        uint16_t sel = p && n <= 0x10000u ? win_ne_guest_global_alloc(g, n) : 0;
        if (sel && !wr_(a, (uint32_t)sel << 16, p, n)) {
            win_ne_guest_global_free(g, sel);
            sel = 0;
        }
        if (sel)
            DeleteMetaFile(w(a, 4));
        *v = sel;
        return 1;
    }
    case 0x30a0: case 0x30c4: {         /* SetMetaFileBits(Better)(HGLOBAL): the block taken */
        uint16_t sel = w(a, 4);
        win_ne_guest_segment *s = win_ne_guest_global(g, sel);
        uint8_t *p = s ? bytes_in(a, (uint32_t)sel << 16, s->size) : NULL;
        *v = p ? mf_from_bits(p, s->size) : 0;
        win_free(p);
        if (*v) {
            win_ne_guest_global_free(g, sel);
            win_ne_forget_selector(a->ctx, a->cpu, sel);
        }
        return 1;
    }
    case 0x30af: {                      /* EnumMetaFile(HDC, HMETAFILE, proc, LPARAM) */
        uint32_t n = 0;
        const uint8_t *p = mf_bits(w(a, 12), &n);
        mf_enum_ctx e = { a, dw(a, 8), dw(a, 4), 0, 0 };
        if (p && n >= 18)
            e.size = (uint32_t)(p[12] | p[13] << 8 | p[14] << 16 | (uint32_t)p[15] << 24) * 2u;
        if (a->bad || !e.proc || !e.size || e.size > 0x10000u ||
            !(e.sel = win_ne_guest_global_alloc(g, e.size)))
            return 1;
        *v = (uint16_t)mf_enum(w(a, 14), w(a, 12), ne_mfproc, &e);
        win_ne_guest_global_free(g, e.sel);
        win_ne_forget_selector(a->ctx, a->cpu, e.sel);
        return 1;
    }
    case 0x30b0: {                      /* PlayMetaFileRecord(HDC, HANDLETABLE FAR *,
                                         * METARECORD FAR *, UINT) */
        int n = w(a, 4);
        uint32_t ht = dw(a, 10), mr = dw(a, 6);
        uint8_t head[4], t[2 * 256];
        HGDIOBJ table[256];
        if (a->bad || n > 256 || !rd_(a, mr, head, 4) || !rd_(a, ht, t, 2u * (uint32_t)n))
            return 1;
        uint32_t bytes = rd16(head) * 2u;
        uint8_t *rec = rd16(head + 2) || bytes < 6 ? NULL : bytes_in(a, mr, bytes);
        if (!rec)
            return 1;
        for (int i = 0; i < n; i++)
            table[i] = rd16(t + 2 * i);
        mf_play_record(w(a, 14), table, n, rec, bytes);
        win_free(rec);
        for (int i = 0; i < n; i++)
            wr16(t + 2 * i, table[i]);
        wr_(a, ht, t, 2u * (uint32_t)n);
        return 1;
    }
    default:
        return 0;
    }
}

static __attribute__((noinline)) int gdi_more(args *a, uint16_t service, uint32_t *v, int *dword)
{
    if (dib_service(a, service, v))
        return 1;
    if (metafile_service(a, service, v))
        return 1;
    switch (service) {
    case 0x3043: case 0x3063: {         /* DPtoLP, LPtoDP(HDC, LPPOINT, int) */
        int n = (int16_t)w(a, 4);
        uint32_t pts = dw(a, 6);
        HDC dc = w(a, 10);
        for (int i = 0; i < n && !a->bad; i++) {
            uint8_t p[4];
            if (!rd_(a, pts + 4u * (uint32_t)i, p, 4))
                break;
            POINT pt = { (int16_t)rd16(p), (int16_t)rd16(p + 2) };
            if (service == 0x3063)
                LPtoDP(dc, &pt, 1);
            else
                DPtoLP(dc, &pt, 1);
            wr16(p, (uint16_t)pt.x);
            wr16(p + 2, (uint16_t)pt.y);
            wr_(a, pts + 4u * (uint32_t)i, p, 4);
        }
        *v = !a->bad;
        return 1;
    }
    case 0x31c2: case 0x31c3:           /* PolyPolygon, CreatePolyPolygonRgn */
        return poly_polygon(a, service == 0x31c3, v);
    case 0x315e:                        /* GetCharWidth */
    case 0x316b: case 0x316c: case 0x3177:  /* the palettes' entries */
        return gdi_buffers(a, service, v);
    case 0x3064: {                      /* LineDDA(x0, y0, x1, y1, proc, LPARAM) */
        dda_ctx d = { a->ctx, dw(a, 8), dw(a, 4) };
        if (!a->bad && d.proc)
            LineDDA((int16_t)w(a, 18), (int16_t)w(a, 16), (int16_t)w(a, 14), (int16_t)w(a, 12),
                    ne_ddaproc, (LPARAM)(uintptr_t)&d);
        return 1;
    }
    case 0x3046: case 0x314a: {         /* EnumFonts, EnumFontFamilies(HDC, LPCSTR, proc, LPARAM) */
        char face[LF_FACESIZE];
        font_enum e = { a->ctx, dw(a, 8), dw(a, 4), service == 0x314a, 0, 0 };
        face[0] = 0;
        if (dw(a, 12) && !str_(a, dw(a, 12), face, sizeof(face)))
            return 1;
        if (e.proc)
            *v = (uint16_t)EnumFonts(w(a, 16), face, ne_fontproc, (LPARAM)(uintptr_t)&e);
        return 1;
    }
    case 0x3265: {                      /* EnumFontFamiliesEx(HDC, LPLOGFONT, proc, LPARAM,
                                         * DWORD): the face named (none: every family),
                                         * the character set's */
        uint8_t lf[50];
        char face[LF_FACESIZE];
        font_enum e = { a->ctx, dw(a, 12), dw(a, 8), 1, 1, DEFAULT_CHARSET };
        if (!rd_(a, dw(a, 16), lf, sizeof(lf)))
            return 1;
        e.charset = lf[13];
        memcpy(face, lf + 18, LF_FACESIZE);
        face[LF_FACESIZE - 1] = 0;
        if (e.proc)
            *v = (uint16_t)EnumFonts(w(a, 20), face, ne_fontproc, (LPARAM)(uintptr_t)&e);
        return 1;
    }
    case 0x3047: {                      /* EnumObjects(HDC, int, proc, LPARAM) */
        obj_enum e = { a->ctx, dw(a, 8), dw(a, 4), (int16_t)w(a, 12) };
        if (e.proc)
            *v = (uint16_t)EnumObjects(w(a, 14), e.type, ne_objproc, (LPARAM)(uintptr_t)&e);
        return 1;
    }
    /* TrueType's */
    case 0x3133: case 0x3134: case 0x3135: case 0x3137: case 0x314c:
        return gdi_tt(a, service, v, dword);
    case 0x3178: {                      /* ResetDC(HDC, DEVMODE FAR *): a printer's settings */
        DEVMODE dm;
        *v = (uint16_t)(uintptr_t)ResetDC(w(a, 8), ne_devmode(a, dw(a, 4), &dm));
        return 1;
    }
    case 0x316f: {                      /* AnimatePalette(HPALETTE, first, n, PALETTEENTRY FAR *) */
        UINT n = w(a, 8);
        PALETTEENTRY pe[256];
        if (n > 256)
            n = 256;
        if (rd_(a, dw(a, 4), pe, n * sizeof(PALETTEENTRY)))
            AnimatePalette(w(a, 12), w(a, 10), n, pe);
        return 1;
    }
    case 0x100b:                        /* SetSystemTimer(HWND, id, ms, proc): WM_SYSTIMER */
        *v = SetSystemTimer(w(a, 12), w(a, 10), w(a, 8), NULL);
        return 1;
    case 0x1192: {                      /* GetPriorityClipboardFormat(UINT FAR *, int) */
        int n = (int16_t)w(a, 4);
        UINT f[64];
        uint8_t g[128];
        if (n < 0)
            n = 0;
        if (n > 64)
            n = 64;
        if (!rd_(a, dw(a, 6), g, (uint32_t)n * 2))
            return 1;
        for (int i = 0; i < n; i++)
            f[i] = rd16(g + 2 * i);
        *v = (uint16_t)GetPriorityClipboardFormat(f, n);
        return 1;
    }
    case 0x11d1: {                      /* DragDetect(HWND, POINT) */
        POINT pt = { (int16_t)w(a, 4), (int16_t)w(a, 6) };
        *v = (uint16_t)DragDetect(w(a, 8), pt);
        return 1;
    }
    /* printing (print.c) */
    case 0x3179: {                      /* StartDoc(HDC, DOCINFO FAR *): cbSize, name, output */
        uint8_t di[10];
        char name[64], out[128];
        DOCINFO d = { sizeof(DOCINFO), name, out };
        *v = 0xffff;
        if (rd_(a, dw(a, 4), di, sizeof(di)) && str_(a, rd32(di + 2), name, sizeof(name)) &&
            str_(a, rd32(di + 6), out, sizeof(out)))
            *v = (uint16_t)StartDoc(w(a, 8), &d);
        return 1;
    }
    case 0x317d:                        /* SetAbortProc(HDC, ABORTPROC) */
        *v = (uint16_t)ne_set_abort(a->ctx, w(a, 8), dw(a, 4));
        return 1;
    case 0x317a: *v = (uint16_t)EndDoc(w(a, 4)); return 1;
    case 0x317b: *v = (uint16_t)StartPage(w(a, 4)); return 1;
    case 0x317c: *v = (uint16_t)EndPage(w(a, 4)); return 1;
    case 0x317e: *v = (uint16_t)AbortDoc(w(a, 4)); return 1;
    case 0x309b:                        /* QueryAbort(HDC, int): the program's AbortProc */
        *v = (uint16_t)QueryAbort(w(a, 6), (int16_t)w(a, 4));
        return 1;
    case 0x3026: {                      /* Escape(HDC, esc, cb, LPCSTR in, LPVOID out) */
        HDC dc = w(a, 16);
        int esc = (int16_t)w(a, 14), cb = (int16_t)w(a, 12);
        uint32_t in = dw(a, 8), out = dw(a, 4);
        uint8_t b[8];
        char s[128];
        int n = 0;
        RECT r;
        POINT pt;
        *v = 0;
        switch (esc) {
        case QUERYESCSUPPORT: case SETCOPYCOUNT:
            if (in && rd_(a, in, b, 2)) {
                n = (int16_t)rd16(b);
                *v = (uint16_t)Escape(dc, esc, sizeof(int), (LPCSTR)&n, &n);
                if (esc == SETCOPYCOUNT && out) {
                    wr16(b, (uint16_t)n);
                    wr_(a, out, b, 2);
                }
            }
            return 1;
        case STARTDOC:
            if (cb > (int)sizeof(s) - 1)
                cb = sizeof(s) - 1;
            if (cb < 0 || !rd_(a, in, s, (uint32_t)cb))
                return 1;
            s[cb] = 0;
            *v = (uint16_t)Escape(dc, esc, lstrlen(s), s, NULL);
            return 1;
        case NEXTBAND:
            *v = (uint16_t)Escape(dc, esc, 0, NULL, &r);
            wr16(b, (uint16_t)r.left); wr16(b + 2, (uint16_t)r.top);
            wr16(b + 4, (uint16_t)r.right); wr16(b + 6, (uint16_t)r.bottom);
            if (out)
                wr_(a, out, b, 8);
            return 1;
        case GETPHYSPAGESIZE: case GETPRINTINGOFFSET: case GETSCALINGFACTOR:
            *v = (uint16_t)Escape(dc, esc, 0, NULL, &pt);
            wr16(b, (uint16_t)pt.x);
            wr16(b + 2, (uint16_t)pt.y);
            if (out && *v)
                wr_(a, out, b, 4);
            return 1;
        case GETSETPRINTORIENT: {       /* ORIENT FAR * (its first DWORD) or NULL */
            DWORD o;
            if (in && rd_(a, in, b, 4)) {
                o = rd32(b);
                *v = (uint16_t)Escape(dc, esc, 4, (LPCSTR)&o, NULL);
            } else if (!in) {
                *v = (uint16_t)Escape(dc, esc, 0, NULL, NULL);
            }
            return 1;
        }
        case SETABORTPROC:              /* in: the procedure itself */
            *v = ne_set_abort(a->ctx, dc, in) > 0;
            return 1;
        case GETTECHNOLOGY:
            *v = (uint16_t)Escape(dc, esc, 0, NULL, s);
            if (*v)
                str_out(a, out, s, 32);
            return 1;
        case PASSTHROUGH: {             /* a word's count, the bytes */
            if (cb < 2 || cb > 4096 || !in)
                return 1;
            char *p = (char *)win_alloc((uint32_t)cb);
            if (p && rd_(a, in, p, (uint32_t)cb))
                *v = (uint16_t)Escape(dc, esc, cb, p, NULL);
            win_free(p);
            return 1;
        }
        default:                        /* NEWFRAME, ENDDOC, ABORTDOC, ...: nothing in or out */
            *v = (uint16_t)Escape(dc, esc, 0, NULL, NULL);
            return 1;
        }
    }
    case 0x3035: case 0x3099: {         /* CreateDC, CreateIC(driver, device, output, init) */
        char drv[64], dev[64], out[128];
        DEVMODE dm;
        if (str_(a, dw(a, 16), drv, sizeof(drv)) && str_(a, dw(a, 12), dev, sizeof(dev)) &&
            str_(a, dw(a, 8), out, sizeof(out)))
            *v = (service == 0x3099 ? CreateIC : CreateDC)(drv[0] ? drv : NULL, dev[0] ? dev : NULL,
                                                          out[0] ? out : NULL,
                                                          ne_devmode(a, dw(a, 4), &dm));
        return 1;
    }
    case 0x3168: {                      /* CreatePalette(const LOGPALETTE FAR *) */
        uint8_t h[4];
        uint32_t far = dw(a, 4);
        if (!rd_(a, far, h, 4) || rd16(h + 2) > 256)
            return 1;
        uint32_t size = 4u + 4u * rd16(h + 2);
        uint8_t *lp = (uint8_t *)win_alloc(size < sizeof(LOGPALETTE) ? sizeof(LOGPALETTE) : size);
        if (lp && rd_(a, far, lp, size))
            *v = CreatePalette((const LOGPALETTE *)lp);
        win_free(lp);
        return 1;
    }
    }
    return 0;
}

/* whether the program may read (or write, or run) n bytes at far: a
 * selector of its own, the bytes within its limit */
static int good_ptr(args *a, uint32_t far, uint32_t n, int write, int code)
{
    const win_ne_guest_image *g = a->ctx->image;
    uint32_t base, limit, off = (uint16_t)far;
    int is_code;
    if (!win_ne_guest_selector_get(g, (uint16_t)(far >> 16), &base, &limit, &is_code))
        return 0;
    is_code &= WIN_NE_SEL_CODE;
    if ((write && is_code) || (code && !is_code))
        return 0;
    return !n || (off <= limit && n - 1u <= limit - off);
}

/* a string at far of up to n characters (to its NUL) readable */
static int good_string(args *a, uint32_t far, uint32_t n)
{
    uint32_t base, limit, off = (uint16_t)far;
    int code;
    uint16_t sel = (uint16_t)(far >> 16);
    if (!win_ne_guest_selector_get(a->ctx->image, sel, &base, &limit, &code) || off > limit)
        return 0;
    while (n) {
        uint8_t buf[32];
        uint32_t k = limit - off < sizeof(buf) ? limit - off + 1u : (uint32_t)sizeof(buf);
        if (k > n)
            k = n;
        if (!k || !win_ne_read(a->ctx, sel, off, buf, k))
            return 0;
        for (uint32_t i = 0; i < k; i++)
            if (!buf[i])
                return 1;
        n -= k;
        off += k;
        if (n && off > limit)
            return 0;
    }
    return 1;
}

/* KERNEL's memory, selectors and the rest a program asks for */
static __attribute__((noinline)) int kernel_misc(args *a, uint16_t service, uint32_t *v,
                                                 int *dword)
{
    win_ne_guest_api_context *c = a->ctx;
    win_ne_guest_image *g = (win_ne_guest_image *)c->image;
    uint32_t base, limit;
    int code;
    switch (service) {
    case 1:                             /* FatalExit(int): the end */
        c->exited = 1;
        c->exit_code = w(a, 4);
        return 1;
    case 29:                            /* Yield: the other tasks' turn */
        Yield();
        return 1;
    case 105: case 167:                 /* GetExeVersion, GetExpWinVer(HINSTANCE) */
        *v = 0x030a;
        return 1;
    case 199:                           /* SetHandleCount(UINT): as many */
        *v = w(a, 4);
        return 1;
    case 203:                           /* DebugBreak */
        return 1;
    case 353: {                         /* lstrcpyn(LPSTR, LPCSTR, int): dst */
        int n = (int16_t)w(a, 4);
        uint32_t src = dw(a, 6), dst = dw(a, 10);
        char s[256];
        *dword = 1;
        if (a->bad || n <= 0)
            return 1;
        if (n > (int)sizeof(s))
            n = (int)sizeof(s);
        s[0] = 0;
        for (int i = 0; i < n - 1; i++) {   /* the source may end at its segment's end */
            if (!rd_(a, src + (uint32_t)i, &s[i], 1))
                return 1;
            if (!s[i])
                break;
            s[i + 1] = 0;
        }
        s[n - 1] = 0;
        if (wr_(a, dst, s, (uint32_t)strlen(s) + 1u))
            *v = dst;
        return 1;
    }
    case 348: {                         /* hmemcpy(void huge *, const void huge *, LONG) */
        uint32_t n = dw(a, 4), src = dw(a, 8), dst = dw(a, 12);
        uint8_t buf[128];
        /* A huge pointer crosses a 64 KiB window by incrementing its
         * selector by __AHINCR (8), not by carrying one into the selector. */
        while (!a->bad && n) {
            uint32_t k = n < sizeof(buf) ? n : (uint32_t)sizeof(buf);
            if (0x10000u - (uint16_t)src < k)
                k = 0x10000u - (uint16_t)src;
            if (0x10000u - (uint16_t)dst < k)
                k = 0x10000u - (uint16_t)dst;
            if (!rd_(a, src, buf, k) || !wr_(a, dst, buf, k))
                break;
            n -= k;
            src += k;
            dst += k;
            if (n && !(uint16_t)src)
                src += 7u << 16;     /* arithmetic carry already added one */
            if (n && !(uint16_t)dst)
                dst += 7u << 16;
        }
        return 1;
    }
    case 334: case 346:                 /* IsBadReadPtr(LPVOID, UINT), IsBadHugeReadPtr(, DWORD) */
    case 335: case 347:                 /* IsBadWritePtr, IsBadHugeWritePtr */
        *v = !good_ptr(a, dw(a, service >= 346 ? 8 : 6),
                       service >= 346 ? dw(a, 4) : w(a, 4), service == 335 || service == 347, 0);
        return 1;
    case 336:                           /* IsBadCodePtr(FARPROC) */
        *v = !good_ptr(a, dw(a, 4), 1, 0, 1);
        return 1;
    case 337:                           /* IsBadStringPtr(LPCSTR, UINT) */
        *v = !good_string(a, dw(a, 6), w(a, 4));
        return 1;
    /* selectors of its own: aliases (ne_guest.c) */
    case 175:                           /* AllocSelector(UINT): a copy of it (0: an empty one) */
        *v = win_ne_guest_selector_alloc(g, w(a, 4), -1);
        return 1;
    case 170: case 171: case 172:       /* AllocCStoDSAlias, AllocDStoCSAlias(UINT), */
                                        /* AllocAlias (a data one) */
        *v = win_ne_guest_selector_alloc(g, w(a, 4), service == 171);
        return 1;
    case 176: case 185: {               /* FreeSelector, GlobalDOSFree(UINT): 0 */
        uint16_t sel = w(a, 4);
        *v = sel;
        if (win_ne_guest_global_free(g, sel)) {
            win_ne_forget_selector(c, a->cpu, sel);
            *v = 0;
        }
        return 1;
    }
    case 177: {                         /* PrestoChangoSelector(src, dst): dst, the other kind */
        uint16_t dst = w(a, 4);
        *v = win_ne_guest_selector_get(g, w(a, 6), &base, &limit, &code) &&
             win_ne_guest_selector_set(g, dst, base, limit, code ^ WIN_NE_SEL_CODE) ? dst : 0;
        return 1;
    }
    case 186: case 188:                 /* GetSelectorBase, GetSelectorLimit(UINT): DWORD */
        *v = win_ne_guest_selector_get(g, w(a, 4), &base, &limit, &code) ?
             (service == 186 ? base : limit) : 0;
        *dword = 1;
        return 1;
    case 187: case 189: {               /* SetSelectorBase(UINT, DWORD): it; SetSelectorLimit: 0 */
        uint16_t sel = w(a, 8);
        uint32_t x = dw(a, 4);
        int ok = win_ne_guest_selector_get(g, sel, &base, &limit, &code) &&
                 win_ne_guest_selector_set(g, sel, service == 187 ? x : base,
                                           service == 189 ? x : limit, code);
        *v = service == 187 ? (ok ? sel : 0) : 0;
        return 1;
    }
    case 206:                           /* AllocSelectorArray(UINT): n of them, in a row */
        *v = win_ne_guest_selector_array(g, w(a, 4));
        return 1;
    case 196: {                         /* SelectorAccessRights(sel, op, rights): 0 get, 1 set */
        uint16_t sel = w(a, 8);
        *v = 0;
        if (!win_ne_guest_selector_get(g, sel, &base, &limit, &code))
            return 1;
        if (!w(a, 6)) {                 /* the access byte; the limit's high bits' flags */
            *v = (uint16_t)(0xf2u | (code & WIN_NE_SEL_CODE ? 0x08u : 0u) |
                            (code & WIN_NE_SEL_32BIT ? 0x4000u : 0u) |
                            (limit > 0xfffffu ? 0x8000u : 0u));
        } else {
            win_ne_guest_selector_set(g, sel, base, limit,
                                      (w(a, 4) & 0x08u ? WIN_NE_SEL_CODE : 0) |
                                      (w(a, 4) & 0x4000u ? WIN_NE_SEL_32BIT : 0));
            *v = 0;
        }
        return 1;
    }
    case 159: {                         /* GlobalHandleNoRIP(UINT): its handle and selector */
        uint16_t sel = w(a, 4);
        *v = win_ne_guest_global(g, sel) ? (uint32_t)sel << 16 | sel : 0;
        *dword = 1;
        return 1;
    }
    case 352: {                         /* lstrcatn(LPSTR, LPCSTR, int): to fit its n */
        int n = (int16_t)w(a, 4);
        uint32_t src = dw(a, 6), dst = dw(a, 10);
        char d[256], s[256];
        *dword = 1;
        if (n <= 0 || n > (int)sizeof(d) || !str_(a, dst, d, sizeof(d)) ||
            !str_(a, src, s, sizeof(s)))
            return 1;
        int len = (int)strlen(d), add = (int)strlen(s);
        if (len + add > n - 1)
            add = n - 1 - len > 0 ? n - 1 - len : 0;
        memcpy(d + len, s, (size_t)add);
        d[len + add] = 0;
        if (wr_(a, dst, d, (uint32_t)(len + add) + 1u))
            *v = dst;
        return 1;
    }
    case 93:                            /* GetCodeHandle(FARPROC): its segment's handle */
        *v = (uint16_t)(dw(a, 4) >> 16);
        return 1;
    case 98:                            /* GetLastDiskChange */
    case 154:                           /* GlobalNotify(proc): nothing is discarded */
        *v = 0;
        return 1;
    case 14:                            /* LocalNotify(proc): the one before */
        *v = 0;
        *dword = 1;
        return 1;
    case 138:                           /* GetHeapSpaces(HMODULE): free, size */
        *v = 0xfff0e000u;
        *dword = 1;
        return 1;
    case 316:                           /* GetFreeMemInfo: no paging */
        *v = 0xffffffffu;
        *dword = 1;
        return 1;
    case 150:                           /* DirectedYield(HTASK) */
        Yield();
        return 1;
    case 46:                            /* FreeModule */
        *v = 0;
        return 1;
    case 45: {                          /* LoadModule(LPCSTR, LPVOID): a program (or -1: a
                                         * library, as LoadLibrary) */
        uint32_t pb = dw(a, 4);
        char cmd[260], tail[130];
        uint8_t blk[10], show[4];
        *v = 2;
        if (!str_(a, dw(a, 8), cmd, 128))
            return 1;
        if (pb == 0xffffffffu) {
            int s = win_dll_load(cmd);  /* a native DLL, used once more */
            if (s >= 0) {
                *v = win_dll_handle(s);
                return 1;
            }
            int d = win_ne_guest_load_library(g, cmd);
            *v = g->dll_error;
            if (d >= 0) {
                win_ne_dll_init(c);
                *v = win_ne_guest_dll_instance(g, d);
            }
            return 1;
        }
        UINT sw = SW_SHOWNORMAL;
        tail[0] = 0;
        if (pb && rd_(a, pb, blk, sizeof(blk))) {   /* its environment, command, show */
            uint32_t line = rd16(blk + 2) | (uint32_t)rd16(blk + 4) << 16;
            uint32_t sh = rd16(blk + 6) | (uint32_t)rd16(blk + 8) << 16;
            uint8_t len;
            if (line && rd_(a, line, &len, 1) && len < sizeof(tail) &&
                rd_(a, line + 1, tail, len))
                tail[len] = 0;
            if (sh && rd_(a, sh, show, 4))
                sw = rd16(show + 2);
        }
        if (tail[0]) {
            size_t n = strlen(cmd);
            cmd[n++] = ' ';
            lstrcpyn(cmd + n, tail[0] == ' ' ? tail + 1 : tail, (int)(sizeof(cmd) - n));
        }
        *v = WinExec(cmd, sw);
        return 1;
    }
    case 184: {                         /* GlobalDOSAlloc(DWORD): segment and selector */
        uint32_t bytes = dw(a, 4);
        uint16_t sel = a->bad ? 0 : win_ne_guest_global_alloc_low(g, bytes ? bytes : 1);
        win_ne_guest_segment *s = sel ? win_ne_guest_global(g, sel) : NULL;
        *dword = 1;
        if (s && !(s->linear & 15u) && s->linear < 0x100000u)
            *v = (s->linear >> 4) << 16 | sel;
        else if (sel)
            win_ne_guest_global_free(g, sel);
        return 1;
    }
    }
    return 0;
}

static __attribute__((noinline)) int shell_service(args *a, uint16_t service,
                                                   uint32_t *v, int *dword)
{
    unsigned op = service - WIN_NE_SERVICE_SHELL;
    if (ne_shell_registry_service(a, op, v)) {
        *dword = 1;                     /* Win16 registry functions return LONG */
        return 1;
    }
    if (ne_shell_drag_service(a, op, v))
        return 1;
    char file[128], params[128], cmd[300];
    switch (op) {
    case 20: {                          /* ShellExecute(HWND, op, file, params, dir, show) */
        *v = 2;                         /* file not found */
        if (str_(a, dw(a, 14), file, sizeof(file)) && str_(a, dw(a, 10), params, sizeof(params))) {
            if (!win_shell_command(file, params, cmd, sizeof(cmd)))
                *v = 31;                /* no association */
            else
                *v = WinExec(cmd, w(a, 4));
        }
        return 1;
    }
    case 21: {                          /* FindExecutable(file, dir, LPSTR result) */
        *v = 2;
        if (str_(a, dw(a, 12), file, sizeof(file)) && win_shell_command(file, "", cmd, sizeof(cmd))) {
            char *sp = strchr(cmd, ' ');
            if (sp)
                *sp = 0;
            if (str_out(a, dw(a, 4), cmd, 128))
                *v = 33;
        }
        return 1;
    }
    case 22: {                          /* ShellAbout(HWND, app, other, HICON) */
        char app[64], other[128], text[300], caption[80];
        if (str_(a, dw(a, 10), app, sizeof(app)) && str_(a, dw(a, 6), other, sizeof(other))) {
            char *hash = strchr(app, '#');      /* "caption#application" */
            if (hash)
                *hash++ = 0;
            wsprintf(caption, "About %s", app);
            wsprintf(text, "%s\n\nWINN: Windows on murm386\n%s", hash ? hash : app, other);
            MessageBox(w(a, 14), text, caption, MB_OK | MB_ICONINFORMATION);
            *v = 1;
        }
        return 1;
    }
    case 34: {                          /* ExtractIcon(HINSTANCE, file, UINT n) */
        if (str_(a, dw(a, 6), file, sizeof(file))) {
            char full[160];
            win_path(file, full, sizeof(full));
            *v = (uint16_t)(uintptr_t)ExtractIconExN(full, w(a, 4) == 0xffffu ? (UINT)-1 : w(a, 4));
        }
        return 1;
    }
    }
    return 0;
}

/* the services with names and buffers of their own: apart, so that their
 * frame is not every call's (a program's procedure, called back, calls
 * again) */
static __attribute__((noinline)) int kernel_strings(args *a, ne_user *u, uint16_t service,
                                                   uint32_t *v, int *dword)
{
    win_ne_guest_api_context *c = a->ctx;
    win_ne_guest_image *g = (win_ne_guest_image *)c->image;
    (void)u;
    switch (service) {
    case 50: {                          /* GetProcAddress(HMODULE, LPCSTR) */
        uint32_t far = dw(a, 4);
        uint16_t h = w(a, 8), m = (uint16_t)(h - 0xf000u);
        char name[64];
        *dword = 1;
        if (a->bad || ((far >> 16) && !str_(a, far, name, sizeof(name))))
            return 1;
        (void)m;
        *v = module_proc(c, h, (uint16_t)far, (far >> 16) ? name : NULL, 0);
        return 1;
    }
    case 95: {                          /* LoadLibrary: the modules WINN has, native DLLs
                                         * (used once more), DLLs */
        char name[64] = "";
        int s = str_(a, dw(a, 4), name, sizeof(name)) && name[0] ? win_dll_load(name) : -1;
        uint16_t h = s >= 0 ? win_dll_handle(s) : module_handle(a, dw(a, 4));
        *v = 2;                         /* file not found */
        if (!h && name[0] && !a->bad) {
            int d = win_ne_guest_load_library(g, name);
            *v = g->dll_error;
            if (d >= 0) {
                win_ne_dll_init(c);     /* its entry, and theirs it needs */
                h = win_ne_guest_dll_instance(g, d);
            }
        }
        if (h)
            *v = h;
        return 1;
    }
    case 137: {                         /* FatalAppExit(UINT, LPCSTR): a message, the end */
        char msg[128];
        if (str_(a, dw(a, 4), msg, sizeof(msg)))
            MessageBox(0, msg, "Application Error", MB_OK | MB_ICONSTOP);
        c->exited = 1;
        c->exit_code = 0xff;
        return 1;
    }
    case 166: {                         /* WinExec(LPCSTR, UINT) */
        char cmd[260];
        *v = 2;
        if (str_(a, dw(a, 6), cmd, sizeof(cmd)))
            *v = WinExec(cmd, w(a, 4));
        return 1;
    }
    case 0x10b5: {                      /* SetSysColors(int, const int FAR *, const COLORREF FAR *) */
        int n = (int16_t)w(a, 12), idx[32];
        COLORREF col[32];
        uint8_t gi[64], gc[128];
        if (a->bad || n <= 0 || n > 32 || !rd_(a, dw(a, 8), gi, 2u * (uint32_t)n) ||
            !rd_(a, dw(a, 4), gc, 4u * (uint32_t)n))
            return 1;
        for (int i = 0; i < n; i++) {
            idx[i] = (int16_t)rd16(gi + 2 * i);
            col[i] = rd32(gc + 4 * i);
        }
        SetSysColors(n, idx, col);
        return 1;
    }
    }
    return 0;
}

/* ---------------------------------------------------------------- self-loading */

/* a module a self-loading program imports from, for its module database:
 * its handle (WINN's modules', a native DLL's, a DLL's loaded now), 0 if
 * there is none */
static uint16_t selfload_modref(void *opaque, const char *name)
{
    args *a = (args *)opaque;
    win_ne_guest_image *g = (win_ne_guest_image *)a->ctx->image;
    int m = win_ne_guest_module(name);
    if (m >= 0)
        return MODULE_HANDLE(m);
    if ((m = win_dll_find(name)) >= 0 || (m = win_dll_load(name)) >= 0)
        return win_dll_handle(m);
    int d = win_ne_guest_load_library(g, name);
    return d >= 0 ? win_ne_guest_dll_instance(g, d) : 0;
}

/* The program's start, its loader's work (Windows' NE_LoadAllSegments):
 * the module database, the SELFLOADHEADER's MyAlloc, EntryAddrProc and
 * SetOwner (KERNEL's), BootApp(hModule, hFile) on the loader's stack (DS
 * the stack's), then LoadAppSeg(hModule, hFile, n) for every segment after
 * the first, the file opened for each; the segment its answer's handle.
 * Then onto its own stack, into its entry (the stub's words); the exit
 * stub its return address. */
static __attribute__((noinline)) int selfload(args *a)
{
    win_ne_guest_api_context *c = a->ctx;
    win_ne_guest_image *g = (win_ne_guest_image *)c->image;
    const win_ne_guest_segment *one = &g->segments[1];
    uint8_t h[40];
    const char *why = "Its loader could not load it";
    uint16_t db = win_ne_guest_module_db(g, selfload_modref, a);
    win_ne_dll_init(c);                 /* the DLLs it imports from, started */
    if (!db || !c->read || !c->read(NULL, one->linear, h, sizeof(h))) {
        why = "No module database";
        goto fail;
    }
    uint32_t boot = rd32(h + 4), load = rd32(h + 8);
    uint32_t procs[3] = { win_ne_guest_proc(g, 0, 668, NULL), win_ne_guest_proc(g, 0, 667, NULL),
                          win_ne_guest_proc(g, 0, 403, NULL) };
    static const uint8_t at[3] = { 16, 20, 36 };      /* MyAlloc, EntryAddrProc, SetOwner */
    for (int i = 0; i < 3; i++) {
        uint8_t p[4] = { (uint8_t)procs[i], (uint8_t)(procs[i] >> 8), (uint8_t)(procs[i] >> 16),
                         (uint8_t)(procs[i] >> 24) };
        if (!procs[i] || !g->io.write(g->opaque, one->linear + at[i], p, 4))
            goto fail;
    }
    if (!(boot >> 16) || !(load >> 16)) {
        why = "No BootApp or LoadAppSeg";
        goto fail;
    }
    HFILE f = _lopen(c->path, OF_READ);
    uint16_t words[3] = { db, (uint16_t)f, 0 };
    if (f == HFILE_ERROR)
        goto fail;
    win_ne_call_ds(c, boot, words, 2, g->loader_stack);
    _lclose(f);
    for (uint16_t k = 2; k <= g->info.segment_count; k++) {
        if (c->dead || c->exited || c->stopped)
            return 1;
        if ((f = _lopen(c->path, OF_READ)) == HFILE_ERROR)
            goto fail;
        g->loading = k;
        words[1] = (uint16_t)f;
        words[2] = k;
        uint16_t handle = (uint16_t)win_ne_call_ds(c, load, words, 3, g->loader_stack);
        _lclose(f);
        g->loading = 0;
        if (c->dead || c->exited || c->stopped)
            return 1;
        if (!win_ne_guest_selfloaded(g, k, handle, c->read)) {
            why = "A segment its loader did not load";
            goto fail;
        }
    }
    /* its entry, its stack (DGROUP's top unless the header says) */
    const win_ne_guest_segment *cs = &g->segments[g->info.cs_index];
    const win_ne_guest_segment *ss = &g->segments[g->info.ss_index];
    uint16_t sp = g->info.sp ? g->info.sp : win_ne_guest_stack_top(g, ss->size);
    if (!cs->linear || (cs->flags & 1u) || g->info.ip >= cs->size ||
        !ss->linear || !(ss->flags & 1u) || sp < 68u || sp > ss->size) {
        why = "No entry or stack after loading";
        goto fail;
    }
    g->cs = cs->selector;
    g->ip = g->info.ip;
    g->ss = ss->selector;
    g->sp = sp;
    sp = (uint16_t)(sp - 4u);
    const uint8_t ret[4] = { (uint8_t)WIN_NE_EXIT_STUB_OFFSET, (uint8_t)(WIN_NE_EXIT_STUB_OFFSET >> 8),
                             (uint8_t)g->thunk3_selector, (uint8_t)(g->thunk3_selector >> 8) };
    const uint8_t entry[8] = { (uint8_t)g->ip, (uint8_t)(g->ip >> 8), (uint8_t)g->cs,
                               (uint8_t)(g->cs >> 8), (uint8_t)g->ss, (uint8_t)(g->ss >> 8),
                               (uint8_t)sp, (uint8_t)(sp >> 8) };
    if (g->io.write(g->opaque, ss->linear + sp, ret, sizeof(ret)) &&
        g->io.write(g->opaque, g->thunk_linear + WIN_NE_SELFLOAD_ENTRY_OFFSET, entry,
                    sizeof(entry)))
        return 1;
fail:
    MessageBox(0, why, "Self-loading program", MB_OK | MB_ICONSTOP);
    c->exited = 1;
    c->exit_code = 0xff;
    return 1;
}

static __attribute__((noinline)) int selfload_service(args *a, uint16_t service, uint32_t *v, int *dword)
{
    win_ne_guest_api_context *c = a->ctx;
    win_ne_guest_image *g = (win_ne_guest_image *)c->image;
    switch (service) {
    case WIN_NE_SERVICE_SELFLOAD:
        *v = 0;
        return selfload(a);
    case 668: {                         /* MyAlloc(UINT flags, UINT size, UINT shift):
                                         * MAKELONG(handle, selector); of size 0 a handle
                                         * without memory, MAKELONG(0, handle) */
        uint32_t bytes = (uint32_t)w(a, 6) << (w(a, 4) & 15u);
        uint16_t sel = win_ne_guest_myalloc(g, w(a, 8), bytes > 65536u ? 65536u : bytes);
        *v = (uint32_t)sel << 16 | (bytes ? sel : 0u);
        *dword = 1;
        return 1;
    }
    case 667:                           /* EntryAddrProc(HMODULE, ordinal): any module's
                                         * (Word for Windows 1.0's loader resolves its
                                         * imports through it) */
        *v = module_proc(c, w(a, 6), w(a, 4), NULL, 1);
        *dword = 1;
        return 1;
    case 403:                           /* FarSetOwner(HGLOBAL, owner): nothing to own */
        *v = 0;
        return 1;
    case 404:                           /* FarGetOwner(HGLOBAL): the program's */
        *v = g->module_db ? g->module_db : dgroup(c);
        return 1;
    }
    return 0;
}

int ne_kernel_service(args *a, ne_user *u, uint16_t service, uint32_t *v, int *dword)
{
    win_ne_guest_api_context *c = a->ctx;
    win_ne_guest_image *g = (win_ne_guest_image *)c->image;
    if (selfload_service(a, service, v, dword))
        return 1;
    if (service >= WIN_NE_SERVICE_SHELL && service < WIN_NE_SERVICE_SHELL + 0x1000u)
        return shell_service(a, service, v, dword);
    if (kernel_misc(a, service, v, dword))
        return 1;
    switch (service) {
    case 50: case 95: case 137: case 166: case 0x10b5:
        return kernel_strings(a, u, service, v, dword);
    case WIN_NE_SERVICE_WIN87EM + 3: {  /* __WinEm87Info(WinInfoStruct FAR *, int) */
        /* its version, the save area's size (FSAVE's), its data and code
         * segments, a coprocessor there (the CPU's own), reserved;
         * __WinEm87Save and __WinEm87Restore are their thunks' code */
        uint8_t b[12];
        int16_t cb = (int16_t)w(a, 4);
        wr16(b, 0x030a);
        wr16(b + 2, 94);
        wr16(b + 4, 0);
        wr16(b + 6, g ? g->thunk3_selector : 0);
        wr16(b + 8, 1);
        wr16(b + 10, 0);
        *v = 0;
        if (cb > 0)
            wr_(a, dw(a, 6), b, cb < 12 ? (uint32_t)cb : 12u);
        return 1;
    }
    }
    if (gdi_more(a, service, v, dword))
        return 1;
    switch (service) {
    /* the serial and parallel ports (comm.c): the structures as Win16's */
    case 0x10c9:                        /* SetCommState(const DCB FAR *) */
    case 0x10ca:                        /* GetCommState(int, DCB FAR *) */
    case 0x10d5: {                      /* BuildCommDCB(LPCSTR, DCB FAR *) */
        uint8_t b[25];
        DCB d;
        char def[64];
        memset(&d, 0, sizeof(d));
        *v = (uint16_t)IE_BADID;
        if (service == 0x10c9) {
            if (rd_(a, dw(a, 4), b, sizeof(b))) {
                dcb_in(b, &d);
                *v = (uint16_t)SetCommState(&d);
            }
            return 1;
        }
        int r = service == 0x10ca ? GetCommState((int16_t)w(a, 8), &d) :
                str_(a, dw(a, 8), def, sizeof(def)) ? BuildCommDCB(def, &d) : IE_BADID;
        *v = (uint16_t)r;
        if (!r) {
            dcb_out(&d, b);
            wr_(a, dw(a, 4), b, sizeof(b));
        }
        return 1;
    }
    case 0x10cb: {                      /* GetCommError(int, COMSTAT FAR *): 5 bytes */
        COMSTAT st;
        uint8_t b[5];
        *v = (uint16_t)GetCommError((int16_t)w(a, 8), &st);
        if (dw(a, 4)) {
            b[0] = st.status;
            wr16(b + 1, (uint16_t)st.cbInQue);
            wr16(b + 3, (uint16_t)st.cbOutQue);
            wr_(a, dw(a, 4), b, sizeof(b));
        }
        return 1;
    }
    case 0x10d0:                        /* SetCommEventMask(int, UINT): the event word's FAR * */
        *v = ne_comm_events(a, (int16_t)w(a, 6), w(a, 4));
        *dword = 1;
        return 1;
    case 25: case 169:                  /* GlobalCompact(DWORD), GetFreeSpace(UINT) */
#if defined(__arm__) || defined(__thumb__)
        /* GlobalCompact: the discardable code discarded (the least
         * recently used first) until a block of that many bytes is free
         * (-1: all of it), the largest free; GetFreeSpace: what is free and
         * what could be by discarding (Windows' answer) */
        *v = service == 25 ? win_ne_guest_compact(dw(a, 4)) :
             win_ne_guest_free_space() + win_ne_guest_discardable();
#else
        *v = 0x00400000u;               /* host-test fallback */
#endif
        *dword = 1;
        return 1;
    case 37:                            /* GetCurrentPDB: its PSP */
        *v = g->psp.selector;
        return 1;
    case 47:                            /* GetModuleHandle(LPCSTR) */
        *v = module_handle(a, dw(a, 4));
        return 1;
    case 48:                            /* GetModuleUsage: 0 for a program that has ended */
        *v = w(a, 4) == NE_DISPLAY_HANDLE || module_handle(a, w(a, 4)) || IsTask(w(a, 4));
        return 1;
    case 54:                            /* GetInstanceData: no other instance */
        *v = 0;
        return 1;
    case 60:
        *v = find_resource(a, u);
        return 1;
    case 61:
        *v = load_resource(a, u);
        return 1;
    case 62:                            /* LockResource(HGLOBAL): its block's start */
        *v = (uint32_t)w(a, 4) << 16;
        if (ne_own_handle(w(a, 4)))     /* an icon's, a cursor's */
            *v = (uint32_t)ne_icon_lock(a, u, w(a, 4)) << 16;
        *dword = 1;
        return 1;
    case 63:                            /* FreeResource: DS or ES the block's no more */
        if (!ne_own_handle(w(a, 4)) && win_ne_guest_global_free(g, w(a, 4))) {
            win_ne_forget_selector(a->ctx, a->cpu, w(a, 4));
            *v = 0;
        } else {
            *v = w(a, 4);
        }
        return 1;
    case 65: {                          /* SizeofResource(HINSTANCE, HRSRC) */
        int i = resource_index(u, w(a, 4));
        uint32_t place, n = 0;
        if (i >= 0 && !resource_place(a, u, i, &place, &n))
            n = 0;
        *v = n;
        *dword = 1;
        return 1;
    }
    case 66: case 168: {                /* AllocResource(HINSTANCE, HRSRC, DWORD), */
                                        /* DirectResAlloc(HINSTANCE, flags, size) */
        uint32_t n = service == 66 ? dw(a, 4) : w(a, 4);
        if (service == 66) {            /* at least the resource's */
            int i = resource_index(u, w(a, 8));
            uint32_t place, size = 0;
            if (i >= 0)
                resource_place(a, u, i, &place, &size);
            if (size > n)
                n = size;
        }
        *v = n ? win_ne_guest_global_alloc(g, n) : 0;
        return 1;
    }
    case 64: {                          /* AccessResource(HINSTANCE, HRSRC): the module's
                                         * file opened, at the resource */
        int i = resource_index(u, w(a, 4));
        uint32_t place, size;
        HFILE f = HFILE_ERROR;
        const char *path = i >= 0 ? win_ne_guest_path_of(a->ctx->image, u->res[i].inst,
                                                         a->ctx->path) : NULL;
        if (path && resource_place(a, u, i, &place, &size) &&
            (f = _lopen(path, OF_READ)) != HFILE_ERROR && _llseek(f, (LONG)place, 0) != (LONG)place) {
            _lclose(f);
            f = HFILE_ERROR;
        }
        *v = (uint16_t)f;
        return 1;
    }
    case 67:                            /* SetResourceHandler(HINSTANCE, type, proc): */
        *v = 0;                         /* none before (WINN loads them itself) */
        *dword = 1;
        return 1;
    case 92:                            /* GetTempDrive: C: */
        *v = 0x3a43;
        return 1;
    case 96:                            /* FreeLibrary: a native DLL used once less */
        win_dll_unref(win_dll_of(w(a, 4)));
        *v = 0;
        return 1;
    case 97:
        *v = temp_file_name(a);
        return 1;
    case 107:                           /* SetErrorMode: the previous one */
        *v = u->error_mode;
        u->error_mode = w(a, 4);
        return 1;
    case 132:                           /* GetWinFlags */
        *v = WIN_NE_WINFLAGS;
        *dword = 1;
        return 1;
    case 133:                           /* GetExePtr: the module is the instance */
        *v = w(a, 4);
        return 1;
#ifdef WINN_NE_HOST
    case 134: case 135: {               /* GetWindowsDirectory, GetSystemDirectory(LPSTR, UINT):
                                         * the host's name as DOS has it */
        char dir[160];
        UINT n = service == 134 ? GetWindowsDirectory(dir, sizeof(dir)) : GetSystemDirectory(dir, sizeof(dir));
        for (char *p = dir; *p; p++)
            if (*p == '/')
                *p = '\\';
        if (n < w(a, 4))
            win_ne_write(c, w(a, 8), w(a, 6), dir, n + 1u);
        *v = n;
        return 1;
    }
#endif
    case 155:                           /* GetTaskDS */
        *v = dgroup(c);
        return 1;
    case 0x111c:                        /* GetFreeSystemResources: plenty */
        *v = 90;
        return 1;
    case 0x11c3: {                      /* TranslateMDISysAccel(HWND, LPMSG) */
        MSG m;
        if (msg_from_guest(a, dw(a, 4), &m))
            *v = (uint16_t)TranslateMDISysAccel(w(a, 8), &m);
        return 1;
    }
    }
    return 0;
}

#endif
