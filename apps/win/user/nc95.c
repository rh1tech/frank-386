/*
 * nc95.c - the Windows 95 look (SetLookN(95), which a shell in that style
 * asks for): raised frames, captions with the program's small icon and the
 * three buttons, scroll bars on a dithered track, and the edges the
 * controls and menus are drawn with. The sizes are Windows 3.1's, but for
 * the 3-pixel frame of a caption window that cannot be sized (wnd.c), so
 * what a program computed of its windows stays true.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include <string.h>
#include "nc.h"

/* ---------------------------------------------------------------- edges */

static HBRUSH black(void) { return GetStockObject(BLACK_BRUSH); }

static void ring(HDC dc, RECT *r, HBRUSH tl, HBRUSH br)
{
    if (r->right <= r->left || r->bottom <= r->top)
        return;
    RECT s = { r->left, r->top, r->right - 1, r->top + 1 };
    FillRect(dc, &s, tl);
    SetRect(&s, r->left, r->top, r->left + 1, r->bottom - 1);
    FillRect(dc, &s, tl);
    SetRect(&s, r->left, r->bottom - 1, r->right, r->bottom);
    FillRect(dc, &s, br);
    SetRect(&s, r->right - 1, r->top, r->right, r->bottom);
    FillRect(dc, &s, br);
    InflateRect(r, -1, -1);
}

void user_edge95(HDC dc, RECT *r, int kind)
{
    HBRUSH face = user_sys_brush(COLOR_BTNFACE), shadow = user_sys_brush(COLOR_BTNSHADOW);
    HBRUSH white = user_sys_brush(COLOR_BTNHIGHLIGHT), dark = black();
    switch (kind) {
    case EDGE95_FRAME:                  /* a window, a menu, a scroll bar's button */
        ring(dc, r, face, dark);
        ring(dc, r, white, shadow);
        break;
    case EDGE95_BUTTON:
        ring(dc, r, white, dark);
        ring(dc, r, face, shadow);
        break;
    case EDGE95_PUSHED:
        ring(dc, r, dark, white);
        ring(dc, r, shadow, face);
        break;
    case EDGE95_FIELD:                  /* WS_EX_CLIENTEDGE, a check box */
        ring(dc, r, shadow, white);
        ring(dc, r, dark, face);
        break;
    case EDGE95_THIN:                   /* one pixel, sunken */
        ring(dc, r, shadow, white);
        break;
    case EDGE95_RAISED1:                /* one pixel, raised */
        ring(dc, r, white, shadow);
        break;
    default:                            /* EDGE95_ETCHED: a group box */
        ring(dc, r, shadow, white);
        ring(dc, r, white, shadow);
        break;
    }
}

void user_button95(HDC dc, const RECT *rc, int pressed)
{
    RECT r = *rc;
    user_edge95(dc, &r, pressed ? EDGE95_PUSHED : EDGE95_BUTTON);
    FillRect(dc, &r, user_sys_brush(COLOR_BTNFACE));
}

HBRUSH user_dither95(HDC dc)
{
    static HBRUSH br;
    if (!win_handle_get(br, WOBJ_BRUSH)) {
        static const uint8_t bits[16] = { 0xAA, 0, 0x55, 0, 0xAA, 0, 0x55, 0,
                                          0xAA, 0, 0x55, 0, 0xAA, 0, 0x55, 0 };
        HBITMAP b = CreateBitmap(8, 8, 1, 1, bits);
        br = CreatePatternBrush(b);
        DeleteObject(b);
        win_handle_set_stock(br);
    }
    SetTextColor(dc, GetSysColor(COLOR_BTNFACE));
    SetBkColor(dc, GetSysColor(COLOR_BTNHIGHLIGHT));
    return br;
}

/* ---------------------------------------------------------------- small pictures */

/* rows of a picture, bit 15 its leftmost pixel */
static void picture(HDC dc, int x, int y, const uint16_t *rows, int n, HBRUSH br)
{
    for (int i = 0; i < n; i++)
        for (int a = 0; a < 16;) {
            if (!(rows[i] & (0x8000u >> a))) {
                a++;
                continue;
            }
            int b = a;
            while (b < 16 && (rows[i] & (0x8000u >> b)))
                b++;
            RECT r = { x + a, y + i, x + b, y + i + 1 };
            FillRect(dc, &r, br);
            a = b;
        }
}

static void picture_state(HDC dc, int x, int y, const uint16_t *rows, int n, int disabled)
{
    if (disabled) {
        picture(dc, x + 1, y + 1, rows, n, user_sys_brush(COLOR_BTNHIGHLIGHT));
        picture(dc, x, y, rows, n, user_sys_brush(COLOR_BTNSHADOW));
    } else {
        picture(dc, x, y, rows, n, user_sys_brush(COLOR_BTNTEXT));
    }
}

void user_arrow95(HDC dc, const RECT *rc, int dir, int disabled)
{
    static const uint16_t up[4] = { 0x1000, 0x3800, 0x7C00, 0xFE00 };
    static const uint16_t down[4] = { 0xFE00, 0x7C00, 0x3800, 0x1000 };
    static const uint16_t left[7] = { 0x1000, 0x3000, 0x7000, 0xF000, 0x7000, 0x3000, 0x1000 };
    static const uint16_t right[7] = { 0x8000, 0xC000, 0xE000, 0xF000, 0xE000, 0xC000, 0x8000 };
    static const uint16_t *const pic[4] = { up, down, left, right };
    int w = dir < 2 ? 7 : 4, h = dir < 2 ? 4 : 7;
    picture_state(dc, (rc->left + rc->right - w) / 2, (rc->top + rc->bottom - h) / 2,
                  pic[dir & 3], h, disabled);
}

void user_capbutton95(HDC dc, const RECT *rc, int hit, int restore, int pressed, int disabled)
{
    static const uint16_t min[2] = { 0xFC00, 0xFC00 };
    static const uint16_t max[9] = { 0xFF80, 0xFF80, 0x8080, 0x8080, 0x8080, 0x8080, 0x8080,
                                     0x8080, 0xFF80 };
    static const uint16_t both[9] = { 0x3F00, 0x3F00, 0x2100, 0xFD00, 0xFD00, 0x8700, 0x8400,
                                      0x8400, 0xFC00 };
    static const uint16_t cross[7] = { 0xC300, 0x6600, 0x3C00, 0x1800, 0x3C00, 0x6600, 0xC300 };
    user_button95(dc, rc, pressed);
    int x = rc->left + pressed, y = rc->top + pressed;
    if (hit == HTMINBUTTON)
        picture_state(dc, x + 4, y + 9, min, 2, disabled);
    else if (hit == HTMAXBUTTON)
        picture_state(dc, x + 3, y + 2, restore ? both : max, 9, disabled);
    else
        picture_state(dc, x + 4, y + 3, cross, 7, disabled);
}

void user_mark95(HDC dc, int x, int y, int radio, HBRUSH br)
{
    static const uint16_t check[7] = { 0x0200, 0x0600, 0x8E00, 0xDC00, 0xF800, 0x7000, 0x2000 };
    static const uint16_t dot[4] = { 0x6000, 0xF000, 0xF000, 0x6000 };
    picture(dc, x, y, radio ? dot : check, radio ? 4 : 7, br);
}

/* a check box (13 x 13) or a radio button (12 x 12); gray: pressed or
 * disabled; check 2 the third state */
void user_checkbox95(HDC dc, int x, int y, int radio, int check, int gray)
{
    HBRUSH in = user_sys_brush(gray ? COLOR_BTNFACE : COLOR_WINDOW);
    HBRUSH ink = user_sys_brush(check == 2 ? COLOR_BTNSHADOW : COLOR_WINDOWTEXT);
    if (radio) {
        static const uint16_t rows[5][12] = {
            { 0x0F00, 0x30C0, 0x4000, 0x4000, 0x8000, 0x8000, 0x8000, 0x8000, 0x4000, 0x4000 },
            { 0, 0x0F00, 0x30C0, 0x2000, 0x4000, 0x4000, 0x4000, 0x4000, 0x2000 },
            { 0, 0, 0, 0x0040, 0x0020, 0x0020, 0x0020, 0x0020, 0x0040, 0x30C0, 0x0F00 },
            { 0, 0, 0x0020, 0x0020, 0x0010, 0x0010, 0x0010, 0x0010, 0x0020, 0x0020, 0x30C0, 0x0F00 },
            { 0, 0, 0x0F00, 0x1F80, 0x3FC0, 0x3FC0, 0x3FC0, 0x3FC0, 0x1F80, 0x0F00 },
        };
        const HBRUSH br[5] = { user_sys_brush(COLOR_BTNSHADOW), black(), user_sys_brush(COLOR_BTNFACE),
                               user_sys_brush(COLOR_BTNHIGHLIGHT), in };
        for (int i = 0; i < 5; i++)
            picture(dc, x, y, rows[i], 12, br[i]);
        if (check)
            user_mark95(dc, x + 4, y + 4, 1, ink);
        return;
    }
    RECT r = { x, y, x + 13, y + 13 };
    user_edge95(dc, &r, EDGE95_FIELD);
    FillRect(dc, &r, check == 2 && !gray ? user_dither95(dc) : in);
    if (check)
        user_mark95(dc, x + 3, y + 3, 0, ink);
}

void user_text95(HDC dc, LPCSTR s, int n, const RECT *rc, UINT fmt, int disabled)
{
    RECT r = *rc;
    if (disabled) {
        RECT o = r;
        OffsetRect(&o, 1, 1);
        SetTextColor(dc, GetSysColor(COLOR_BTNHIGHLIGHT));
        user_draw_text(dc, s, n, &o, fmt);
        SetTextColor(dc, GetSysColor(COLOR_BTNSHADOW));
    }
    user_draw_text(dc, s, n, &r, fmt);
}

/* ---------------------------------------------------------------- the frame */

HICON user_window_icon(const wwnd *w, int big)
{
    HICON i = w->icon[big != 0] ? w->icon[big != 0] : w->icon[big == 0];
    return i ? i : w->cls ? w->cls->wc.hIcon : 0;
}

/* a caption has its window's icon; without one Windows', but a dialog */
static HICON caption_icon(const wwnd *w)
{
    if (!(w->style & WS_SYSMENU) || (w->exstyle & (WS_EX_DLGMODALFRAME | WS_EX_TOOLWINDOW)))
        return 0;
    HICON i = user_window_icon(w, 0);
    return i || w->dialog ? i : LoadIcon(0, IDI_APPLICATION);
}

void user_caption_boxes95(const wwnd *w, ncgeo *g)
{
    const RECT *c = &g->caption;
    int x = c->right - 2, t = c->top + 2, b = c->top + 16;
    if (w->style & WS_SYSMENU) {
        SetRect(&g->closebox, x - 16, t, x, b);
        x -= 18;
    }
    if ((w->style & (WS_MINIMIZEBOX | WS_MAXIMIZEBOX)) && !(w->exstyle & WS_EX_TOOLWINDOW)) {
        SetRect(&g->maxbox, x - 16, t, x, b);
        SetRect(&g->minbox, x - 32, t, x - 16, b);
    }
    if (caption_icon(w))
        SetRect(&g->sysbox, c->left, c->top, c->left + 19, c->bottom);
}

void user_caption95(HDC dc, wwnd *w, const ncgeo *g, int pressed)
{
    if (IsRectEmpty(&g->caption))
        return;
    int active = w->active_frame;
    RECT c = g->caption, line = { c.left, c.bottom, c.right, c.bottom + 1 }, text = c;
    FillRect(dc, &c, user_sys_brush(active ? COLOR_ACTIVECAPTION : COLOR_INACTIVECAPTION));
    FillRect(dc, &line, user_sys_brush(COLOR_BTNFACE));
    if (!IsRectEmpty(&g->sysbox)) {
        user_draw_small_icon(dc, g->sysbox.left + 2, g->sysbox.top + 1, caption_icon(w));
        text.left = g->sysbox.right;
    }
    text.left += 2;
    if (!IsRectEmpty(&g->closebox)) {
        user_capbutton95(dc, &g->closebox, HTCLOSE, 0, pressed == HTCLOSE, 0);
        text.right = g->closebox.left - 2;
    }
    if (!IsRectEmpty(&g->minbox)) {
        user_capbutton95(dc, &g->maxbox, HTMAXBUTTON, (w->style & WS_MAXIMIZE) != 0,
                         pressed == HTMAXBUTTON, !(w->style & WS_MAXIMIZEBOX));
        user_capbutton95(dc, &g->minbox, HTMINBUTTON, 0, pressed == HTMINBUTTON,
                         !(w->style & WS_MINIMIZEBOX));
        text.right = g->minbox.left - 2;
    }
    if (text.right <= text.left)
        return;
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, GetSysColor(active ? COLOR_CAPTIONTEXT : COLOR_INACTIVECAPTIONTEXT));
    user_draw_text(dc, w->text, -1, &text,
                   DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
}

void user_frame95(HDC dc, wwnd *w, const ncgeo *g)
{
    RECT r = { 0, 0, w->rc.right - w->rc.left, w->rc.bottom - w->rc.top };
    if (g->f == 1) {
        /* a control's: sunken; a pop-up's and an old program's window's: a line */
        if ((w->style & WS_CHILD) && !user_has_caption(w->style))
            user_edge95(dc, &r, EDGE95_THIN);
        else
            FrameRect(dc, &r, user_sys_brush(COLOR_WINDOWFRAME));
    } else if (g->f) {
        user_edge95(dc, &r, EDGE95_FRAME);
        for (int i = 2; i < g->f; i++) {
            FrameRect(dc, &r, user_sys_brush(COLOR_BTNFACE));
            InflateRect(&r, -1, -1);
        }
    }
    int e = user_client_edge(w->exstyle);
    if (e) {                            /* around the client area and its scroll bars */
        SetRect(&r, g->f, IsRectEmpty(&g->menu) ? IsRectEmpty(&g->caption) ? g->f :
                g->caption.bottom + 1 : g->menu.bottom + 1,
                w->rc.right - w->rc.left - g->f, w->rc.bottom - w->rc.top - g->f);
        user_edge95(dc, &r, e == 2 ? EDGE95_FIELD : EDGE95_THIN);
    }
}

/* ---------------------------------------------------------------- scroll bars */

void user_scrollbar95(HDC dc, const sbgeo *s, int pressed_part, UINT off)
{
    if (IsRectEmpty(&s->bar))
        return;
    int save = SaveDC(dc);
    if (IsRectEmpty(&s->thumb) || off == ESB_DISABLE_BOTH) {
        FillRect(dc, &s->track, user_dither95(dc));
    } else {
        /* the track on both sides of the thumb: nothing drawn twice */
        RECT a = s->track, b = s->track, t = s->thumb;
        if (s->vert) {
            a.bottom = t.top;
            b.top = t.bottom;
        } else {
            a.right = t.left;
            b.left = t.right;
        }
        HBRUSH d = user_dither95(dc);
        if (!IsRectEmpty(&a))
            FillRect(dc, &a, d);
        if (!IsRectEmpty(&b))
            FillRect(dc, &b, d);
        user_edge95(dc, &t, EDGE95_FRAME);
        FillRect(dc, &t, user_sys_brush(COLOR_BTNFACE));
    }
    RestoreDC(dc, save);
    for (int k = 0; k < 2; k++) {
        RECT b = k ? s->down : s->up;
        if (IsRectEmpty(&b))
            continue;
        int push = pressed_part == k + 1;
        RECT a = b;
        if (push) {                     /* flat, a pixel in */
            FrameRect(dc, &b, user_sys_brush(COLOR_BTNSHADOW));
            InflateRect(&b, -1, -1);
            OffsetRect(&a, 1, 1);
        } else {
            user_edge95(dc, &b, EDGE95_FRAME);
        }
        FillRect(dc, &b, user_sys_brush(COLOR_BTNFACE));
        user_arrow95(dc, &a, k + (s->vert ? 0 : 2),
                     (off & (k ? ESB_DISABLE_RTDN : ESB_DISABLE_LTUP)) != 0);
    }
}
