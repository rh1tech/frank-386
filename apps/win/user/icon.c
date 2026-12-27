/*
 * icon.c - cursor and icon handles, built-in shapes, keyboard layout.
 *
 * Cursor and icon handles are WOBJ_CURSOR entries whose object pointer
 * carries a small id: 1..WCUR_COUNT built-in cursors, 101.. built-in icons;
 * or points at a uicon, an icon made from an application's winapp_info
 * (ExtractIconN, LoadIcon of the application's instance).
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include <string.h>
#include "user.h"

static HANDLE shape_handles[16];

static HANDLE shape_handle(int slot, int id)
{
    if (!shape_handles[slot]) {
        shape_handles[slot] = win_handle_alloc(WOBJ_CURSOR, (void *)(intptr_t)id);
        win_handle_set_stock(shape_handles[slot]);
    }
    return shape_handles[slot];
}

HCURSOR WINAPI LoadCursor(HINSTANCE inst, LPCSTR name)
{
    (void)inst;
    if (!IS_INTRESOURCE(name))
        return shape_handle(0, 1);
    switch ((uintptr_t)name) {
    case 32513: return shape_handle(1, 1 + WCUR_IBEAM);
    case 32514: return shape_handle(2, 1 + WCUR_WAIT);
    case 32515: return shape_handle(3, 1 + WCUR_CROSS);
    case 32644: return shape_handle(4, 1 + WCUR_SIZEWE);
    case 32645: return shape_handle(5, 1 + WCUR_SIZENS);
    default:    return shape_handle(0, 1 + WCUR_ARROW);
    }
}

/* ---------------------------------------------------------------- application icons */

#define UICON_MAGIC 0x4E434955u     /* "UICN" */
#define ICON_IDS    1000            /* below: built-in ids, not pointers */

typedef struct {
    uint32_t magic;
    HBITMAP  color;                 /* black where transparent */
    HBITMAP  mask;                  /* 1: transparent */
} uicon;

/* a cursor of a program's own (its resources) */
#define UCURSOR_MAGIC 0x52434355u   /* "UCCR" */
typedef struct {
    uint32_t magic;
    uint8_t  and_m[128], xor_m[128];    /* 32x32, as cursor_set_shape takes them */
    int      hx, hy;
} ucursor;

static ucursor *cursor_of(HCURSOR h)
{
    void *p = win_handle_get(h, WOBJ_CURSOR);
    if ((uintptr_t)p < ICON_IDS)
        return NULL;
    ucursor *c = (ucursor *)p;
    return c->magic == UCURSOR_MAGIC ? c : NULL;
}

HCURSOR user_cursor_create(const uint8_t and_m[128], const uint8_t xor_m[128], int hx, int hy)
{
    ucursor *c = (ucursor *)win_alloc(sizeof(ucursor));
    if (!c)
        return 0;
    c->magic = UCURSOR_MAGIC;
    memcpy(c->and_m, and_m, sizeof(c->and_m));
    memcpy(c->xor_m, xor_m, sizeof(c->xor_m));
    c->hx = hx;
    c->hy = hy;
    HCURSOR h = win_handle_alloc(WOBJ_CURSOR, c);
    if (!h)
        win_free(c);
    return h;
}

static const COLORREF vga16[16] = {
    RGB(0, 0, 0), RGB(128, 0, 0), RGB(0, 128, 0), RGB(128, 128, 0),
    RGB(0, 0, 128), RGB(128, 0, 128), RGB(0, 128, 128), RGB(192, 192, 192),
    RGB(128, 128, 128), RGB(255, 0, 0), RGB(0, 255, 0), RGB(255, 255, 0),
    RGB(0, 0, 255), RGB(255, 0, 255), RGB(0, 255, 255), RGB(255, 255, 255),
};

static uicon *icon_of(HICON h)
{
    void *p = win_handle_get(h, WOBJ_CURSOR);
    if ((uintptr_t)p < ICON_IDS)
        return NULL;
    uicon *u = (uicon *)p;
    return u->magic == UICON_MAGIC ? u : NULL;
}

/* icon n (0 the first) of an application's winapp_info */
static HICON icon_from_info(const winapp_info *inf, int n)
{
    if (!inf || n < 0 || n >= inf->icon_count)
        return 0;
    return user_icon_create(&inf->icon[n]);
}

HICON user_icon_create(const winapp_icon *ic)
{
    uicon *u = (uicon *)win_alloc(sizeof(uicon));
    if (!u)
        return 0;
    u->magic = UICON_MAGIC;
    u->mask = CreateBitmap(32, 32, 1, 1, ic->and_bits);
    HDC sdc = GetDC(0);
    u->color = CreateCompatibleBitmap(sdc, 32, 32);
    HDC m = CreateCompatibleDC(sdc);
    ReleaseDC(0, sdc);
    HGDIOBJ old = SelectObject(m, u->color);
    for (int y = 0; y < 32; y++)
        for (int x = 0; x < 32; x++) {
            int c = (ic->xor_bits[y * 16 + x / 2] >> (x & 1 ? 0 : 4)) & 15;
            int clear = (ic->and_bits[y * 4 + x / 8] >> (7 - (x & 7))) & 1;
            SetPixel(m, x, y, clear ? RGB(0, 0, 0) : vga16[c]);
        }
    SelectObject(m, old);
    DeleteDC(m);
    HICON h = win_handle_alloc(WOBJ_CURSOR, u);
    if (!h || !u->mask || !u->color) {
        if (h)
            win_handle_free(h);
        DeleteObject(u->mask);
        DeleteObject(u->color);
        win_free(u);
        return 0;
    }
    return h;
}

/* a copy of an icon or cursor (the built-in ones are their own) */
HICON WINAPI CopyIcon(HINSTANCE inst, HICON icon)
{
    (void)inst;
    void *p = win_handle_get(icon, WOBJ_CURSOR);
    ucursor *c = cursor_of(icon);
    uicon *u = c ? NULL : icon_of(icon);
    if (c)
        return user_cursor_create(c->and_m, c->xor_m, c->hx, c->hy);
    if (!u)
        return p ? icon : 0;
    uicon *n = (uicon *)win_alloc(sizeof(uicon));
    if (!n)
        return 0;
    *n = *u;
    HDC sdc = GetDC(0), a = CreateCompatibleDC(sdc), b = CreateCompatibleDC(sdc);
    n->color = CreateCompatibleBitmap(sdc, 32, 32);
    n->mask = CreateBitmap(32, 32, 1, 1, NULL);
    ReleaseDC(0, sdc);
    HBITMAP pair[2][2] = { { u->color, n->color }, { u->mask, n->mask } };
    for (int k = 0; k < 2; k++)
        if (pair[k][1]) {
            HGDIOBJ oa = SelectObject(a, pair[k][0]), ob = SelectObject(b, pair[k][1]);
            BitBlt(b, 0, 0, 32, 32, a, 0, 0, SRCCOPY);
            SelectObject(a, oa);
            SelectObject(b, ob);
        }
    DeleteDC(a);
    DeleteDC(b);
    HICON h = n->color && n->mask ? win_handle_alloc(WOBJ_CURSOR, n) : 0;
    if (!h) {
        DeleteObject(n->color);
        DeleteObject(n->mask);
        win_free(n);
    }
    return h;
}

HCURSOR WINAPI CopyCursor(HINSTANCE inst, HCURSOR cursor) { return CopyIcon(inst, cursor); }

/* a cursor of bits: 32x32 masks (rows of 4 bytes) */
HCURSOR WINAPI CreateCursor(HINSTANCE inst, int hx, int hy, int w, int h, const void *and_bits,
                            const void *xor_bits)
{
    (void)inst;
    if (w != 32 || h != 32 || !and_bits || !xor_bits)
        return 0;
    return user_cursor_create((const uint8_t *)and_bits, (const uint8_t *)xor_bits,
                              hx < 32 ? hx : 31, hy < 32 ? hy : 31);
}

/* an icon of bits: 32x32, the AND mask 1 bit a pixel; the XOR image
 * monochrome (1 plane, 1 bit) or 16 colours (1 plane, 4 bits) */
HICON WINAPI CreateIcon(HINSTANCE inst, int w, int h, BYTE planes, BYTE bpp,
                        const void *and_bits, const void *xor_bits)
{
    (void)inst;
    if (w != 32 || h != 32 || planes != 1 || (bpp != 1 && bpp != 4) || !and_bits || !xor_bits)
        return 0;
    winapp_icon ic;
    const uint8_t *x = (const uint8_t *)xor_bits;
    memcpy(ic.and_bits, and_bits, sizeof(ic.and_bits));
    if (bpp == 4) {
        memcpy(ic.xor_bits, x, sizeof(ic.xor_bits));
    } else {
        for (int y = 0; y < 32; y++)
            for (int k = 0; k < 16; k++) {
                int b = x[y * 4 + k / 4] >> (6 - 2 * (k & 3));
                ic.xor_bits[y * 16 + k] = (uint8_t)((b & 2 ? 0xF0 : 0) | (b & 1 ? 0x0F : 0));
            }
    }
    return user_icon_create(&ic);
}

static HCURSOR current_cursor;     /* SetCursor's (below) */

/* ---------------------------------------------------------------- icons at 16 x 16 */

/* The ones drawn small of late (captions, menus, the taskbar in the
 * Windows 95 look), made once: the icon's mask and colours reduced */
#define SMALL_ICONS 24
static struct {
    HICON    icon;                  /* 0: free */
    HBITMAP  mask, color;
    uint32_t used;
} small_icons[SMALL_ICONS];
static uint32_t small_use;

static void small_drop(int i)
{
    if (!small_icons[i].icon)
        return;
    DeleteObject(small_icons[i].mask);
    DeleteObject(small_icons[i].color);
    small_icons[i].icon = 0;
}

void user_small_icon_forget(HICON icon)
{
    for (int i = 0; i < SMALL_ICONS; i++)
        if (small_icons[i].icon == icon)
            small_drop(i);
}

static int brightness(COLORREF c)
{
    return GetRValue(c) * 3 + GetGValue(c) * 6 + GetBValue(c);
}

/* A pixel of 2 x 2 of the icon's: there if two of them are, of the colour
 * most of them have, the darkest of as many (lines stay) */
static void small_pixel(HDC mask, HDC color, HDC sm, HDC sc, int x, int y)
{
    COLORREF c[4], best = 0;
    int n = 0, most = 0;
    for (int k = 0; k < 4; k++) {
        int sx = x * 2 + (k & 1), sy = y * 2 + (k >> 1);
        if (GetPixel(mask, sx, sy) == RGB(0, 0, 0))
            c[n++] = GetPixel(color, sx, sy);
    }
    for (int i = 0; i < n; i++) {
        int same = 0;
        for (int k = 0; k < n; k++)
            same += c[k] == c[i];
        if (same > most || (same == most && brightness(c[i]) < brightness(best))) {
            most = same;
            best = c[i];
        }
    }
    SetPixel(sm, x, y, n < 2 ? RGB(255, 255, 255) : RGB(0, 0, 0));
    SetPixel(sc, x, y, n < 2 ? RGB(0, 0, 0) : best);
}

static int small_make(HICON icon)
{
    ICONINFO info;
    int at = 0;
    for (int i = 0; i < SMALL_ICONS; i++) {
        if (small_icons[i].icon == icon) {
            small_icons[i].used = ++small_use;
            return i;
        }
        if (!small_icons[i].icon)
            at = i;
        else if (small_icons[at].icon && small_icons[i].used < small_icons[at].used)
            at = i;
    }
    if (!GetIconInfo(icon, &info))
        return -1;
    small_drop(at);
    HDC sdc = GetDC(0), dc[4];
    HBITMAP bm[4] = { info.hbmMask, info.hbmColor, CreateBitmap(16, 16, 1, 1, NULL),
                      CreateCompatibleBitmap(sdc, 16, 16) };
    HGDIOBJ old[4];
    int ok = info.fIcon && bm[2] && bm[3];
    for (int k = 0; ok && k < 4; k++) {
        dc[k] = CreateCompatibleDC(sdc);
        old[k] = SelectObject(dc[k], bm[k]);
    }
    for (int y = 0; ok && y < 16; y++)
        for (int x = 0; x < 16; x++)
            small_pixel(dc[0], dc[1], dc[2], dc[3], x, y);
    for (int k = 0; ok && k < 4; k++) {
        SelectObject(dc[k], old[k]);
        DeleteDC(dc[k]);
    }
    ReleaseDC(0, sdc);
    DeleteObject(bm[0]);
    if (bm[1])
        DeleteObject(bm[1]);
    if (!ok) {
        if (bm[2])
            DeleteObject(bm[2]);
        if (bm[3])
            DeleteObject(bm[3]);
        return -1;
    }
    small_icons[at].icon = icon;
    small_icons[at].mask = bm[2];
    small_icons[at].color = bm[3];
    small_icons[at].used = ++small_use;
    return at;
}

/* the mask cuts the shape out, the colours go in */
static void draw_pair(HDC dc, int x, int y, int size, HBITMAP mask, HBITMAP color)
{
    HDC m = CreateCompatibleDC(dc);
    COLORREF fg = SetTextColor(dc, RGB(0, 0, 0)), bk = SetBkColor(dc, RGB(255, 255, 255));
    HGDIOBJ old = SelectObject(m, mask);
    BitBlt(dc, x, y, size, size, m, 0, 0, SRCAND);
    SelectObject(m, color);
    BitBlt(dc, x, y, size, size, m, 0, 0, SRCINVERT);
    SelectObject(m, old);
    DeleteDC(m);
    SetTextColor(dc, fg);
    SetBkColor(dc, bk);
}

BOOL user_draw_small_icon(HDC dc, int x, int y, HICON icon)
{
    int i = icon ? small_make(icon) : -1;
    if (i < 0)
        return FALSE;
    draw_pair(dc, x, y, 16, small_icons[i].mask, small_icons[i].color);
    return TRUE;
}

BOOL WINAPI DestroyIcon(HICON icon)
{
    uicon *u = icon_of(icon);
    ucursor *c = u ? NULL : cursor_of(icon);
    if (c) {                        /* a program's cursor (the arrow, if it is shown) */
        if (current_cursor == icon)
            user_cursor_builtin(WCUR_ARROW);
        c->magic = 0;
        win_free(c);
        win_handle_free(icon);
        return TRUE;
    }
    if (!u)
        return FALSE;               /* the built-in ones stay */
    user_small_icon_forget(icon);
    DeleteObject(u->mask);
    DeleteObject(u->color);
    u->magic = 0;
    win_free(u);
    win_handle_free(icon);
    return TRUE;
}

/* WINN: icon n (0 the first) of an application file, 0 if there is no such
 * (free it with DestroyIcon); n (UINT)-1: how many there are. As SHELL's
 * ExtractIcon of Windows 3.1. */
HICON WINAPI ExtractIconExN(LPCSTR path, UINT n)
{
    winapp_info *inf = path ? win_app_info(path) : NULL;
    if (!inf)
        return 0;
    HICON h = n == (UINT)-1 ? (HICON)(uintptr_t)inf->icon_count : icon_from_info(inf, (int)n);
    win_free(inf);
    return h;
}

/* WINN: the program's icon (the first) of an application file */
HICON WINAPI ExtractIconN(LPCSTR path)
{
    return ExtractIconExN(path, 0);
}

/* WINN: an application file's name for the Program Manager */
int WINAPI GetAppInfoN(LPCSTR path, LPSTR desc, int size)
{
    winapp_info *inf = path && desc && size > 0 ? win_app_info(path) : NULL;
    if (!inf)
        return 0;
    lstrcpyn(desc, inf->description, size);
    win_free(inf);
    return lstrlen(desc);
}

HICON WINAPI LoadIcon(HINSTANCE inst, LPCSTR name)
{
    /* an application's own icons: MAKEINTRESOURCE(n) the n-th, a name the
     * first (Win16: its icon resources) */
    if (inst && !(IS_INTRESOURCE(name) && (uintptr_t)name >= 32512)) {
        wtask *t = task_from_handle((HTASK)inst);
        int n = IS_INTRESOURCE(name) && name ? (int)(uintptr_t)name - 1 : 0;
        if (t && t->info && n >= 0 && n < WINAPP_MAX_ICONS) {
            if (!t->icons[n])
                t->icons[n] = icon_from_info(t->info, n);
            if (t->icons[n])
                return t->icons[n];
        }
    }
    int id = IS_INTRESOURCE(name) ? (int)(uintptr_t)name - 32512 : 0;
    if (id < 0 || id > 4)
        id = 0;
    return shape_handle(8 + id, 101 + id);
}

/* the cursor set, by SetCursor or as a window's (WM_SETCURSOR); the arrow
 * until one is, none after SetCursor(NULL). A program's "old = SetCursor
 * (hourglass) ... SetCursor(old)" gets the one it had back, never none. */
static HCURSOR current_cursor;
static int cursor_none;

static HCURSOR cursor_now(void)
{
    if (!current_cursor && !cursor_none)
        current_cursor = shape_handle(0, 1 + WCUR_ARROW);
    return current_cursor;
}

HCURSOR WINAPI GetCursor(void) { return cursor_now(); }

HCURSOR WINAPI SetCursor(HCURSOR c)
{
    HCURSOR old = cursor_now();
    int id = (int)(intptr_t)win_handle_get(c, WOBJ_CURSOR);
    ucursor *own = cursor_of(c);
    if (id >= 1 && id <= WCUR_COUNT) {
        cursor_select_builtin(id - 1);
        current_cursor = c;
    } else if (own) {
        cursor_set_shape(own->and_m, own->xor_m, own->hx, own->hy);
        current_cursor = c;
    } else if (!c) {
        cursor_set_shape(NULL, NULL, 0, 0);
        current_cursor = 0;
    }
    cursor_none = !current_cursor;
    return old;
}

void user_cursor_builtin(int id)
{
    if (id < 0 || id >= WCUR_COUNT)
        id = WCUR_ARROW;
    cursor_select_builtin(id);
    current_cursor = shape_handle(id, 1 + id);
    cursor_none = 0;
}

int WINAPI ShowCursor(BOOL show) { return cursor_show(show); }

/* ---------------------------------------------------------------- icons */

static void circle(HDC dc, int x, int y, int d, COLORREF fill_c)
{
    HBRUSH b = CreateSolidBrush(fill_c);
    HGDIOBJ ob = SelectObject(dc, b), op = SelectObject(dc, GetStockObject(BLACK_PEN));
    Ellipse(dc, x, y, x + d, y + d);
    SelectObject(dc, ob);
    SelectObject(dc, op);
    DeleteObject(b);
}

static void glyph(HDC dc, int x, int y, const char *s, COLORREF c, int bold)
{
    HFONT f = CreateFont(16, 0, 0, 0, bold ? FW_BOLD : FW_NORMAL, 0, 0, 0, 0, 0, 0, 0, 0, "System");
    HGDIOBJ of = SelectObject(dc, f);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, c);
    SIZE sz;
    GetTextExtentPoint(dc, s, lstrlen(s), &sz);
    TextOut(dc, x - sz.cx / 2, y - 8, s, lstrlen(s));
    SelectObject(dc, of);
    DeleteObject(f);
}

void user_draw_icon_id(HDC dc, int x, int y, int id)
{
    int saved = SaveDC(dc);
    switch (id) {
    case 102: {     /* hand / stop */
        POINT p[8] = { { x + 10, y + 1 }, { x + 21, y + 1 }, { x + 30, y + 10 }, { x + 30, y + 21 },
                       { x + 21, y + 30 }, { x + 10, y + 30 }, { x + 1, y + 21 }, { x + 1, y + 10 } };
        HBRUSH r = CreateSolidBrush(RGB(255, 0, 0));
        SelectObject(dc, r);
        SelectObject(dc, GetStockObject(BLACK_PEN));
        Polygon(dc, p, 8);
        SelectObject(dc, GetStockObject(WHITE_BRUSH));
        DeleteObject(r);
        glyph(dc, x + 16, y + 16, "STOP", RGB(255, 255, 255), 0);
        break;
    }
    case 103:       /* question */
        circle(dc, x + 2, y + 2, 28, RGB(255, 255, 255));
        glyph(dc, x + 16, y + 16, "?", RGB(0, 0, 128), 1);
        break;
    case 104:       /* exclamation */
        circle(dc, x + 2, y + 2, 28, RGB(255, 255, 0));
        glyph(dc, x + 16, y + 16, "!", RGB(0, 0, 0), 1);
        break;
    case 105:       /* asterisk / information */
        circle(dc, x + 2, y + 2, 28, RGB(255, 255, 255));
        glyph(dc, x + 16, y + 16, "i", RGB(0, 0, 255), 1);
        break;
    default: {      /* application: a little window */
        RECT r = { x + 2, y + 4, x + 30, y + 28 };
        FillRect(dc, &r, GetStockObject(WHITE_BRUSH));
        FrameRect(dc, &r, GetStockObject(BLACK_BRUSH));
        RECT c = { x + 3, y + 5, x + 29, y + 10 };
        FillRect(dc, &c, user_sys_brush(COLOR_ACTIVECAPTION));
        RECT l = { x + 2, y + 10, x + 30, y + 11 };
        FillRect(dc, &l, GetStockObject(BLACK_BRUSH));
        break;
    }
    }
    RestoreDC(dc, saved);
}

BOOL WINAPI DrawIcon(HDC dc, int x, int y, HICON icon)
{
    uicon *u = icon_of(icon);
    if (u) {
        draw_pair(dc, x, y, 32, u->mask, u->color);
        return TRUE;
    }
    int id = (int)(intptr_t)win_handle_get(icon, WOBJ_CURSOR);
    if (id < 101 || id >= ICON_IDS)
        return FALSE;
    user_draw_icon_id(dc, x, y, id);
    return TRUE;
}

/* ---------------------------------------------------------------- keyboard layout */

/* US: virtual key -> character, unshifted and shifted. */
static const struct { uint8_t vk; char n, s; } us_keys[] = {
    { '1', '1', '!' }, { '2', '2', '@' }, { '3', '3', '#' }, { '4', '4', '$' },
    { '5', '5', '%' }, { '6', '6', '^' }, { '7', '7', '&' }, { '8', '8', '*' },
    { '9', '9', '(' }, { '0', '0', ')' }, { 0xBD, '-', '_' }, { 0xBB, '=', '+' },
    { 0xDB, '[', '{' }, { 0xDD, ']', '}' }, { 0xBA, ';', ':' }, { 0xDE, '\'', '"' },
    { 0xC0, '`', '~' }, { 0xDC, '\\', '|' }, { 0xBC, ',', '<' }, { 0xBE, '.', '>' },
    { 0xBF, '/', '?' }, { 0xE2, '\\', '|' },
};

/* Russian (Windows-1251): US key -> lower-case letter. */
static const struct { uint8_t vk; uint8_t lo; } ru_keys[] = {
    { 'Q', 0xE9 }, { 'W', 0xF6 }, { 'E', 0xF3 }, { 'R', 0xEA }, { 'T', 0xE5 }, { 'Y', 0xED },
    { 'U', 0xE3 }, { 'I', 0xF8 }, { 'O', 0xF9 }, { 'P', 0xE7 }, { 0xDB, 0xF5 }, { 0xDD, 0xFA },
    { 'A', 0xF4 }, { 'S', 0xFB }, { 'D', 0xE2 }, { 'F', 0xE0 }, { 'G', 0xEF }, { 'H', 0xF0 },
    { 'J', 0xEE }, { 'K', 0xEB }, { 'L', 0xE4 }, { 0xBA, 0xE6 }, { 0xDE, 0xFD },
    { 'Z', 0xFF }, { 'X', 0xF7 }, { 'C', 0xF1 }, { 'V', 0xEC }, { 'B', 0xE8 }, { 'N', 0xF2 },
    { 'M', 0xFC }, { 0xBC, 0xE1 }, { 0xBE, 0xFE }, { 0xC0, 0xB8 },
};

static const struct { uint8_t vk; char s; } ru_shift_digits[] = {
    { '2', '"' }, { '3', (char)0xB9 }, { '4', ';' }, { '6', ':' }, { '7', '?' }, { 0xBF, ',' },
};

int user_vk_to_char(int vk, int sc, unsigned char *out)
{
    (void)sc;
    return user_key_char(U.keys, vk, out);
}

/* the character of a key with the keys' state given (bit 7 down, bit 0
 * toggled), in the layout in use: 1 with it, 0 for none */
int user_key_char(const BYTE *keys, int vk, unsigned char *out)
{
    int shift = (keys[VK_SHIFT] & 0x80) != 0;
    int ctrl = (keys[VK_CONTROL] & 0x80) != 0;
    int caps = keys[VK_CAPITAL] & 1;
    int alt = (keys[VK_MENU] & 0x80) != 0;

    switch (vk) {
    case VK_BACK: *out = 8; return 1;
    case VK_TAB: *out = 9; return 1;
    case VK_RETURN: *out = ctrl ? 10 : 13; return 1;
    case VK_ESCAPE: *out = 27; return 1;
    case VK_SPACE: *out = ' '; return 1;
    case VK_MULTIPLY: *out = '*'; return 1;
    case VK_ADD: *out = '+'; return 1;
    case VK_SUBTRACT: *out = '-'; return 1;
    case VK_DIVIDE: *out = '/'; return 1;
    case VK_DECIMAL: *out = '.'; return 1;
    default: break;
    }
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD0 + 9) {
        *out = (unsigned char)('0' + vk - VK_NUMPAD0);
        return 1;
    }
    if (ctrl && !alt && vk >= 'A' && vk <= 'Z') {
        *out = (unsigned char)(vk - 'A' + 1);
        return 1;
    }
    if (ctrl && !alt)
        return 0;

    if (U.layout == 1) {
        for (unsigned i = 0; i < sizeof(ru_keys) / sizeof(ru_keys[0]); i++)
            if (ru_keys[i].vk == vk) {
                unsigned char c = ru_keys[i].lo;
                if (shift ^ caps)
                    c = c == 0xB8 ? 0xA8 : (unsigned char)(c - 0x20);
                *out = c;
                return 1;
            }
        if (shift)
            for (unsigned i = 0; i < sizeof(ru_shift_digits) / sizeof(ru_shift_digits[0]); i++)
                if (ru_shift_digits[i].vk == vk) {
                    *out = (unsigned char)ru_shift_digits[i].s;
                    return 1;
                }
        if (vk == 0xBF) {
            *out = '.';
            return 1;
        }
    }
    if (vk >= 'A' && vk <= 'Z') {
        *out = (unsigned char)((shift ^ caps) ? vk : vk + 32);
        return 1;
    }
    for (unsigned i = 0; i < sizeof(us_keys) / sizeof(us_keys[0]); i++)
        if (us_keys[i].vk == vk) {
            *out = (unsigned char)(shift ? us_keys[i].s : us_keys[i].n);
            return 1;
        }
    return 0;
}

/* the key and shift state (1 Shift, 2 Ctrl) that type a character: vk |
 * state << 8; -1 for none (VkKeyScan) */
int user_char_key(unsigned char c)
{
    BYTE keys[256];
    memset(keys, 0, sizeof(keys));
    for (int state = 0; state < 3; state++) {
        keys[VK_SHIFT] = state == 1 ? 0x80 : 0;
        keys[VK_CONTROL] = state == 2 ? 0x80 : 0;
        for (int vk = 1; vk < 256; vk++) {
            unsigned char ch;
            if (vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU)
                continue;
            if (vk >= VK_NUMPAD0 && vk <= VK_DIVIDE)
                continue;               /* the main block's keys first */
            if (user_key_char(keys, vk, &ch) && ch == c)
                return vk | state << 8;
        }
    }
    for (int vk = VK_NUMPAD0; vk <= VK_DIVIDE; vk++) {
        unsigned char ch;
        if (user_key_char(keys, vk, &ch) && ch == c)
            return vk;
    }
    return -1;
}

/* Set 1 scan codes 0..58h: their virtual keys */
static const uint8_t scan_vk[0x59] = {
    0, VK_ESCAPE, '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', 0xBD, 0xBB, VK_BACK, VK_TAB,
    'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', 0xDB, 0xDD, VK_RETURN, VK_CONTROL, 'A', 'S',
    'D', 'F', 'G', 'H', 'J', 'K', 'L', 0xBA, 0xDE, 0xC0, VK_SHIFT, 0xDC, 'Z', 'X', 'C', 'V',
    'B', 'N', 'M', 0xBC, 0xBE, 0xBF, VK_SHIFT, VK_MULTIPLY, VK_MENU, VK_SPACE, VK_CAPITAL,
    VK_F1, VK_F1 + 1, VK_F1 + 2, VK_F1 + 3, VK_F1 + 4,
    VK_F1 + 5, VK_F1 + 6, VK_F1 + 7, VK_F1 + 8, VK_F10, VK_NUMLOCK, VK_SCROLL,
    VK_NUMPAD0 + 7, VK_NUMPAD0 + 8, VK_NUMPAD0 + 9, VK_SUBTRACT,
    VK_NUMPAD0 + 4, VK_NUMPAD0 + 5, VK_NUMPAD0 + 6, VK_ADD,
    VK_NUMPAD0 + 1, VK_NUMPAD0 + 2, VK_NUMPAD0 + 3, VK_NUMPAD0, VK_DECIMAL,
    0, 0, 0xE2, VK_F11, VK_F12,
};

/* the grey keys (E0 prefix): their scan codes */
static const struct { uint8_t vk, sc; } grey_keys[] = {
    { VK_HOME, 0x47 }, { VK_UP, 0x48 }, { VK_PRIOR, 0x49 }, { VK_LEFT, 0x4B },
    { VK_RIGHT, 0x4D }, { VK_END, 0x4F }, { VK_DOWN, 0x50 }, { VK_NEXT, 0x51 },
    { VK_INSERT, 0x52 }, { VK_DELETE, 0x53 }, { VK_DIVIDE, 0x35 }, { VK_CLEAR, 0x4C },
};

/* MapVirtualKey: 0 a key's scan code, 1 a scan code's key, 2 a key's
 * character (unshifted; letters upper case); 0 for none */
UINT user_map_key(UINT code, UINT type)
{
    if (type == 0) {
        for (unsigned i = 0; i < sizeof(grey_keys) / sizeof(grey_keys[0]); i++)
            if (grey_keys[i].vk == code)
                return grey_keys[i].sc;
        for (unsigned sc = 1; sc < sizeof(scan_vk); sc++)
            if (scan_vk[sc] == code)
                return sc;
        return 0;
    }
    if (type == 1)
        return code < sizeof(scan_vk) ? scan_vk[code] : 0;
    if (type == 2) {
        BYTE keys[256];
        unsigned char ch;
        memset(keys, 0, sizeof(keys));
        if (code >= 'A' && code <= 'Z')
            return code;
        return code < 256 && user_key_char(keys, (int)code, &ch) ? ch : 0;
    }
    return 0;
}

/* GetKeyNameText: the name of a key by WM_KEYDOWN's lParam (bits 16-23
 * its scan code, 24 extended, 25 "left or right alike") */
int user_key_name(LONG lp, char *out, int cap)
{
    static const char *const names[0x59] = {
        NULL, "Esc", NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
        "Backspace", "Tab", NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
        NULL, "Enter", "Ctrl", NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
        NULL, NULL, "Shift", NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
        NULL, "Right Shift", "Num *", "Alt", "Space", "Caps Lock", "F1", "F2", "F3", "F4",
        "F5", "F6", "F7", "F8", "F9", "F10", "Num Lock", "Scroll Lock", "Num 7", "Num 8",
        "Num 9", "Num -", "Num 4", "Num 5", "Num 6", "Num +", "Num 1", "Num 2", "Num 3",
        "Num 0", "Num Del", NULL, NULL, NULL, "F11", "F12",
    };
    static const struct { uint8_t sc; const char *name; } grey[] = {
        { 0x47, "Home" }, { 0x48, "Up" }, { 0x49, "Page Up" }, { 0x4B, "Left" },
        { 0x4D, "Right" }, { 0x4F, "End" }, { 0x50, "Down" }, { 0x51, "Page Down" },
        { 0x52, "Insert" }, { 0x53, "Delete" }, { 0x35, "Num /" }, { 0x1C, "Num Enter" },
        { 0x1D, "Right Ctrl" }, { 0x38, "Right Alt" },
    };
    unsigned sc = (unsigned)(lp >> 16) & 0xFFu;
    int ext = (lp >> 24) & 1, any = (lp >> 25) & 1;
    char one[2] = { 0, 0 };
    const char *n = NULL;
    if (ext && !(any && (sc == 0x1D || sc == 0x38)))
        for (unsigned i = 0; i < sizeof(grey) / sizeof(grey[0]) && !n; i++)
            if (grey[i].sc == sc)
                n = grey[i].name;
    if (!n && any && sc == 0x36)
        n = "Shift";
    if (!n && sc < sizeof(names) / sizeof(names[0]))
        n = names[sc];
    if (!n && sc < sizeof(scan_vk)) {
        UINT c = user_map_key(scan_vk[sc], 2);
        if (c) {
            one[0] = (char)c;
            n = one;
        }
    }
    if (!n || cap <= 0)
        return 0;
    lstrcpyn(out, n, cap);
    return lstrlen(out);
}

/* ---------------------------------------------------------------- Windows 95's for Win16 */

HANDLE WINAPI LoadImage(HINSTANCE inst, LPCSTR name, UINT type, int cx, int cy, UINT flags)
{
    (void)cx; (void)cy;                 /* the nearest to 32 x 32: WINN's only size */
    if (flags & LR_LOADFROMFILE) {
        char path[160];
        int w, h;
        if (!name || !((uintptr_t)name >> 16))
            return 0;
        win_find_path(name, path, sizeof(path));
        return type == IMAGE_BITMAP ? (HANDLE)user_load_bmp(path, &w, &h) :
               type <= IMAGE_CURSOR ? win_image_file(path, type == IMAGE_CURSOR) : 0;
    }
    /* a native module has no bitmaps of its resources (a Win16 program's:
     * ne_guest_user.c) */
    return type == IMAGE_ICON ? (HANDLE)LoadIcon(inst, name) :
           type == IMAGE_CURSOR ? (HANDLE)LoadCursor(inst, name) : 0;
}

/* a bitmap copied (to cx x cy, 0: as it is), an icon or a cursor copied */
HANDLE WINAPI CopyImage(HANDLE h, UINT type, int cx, int cy, UINT flags)
{
    HANDLE n = 0;
    if (type == IMAGE_BITMAP) {
        BITMAP bm;
        if (!GetObject(h, sizeof(bm), &bm))
            return 0;
        int w = cx ? cx : bm.bmWidth, ht = cy ? cy : bm.bmHeight;
        HDC sdc = GetDC(0), a = CreateCompatibleDC(sdc), b = CreateCompatibleDC(sdc);
        n = (flags & LR_MONOCHROME) || bm.bmBitsPixel == 1 ? CreateBitmap(w, ht, 1, 1, NULL) :
            CreateCompatibleBitmap(sdc, w, ht);
        ReleaseDC(0, sdc);
        if (n) {
            HGDIOBJ oa = SelectObject(a, h), ob = SelectObject(b, n);
            StretchBlt(b, 0, 0, w, ht, a, 0, 0, bm.bmWidth, bm.bmHeight, SRCCOPY);
            SelectObject(a, oa);
            SelectObject(b, ob);
        }
        DeleteDC(a);
        DeleteDC(b);
    } else if (type == IMAGE_ICON || type == IMAGE_CURSOR) {
        n = CopyIcon(0, h);
    }
    if (n && (flags & LR_COPYDELETEORG)) {
        if (type == IMAGE_BITMAP)
            DeleteObject(h);
        else
            DestroyIcon(h);
    }
    return n;
}

/* DrawIcon at a size (0: the icon's), its mask, its image or both, over
 * the brush first if there is one */
BOOL WINAPI DrawIconEx(HDC dc, int x, int y, HICON icon, int cx, int cy, UINT step,
                       HBRUSH flicker, UINT flags)
{
    (void)step;                         /* an animated cursor's frame: none */
    uicon *u = icon_of(icon);
    int w = cx && !(flags & DI_DEFAULTSIZE) ? cx : 32, h = cy && !(flags & DI_DEFAULTSIZE) ? cy : 32;
    if (flicker) {
        RECT r = { x, y, x + w, y + h };
        FillRect(dc, &r, flicker);
    }
    if (!(flags & DI_NORMAL))
        flags |= DI_NORMAL;
    if (U.look95 && w == 16 && h == 16 && (flags & DI_NORMAL) == DI_NORMAL &&
        user_draw_small_icon(dc, x, y, icon))
        return TRUE;
    if (!u)
        return (w == 32 && h == 32) ? DrawIcon(dc, x, y, icon) : FALSE;
    HDC m = CreateCompatibleDC(dc);
    COLORREF fg = SetTextColor(dc, RGB(0, 0, 0)), bk = SetBkColor(dc, RGB(255, 255, 255));
    HGDIOBJ old = SelectObject(m, u->mask);
    if (flags & DI_MASK)
        StretchBlt(dc, x, y, w, h, m, 0, 0, 32, 32, (flags & DI_IMAGE) ? SRCAND : SRCCOPY);
    SelectObject(m, u->color);
    if (flags & DI_IMAGE)
        StretchBlt(dc, x, y, w, h, m, 0, 0, 32, 32, (flags & DI_MASK) ? SRCINVERT : SRCCOPY);
    SelectObject(m, old);
    DeleteDC(m);
    SetTextColor(dc, fg);
    SetBkColor(dc, bk);
    return TRUE;
}

/* an icon's (a cursor's) bitmaps, copies the caller deletes: an icon's
 * mask and image (32 x 32); a cursor's AND and XOR masks one above the
 * other (32 x 64), no image; the system's drawn */
BOOL WINAPI GetIconInfo(HICON icon, LPICONINFO info)
{
    uicon *u = icon_of(icon);
    ucursor *c = u ? NULL : cursor_of(icon);
    int id = (int)(intptr_t)win_handle_get(icon, WOBJ_CURSOR);
    if (!info || (!u && !c && (id < 101 || id >= ICON_IDS)))
        return FALSE;
    memset(info, 0, sizeof(*info));
    info->fIcon = !c;
    info->xHotspot = c ? (DWORD)c->hx : 16;
    info->yHotspot = c ? (DWORD)c->hy : 16;
    if (c) {
        uint8_t bits[256];
        memcpy(bits, c->and_m, 128);
        memcpy(bits + 128, c->xor_m, 128);
        info->hbmMask = CreateBitmap(32, 64, 1, 1, bits);
        return info->hbmMask != 0;
    }
    HDC sdc = GetDC(0), a = CreateCompatibleDC(sdc), b = CreateCompatibleDC(sdc);
    info->hbmColor = CreateCompatibleBitmap(sdc, 32, 32);
    info->hbmMask = CreateBitmap(32, 32, 1, 1, NULL);
    ReleaseDC(0, sdc);
    if (u) {
        HBITMAP pair[2][2] = { { u->color, info->hbmColor }, { u->mask, info->hbmMask } };
        for (int k = 0; k < 2; k++) {
            HGDIOBJ oa = SelectObject(a, pair[k][0]), ob = SelectObject(b, pair[k][1]);
            BitBlt(b, 0, 0, 32, 32, a, 0, 0, SRCCOPY);
            SelectObject(a, oa);
            SelectObject(b, ob);
        }
    } else {
        /* a built-in one: drawn on black and on white, the pixels that
         * differ the background's (the mask's 1s), the rest its own */
        RECT all = { 0, 0, 32, 32 };
        HGDIOBJ ob = SelectObject(b, info->hbmColor);
        FillRect(b, &all, GetStockObject(BLACK_BRUSH));
        user_draw_icon_id(b, 0, 0, id);
        HBITMAP white = CreateCompatibleBitmap(b, 32, 32);
        HGDIOBJ oa = SelectObject(a, white);
        FillRect(a, &all, GetStockObject(WHITE_BRUSH));
        user_draw_icon_id(a, 0, 0, id);
        HDC mk = CreateCompatibleDC(b);
        HGDIOBJ om = SelectObject(mk, info->hbmMask);
        for (int y = 0; y < 32; y++)
            for (int x = 0; x < 32; x++)
                SetPixel(mk, x, y, GetPixel(a, x, y) != GetPixel(b, x, y) ?
                                   RGB(255, 255, 255) : RGB(0, 0, 0));
        SelectObject(mk, om);
        DeleteDC(mk);
        SelectObject(a, oa);
        DeleteObject(white);
        SelectObject(b, ob);
    }
    DeleteDC(a);
    DeleteDC(b);
    return info->hbmColor && info->hbmMask;
}
