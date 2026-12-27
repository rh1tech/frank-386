/*
 * ctl_edit.c - EDIT window class: single and multi-line text editing.
 *
 * Text is one buffer with CR LF line breaks, as in Windows. Multi-line
 * controls without ES_AUTOHSCROLL wrap at the right edge, with it they
 * scroll sideways; line starts are recomputed after each change. Tabs stop
 * every 8 average characters or where EM_SETTABSTOPS says; ES_CENTER and
 * ES_RIGHT place wrapped lines; EM_SETRECT gives the text a rectangle of its
 * own until the next WM_SIZE. Cut, copy and paste go through the clipboard;
 * one step of undo (a run of typing is one step), undo again redoes. The
 * same is in its own menu: the Menu key, the right button in the 95 look.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include <string.h>
#include "user.h"

void *user_ctl_data(HWND h);
void  user_ctl_set_data(HWND h, void *p);

#define MARGIN 2

typedef struct {
    char *text;
    int   len, cap, limit;
    int   anchor, caret;        /* selection = [min, max) */
    int   xscroll;              /* single line: pixels scrolled */
    int   top;                  /* multi line: first visible line */
    int  *lines;                /* line start offsets */
    int   nlines, lines_cap;
    int   modified, focus, tracking;
    char  pwchar;
    int   lh;                   /* line height */
    int   goal_x;               /* column memory for up/down */
    int   maxw;                 /* widest line (multi line, no wrap) */
    short cw[256];              /* character widths of the font */
    int   tabw, cw_ok;
    char *u_text;               /* undo: the text before the last change */
    int   u_len, u_caret, u_anchor, u_valid;
    int   u_group, op_typing;   /* typing goes into one undo step */
    int  *tabs, ntabs;          /* EM_SETTABSTOPS', pixels */
    RECT  fmt;                  /* EM_SETRECT's, empty: the client's */
    int   lm, rm;               /* EM_SETMARGINS', more than MARGIN */
    int   fmtlines;             /* EM_FMTLINES: soft line breaks given out */
} wedit;

#define TRACK_TIMER 0x7c02

static DWORD estyle(HWND h) { return (DWORD)GetWindowLong(h, GWL_STYLE); }
static int multi(HWND h) { return (estyle(h) & ES_MULTILINE) != 0; }

static void notify(HWND h, int code)
{
    wwnd *w = user_wnd(h);
    if (w && w->parent && w->parent != U.desktop)
        SendMessage(w->parent->h, WM_COMMAND, w->id, MAKELPARAM(h, code));
}

static int smin(wedit *e) { return e->anchor < e->caret ? e->anchor : e->caret; }
static int smax(wedit *e) { return e->anchor > e->caret ? e->anchor : e->caret; }

static void text_rect(HWND h, RECT *r)
{
    const wedit *e = (const wedit *)user_ctl_data(h);
    if (e && !IsRectEmpty(&e->fmt)) {
        *r = e->fmt;
        return;
    }
    GetClientRect(h, r);
    InflateRect(r, -MARGIN, 0);
    if (e) {
        r->left += e->lm;
        r->right -= e->rm;
    }
}

static HDC edit_dc(HWND h)
{
    HDC dc = GetDC(h);
    SelectObject(dc, user_ctl_font(h));
    return dc;
}

static void measure(HWND h, wedit *e)
{
    HDC dc = edit_dc(h);
    for (int c = 0; c < 256; c++) {
        char ch = (char)c;
        SIZE sz;
        GetTextExtentPoint(dc, &ch, 1, &sz);
        e->cw[c] = (short)sz.cx;
    }
    TEXTMETRIC tm;
    GetTextMetrics(dc, &tm);
    ReleaseDC(h, dc);
    e->lh = tm.tmHeight > 0 ? tm.tmHeight : 16;
    e->tabw = 8 * (tm.tmAveCharWidth > 0 ? tm.tmAveCharWidth : 8);
    e->cw['\t'] = 0;
    e->cw_ok = 1;
}

/* advance of character c at x pixels from the line start */
static int adv(wedit *e, unsigned char c, int x)
{
    if (e->pwchar)
        return e->cw[(unsigned char)e->pwchar];
    if (c == '\t') {
        for (int i = 0; e->ntabs > 1 && i < e->ntabs; i++)
            if (e->tabs[i] > x)
                return e->tabs[i] - x;
        int every = e->ntabs == 1 ? e->tabs[0] : e->tabw;
        return every - x % every;
    }
    return e->cw[c];
}

/* width of n characters from a line start */
static int width_of(HDC dc, wedit *e, const char *s, int n)
{
    (void)dc;
    int x = 0;
    for (int i = 0; i < n; i++)
        x += adv(e, (unsigned char)s[i], x);
    return x;
}

/* ---------------------------------------------------------------- lines */

static void push_line(wedit *e, int start)
{
    if (e->nlines == e->lines_cap) {
        int nc = e->lines_cap ? e->lines_cap * 2 : 16;
        int *n = (int *)win_realloc(e->lines, sizeof(int) * (size_t)nc);
        if (!n)
            return;
        e->lines = n;
        e->lines_cap = nc;
    }
    e->lines[e->nlines++] = start;
}

static void relayout(HWND h, wedit *e)
{
    e->nlines = 0;
    if (!multi(h)) {
        push_line(e, 0);
        return;
    }
    int wrap = !(estyle(h) & ES_AUTOHSCROLL);
    e->maxw = 0;
    RECT tr;
    text_rect(h, &tr);
    int width = tr.right - tr.left;
    HDC dc = edit_dc(h);
    int i = 0;
    push_line(e, 0);
    while (i < e->len) {
        int start = e->lines[e->nlines - 1];
        int end = i;
        while (end < e->len && e->text[end] != '\r' && e->text[end] != '\n')
            end++;
        if (wrap && width > 8 && width_of(dc, e, e->text + start, end - start) > width) {
            /* break at the last space that fits, or inside the word */
            int brk = -1;
            for (int k = start; k < end; k++) {
                if (e->text[k] == ' ') {
                    if (width_of(dc, e, e->text + start, k + 1 - start) <= width + 8)
                        brk = k + 1;
                    else
                        break;
                }
            }
            if (brk <= start) {
                brk = start + 1;
                while (brk < end && width_of(dc, e, e->text + start, brk + 1 - start) <= width)
                    brk++;
            }
            push_line(e, brk);
            i = brk;
            continue;
        }
        if (!wrap) {
            int lw = width_of(dc, e, e->text + start, end - start);
            if (lw > e->maxw)
                e->maxw = lw;
        }
        i = end;
        if (i < e->len && e->text[i] == '\r') i++;
        if (i < e->len && e->text[i] == '\n') i++;
        if (i > end)
            push_line(e, i);
        else
            break;
    }
    ReleaseDC(h, dc);
}

static int line_of(wedit *e, int pos)
{
    int l = 0;
    while (l + 1 < e->nlines && e->lines[l + 1] <= pos)
        l++;
    return l;
}

/* end of line l, without the line break */
static int line_end(wedit *e, int l)
{
    int end = l + 1 < e->nlines ? e->lines[l + 1] : e->len;
    while (end > e->lines[l] && (e->text[end - 1] == '\n' || e->text[end - 1] == '\r'))
        end--;
    return end;
}

static int visible_lines(HWND h, wedit *e)
{
    RECT r;
    text_rect(h, &r);
    int n = (r.bottom - r.top) / e->lh;
    return n > 0 ? n : 1;
}

/* ---------------------------------------------------------------- positions */

/* where line l begins in tr: ES_CENTER, ES_RIGHT in multi-line controls that wrap */
static int line_left(HWND h, wedit *e, const RECT *tr, int l)
{
    DWORD st = estyle(h);
    if (!(st & ES_MULTILINE) || !(st & (ES_CENTER | ES_RIGHT)) || (st & ES_AUTOHSCROLL))
        return tr->left;
    int s = e->lines[l], end = line_end(e, l);
    while (end > s && e->text[end - 1] == ' ')
        end--;
    int room = tr->right - tr->left - width_of(0, e, e->text + s, end - s);
    return tr->left + (room <= 0 ? 0 : st & ES_RIGHT ? room : room / 2);
}

static void pos_to_xy(HWND h, HDC dc, wedit *e, int pos, int *x, int *y)
{
    RECT tr;
    text_rect(h, &tr);
    int l = line_of(e, pos);
    int s = e->lines[l];
    *x = line_left(h, e, &tr, l) + width_of(dc, e, e->text + s, pos - s) - e->xscroll;
    *y = multi(h) ? tr.top + (l - e->top) * e->lh : (tr.bottom - tr.top - e->lh) / 2;
    if (!multi(h) && *y < 0)
        *y = 0;
}

static int xy_to_pos(HWND h, wedit *e, int x, int y)
{
    RECT tr;
    text_rect(h, &tr);
    y -= tr.top;
    int l = multi(h) ? e->top + (y < 0 ? -1 : y / e->lh) : 0;
    if (l < 0) l = 0;
    if (l >= e->nlines) l = e->nlines - 1;
    int s = e->lines[l], end = line_end(e, l);
    int px = x - line_left(h, e, &tr, l) + e->xscroll;
    int pos = s, acc = 0;
    while (pos < end) {
        int cw = adv(e, (unsigned char)e->text[pos], acc);
        if (acc + cw / 2 > px)
            break;
        acc += cw;
        pos++;
    }
    return pos;
}

/* ---------------------------------------------------------------- painting */

static void paint(HWND h, HDC dc, wedit *e)
{
    RECT rc;
    GetClientRect(h, &rc);
    HBRUSH bg = user_ctl_color(h, dc, CTLCOLOR_EDIT);
    COLORREF fg = GetTextColor(dc), bk = GetBkColor(dc);
    FillRect(dc, &rc, bg);
    SelectObject(dc, user_ctl_font(h));
    SetBkMode(dc, OPAQUE);
    int s0 = smin(e), s1 = smax(e);
    int show_sel = e->focus || (estyle(h) & ES_NOHIDESEL);
    int first = multi(h) ? e->top : 0;
    int last = multi(h) ? e->top + visible_lines(h, e) : 0;
    if (!IsWindowEnabled(h))
        fg = GetSysColor(COLOR_GRAYTEXT);
    int own = e->lm || e->rm || !IsRectEmpty(&e->fmt);
    if (own) {                          /* the text within its rectangle */
        RECT t;
        text_rect(h, &t);
        SaveDC(dc);
        IntersectClipRect(dc, t.left, t.top, t.right, t.bottom);
    }
    for (int l = first; l <= last && l < e->nlines; l++) {
        int s = e->lines[l], end = line_end(e, l);
        int x, y;
        pos_to_xy(h, dc, e, s, &x, &y);
        /* up to three runs: before, selected, after */
        int cuts[4] = { s, s, end, end };
        if (show_sel && s1 > s0) {
            cuts[1] = s0 < s ? s : (s0 > end ? end : s0);
            cuts[2] = s1 < s ? s : (s1 > end ? end : s1);
        } else {
            cuts[1] = cuts[2] = end;
        }
        for (int k = 0; k < 3; k++) {
            int a = cuts[k], b = cuts[k + 1];
            if (b <= a)
                continue;
            int sel = k == 1;
            SetTextColor(dc, sel ? GetSysColor(COLOR_HIGHLIGHTTEXT) : fg);
            SetBkColor(dc, sel ? GetSysColor(COLOR_HIGHLIGHT) : bk);
            int xa = x + width_of(dc, e, e->text + s, a - s);
            if (e->pwchar) {
                char stars[64];
                memset(stars, e->pwchar, sizeof(stars));
                for (int n; b > a && xa < rc.right; a += n) {
                    n = b - a > (int)sizeof(stars) ? (int)sizeof(stars) : b - a;
                    TextOut(dc, xa, y, stars, n);
                    xa += n * e->cw[(unsigned char)e->pwchar];
                }
                continue;
            }
            /* pieces between tabs; a tab is filled with the background */
            int lx = xa - x;            /* from the line start */
            for (int p = a; p < b;) {
                int q = p;
                while (q < b && e->text[q] != '\t')
                    q++;
                if (q > p) {
                    TextOut(dc, x + lx, y, e->text + p, q - p);
                    lx += width_of(dc, e, e->text + p, q - p);
                }
                if (q < b) {
                    int tw = adv(e, '\t', lx);
                    RECT tr = { x + lx, y, x + lx + tw, y + e->lh };
                    ExtTextOut(dc, x + lx, y, ETO_OPAQUE, &tr, "", 0, NULL);
                    lx += tw;
                    q++;
                }
                p = q;
            }
        }
    }
    if (own)
        RestoreDC(dc, -1);
}

static void redraw(HWND h)
{
    wedit *e = (wedit *)user_ctl_data(h);
    if (!e || !IsWindowVisible(h))
        return;
    HideCaret(h);
    HDC dc = GetDC(h);
    paint(h, dc, e);
    ReleaseDC(h, dc);
    ShowCaret(h);
}

static int hscroll_max(HWND h, wedit *e)
{
    RECT tr;
    text_rect(h, &tr);
    int m = e->maxw + 8 - (tr.right - tr.left);
    return m > 0 ? m : 0;
}

static void update_scrollbar(HWND h, wedit *e)
{
    if (!multi(h))
        return;
    if (estyle(h) & WS_VSCROLL) {
        int maxtop = e->nlines - visible_lines(h, e);
        if (maxtop < 0) maxtop = 0;
        SetScrollRange(h, SB_VERT, 0, maxtop > 0 ? maxtop : 1, FALSE);
        SetScrollPos(h, SB_VERT, e->top, TRUE);
    }
    if (estyle(h) & WS_HSCROLL) {
        int m = hscroll_max(h, e);
        SetScrollRange(h, SB_HORZ, 0, m > 0 ? m : 1, FALSE);
        SetScrollPos(h, SB_HORZ, e->xscroll, TRUE);
    }
}

/* Keep the caret visible; returns 1 if the view moved. */
static int scroll_to_caret(HWND h, wedit *e)
{
    int moved = 0;
    int s = 0;
    if (multi(h)) {
        int l = line_of(e, e->caret), vis = visible_lines(h, e);
        if (l < e->top) { e->top = l; moved = 1; }
        if (l >= e->top + vis) { e->top = l - vis + 1; moved = 1; }
        s = e->lines[l];
        if (!(estyle(h) & ES_AUTOHSCROLL)) {
            if (e->xscroll) { e->xscroll = 0; moved = 1; }
            if (moved)
                update_scrollbar(h, e);
            return moved;
        }
    }
    RECT tr;
    text_rect(h, &tr);
    int x = width_of(0, e, e->text + s, e->caret - s);
    int w = tr.right - tr.left;
    int old = e->xscroll;
    if (x - e->xscroll < 0) e->xscroll = x - w / 4;
    if (x - e->xscroll > w - 1) e->xscroll = x - w + w / 4;
    if (e->xscroll < 0) e->xscroll = 0;
    if (e->xscroll != old)
        moved = 1;
    if (moved)
        update_scrollbar(h, e);
    return moved;
}

static void place_caret(HWND h, wedit *e)
{
    if (!e->focus)
        return;
    HDC dc = edit_dc(h);
    int x, y;
    pos_to_xy(h, dc, e, e->caret, &x, &y);
    ReleaseDC(h, dc);
    SetCaretPos(x, y);
}

static void after_move(HWND h, wedit *e, int full)
{
    if (scroll_to_caret(h, e))
        full = 1;
    (void)full;
    redraw(h);
    place_caret(h, e);
}

/* ---------------------------------------------------------------- editing */

static int ensure_cap(wedit *e, int n)
{
    if (n + 1 <= e->cap)
        return 1;
    int nc = e->cap ? e->cap : 64;
    while (nc < n + 1)
        nc *= 2;
    char *t = (char *)win_realloc(e->text, (size_t)nc);
    if (!t)
        return 0;
    e->text = t;
    e->cap = nc;
    return 1;
}

/* keep the text as it is now for EM_UNDO */
static void snapshot(wedit *e)
{
    char *t = (char *)win_realloc(e->u_text, (size_t)e->len + 1);
    if (!t) {
        e->u_valid = 0;
        return;
    }
    memcpy(t, e->text, (size_t)e->len + 1);
    e->u_text = t;
    e->u_len = e->len;
    e->u_caret = e->caret;
    e->u_anchor = e->anchor;
    e->u_valid = 1;
}

/* Replace the selection with s (n bytes); single-line drops line breaks. */
static int replace_sel(HWND h, wedit *e, const char *s, int n)
{
    int one = !multi(h);
    if (one) {
        int k = 0;
        for (int i = 0; i < n; i++)
            k += s[i] != '\r' && s[i] != '\n';
        n = k;
    }
    DWORD st = estyle(h);
    int a = smin(e), b = smax(e);
    int nl = e->len - (b - a) + n;
    if (nl > e->limit) {
        n -= nl - e->limit;
        if (n < 0) n = 0;
        nl = e->len - (b - a) + n;
        if (e->op_typing)               /* a key's that finds no room */
            MessageBeep(0);
        notify(h, EN_MAXTEXT);
    }
    if (!ensure_cap(e, nl))
        return 0;
    if (!(e->op_typing && e->u_group))
        snapshot(e);
    e->u_group = e->op_typing;
    e->op_typing = 0;
    memmove(e->text + a + n, e->text + b, (size_t)(e->len - b));
    for (int i = 0; i < n; s++) {
        char c = *s;
        if (one && (c == '\r' || c == '\n'))
            continue;
        if (st & ES_UPPERCASE) c = (char)(uintptr_t)AnsiUpper((LPSTR)(uintptr_t)(unsigned char)c);
        if (st & ES_LOWERCASE) c = (char)(uintptr_t)AnsiLower((LPSTR)(uintptr_t)(unsigned char)c);
        e->text[a + i++] = c;
    }
    e->len = nl;
    e->text[e->len] = 0;
    e->anchor = e->caret = a + n;
    e->modified = 1;
    relayout(h, e);
    update_scrollbar(h, e);
    return 1;
}

static void changed(HWND h, wedit *e)
{
    notify(h, EN_UPDATE);
    after_move(h, e, 1);
    notify(h, EN_CHANGE);
}

static void set_text(HWND h, wedit *e, const char *s)
{
    e->anchor = 0;
    e->caret = e->len;
    e->xscroll = 0;
    e->top = 0;
    replace_sel(h, e, s ? s : "", s ? lstrlen(s) : 0);
    e->anchor = e->caret = 0;
    e->modified = 0;
    e->u_valid = 0;                 /* new text: nothing to undo */
    scroll_to_caret(h, e);
}

/* undo: swap the text with the one kept (so undo again redoes) */
static int undo(HWND h, wedit *e)
{
    if (!e->u_valid || (estyle(h) & ES_READONLY))
        return FALSE;
    char *t = e->u_text;
    int len = e->u_len, caret = e->u_caret, anchor = e->u_anchor;
    e->u_text = e->text;
    e->u_len = e->len;
    e->u_caret = e->caret;
    e->u_anchor = e->anchor;
    e->text = t;
    e->len = len;
    e->cap = len + 1;               /* snapshot() sized it exactly */
    e->caret = caret > len ? len : caret;
    e->anchor = anchor > len ? len : anchor;
    e->u_group = 0;
    e->modified = 1;
    relayout(h, e);
    update_scrollbar(h, e);
    changed(h, e);
    return TRUE;
}

static void copy_sel(HWND h, wedit *e)
{
    int a = smin(e), b = smax(e);
    if (b > a && !e->pwchar)
        user_clipboard_put_text(h, e->text + a, b - a);
}

static void paste(HWND h, wedit *e)
{
    if (estyle(h) & ES_READONLY)
        return;
    char *t = user_clipboard_get_text(h);
    if (!t)
        return;
    replace_sel(h, e, t, lstrlen(t));
    win_free(t);
    changed(h, e);
}

static void cut(HWND h, wedit *e)
{
    if ((estyle(h) & ES_READONLY) || smin(e) == smax(e))
        return;
    copy_sel(h, e);
    replace_sel(h, e, "", 0);
    changed(h, e);
}

static int is_word(char c) { return c != ' ' && c != '\t' && c != '\r' && c != '\n'; }

static void key_down(HWND h, wedit *e, int vk)
{
    int shift = GetKeyState(VK_SHIFT) < 0;
    int ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    int ro = (estyle(h) & ES_READONLY) != 0;
    int p = e->caret, l = line_of(e, p);
    int keep_goal = 0;
    switch (vk) {
    case VK_LEFT:
        if (!shift && smin(e) != smax(e)) p = smin(e);
        else if (p > 0) {
            p--;
            if (p > 0 && e->text[p] == '\n' && e->text[p - 1] == '\r') p--;
            if (ctrl) while (p > 0 && !(is_word(e->text[p]) && !is_word(e->text[p - 1]))) p--;
        }
        break;
    case VK_RIGHT:
        if (!shift && smin(e) != smax(e)) p = smax(e);
        else if (p < e->len) {
            if (e->text[p] == '\r' && p + 1 < e->len && e->text[p + 1] == '\n') p++;
            p++;
            if (ctrl) while (p < e->len && !(is_word(e->text[p]) && !is_word(e->text[p - 1]))) p++;
        }
        break;
    case VK_HOME:
        p = ctrl ? 0 : e->lines[l];
        break;
    case VK_END:
        p = ctrl ? e->len : line_end(e, l);
        break;
    case VK_UP: case VK_DOWN: case VK_PRIOR: case VK_NEXT: {
        if (!multi(h))
            return;
        HDC dc = edit_dc(h);
        int x, y;
        pos_to_xy(h, dc, e, p, &x, &y);
        ReleaseDC(h, dc);
        if (e->goal_x < 0)
            e->goal_x = x;
        int step = (vk == VK_UP || vk == VK_DOWN) ? 1 : visible_lines(h, e);
        int nl = (vk == VK_UP || vk == VK_PRIOR) ? l - step : l + step;
        if (nl < 0) nl = 0;
        if (nl >= e->nlines) nl = e->nlines - 1;
        if (vk == VK_PRIOR || vk == VK_NEXT) {
            e->top += nl - l;
            if (e->top < 0) e->top = 0;
        }
        p = xy_to_pos(h, e, e->goal_x, (nl - e->top) * e->lh);
        keep_goal = 1;
        break;
    }
    case VK_DELETE:
        if (ro)
            return;
        if (shift && smin(e) != smax(e)) {
            copy_sel(h, e);
        } else if (smin(e) == smax(e)) {
            if (p >= e->len)
                return;
            e->anchor = p;
            e->caret = p + ((e->text[p] == '\r' && p + 1 < e->len && e->text[p + 1] == '\n') ? 2 : 1);
        }
        replace_sel(h, e, "", 0);
        changed(h, e);
        return;
    case VK_INSERT:
        if (ctrl)
            copy_sel(h, e);
        else if (shift)
            paste(h, e);
        return;
    default:
        return;
    }
    if (!keep_goal)
        e->goal_x = -1;
    e->u_group = 0;
    e->caret = p;
    if (!shift)
        e->anchor = p;
    after_move(h, e, 0);
}

static void char_in(HWND h, wedit *e, unsigned char c)
{
    int ro = (estyle(h) & ES_READONLY) != 0;
    switch (c) {
    case 3:             /* ^C */
        copy_sel(h, e);
        return;
    case 24:            /* ^X */
        cut(h, e);
        return;
    case 22:            /* ^V */
        paste(h, e);
        return;
    case 26:            /* ^Z */
        undo(h, e);
        return;
    case 8:
        if (ro) return;
        if (smin(e) == smax(e)) {
            if (e->caret == 0)
                return;
            e->anchor = e->caret - 1;
            if (e->anchor > 0 && e->text[e->anchor] == '\n' && e->text[e->anchor - 1] == '\r')
                e->anchor--;
        }
        replace_sel(h, e, "", 0);
        changed(h, e);
        return;
    case 13:
    case 10:
        if (!multi(h) || ro)
            return;
        replace_sel(h, e, "\r\n", 2);
        changed(h, e);
        return;
    case 9:
        if (!multi(h) || ro)
            return;
        replace_sel(h, e, "\t", 1);
        changed(h, e);
        return;
    default:
        if (c < 32 || ro)
            return;
        {
            char s = (char)c;
            e->op_typing = 1;
            replace_sel(h, e, &s, 1);
        }
        e->goal_x = -1;
        changed(h, e);
        return;
    }
}

/* the text as WM_GETTEXT gives it, with CR CR LF where a line was wrapped
 * (EM_FMTLINES): up to max bytes with the NUL; its length. buf NULL: that */
static int get_text(wedit *e, char *buf, int max)
{
    int k = 0;
    for (int l = 0; l < (e->fmtlines ? e->nlines : 1); l++) {
        int a = e->fmtlines ? e->lines[l] : 0;
        int b = e->fmtlines && l + 1 < e->nlines ? e->lines[l + 1] : e->len;
        for (int i = a; i < b && (!buf || k + 1 < max); i++, k++)
            if (buf)
                buf[k] = e->text[i];
        if (e->fmtlines && l + 1 < e->nlines && (b == a || e->text[b - 1] != '\n'))
            for (int i = 0; i < 3 && (!buf || k + 1 < max); i++, k++)
                if (buf)
                    buf[k] = "\r\r\n"[i];
    }
    if (buf)
        buf[k] = 0;
    return k;
}

/* n tab stops in dialog units (quarters of a character); 0: as ever */
static int set_tabs(HWND h, wedit *e, int n, const void *units)
{
    if (!multi(h) || n < 0 || (n && !units))
        return FALSE;
    if (n) {
        int *t = (int *)win_realloc(e->tabs, sizeof(int) * (size_t)n);
        if (!t)
            return FALSE;
        memcpy(t, units, sizeof(int) * (size_t)n);
        for (int i = 0; i < n; i++)
            t[i] = t[i] * e->tabw / 32 > 0 ? t[i] * e->tabw / 32 : 1;
        e->tabs = t;
    }
    e->ntabs = n;
    relayout(h, e);
    return TRUE;
}

static void end_track(HWND h, wedit *e)
{
    if (!e->tracking)
        return;
    e->tracking = 0;
    KillTimer(h, TRACK_TIMER);
    if (GetCapture() == h)
        ReleaseCapture();
}

static void track(HWND h, wedit *e, int x, int y)
{
    int p = xy_to_pos(h, e, x, y);
    if (p != e->caret) {
        e->caret = p;
        after_move(h, e, 0);
    }
}

/* lines down (up), pixels right (left): the view alone */
static int scroll_by(HWND h, wedit *e, int lines, int dx)
{
    int old = e->top, oldx = e->xscroll, max = hscroll_max(h, e);
    e->top += lines;
    if (e->top > e->nlines - 1) e->top = e->nlines - 1;
    if (e->top < 0) e->top = 0;
    if (dx) {
        e->xscroll += dx;
        if (e->xscroll > max) e->xscroll = max;
        if (e->xscroll < 0) e->xscroll = 0;
    }
    if (e->top != old || e->xscroll != oldx) {
        update_scrollbar(h, e);
        redraw(h);
        place_caret(h, e);
    }
    return e->top - old;
}

/* Its own menu at a point of the screen; -1, -1: from the keyboard, below the
 * caret. The choice is a message, as from a program's Edit menu. */
static void context_menu(HWND h, wedit *e, int x, int y)
{
    static const struct { const char *text; WORD msg; } item[] = {
        { "&Undo", WM_UNDO }, { NULL, 0 }, { "Cu&t", WM_CUT }, { "&Copy", WM_COPY }, { "&Paste", WM_PASTE },
        { "&Delete", WM_CLEAR }, { NULL, 0 }, { "Select &All", EM_SETSEL }
    };
    const int ro = (estyle(h) & ES_READONLY) != 0, some = smin(e) != smax(e), seen = !e->pwchar;
    const HMENU m = CreatePopupMenu();
    if (!m)
        return;
    if (GetFocus() != h)
        SetFocus(h);
    for (int i = 0; i < (int)(sizeof(item) / sizeof(item[0])); i++) {
        const WORD id = item[i].msg;
        const int on = id == WM_UNDO ? e->u_valid && !ro : id == WM_CUT ? some && seen && !ro :
                       id == WM_COPY ? some && seen : id == WM_CLEAR ? some && !ro :
                       id == WM_PASTE ? !ro && IsClipboardFormatAvailable(CF_TEXT) : e->len > 0;
        AppendMenu(m, item[i].text ? on ? MF_STRING : MF_STRING | MF_GRAYED : MF_SEPARATOR, id, item[i].text);
    }
    if (x == -1 && y == -1) {
        RECT rc;
        POINT p;
        GetClientRect(h, &rc);
        pos_to_xy(h, 0, e, e->caret, &x, &y);
        p.x = x < rc.left ? rc.left : x > rc.right ? rc.right : x;
        p.y = y + e->lh < rc.top ? rc.top : y + e->lh > rc.bottom ? rc.bottom : y + e->lh;
        ClientToScreen(h, &p);
        x = p.x;
        y = p.y;
    }
    const UINT chosen = (UINT)TrackPopupMenu(m, TPM_RETURNCMD, x, y, 0, h, NULL);
    DestroyMenu(m);
    if (chosen && IsWindow(h))
        SendMessage(h, chosen, 0, chosen == EM_SETSEL ? MAKELPARAM(0, -1) : 0);
}

/* ---------------------------------------------------------------- window procedure */

LRESULT CALLBACK user_edit_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    wedit *e = (wedit *)user_ctl_data(h);
    switch (msg) {
    case WM_CREATE: {
        e = (wedit *)win_alloc(sizeof(*e));
        if (!e)
            return -1;
        user_ctl_set_data(h, e);
        e->limit = 30000;
        e->goal_x = -1;
        e->lh = 16;
        if (estyle(h) & ES_PASSWORD)
            e->pwchar = '*';
        measure(h, e);
        ensure_cap(e, 0);
        e->text[0] = 0;
        CREATESTRUCT *cs = (CREATESTRUCT *)(intptr_t)lp;
        set_text(h, e, cs ? cs->lpszName : "");
        return 0;
    }
    case WM_NCDESTROY:
        if (e) {
            win_free(e->text);
            win_free(e->lines);
            win_free(e->u_text);
            win_free(e->tabs);
            win_free(e);
        }
        user_ctl_set_data(h, NULL);
        RemoveProp(h, MAKEINTATOM(1));
        return 0;
    case WM_SIZE:
        if (e) {
            SetRectEmpty(&e->fmt);
            relayout(h, e);
            update_scrollbar(h, e);
        }
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        if (e)
            paint(h, dc, e);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_SETFONT:
        SetProp(h, MAKEINTATOM(1), (HANDLE)wp);
        if (e) {
            measure(h, e);
            relayout(h, e);
            if (lp)
                InvalidateRect(h, NULL, TRUE);
        }
        return 0;
    case WM_GETFONT:
        return GetProp(h, MAKEINTATOM(1));
    case WM_GETDLGCODE: {
        /* ES_WANTRETURN: Enter makes a new line instead of pressing the
         * default button; Tab and Esc still belong to the dialog */
        const MSG *m = (const MSG *)(intptr_t)lp;
        int ret = m && m->message == WM_KEYDOWN && m->wParam == VK_RETURN;
        return DLGC_WANTCHARS | DLGC_HASSETSEL | DLGC_WANTARROWS |
               (ret && multi(h) && (estyle(h) & ES_WANTRETURN) ? DLGC_WANTALLKEYS : 0);
    }
    case WM_SETFOCUS:
        if (!e)
            return 0;
        e->focus = 1;
        CreateCaret(h, 0, 1, e->lh);
        place_caret(h, e);
        ShowCaret(h);
        redraw(h);
        notify(h, EN_SETFOCUS);
        return 0;
    case WM_KILLFOCUS:
        if (!e)
            return 0;
        e->focus = 0;
        end_track(h, e);
        DestroyCaret();
        redraw(h);
        notify(h, EN_KILLFOCUS);
        return 0;
    case WM_ENABLE:
        InvalidateRect(h, NULL, TRUE);
        return 0;
    case WM_KEYDOWN:
        if (e)
            key_down(h, e, (int)wp);
        return 0;
    case WM_CHAR:
        if (e)
            char_in(h, e, (unsigned char)wp);
        return 0;
    case WM_LBUTTONDOWN:
        if (!e)
            return 0;
        if (GetFocus() != h)
            SetFocus(h);
        e->caret = xy_to_pos(h, e, (int16_t)LOWORD(lp), (int16_t)HIWORD(lp));
        if (!(wp & MK_SHIFT))
            e->anchor = e->caret;
        e->tracking = 1;
        e->goal_x = -1;
        e->u_group = 0;
        SetCapture(h);
        SetTimer(h, TRACK_TIMER, 100, NULL);
        after_move(h, e, 0);
        return 0;
    case WM_LBUTTONDBLCLK:
        if (!e)
            return 0;
        {
            int p = xy_to_pos(h, e, (int16_t)LOWORD(lp), (int16_t)HIWORD(lp));
            int a = p, b = p;
            while (a > 0 && is_word(e->text[a - 1])) a--;
            while (b < e->len && is_word(e->text[b])) b++;
            e->anchor = a;
            e->caret = b;
            after_move(h, e, 0);
        }
        return 0;
    case WM_MOUSEMOVE:
        if (e && e->tracking)
            track(h, e, (int16_t)LOWORD(lp), (int16_t)HIWORD(lp));
        return 0;
    case WM_TIMER:
        if (e && wp == TRACK_TIMER) {   /* the mouse beyond an edge scrolls on */
            RECT rc;
            POINT p;
            GetCursorPos(&p);
            ScreenToClient(h, &p);
            GetClientRect(h, &rc);
            if (e->tracking && !PtInRect(&rc, p))
                track(h, e, p.x, p.y);
            return 0;
        }
        break;
    case WM_CANCELMODE:
        if (e)
            end_track(h, e);
        break;
    case WM_LBUTTONUP:
        if (e)
            end_track(h, e);
        return 0;
    case WM_VSCROLL: {
        if (!e || !multi(h))
            return 0;
        int vis = visible_lines(h, e), maxtop = e->nlines - vis;
        if (maxtop < 0) maxtop = 0;
        int t = e->top;
        switch (wp) {
        case SB_LINEUP: t--; break;
        case SB_LINEDOWN: t++; break;
        case SB_PAGEUP: t -= vis; break;
        case SB_PAGEDOWN: t += vis; break;
        case SB_THUMBTRACK: case SB_THUMBPOSITION: t = (int16_t)LOWORD(lp); break;
        case SB_TOP: t = 0; break;
        case SB_BOTTOM: t = maxtop; break;
        default: return 0;
        }
        if (t > maxtop) t = maxtop;
        if (t < 0) t = 0;
        if (t != e->top) {
            e->top = t;
            update_scrollbar(h, e);
            redraw(h);
            place_caret(h, e);
            notify(h, EN_VSCROLL);
        }
        return 0;
    }
    case WM_SETTEXT:
        if (!e)
            return 0;
        set_text(h, e, (LPCSTR)(intptr_t)lp);
        redraw(h);
        place_caret(h, e);
        notify(h, EN_CHANGE);
        return TRUE;
    case WM_GETTEXT:
        if (!e || !wp)
            return 0;
        return get_text(e, (char *)(intptr_t)lp, (int)wp);
    case WM_GETTEXTLENGTH:
        return !e ? 0 : e->fmtlines ? get_text(e, NULL, 0) : e->len;
    case EM_GETSEL:
        return e ? MAKELONG(smin(e), smax(e)) : 0;
    case EM_SETSEL: {
        if (!e)
            return 0;
        int a = (int16_t)LOWORD(lp), b = (int16_t)HIWORD(lp);
        if (a < 0) { a = e->len; b = e->len; }
        if (b < 0 || b > e->len) b = e->len;
        if (a > e->len) a = e->len;
        e->anchor = a;
        e->caret = b;
        if (wp) {                       /* not scrolled to it */
            redraw(h);
            place_caret(h, e);
            return 0;
        }
        after_move(h, e, 0);
        return 0;
    }
    case EM_REPLACESEL:
        if (e) {
            LPCSTR s = (LPCSTR)(intptr_t)lp;
            replace_sel(h, e, s ? s : "", s ? lstrlen(s) : 0);
            changed(h, e);
        }
        return 0;
    case EM_LIMITTEXT:
        if (e)
            e->limit = wp ? (int)wp : 65535;
        return 0;
    case EM_SETREADONLY: {
        wwnd *w = user_wnd(h);
        if (wp) w->style |= ES_READONLY; else w->style &= ~(DWORD)ES_READONLY;
        return TRUE;
    }
    case EM_GETMODIFY:
        return e ? e->modified : 0;
    case EM_SETMODIFY:
        if (e) e->modified = wp != 0;
        return 0;
    case EM_GETLINECOUNT:
        return e ? e->nlines : 1;
    case EM_LINEINDEX: {
        if (!e) return -1;
        int l = (int)wp == -1 || wp == 0xFFFF ? line_of(e, e->caret) : (int)wp;
        return l < e->nlines ? e->lines[l] : -1;
    }
    case EM_LINELENGTH: {
        if (!e) return 0;
        int l = (int)wp == -1 || wp == 0xFFFF ? line_of(e, e->caret) : line_of(e, (int)wp);
        return line_end(e, l) - e->lines[l];
    }
    case EM_LINEFROMCHAR:
        if (!e) return 0;
        return line_of(e, ((int)wp == -1 || wp == 0xFFFF) ? e->caret : (int)wp);
    case EM_GETLINE: {
        if (!e || (int)wp >= e->nlines) return 0;
        char *buf = (char *)(intptr_t)lp;
        int max = (uint8_t)buf[0] | ((uint8_t)buf[1] << 8);
        int n = line_end(e, (int)wp) - e->lines[wp];
        if (n > max) n = max;
        memcpy(buf, e->text + e->lines[wp], (size_t)n);
        return n;
    }
    case EM_SETPASSWORDCHAR:
        if (e) {
            e->pwchar = (char)wp;
            InvalidateRect(h, NULL, TRUE);
        }
        return 0;
    case EM_GETPASSWORDCHAR:
        return e ? (unsigned char)e->pwchar : 0;
    case EM_LINESCROLL:                 /* lines in the low word, characters in the high */
        if (!e || !multi(h))
            return FALSE;
        scroll_by(h, e, (int16_t)LOWORD(lp), (int16_t)HIWORD(lp) * e->tabw / 8);
        return TRUE;
    case EM_SCROLL: {                   /* Win32's: as the scroll bar's arrows and pages */
        if (!e || !multi(h) || wp > SB_PAGEDOWN)
            return 0;
        int vis = visible_lines(h, e), max = e->nlines - vis;
        int by = wp == SB_LINEUP ? -1 : wp == SB_LINEDOWN ? 1 : wp == SB_PAGEUP ? -vis : vis;
        if (by > 0 && e->top + by > max)
            by = max > e->top ? max - e->top : 0;
        return MAKELONG(scroll_by(h, e, by, 0), TRUE);
    }
    case EM_SCROLLCARET:
        if (e)
            after_move(h, e, 0);
        return TRUE;
    case EM_GETFIRSTVISIBLELINE:        /* one line: its first character in view */
        return !e ? 0 : multi(h) ? e->top : xy_to_pos(h, e, 0, 0);
    case EM_GETRECT:
        if (lp) {
            RECT r;
            text_rect(h, &r);
            memcpy((void *)(intptr_t)lp, &r, sizeof(r));
        }
        return 0;
    case EM_SETRECT:
    case EM_SETRECTNP:
        if (e && multi(h)) {
            SetRectEmpty(&e->fmt);
            if (lp)
                memcpy(&e->fmt, (const void *)(intptr_t)lp, sizeof(RECT));
            relayout(h, e);
            update_scrollbar(h, e);
            if (msg == EM_SETRECT)
                InvalidateRect(h, NULL, TRUE);
            place_caret(h, e);
        }
        return 0;
    case EM_SETTABSTOPS:
        return e ? set_tabs(h, e, (int16_t)wp, (const void *)(intptr_t)lp) : FALSE;
    case EM_FMTLINES:
        if (e)
            e->fmtlines = wp != 0 && multi(h);
        return wp != 0;
    case EM_SETMARGINS:                 /* 1 the left, 2 the right; FFFF: the font's */
        if (e) {
            int l = LOWORD(lp) == 0xffff ? 0 : LOWORD(lp), r = HIWORD(lp) == 0xffff ? 0 : HIWORD(lp);
            if (wp & 1) e->lm = l > MARGIN ? l - MARGIN : 0;
            if (wp & 2) e->rm = r > MARGIN ? r - MARGIN : 0;
            relayout(h, e);
            InvalidateRect(h, NULL, TRUE);
        }
        return 0;
    case EM_GETMARGINS:
        return e ? MAKELONG(e->lm + MARGIN, e->rm + MARGIN) : 0;
    case EM_GETLIMITTEXT:
        return e ? e->limit : 0;
    case EM_POSFROMCHAR: {
        int x, y;
        if (!e || (int)wp < 0 || (int)wp > e->len)
            return -1;
        pos_to_xy(h, 0, e, (int)wp, &x, &y);
        return MAKELONG(x, y);
    }
    case EM_CHARFROMPOS: {
        int p = e ? xy_to_pos(h, e, (int16_t)LOWORD(lp), (int16_t)HIWORD(lp)) : 0;
        return e ? MAKELONG(p, line_of(e, p)) : -1;
    }
    case EM_CANUNDO:
        return e && e->u_valid;
    case EM_UNDO:
    case WM_UNDO:
        return e ? undo(h, e) : FALSE;
    case EM_EMPTYUNDOBUFFER:
        if (e)
            e->u_valid = 0;
        return 0;
    case WM_CUT:
        if (e) cut(h, e);
        return 0;
    case WM_COPY:
        if (e) copy_sel(h, e);
        return 0;
    case WM_PASTE:
        if (e) paste(h, e);
        return 0;
    case WM_CLEAR:
        if (e && !(estyle(h) & ES_READONLY) && smin(e) != smax(e)) {
            replace_sel(h, e, "", 0);
            changed(h, e);
        }
        return 0;
    case WM_CONTEXTMENU:
        if (e)
            context_menu(h, e, (int16_t)LOWORD(lp), (int16_t)HIWORD(lp));
        return 0;
    case WM_SYSKEYDOWN:
        if (e && wp == VK_BACK) {      /* Alt+Backspace: undo */
            undo(h, e);
            return 0;
        }
        break;
    case WM_HSCROLL: {
        if (!e || !multi(h))
            return 0;
        RECT tr;
        text_rect(h, &tr);
        int page = tr.right - tr.left, m = hscroll_max(h, e), x = e->xscroll;
        switch (wp) {
        case SB_LINEUP: x -= e->cw['x'] * 2; break;
        case SB_LINEDOWN: x += e->cw['x'] * 2; break;
        case SB_PAGEUP: x -= page; break;
        case SB_PAGEDOWN: x += page; break;
        case SB_THUMBTRACK: case SB_THUMBPOSITION: x = (int16_t)LOWORD(lp); break;
        case SB_TOP: x = 0; break;
        case SB_BOTTOM: x = m; break;
        default: return 0;
        }
        if (x > m) x = m;
        if (x < 0) x = 0;
        if (x != e->xscroll) {
            e->xscroll = x;
            update_scrollbar(h, e);
            redraw(h);
            place_caret(h, e);
            notify(h, EN_HSCROLL);
        }
        return 0;
    }
    }
    return DefWindowProc(h, msg, wp, lp);
}
