/*
 * nc.c - non-client area: frames, caption, scroll bars, hit testing,
 * caption buttons, moving and sizing, system commands.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include <string.h>
#include "nc.h"

/* ---------------------------------------------------------------- 3D helpers */

static void fill(HDC dc, int l, int t, int r, int b, int color)
{
    RECT rc = { l, t, r, b };
    FillRect(dc, &rc, user_sys_brush(color));
}

static void hline(HDC dc, int x0, int x1, int y, int color)
{
    fill(dc, x0, y, x1, y + 1, color);
}

static void vline(HDC dc, int x, int y0, int y1, int color)
{
    fill(dc, x, y0, x + 1, y1, color);
}

/* Windows 3.x button face inside rc (no black outline): white top-left,
 * 2-pixel grey shadow bottom-right; pressed: grey top-left only. */
void user_draw_3d(HDC dc, const RECT *rc, int pressed)
{
    int l = rc->left, t = rc->top, r = rc->right, b = rc->bottom;
    fill(dc, l, t, r, b, COLOR_BTNFACE);
    if (pressed) {
        hline(dc, l, r, t, COLOR_BTNSHADOW);
        vline(dc, l, t, b, COLOR_BTNSHADOW);
        return;
    }
    hline(dc, l, r - 1, t, COLOR_BTNHIGHLIGHT);
    vline(dc, l, t, b - 1, COLOR_BTNHIGHLIGHT);
    hline(dc, l + 1, r, b - 1, COLOR_BTNSHADOW);
    vline(dc, r - 1, t + 1, b, COLOR_BTNSHADOW);
    if (r - l > 8 && b - t > 8) {
        hline(dc, l + 2, r - 1, b - 2, COLOR_BTNSHADOW);
        vline(dc, r - 2, t + 2, b - 1, COLOR_BTNSHADOW);
    }
}

/* Solid triangle centred in rc. dir: 0 up, 1 down, 2 left, 3 right. */
void user_draw_arrow(HDC dc, const RECT *rc, int dir, COLORREF c)
{
    HBRUSH br = CreateSolidBrush(c);
    int cx = (rc->left + rc->right) / 2, cy = (rc->top + rc->bottom) / 2;
    int n = ((rc->right - rc->left) < (rc->bottom - rc->top) ?
             (rc->right - rc->left) : (rc->bottom - rc->top)) / 4;
    if (n < 2) n = 2;
    for (int i = 0; i < n; i++) {
        RECT r;
        switch (dir) {
        case 0: SetRect(&r, cx - i, cy - n / 2 + i, cx + i + 1, cy - n / 2 + i + 1); break;
        case 1: SetRect(&r, cx - i, cy + n / 2 - i, cx + i + 1, cy + n / 2 - i + 1); break;
        case 2: SetRect(&r, cx - n / 2 + i, cy - i, cx - n / 2 + i + 1, cy + i + 1); break;
        default: SetRect(&r, cx + n / 2 - i, cy - i, cx + n / 2 - i + 1, cy + i + 1); break;
        }
        FillRect(dc, &r, br);
    }
    DeleteObject(br);
}

/* ---------------------------------------------------------------- geometry */

static void nc_geo(const wwnd *w, ncgeo *g)
{
    memset(g, 0, sizeof(*g));
    int ww = w->rc.right - w->rc.left, wh = w->rc.bottom - w->rc.top;
    g->f = user_frame_width(w->style, w->exstyle);
    int f = g->f;
    if (user_has_caption(w->style)) {
        SetRect(&g->caption, f, f, ww - f, f + UM_CAPTION);
        int s = UM_CAPTION;
        if (U.look95)
            user_caption_boxes95(w, g);
        else if (w->style & WS_SYSMENU)
            SetRect(&g->sysbox, f, f, f + s, f + s);
        int x = ww - f;
        if ((w->style & WS_MAXIMIZEBOX) && !U.look95) {
            SetRect(&g->maxbox, x - s, f, x, f + s);
            x -= s + 1;
        }
        if ((w->style & WS_MINIMIZEBOX) && !U.look95)
            SetRect(&g->minbox, x - s, f, x, f + s);
    }
    if (user_menu_bar_height(w)) {
        int top = f + (user_has_caption(w->style) ? UM_CAPTION + 1 : 0);
        SetRect(&g->menu, f, top, ww - f, top + UM_MENU);
    }
    RECT c = w->client;
    OffsetRect(&c, -w->rc.left, -w->rc.top);
    /* Bars share their outer lines with the frame and the caption line. */
    int vs = (w->style & WS_VSCROLL) != 0, hs = (w->style & WS_HSCROLL) != 0;
    if (U.look95) {                     /* Windows 95's have none, but an edge around */
        int r = ww - f - user_client_edge(w->exstyle), b = wh - f - user_client_edge(w->exstyle);
        if (vs)
            SetRect(&g->vbar, c.right, c.top, r, hs ? c.bottom : b);
        if (hs)
            SetRect(&g->hbar, c.left, c.bottom, vs ? c.right : r, b);
        if (vs && hs)
            SetRect(&g->corner, c.right, c.bottom, r, b);
        return;
    }
    if (vs)
        SetRect(&g->vbar, c.right, c.top - 1, ww - f + 1, hs ? c.bottom + 1 : wh - f + 1);
    if (hs)
        SetRect(&g->hbar, c.left - 1, c.bottom, vs ? c.right + 1 : ww - f + 1, wh - f + 1);
    if (vs && hs)
        SetRect(&g->corner, c.right + 1, c.bottom + 1, ww - f, wh - f);
}

/* SB_CTL: a SCROLLBAR control keeps its state in vs and fills its window */
static wscroll *bar_info(wwnd *w, int bar) { return bar == SB_HORZ ? &w->hs : &w->vs; }

static int ctl_vert(const wwnd *w) { return (w->style & SBS_VERT) != 0; }

static void sb_geo(wwnd *w, int bar, sbgeo *s)
{
    memset(s, 0, sizeof(*s));
    if (bar == SB_CTL) {
        s->vert = ctl_vert(w);
        SetRect(&s->bar, 0, 0, w->rc.right - w->rc.left, w->rc.bottom - w->rc.top);
    } else {
        ncgeo g;
        nc_geo(w, &g);
        s->vert = bar == SB_VERT;
        s->bar = s->vert ? g.vbar : g.hbar;
    }
    RECT b = s->bar;
    int line = !U.look95;               /* the parts share their outlines */
    int a = UM_SCROLL - 1 + line;
    if (s->vert) {
        if (b.bottom - b.top < 2 * a)
            a = (b.bottom - b.top) / 2;
        SetRect(&s->up, b.left, b.top, b.right, b.top + a);
        SetRect(&s->down, b.left, b.bottom - a, b.right, b.bottom);
        SetRect(&s->track, b.left, s->up.bottom - line, b.right, s->down.top + line);
        s->len = s->track.bottom - s->track.top;
    } else {
        if (b.right - b.left < 2 * a)
            a = (b.right - b.left) / 2;
        SetRect(&s->up, b.left, b.top, b.left + a, b.bottom);
        SetRect(&s->down, b.right - a, b.top, b.right, b.bottom);
        SetRect(&s->track, s->up.right - line, b.top, s->down.left + line, b.bottom);
        s->len = s->track.right - s->track.left;
    }
    wscroll *sc = bar_info(w, bar);
    int range = sc->max - sc->min;
    s->tlen = UM_SCROLL - 1 + line;
    if (U.look95 && sc->page > 0 && range > 0) {    /* as much of it as is seen */
        int n = (int)((long)s->len * sc->page / (range + sc->page));
        s->tlen = n < 8 ? 8 : n;
    }
    int room = s->len - s->tlen;
    if (range <= 0 || room <= 0) {
        SetRectEmpty(&s->thumb);
        return;
    }
    s->tpos = (int)((long)(sc->pos - sc->min) * room / range);
    if (s->vert)
        SetRect(&s->thumb, b.left, s->track.top + s->tpos, b.right, s->track.top + s->tpos + s->tlen);
    else
        SetRect(&s->thumb, s->track.left + s->tpos, b.top, s->track.left + s->tpos + s->tlen, b.bottom);
}

static void draw_button_box(HDC dc, const RECT *r, int pressed)
{
    HBRUSH frame = user_sys_brush(COLOR_WINDOWFRAME);
    FrameRect(dc, r, frame);
    RECT in = *r;
    InflateRect(&in, -1, -1);
    user_draw_3d(dc, &in, pressed);
}

static void draw_scrollbar(HDC dc, wwnd *w, int bar, int pressed_part)
{
    sbgeo s;
    sb_geo(w, bar, &s);
    if (IsRectEmpty(&s.bar))
        return;
    if (U.look95) {
        user_scrollbar95(dc, &s, pressed_part, bar_info(w, bar)->off);
        return;
    }
    /* track */
    RECT t = s.track;
    FrameRect(dc, &t, user_sys_brush(COLOR_WINDOWFRAME));
    InflateRect(&t, -1, -1);
    if (s.vert) InflateRect(&t, 0, 1); else InflateRect(&t, 1, 0);
    FillRect(dc, &t, user_sys_brush(COLOR_SCROLLBAR));
    /* arrows: grey if disabled (EnableScrollBar), no thumb with both */
    UINT off = bar_info(w, bar)->off;
    draw_button_box(dc, &s.up, pressed_part == 1);
    draw_button_box(dc, &s.down, pressed_part == 2);
    RECT a = s.up, b = s.down;
    if (pressed_part == 1) OffsetRect(&a, 1, 1);
    if (pressed_part == 2) OffsetRect(&b, 1, 1);
    COLORREF grey = GetSysColor(COLOR_GRAYTEXT);
    user_draw_arrow(dc, &a, s.vert ? 0 : 2, (off & ESB_DISABLE_LTUP) ? grey : RGB(0, 0, 0));
    user_draw_arrow(dc, &b, s.vert ? 1 : 3, (off & ESB_DISABLE_RTDN) ? grey : RGB(0, 0, 0));
    if (!IsRectEmpty(&s.thumb) && off != ESB_DISABLE_BOTH)
        draw_button_box(dc, &s.thumb, 0);
}

/* ---------------------------------------------------------------- icons */

void user_draw_icon_id(HDC dc, int x, int y, int id);

static void paint_iconic(wwnd *w, HDC dc)
{
    int ww = w->rc.right - w->rc.left, wh = w->rc.bottom - w->rc.top;
    /* The icon and the label are overlays: do not fill the bounding box.
     * The underlying desktop (including its pattern) or another window
     * is responsible for the transparent pixels. */
    int child = (w->style & WS_CHILD) != 0;
    /* a class without an icon: the window paints it in its client area */
    if (w->cls->wc.hIcon && !DrawIcon(dc, (ww - UM_ICON) / 2, 2, w->cls->wc.hIcon))
        user_draw_icon_id(dc, (ww - UM_ICON) / 2, 2, 101);
    /* the title wraps at spaces (or anywhere in a long word) to two lines,
     * centred; the active one's lines get the caption colour */
    RECT tr = { 1, UM_ICON + 3, ww - 1, wh };
    RECT m = tr;
    const char *t = w->text ? w->text : "";
    user_draw_text(dc, t, -1, &m, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
    int tw = m.right - m.left, th = m.bottom - m.top;
    if (th > tr.bottom - tr.top)
        th = tr.bottom - tr.top;
    /* as the caption would be: set by WM_NCACTIVATE before this repaint */
    int active = w->active_frame;
    RECT hb = { (ww - tw) / 2 - 1, tr.top, (ww + tw) / 2 + 1, tr.top + th };
    if (active)
        fill(dc, hb.left, hb.top, hb.right, hb.bottom, COLOR_ACTIVECAPTION);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, GetSysColor(active ? COLOR_CAPTIONTEXT : child ? COLOR_WINDOWTEXT : COLOR_CAPTIONTEXT));
    user_draw_text(dc, t, -1, &tr, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);
}

/* ---------------------------------------------------------------- painting */

static void paint_caption(HDC dc, wwnd *w, const ncgeo *g, int pressed)
{
    if (U.look95) {
        user_caption95(dc, w, g, pressed);
        return;
    }
    if (IsRectEmpty(&g->caption))
        return;
    int active = w->active_frame;
    RECT c = g->caption;
    FillRect(dc, &c, user_sys_brush(active ? COLOR_ACTIVECAPTION : COLOR_INACTIVECAPTION));
    hline(dc, c.left, c.right, c.bottom, COLOR_WINDOWFRAME);

    RECT text = c;
    if (!IsRectEmpty(&g->sysbox)) {
        RECT s = g->sysbox;
        fill(dc, s.left, s.top, s.right, s.bottom, COLOR_BTNFACE);
        vline(dc, s.right, s.top, s.bottom, COLOR_WINDOWFRAME);
        /* the "-" bar with its shadow */
        int cy = (s.top + s.bottom) / 2, x0 = s.left + 3, x1 = s.right - 3;
        fill(dc, x0 + 1, cy, x1 + 1, cy + 3, COLOR_BTNSHADOW);
        fill(dc, x0, cy - 1, x1, cy + 2, COLOR_WINDOWFRAME);
        fill(dc, x0 + 1, cy, x1 - 1, cy + 1, COLOR_BTNHIGHLIGHT);
        text.left = s.right + 1;
    }
    if (!IsRectEmpty(&g->maxbox)) {
        RECT m = g->maxbox;
        vline(dc, m.left - 1, m.top, m.bottom, COLOR_WINDOWFRAME);
        user_draw_3d(dc, &m, pressed == HTMAXBUTTON);
        RECT a = m;
        if (pressed == HTMAXBUTTON) OffsetRect(&a, 1, 1);
        if (w->style & WS_MAXIMIZE) {
            RECT u = a, d = a;
            u.bottom = (a.top + a.bottom) / 2 + 1;
            d.top = (a.top + a.bottom) / 2 - 1;
            user_draw_arrow(dc, &u, 0, RGB(0, 0, 0));
            user_draw_arrow(dc, &d, 1, RGB(0, 0, 0));
        } else {
            user_draw_arrow(dc, &a, 0, RGB(0, 0, 0));
        }
        text.right = m.left - 1;
    }
    if (!IsRectEmpty(&g->minbox)) {
        RECT m = g->minbox;
        vline(dc, m.left - 1, m.top, m.bottom, COLOR_WINDOWFRAME);
        user_draw_3d(dc, &m, pressed == HTMINBUTTON);
        RECT a = m;
        if (pressed == HTMINBUTTON) OffsetRect(&a, 1, 1);
        user_draw_arrow(dc, &a, 1, RGB(0, 0, 0));
        text.right = m.left - 1;
    }
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, GetSysColor(active ? COLOR_CAPTIONTEXT : COLOR_INACTIVECAPTIONTEXT));
    user_draw_text(dc, w->text, -1, &text, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
}

static void paint_frame(HDC dc, wwnd *w, const ncgeo *g)
{
    int ww = w->rc.right - w->rc.left, wh = w->rc.bottom - w->rc.top, f = g->f;
    if (U.look95) {
        user_frame95(dc, w, g);
        return;
    }
    if (!f)
        return;
    RECT all = { 0, 0, ww, wh };
    FrameRect(dc, &all, user_sys_brush(COLOR_WINDOWFRAME));
    if (f == 1)
        return;
    int active = w->active_frame;
    int band;
    if (w->style & WS_THICKFRAME)
        band = active ? COLOR_ACTIVEBORDER : COLOR_INACTIVEBORDER;
    else
        band = active ? COLOR_ACTIVECAPTION : COLOR_INACTIVECAPTION;
    fill(dc, 1, 1, ww - 1, f - 1, band);
    fill(dc, 1, wh - f + 1, ww - 1, wh - 1, band);
    fill(dc, 1, f - 1, f - 1, wh - f + 1, band);
    fill(dc, ww - f + 1, f - 1, ww - 1, wh - f + 1, band);
    RECT in = { f - 1, f - 1, ww - f + 1, wh - f + 1 };
    FrameRect(dc, &in, user_sys_brush(COLOR_WINDOWFRAME));
    if (w->style & WS_THICKFRAME) {
        /* sizing corner marks */
        int k = UM_CAPTION + f;
        hline(dc, 0, f, k, COLOR_WINDOWFRAME);
        hline(dc, ww - f, ww, k, COLOR_WINDOWFRAME);
        hline(dc, 0, f, wh - k - 1, COLOR_WINDOWFRAME);
        hline(dc, ww - f, ww, wh - k - 1, COLOR_WINDOWFRAME);
        vline(dc, k, 0, f, COLOR_WINDOWFRAME);
        vline(dc, k, wh - f, wh, COLOR_WINDOWFRAME);
        vline(dc, ww - k - 1, 0, f, COLOR_WINDOWFRAME);
        vline(dc, ww - k - 1, wh - f, wh, COLOR_WINDOWFRAME);
    }
}

static void nc_paint_ex(wwnd *w, int pressed, const wrgn *limit)
{
    if (!user_is_visible(w))
        return;
    HDC dc = user_get_dc(w, 1, limit);
    if (!dc)
        return;
    /* never touch the client area */
    RECT c = w->client;
    OffsetRect(&c, -w->rc.left, -w->rc.top);
    ExcludeClipRect(dc, c.left, c.top, c.right, c.bottom);
    if (w->style & WS_MINIMIZE) {
        paint_iconic(w, dc);
    } else {
        ncgeo g;
        nc_geo(w, &g);
        paint_frame(dc, w, &g);
        paint_caption(dc, w, &g, pressed);
        if (!IsRectEmpty(&g.menu)) {
            user_menu_paint_bar(w, dc, &g.menu);
            RECT l = { g.menu.left, g.menu.bottom, g.menu.right, g.menu.bottom + 1 };
            FillRect(dc, &l, user_sys_brush(U.look95 ? COLOR_MENU : COLOR_WINDOWFRAME));
        }
        if (w->style & WS_VSCROLL)
            draw_scrollbar(dc, w, SB_VERT, 0);
        if (w->style & WS_HSCROLL)
            draw_scrollbar(dc, w, SB_HORZ, 0);
        if (!IsRectEmpty(&g.corner))
            FillRect(dc, &g.corner, user_sys_brush(COLOR_BTNFACE));
    }
    ReleaseDC(w->h, dc);
    if ((w->style & WS_MINIMIZE) && !limit)
        user_overlay_icons(0, &w->rc);
}

void user_nc_paint(wwnd *w) { nc_paint_ex(w, 0, NULL); }

/* Transparent minimized windows do not clip the windows below them.
 * After a lower window or the desktop paints, restore the icon layers in
 * back-to-front order. Reentrancy guard: painting an icon uses GDI itself. */
static int icons_overlaying;

static void overlay_icon_tree(wwnd *w, const RECT *damage, wrgn *limit)
{
    if (!w)
        return;
    overlay_icon_tree(w->next, damage, limit);  /* bottom siblings first */
    if (!user_is_visible(w))
        return;
    if (w->style & WS_MINIMIZE) {
        RECT intersection;
        if (IntersectRect(&intersection, &w->rc, damage)) {
            if (!limit->n)              /* (each drawing comes here: no memory for nothing) */
                wrgn_set_rect(limit, damage);
            nc_paint_ex(w, 0, limit);
        }
    }
    overlay_icon_tree(w->child, damage, limit);
}

void user_overlay_icons(HWND source, const RECT *damage)
{
    if (icons_overlaying || !U.desktop || !damage)
        return;
    wwnd *painter = user_wnd(source);
    if (painter && (painter->style & WS_MINIMIZE))
        return;                         /* its own completed icon is handled above */
    wrgn limit;
    wrgn_init(&limit);
    icons_overlaying = 1;
    overlay_icon_tree(U.desktop->child, damage, &limit);
    icons_overlaying = 0;
    wrgn_free(&limit);
}

/* ---------------------------------------------------------------- hit test */

LRESULT user_nc_hittest(wwnd *w, int x, int y)
{
    POINT p = { x, y };
    if (!PtInRect(&w->rc, p))
        return HTNOWHERE;
    if (w->style & WS_MINIMIZE)
        return HTCAPTION;
    if (PtInRect(&w->client, p))
        return HTCLIENT;
    ncgeo g;
    nc_geo(w, &g);
    POINT q = { x - w->rc.left, y - w->rc.top };
    int ww = w->rc.right - w->rc.left, wh = w->rc.bottom - w->rc.top, f = g.f;

    if ((w->style & WS_THICKFRAME) && !(w->style & WS_MAXIMIZE)) {
        int k = UM_CAPTION + f;
        int left = q.x < f, right = q.x >= ww - f, top = q.y < f, bottom = q.y >= wh - f;
        if (left || right || top || bottom) {
            int nl = q.x < k, nr = q.x >= ww - k, nt = q.y < k, nb = q.y >= wh - k;
            if ((top && nl) || (left && nt)) return HTTOPLEFT;
            if ((top && nr) || (right && nt)) return HTTOPRIGHT;
            if ((bottom && nl) || (left && nb)) return HTBOTTOMLEFT;
            if ((bottom && nr) || (right && nb)) return HTBOTTOMRIGHT;
            if (top) return HTTOP;
            if (bottom) return HTBOTTOM;
            if (left) return HTLEFT;
            return HTRIGHT;
        }
    }
    if (PtInRect(&g.caption, q)) {
        if (PtInRect(&g.sysbox, q)) return HTSYSMENU;
        if (PtInRect(&g.closebox, q)) return HTCLOSE;
        /* a caption button that is there disabled (the Windows 95 look) */
        if (PtInRect(&g.maxbox, q) && !(w->style & WS_MAXIMIZEBOX)) return HTCAPTION;
        if (PtInRect(&g.minbox, q) && !(w->style & WS_MINIMIZEBOX)) return HTCAPTION;
        if (PtInRect(&g.maxbox, q)) return HTMAXBUTTON;
        if (PtInRect(&g.minbox, q)) return HTMINBUTTON;
        return HTCAPTION;
    }
    if (PtInRect(&g.menu, q)) return HTMENU;
    if (PtInRect(&g.vbar, q)) return HTVSCROLL;
    if (PtInRect(&g.hbar, q)) return HTHSCROLL;
    if (f && (q.x < f || q.y < f || q.x >= ww - f || q.y >= wh - f))
        return HTBORDER;
    return HTNOWHERE;
}

/* ---------------------------------------------------------------- tracking loops */

/* Next mouse or key message for a capture loop, screen coordinates.
 * Returns 0 when nothing arrived within the wait. */
static int track_msg(wwnd *w, MSG *m, POINT *pt)
{
    int busy = user_press_track(m, pt);     /* its program is: USER's own */
    if (busy >= 0)
        return busy;
    if (user_peek(m, 0, WM_KEYFIRST, WM_KEYLAST, PM_REMOVE) ||
        user_peek(m, 0, WM_MOUSEFIRST, WM_MOUSELAST, PM_REMOVE) ||
        user_peek(m, 0, WM_NCMOUSEMOVE, WM_NCRBUTTONDBLCLK, PM_REMOVE)) {
        /* a release queued before the capture was taken arrives as a
         * non-client message: treat it like the client one */
        if (m->message >= WM_NCMOUSEMOVE && m->message <= WM_NCRBUTTONDBLCLK)
            m->message += WM_MOUSEMOVE - WM_NCMOUSEMOVE;
        pt->x = U.mouse_x;
        pt->y = U.mouse_y;
        (void)w;
        return 1;
    }
    if (win_sys.input)
        win_sys.input->idle();
    pt->x = U.mouse_x;
    pt->y = U.mouse_y;
    return 0;
}

static void xor_frame(HDC dc, const RECT *r, int t)
{
    PatBlt(dc, r->left, r->top, r->right - r->left, t, PATINVERT);
    PatBlt(dc, r->left, r->bottom - t, r->right - r->left, t, PATINVERT);
    PatBlt(dc, r->left, r->top + t, t, r->bottom - r->top - 2 * t, PATINVERT);
    PatBlt(dc, r->right - t, r->top + t, t, r->bottom - r->top - 2 * t, PATINVERT);
}

static HBRUSH gray_pattern(void)
{
    static const uint8_t bits[16] = { 0xAA, 0, 0x55, 0, 0xAA, 0, 0x55, 0,
                                      0xAA, 0, 0x55, 0, 0xAA, 0, 0x55, 0 };
    HBITMAP b = CreateBitmap(8, 8, 1, 1, bits);
    HBRUSH br = CreatePatternBrush(b);
    DeleteObject(b);
    return br;
}

/* the edge or corner of dir and the one of vk (an arrow), or the mouse past
 * an edge of r (vk 0); dir itself, there is none. p0: where the mouse is as
 * an edge is taken */
static int size_dir(int dir, int vk, const RECT *r, POINT pt, POINT *p0)
{
    static const uint8_t at[3][3] = { { HTTOPLEFT, HTTOP, HTTOPRIGHT },
                                      { HTLEFT, 0, HTRIGHT },
                                      { HTBOTTOMLEFT, HTBOTTOM, HTBOTTOMRIGHT } };
    int x = 1, y = 1;
    for (int i = 0; dir && i < 9; i++)
        if (at[i / 3][i % 3] == dir)
            x = i % 3, y = i / 3;
    if (x == 1) {
        x += vk ? (vk == VK_RIGHT) - (vk == VK_LEFT) : (pt.x >= r->right) - (pt.x < r->left);
        p0->x = pt.x;
    }
    if (y == 1) {
        y += vk ? (vk == VK_DOWN) - (vk == VK_UP) : (pt.y >= r->bottom) - (pt.y < r->top);
        p0->y = pt.y;
    }
    return at[y][x];
}

/* SC_MOVE / SC_SIZE with an outline. dir: 0 move, else HT* edge code. keys:
 * the system menu's, no button held: the arrows too (Ctrl: by a pixel),
 * Enter or a click ends it; size's edge (dir 0) is that of the first arrow,
 * or the one the mouse passes. */
static void move_size_loop(wwnd *w, int dir, int size, int keys)
{
    RECT r = w->rc, start = w->rc;
    POINT p0 = { U.mouse_x, U.mouse_y };
    user_press_from(&p0);
    POINT by = { 0, 0 };                /* the arrows' */
    MINMAXINFO mm;
    memset(&mm, 0, sizeof(mm));
    mm.ptMinTrackSize.x = GetSystemMetrics(SM_CXMIN);
    mm.ptMinTrackSize.y = GetSystemMetrics(SM_CYMIN);
    mm.ptMaxTrackSize.x = 4096;
    mm.ptMaxTrackSize.y = 4096;
    SendMessage(w->h, WM_GETMINMAXINFO, 0, (LPARAM)(intptr_t)&mm);

    HDC dc = CreateDC("DISPLAY", NULL, NULL, NULL);
    HBRUSH br = gray_pattern();
    SelectObject(dc, br);
    SetTextColor(dc, RGB(0, 0, 0));
    SetBkColor(dc, RGB(255, 255, 255));
    int t = (w->style & WS_THICKFRAME) ? UM_FRAME : 3;
    SetCapture(w->h);
    U.in_modal_move = 1;
    xor_frame(dc, &r, t);
    int done = 0, cancel = 0;
    while (!done) {
        MSG m;
        POINT pt;
        if (!track_msg(w, &m, &pt))
            continue;
        /* WM_SYSKEYDOWN: no window has the focus */
        const int vk = m.message == WM_KEYDOWN || m.message == WM_SYSKEYDOWN ? (int)m.wParam : 0;
        if (vk == VK_ESCAPE) {
            cancel = done = 1;
            continue;
        }
        if (vk == VK_RETURN) {
            done = 1;
            continue;
        }
        if (m.message == WM_LBUTTONUP) {
            done = 1;
            continue;
        }
        if (keys && vk >= VK_LEFT && vk <= VK_DOWN) {
            const int was = dir;
            if (size)
                dir = size_dir(dir, vk, &r, pt, &p0);
            if (dir == was) {
                const int step = GetKeyState(VK_CONTROL) < 0 ? 1 : 8;
                by.x += vk == VK_LEFT ? -step : vk == VK_RIGHT ? step : 0;
                by.y += vk == VK_UP ? -step : vk == VK_DOWN ? step : 0;
            }
        } else if (m.message != WM_MOUSEMOVE) {
            continue;
        } else if (keys && size) {
            dir = size_dir(dir, 0, &r, pt, &p0);
        }
        if (size && !dir)
            continue;
        RECT n = start;
        int dx = pt.x - p0.x + by.x, dy = pt.y - p0.y + by.y;
        if (!size) {
            OffsetRect(&n, dx, dy);
        } else {
            if (dir == HTLEFT || dir == HTTOPLEFT || dir == HTBOTTOMLEFT) n.left += dx;
            if (dir == HTRIGHT || dir == HTTOPRIGHT || dir == HTBOTTOMRIGHT) n.right += dx;
            if (dir == HTTOP || dir == HTTOPLEFT || dir == HTTOPRIGHT) n.top += dy;
            if (dir == HTBOTTOM || dir == HTBOTTOMLEFT || dir == HTBOTTOMRIGHT) n.bottom += dy;
            if (n.right - n.left < mm.ptMinTrackSize.x) {
                if (n.left != start.left) n.left = n.right - mm.ptMinTrackSize.x;
                else n.right = n.left + mm.ptMinTrackSize.x;
            }
            if (n.bottom - n.top < mm.ptMinTrackSize.y) {
                if (n.top != start.top) n.top = n.bottom - mm.ptMinTrackSize.y;
                else n.bottom = n.top + mm.ptMinTrackSize.y;
            }
        }
        if (!EqualRect(&n, &r)) {
            xor_frame(dc, &r, t);
            r = n;
            xor_frame(dc, &r, t);
        }
    }
    xor_frame(dc, &r, t);
    U.in_modal_move = 0;
    ReleaseCapture();
    DeleteDC(dc);
    DeleteObject(br);
    if (!cancel && !EqualRect(&r, &w->rc)) {
        if (w->parent && w->parent != U.desktop)
            OffsetRect(&r, -w->parent->client.left, -w->parent->client.top);
        SetWindowPos(w->h, 0, r.left, r.top, r.right - r.left, r.bottom - r.top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

/* Caption button: pressed while the mouse is over it, acts on release. */
static int track_box(wwnd *w, int hit)
{
    ncgeo g;
    nc_geo(w, &g);
    RECT box = hit == HTMAXBUTTON ? g.maxbox : hit == HTCLOSE ? g.closebox : g.minbox;
    OffsetRect(&box, w->rc.left, w->rc.top);
    int in = 1;
    nc_paint_ex(w, hit, NULL);
    SetCapture(w->h);
    for (;;) {
        MSG m;
        POINT pt;
        if (!track_msg(w, &m, &pt))
            continue;
        if (m.message == WM_LBUTTONUP)
            break;
        if (m.message == WM_MOUSEMOVE) {
            int now = PtInRect(&box, pt);
            if (now != in) {
                in = now;
                nc_paint_ex(w, in ? hit : 0, NULL);
            }
        }
    }
    ReleaseCapture();
    nc_paint_ex(w, 0, NULL);
    return in;
}

/* ---------------------------------------------------------------- scroll bars */

/* Programs set it again and again, also as it is: that must not be seen */
static void scroll_draw(wwnd *w, int bar, int redraw)
{
    wscroll *s = bar_info(w, bar);
    if (!redraw || !s->stale || !user_is_visible(w))
        return;
    HDC dc = user_get_dc(w, 1, NULL);
    draw_scrollbar(dc, w, bar, 0);
    ReleaseDC(w->h, dc);
    s->stale = 0;
}

static void scroll_values(wscroll *s, int min, int max, int pos)
{
    if (pos < min) pos = min;
    if (pos > max) pos = max;
    if (s->min != min || s->max != max || s->pos != pos)
        s->stale = 1;
    s->min = min;
    s->max = max;
    s->pos = pos;
}

/* a range: the window's bar is there while it is not empty */
void user_scroll_set(wwnd *w, int bar, int min, int max, int pos, int redraw)
{
    scroll_values(bar_info(w, bar), min, max, pos);
    if (bar == SB_CTL) {
        scroll_draw(w, bar, redraw);
        return;
    }
    DWORD bit = bar == SB_VERT ? WS_VSCROLL : WS_HSCROLL;
    DWORD want = min < max ? bit : 0;
    if ((w->style & bit) != want) {
        w->style = (w->style & ~bit) | want;
        RECT r = w->rc;
        if (w->parent && w->parent != U.desktop)
            OffsetRect(&r, -w->parent->client.left, -w->parent->client.top);
        SetWindowPos(w->h, 0, r.left, r.top, r.right - r.left, r.bottom - r.top,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        return;
    }
    if (w->style & bit)
        scroll_draw(w, bar, redraw);
}

/* a position only: it neither shows nor hides the bar (a program that shows
 * it with an empty range, ShowScrollBar, at each WM_SIZE and then sets the
 * position would never come to an end) */
int WINAPI SetScrollPos(HWND h, int bar, int pos, BOOL redraw)
{
    wwnd *w = user_wnd(h);
    if (!w)
        return 0;
    wscroll *s = bar_info(w, bar);
    int old = s->pos;
    scroll_values(s, s->min, s->max, pos);
    if (bar == SB_CTL || (w->style & (bar == SB_VERT ? WS_VSCROLL : WS_HSCROLL)))
        scroll_draw(w, bar, redraw);
    return old;
}

int WINAPI GetScrollPos(HWND h, int bar)
{
    wwnd *w = user_wnd(h);
    return w ? bar_info(w, bar)->pos : 0;
}

void WINAPI SetScrollRange(HWND h, int bar, int min, int max, BOOL redraw)
{
    wwnd *w = user_wnd(h);
    if (!w)
        return;
    user_scroll_set(w, bar, min, max, bar_info(w, bar)->pos, redraw);
}

void WINAPI GetScrollRange(HWND h, int bar, LPINT min, LPINT max)
{
    wwnd *w = user_wnd(h);
    wscroll *s = w ? bar_info(w, bar) : NULL;
    if (min) *min = s ? s->min : 0;
    if (max) *max = s ? s->max : 0;
}

void WINAPI ShowScrollBar(HWND h, int bar, BOOL show)
{
    wwnd *w = user_wnd(h);
    if (!w)
        return;
    DWORD bits = bar == SB_VERT ? WS_VSCROLL : bar == SB_HORZ ? WS_HSCROLL :
                 bar == SB_BOTH ? (WS_VSCROLL | WS_HSCROLL) : 0;
    DWORD ns = show ? (w->style | bits) : (w->style & ~bits);
    if (ns == w->style)
        return;
    w->style = ns;
    RECT r = w->rc;
    if (w->parent && w->parent != U.desktop)
        OffsetRect(&r, -w->parent->client.left, -w->parent->client.top);
    SetWindowPos(h, 0, r.left, r.top, r.right - r.left, r.bottom - r.top,
                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
}

static void scroll_track(wwnd *w, int bar, int x, int y)
{
    sbgeo s;
    sb_geo(w, bar, &s);
    POINT q = { x - w->rc.left, y - w->rc.top };
    UINT msg = (bar == SB_CTL ? s.vert : bar == SB_VERT) ? WM_VSCROLL : WM_HSCROLL;
    /* the window itself, or for a control its parent with the control's
     * handle in HIWORD(lParam), as in Win16 */
    HWND to = w->h;
    WORD from = 0;
    if (bar == SB_CTL) {
        to = w->parent ? w->parent->h : w->h;
        from = w->h;
    }
    int code, part = 0;
    UINT off = bar_info(w, bar)->off;
    if (off == ESB_DISABLE_BOTH || (PtInRect(&s.up, q) && (off & ESB_DISABLE_LTUP)) ||
        (PtInRect(&s.down, q) && (off & ESB_DISABLE_RTDN)))
        return;                         /* disabled (EnableScrollBar) */
    if (PtInRect(&s.up, q)) { code = SB_LINEUP; part = 1; }
    else if (PtInRect(&s.down, q)) { code = SB_LINEDOWN; part = 2; }
    else if (PtInRect(&s.thumb, q)) code = SB_THUMBTRACK;
    else if (s.vert ? q.y < s.thumb.top : q.x < s.thumb.left) code = SB_PAGEUP;
    else code = SB_PAGEDOWN;

    SetCapture(w->h);
    if (code == SB_THUMBTRACK) {
        int grab = s.vert ? q.y - s.thumb.top : q.x - s.thumb.left;
        wscroll *sc = bar_info(w, bar);
        int room = s.len - s.tlen, pos = sc->pos;
        HDC dc = user_get_dc(w, 1, NULL);
        for (;;) {
            MSG m;
            POINT pt;
            if (!track_msg(w, &m, &pt))
                continue;
            if (m.message == WM_LBUTTONUP)
                break;
            if (m.message != WM_MOUSEMOVE || room <= 0)
                continue;
            int v = (s.vert ? pt.y - w->rc.top - s.track.top : pt.x - w->rc.left - s.track.left) - grab;
            if (v < 0) v = 0;
            if (v > room) v = room;
            int np = sc->min + (int)((long)v * (sc->max - sc->min) / room);
            if (np != pos) {
                pos = np;
                SendMessage(to, msg, SB_THUMBTRACK, MAKELPARAM(pos, from));
            }
        }
        ReleaseDC(w->h, dc);
        SendMessage(to, msg, SB_THUMBPOSITION, MAKELPARAM(pos, from));
    } else {
        HDC dc = user_get_dc(w, 1, NULL);
        if (part) {
            draw_scrollbar(dc, w, bar, part);
        }
        SendMessage(to, msg, (WPARAM)code, MAKELPARAM(0, from));
        uint32_t next = GetTickCount() + 400;
        for (;;) {
            MSG m;
            POINT pt;
            if (track_msg(w, &m, &pt) && m.message == WM_LBUTTONUP)
                break;
            if ((int32_t)(GetTickCount() - next) >= 0) {
                sbgeo s2;
                sb_geo(w, bar, &s2);
                POINT q2 = { pt.x - w->rc.left, pt.y - w->rc.top };
                int still = part == 1 ? PtInRect(&s2.up, q2) : part == 2 ? PtInRect(&s2.down, q2) :
                            PtInRect(&s2.track, q2) && !PtInRect(&s2.thumb, q2);
                if (still)
                    SendMessage(to, msg, (WPARAM)code, MAKELPARAM(0, from));
                next = GetTickCount() + 60;
            }
        }
        if (part)
            draw_scrollbar(dc, w, bar, 0);
        ReleaseDC(w->h, dc);
    }
    ReleaseCapture();
    SendMessage(to, msg, SB_ENDSCROLL, MAKELPARAM(0, from));
}

/* ---------------------------------------------------------------- NC mouse, sys commands */

void user_nc_button(wwnd *w, UINT msg, int hit, int x, int y)
{
    /* a quick second click is only special on the caption and the system
     * menu box; elsewhere (menu bar, buttons, scroll bars, borders) it is
     * another press */
    if (msg == WM_NCLBUTTONDBLCLK && hit != HTCAPTION && hit != HTSYSMENU)
        msg = WM_NCLBUTTONDOWN;
    if (msg == WM_NCLBUTTONDBLCLK) {
        if (hit == HTSYSMENU && (w->style & WS_SYSMENU))
            SendMessage(w->h, WM_SYSCOMMAND, SC_CLOSE, MAKELPARAM(x, y));
        else if (hit == HTCAPTION && (w->style & WS_MINIMIZE))
            SendMessage(w->h, WM_SYSCOMMAND, SC_RESTORE, MAKELPARAM(x, y));
        else if (hit == HTCAPTION && (w->style & WS_MAXIMIZEBOX))
            SendMessage(w->h, WM_SYSCOMMAND, (w->style & WS_MAXIMIZE) ? SC_RESTORE : SC_MAXIMIZE,
                        MAKELPARAM(x, y));
        return;
    }
    if (msg != WM_NCLBUTTONDOWN)
        return;
    switch (hit) {
    case HTCAPTION:
        if (!(w->style & WS_MAXIMIZE))
            SendMessage(w->h, WM_SYSCOMMAND, SC_MOVE + HTCAPTION, MAKELPARAM(x, y));
        break;
    case HTMENU:
        user_menu_track_bar(w, x, y);
        break;
    case HTSYSMENU:
        user_menu_track_sys(w, 0);
        break;
    case HTMINBUTTON:
        if (track_box(w, hit))
            SendMessage(w->h, WM_SYSCOMMAND, SC_MINIMIZE, MAKELPARAM(x, y));
        break;
    case HTMAXBUTTON:
        if (track_box(w, hit))
            SendMessage(w->h, WM_SYSCOMMAND, (w->style & WS_MAXIMIZE) ? SC_RESTORE : SC_MAXIMIZE,
                        MAKELPARAM(x, y));
        break;
    case HTCLOSE:
        if (track_box(w, hit))
            SendMessage(w->h, WM_SYSCOMMAND, SC_CLOSE, MAKELPARAM(x, y));
        break;
    case HTVSCROLL:
        scroll_track(w, SB_VERT, x, y);
        break;
    case HTHSCROLL:
        scroll_track(w, SB_HORZ, x, y);
        break;
    case HTLEFT: case HTRIGHT: case HTTOP: case HTBOTTOM:
    case HTTOPLEFT: case HTTOPRIGHT: case HTBOTTOMLEFT: case HTBOTTOMRIGHT:
        SendMessage(w->h, WM_SYSCOMMAND, SC_SIZE + (hit - HTLEFT + 1), MAKELPARAM(x, y));
        break;
    default:
        break;
    }
}

/* ---------------------------------------------------------------- Alt+Tab */

static void switch_box(HDC dc, const RECT *box, wwnd *t)
{
    RECT r = *box;
    FillRect(dc, &r, user_sys_brush(COLOR_BTNFACE));
    FrameRect(dc, &r, GetStockObject(BLACK_BRUSH));
    InflateRect(&r, -2, -2);
    FrameRect(dc, &r, GetStockObject(BLACK_BRUSH));
    int ih = box->bottom - box->top;
    if (!t->cls->wc.hIcon || !DrawIcon(dc, box->left + 12, box->top + (ih - UM_ICON) / 2, t->cls->wc.hIcon))
        user_draw_icon_id(dc, box->left + 12, box->top + (ih - UM_ICON) / 2, 101);
    RECT tr = { box->left + 12 + UM_ICON + 10, box->top, box->right - 8, box->bottom };
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, GetSysColor(COLOR_BTNTEXT));
    user_draw_text(dc, t->text ? t->text : "", -1, &tr,
                   DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
}

/* Windows 95's: the windows' icons in a row (rows), the one chosen in a
 * frame, its name under them */
static void switch_box95(HDC dc, const RECT *box, wwnd *const *list, int n, int sel, int cols)
{
    RECT r = *box;
    user_edge95(dc, &r, EDGE95_FRAME);
    FillRect(dc, &r, user_sys_brush(COLOR_BTNFACE));
    for (int i = 0; i < n; i++) {
        int x = box->left + 12 + i % cols * 44, y = box->top + 12 + i / cols * 44;
        HICON ic = user_window_icon(list[i], 1);
        if (!ic || !DrawIcon(dc, x + 6, y + 6, ic))
            user_draw_icon_id(dc, x + 6, y + 6, 101);
        if (i == sel) {
            RECT f = { x, y, x + 44, y + 44 };
            FrameRect(dc, &f, user_sys_brush(COLOR_HIGHLIGHT));
            InflateRect(&f, -1, -1);
            FrameRect(dc, &f, user_sys_brush(COLOR_HIGHLIGHT));
        }
    }
    RECT t = { box->left + 12, box->bottom - 36, box->right - 12, box->bottom - 12 };
    user_edge95(dc, &t, EDGE95_FIELD);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, GetSysColor(COLOR_BTNTEXT));
    user_draw_text(dc, list[sel]->text ? list[sel]->text : "", -1, &t,
                   DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
}

/* Alt+Tab, as the fast switching of Windows 3.1: while Alt is held, every
 * Tab (Shift+Tab back) shows the next window's name in a box; releasing
 * Alt switches to it, restoring it if it is minimized; Esc cancels. The
 * list has the unowned windows, also one disabled by its modal dialog:
 * switching to it activates the dialog. */
static void alt_tab(wwnd *from)
{
    wwnd *list[32];
    int n = 0;
    for (wwnd *t = U.desktop->child; t && n < 32; t = t->next)
        if (user_task_window(t))
            list[n++] = t;
    if (n < 2 && !(n && U.look95))
        return;
    int cur = U.look95 ? -1 : 0;         /* -1: the desktop or the taskbar active */
    wwnd *active = user_root_owner(U.active);
    for (int i = 0; i < n; i++)
        if (list[i] == active)
            cur = i;
    int sel = (cur + 1) % n;
    if (GetKeyState(VK_SHIFT) < 0)
        sel = cur < 0 ? n - 1 : (cur + n - 1) % n;

    int sw = win_sys.screen.width, sh = win_sys.screen.height;
    int bw = sw * 3 / 5, bh = UM_ICON + 24;
    int cols = n < 7 ? n : 7;
    if (U.look95) {
        bw = (cols < 5 ? 5 : cols) * 44 + 24;
        bh = (n + cols - 1) / cols * 44 + 24 + 32;
    }
    RECT box = { (sw - bw) / 2, (sh - bh) / 2, (sw + bw) / 2, (sh + bh) / 2 };
    HDC dc = CreateDC("DISPLAY", NULL, NULL, NULL);
    if (U.look95)
        switch_box95(dc, &box, list, n, sel, cols);
    else
        switch_box(dc, &box, list[sel]);
    int cancel = 0;
    for (;;) {
        MSG m;
        POINT pt;
        if (!track_msg(from, &m, &pt)) {
            if (GetKeyState(VK_MENU) >= 0)          /* Alt already up */
                break;
            continue;
        }
        if ((m.message == WM_KEYUP || m.message == WM_SYSKEYUP) && m.wParam == VK_MENU)
            break;
        if (m.message != WM_KEYDOWN && m.message != WM_SYSKEYDOWN)
            continue;
        if (m.wParam == VK_ESCAPE) {
            cancel = 1;
            break;
        }
        if (m.wParam == VK_TAB) {
            sel = GetKeyState(VK_SHIFT) < 0 ? (sel + n - 1) % n : (sel + 1) % n;
            if (U.look95)
                switch_box95(dc, &box, list, n, sel, cols);
            else
                switch_box(dc, &box, list[sel]);
        }
    }
    DeleteDC(dc);
    wrgn g;
    wrgn_init(&g);
    wrgn_set_rect(&g, &box);
    user_invalidate_screen(&g);
    wrgn_free(&g);
    if (!cancel)
        user_switch_to(list[sel]);
}

void user_alt_tab(wwnd *w)
{
    if (!GetSysModalWindow())           /* a system-modal window: none */
        alt_tab(w);
}

void user_syscommand(wwnd *w, UINT cmd, int x, int y)
{
    if (user_hook(WH_CBT, HCBT_SYSCOMMAND, (WPARAM)cmd, MAKELPARAM(x, y)) || !IsWindow(w->h))
        return;                         /* the CBT hook refused it */
    switch (cmd & 0xFFF0) {
    case SC_MOVE:
        move_size_loop(w, 0, 0, !(cmd & 0x0F));
        break;
    case SC_SIZE:
        move_size_loop(w, cmd & 0x0F ? (int)(cmd & 0x0F) - 1 + HTLEFT : 0, 1, !(cmd & 0x0F));
        break;
    case SC_MINIMIZE:
        ShowWindow(w->h, SW_MINIMIZE);
        break;
    case SC_MAXIMIZE:
        ShowWindow(w->h, SW_SHOWMAXIMIZED);
        break;
    case SC_RESTORE:
        if ((w->style & WS_MINIMIZE) && !SendMessage(w->h, WM_QUERYOPEN, 0, 0))
            break;
        ShowWindow(w->h, SW_RESTORE);
        break;
    case SC_CLOSE:
        SendMessage(w->h, WM_CLOSE, 0, 0);
        break;
    case SC_KEYMENU:
        user_menu_key(w, (int)(unsigned char)x);
        break;
    case SC_NEXTWINDOW: {
        /* the bottom-most other application comes to the front */
        wwnd *pick = NULL, *active = user_root_owner(U.active);
        for (wwnd *t = U.desktop->child; t; t = t->next)
            if (t != active && user_task_window(t))
                pick = t;
        if (pick)
            user_switch_to(pick);
        break;
    }
    case SC_TASKLIST: {
        /* the Task List: the one already open, or SYSTEM.INI [boot]
         * taskman.exe (TASKMAN.EXE) started */
        win_trace_dump();               /* SYSTEM.INI [debug] trace=1 */
        if (GetSysModalWindow())        /* no switching from it */
            break;
        HWND tl = FindWindow(NULL, "Task List");
        if (tl && IsWindowVisible(tl)) {
            SetActiveWindow(tl);
            break;
        }
        char prog[80];
        GetPrivateProfileString("boot", "taskman.exe", "TASKMAN.EXE", prog, sizeof(prog), "SYSTEM.INI");
        if (WinExec(prog, SW_SHOWNORMAL) < 32)
            MessageBeep(0);
        break;
    }
    default:
        break;
    }
}

/* ---------------------------------------------------------------- SCROLLBAR control */

void user_scroll_ctl_track(wwnd *w, int x, int y) { scroll_track(w, SB_CTL, x, y); }

LRESULT CALLBACK user_scrollbar_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    wwnd *w = user_wnd(h);
    switch (msg) {
    case WM_CREATE: {
        w->vs.min = 0;
        w->vs.max = 100;
        w->vs.pos = 0;
        /* SBS_TOPALIGN/LEFTALIGN, SBS_BOTTOMALIGN/RIGHTALIGN: the standard
         * thickness at that edge of the rectangle given, as Windows makes it */
        const CREATESTRUCT *cs = (const CREATESTRUCT *)lp;
        DWORD align = (DWORD)cs->style & (SBS_TOPALIGN | SBS_BOTTOMALIGN);
        if (align) {
            int x = cs->x, y = cs->y, cx = cs->cx, cy = cs->cy;
            if (cs->style & SBS_VERT) {
                int t = GetSystemMetrics(SM_CXVSCROLL);
                if (align & SBS_RIGHTALIGN)
                    x += cx - t;
                cx = t;
            } else {
                int t = GetSystemMetrics(SM_CYHSCROLL);
                if (align & SBS_BOTTOMALIGN)
                    y += cy - t;
                cy = t;
            }
            MoveWindow(h, x, y, cx, cy, FALSE);
        }
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(h, &ps);
        EndPaint(h, &ps);
        HDC dc = user_get_dc(w, 1, NULL);
        draw_scrollbar(dc, w, SB_CTL, 0);
        ReleaseDC(h, dc);
        return 0;
    }
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK: {
        POINT p = { (int16_t)LOWORD(lp), (int16_t)HIWORD(lp) };
        ClientToScreen(h, &p);
        if (w->style & WS_TABSTOP)
            SetFocus(h);                /* the keys are its then */
        scroll_track(w, SB_CTL, p.x, p.y);
        return 0;
    }
    case WM_GETDLGCODE:
        return DLGC_WANTARROWS;
    case WM_KEYDOWN: {                  /* the keys as the arrows and the trough */
        int code;
        switch (wp) {
        case VK_LEFT: case VK_UP: code = SB_LINEUP; break;
        case VK_RIGHT: case VK_DOWN: code = SB_LINEDOWN; break;
        case VK_PRIOR: code = SB_PAGEUP; break;
        case VK_NEXT: code = SB_PAGEDOWN; break;
        case VK_HOME: code = SB_TOP; break;
        case VK_END: code = SB_BOTTOM; break;
        default: return 0;
        }
        HWND to = w->parent ? w->parent->h : h;
        UINT m = (w->style & SBS_VERT) ? WM_VSCROLL : WM_HSCROLL;
        SendMessage(to, m, (WPARAM)code, MAKELPARAM(0, h));
        SendMessage(to, m, SB_ENDSCROLL, MAKELPARAM(0, h));
        return 0;
    }
    }
    return DefWindowProc(h, msg, wp, lp);
}

/* ---------------------------------------------------------------- the system's bitmaps */

/* LoadBitmap(NULL, OBM_...): the scroll bars' arrows (pressed: D,
 * inactive: I), the caption's buttons, the size box, the combo box's and
 * the menus' arrows, the check mark and boxes, drawn as the frames draw
 * them, of their sizes; 0 for none of them */
HBITMAP user_obm_bitmap(int id)
{
    int cx, cy, dir = -1, pressed = 0, gray = 0, box = 1;
    int sbx = GetSystemMetrics(SM_CXVSCROLL), sby = GetSystemMetrics(SM_CYHSCROLL);
    int bx = GetSystemMetrics(SM_CXSIZE), by = GetSystemMetrics(SM_CYSIZE);
    switch (id) {                       /* Windows 2.x's: as 3.x's */
    case OBM_OLD_CLOSE: id = OBM_CLOSE; break;
    case OBM_OLD_UPARROW: id = OBM_UPARROW; break;
    case OBM_OLD_DNARROW: id = OBM_DNARROW; break;
    case OBM_OLD_RGARROW: id = OBM_RGARROW; break;
    case OBM_OLD_LFARROW: id = OBM_LFARROW; break;
    case OBM_OLD_REDUCE: id = OBM_REDUCE; break;
    case OBM_OLD_ZOOM: id = OBM_ZOOM; break;
    case OBM_OLD_RESTORE: id = OBM_RESTORE; break;
    }
    switch (id) {
    case OBM_UPARROW: case OBM_UPARROWD: case OBM_UPARROWI: dir = 0; cx = sbx; cy = sbx; break;
    case OBM_DNARROW: case OBM_DNARROWD: case OBM_DNARROWI: dir = 1; cx = sbx; cy = sbx; break;
    case OBM_LFARROW: case OBM_LFARROWD: case OBM_LFARROWI: dir = 2; cx = sby; cy = sby; break;
    case OBM_RGARROW: case OBM_RGARROWD: case OBM_RGARROWI: dir = 3; cx = sby; cy = sby; break;
    case OBM_COMBO: dir = 1; cx = sbx; cy = sbx; break;
    case OBM_MNARROW: dir = 3; cx = 8; cy = 16; box = 0; break;
    case OBM_REDUCE: case OBM_REDUCED: dir = 1; cx = bx; cy = by; break;
    case OBM_ZOOM: case OBM_ZOOMD: dir = 0; cx = bx; cy = by; break;
    case OBM_RESTORE: case OBM_RESTORED: dir = 4; cx = bx; cy = by; break;
    case OBM_CLOSE: dir = 5; cx = 2 * bx; cy = by; box = 0; break;
    case OBM_SIZE: case OBM_BTSIZE: cx = sbx; cy = sby; break;
    case OBM_CHECK: dir = 6; cx = 13; cy = 13; box = 0; break;
    case OBM_CHECKBOXES: dir = 7; cx = 4 * 13; cy = 3 * 13; box = 0; break;
    case OBM_BTNCORNERS: cx = 5; cy = 5; box = 0; break;
    default: return 0;
    }
    pressed = id == OBM_UPARROWD || id == OBM_DNARROWD || id == OBM_LFARROWD ||
              id == OBM_RGARROWD || id == OBM_REDUCED || id == OBM_ZOOMD || id == OBM_RESTORED;
    gray = id == OBM_UPARROWI || id == OBM_DNARROWI || id == OBM_LFARROWI || id == OBM_RGARROWI;
    HDC screen = GetDC(0);
    HDC dc = CreateCompatibleDC(screen);
    HBITMAP b = CreateCompatibleBitmap(screen, cx, cy);
    ReleaseDC(0, screen);
    if (!dc || !b) {
        if (b)
            DeleteObject(b);
        if (dc)
            DeleteDC(dc);
        return 0;
    }
    HGDIOBJ old = SelectObject(dc, b);
    RECT r = { 0, 0, cx, cy };
    COLORREF ink = gray ? GetSysColor(COLOR_GRAYTEXT) : GetSysColor(COLOR_BTNTEXT);
    if (box)
        draw_button_box(dc, &r, pressed);
    else
        FillRect(dc, &r, user_sys_brush(dir == 5 ? COLOR_BTNFACE : COLOR_WINDOW));
    if (pressed)
        OffsetRect(&r, 1, 1);
    if (dir >= 0 && dir <= 3) {
        user_draw_arrow(dc, &r, dir, ink);
    } else if (dir == 4) {                  /* restore: up over down */
        RECT up = r, dn = r;
        up.bottom = (r.top + r.bottom) / 2 + 1;
        dn.top = (r.top + r.bottom) / 2 - 1;
        user_draw_arrow(dc, &up, 0, ink);
        user_draw_arrow(dc, &dn, 1, ink);
    } else if (dir == 5) {                  /* the system menu's boxes */
        for (int i = 0; i < 2; i++) {
            RECT bar = { i * bx + bx / 4, by / 2 - 1, i * bx + bx - bx / 4, by / 2 + 2 };
            FillRect(dc, &bar, user_sys_brush(COLOR_BTNTEXT));
        }
    } else if (dir == 6 || dir == 7) {      /* a check mark; the boxes' grid */
        int n = dir == 6 ? 1 : 4, m = dir == 6 ? 1 : 3;
        for (int j = 0; j < m; j++)
            for (int i = 0; i < n; i++) {
                RECT c = { i * 13, j * 13, i * 13 + 13, j * 13 + 13 };
                if (dir == 7)
                    FrameRect(dc, &c, user_sys_brush(COLOR_WINDOWFRAME));
                if (dir == 6 || (i & 1)) {
                    for (int k = 0; k < 3; k++) {
                        RECT t = { c.left + 3 + k, c.top + 6 + k, c.left + 4 + k, c.top + 8 + k };
                        FillRect(dc, &t, user_sys_brush(COLOR_BTNTEXT));
                    }
                    for (int k = 0; k < 5; k++) {
                        RECT t = { c.left + 6 + k, c.top + 7 - k, c.left + 7 + k, c.top + 9 - k };
                        FillRect(dc, &t, user_sys_brush(COLOR_BTNTEXT));
                    }
                }
            }
    }
    SelectObject(dc, old);
    DeleteDC(dc);
    return b;
}
