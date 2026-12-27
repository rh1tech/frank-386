/*
 * shell95.c - Windows 95's shell services for a shell in that style
 * (PROG98.EXE) and for the programs that talk to it: the look (SetLookN),
 * the desktop's window and the taskbar's (SetShellWindow,
 * SetTaskmanWindow), the windows told of the top-level windows
 * (RegisterShellHookWindow), the icons beside the clock (Shell_NotifyIcon),
 * the taskbar's place and other programs' bars at the screen's edges
 * (SHAppBarMessage).
 *
 * The icons are kept here, not in the shell: a program may add its own
 * before the taskbar is there, and the taskbar shows what there is
 * (GetTrayIconN). A window's icons go with it.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include <string.h>
#include "user.h"

#define max(a, b) ((a) > (b) ? (a) : (b))
#define min(a, b) ((a) < (b) ? (a) : (b))

/* ---------------------------------------------------------------- the look */

static HTASK look_task;             /* asked for the look: 3.1's again as it ends */

int WINAPI GetLookN(void) { return U.look95 ? 95 : 31; }

/* the frames of all windows made anew; the minimized ones off the screen,
 * back on it */
static void reframe(wwnd *w)
{
    for (; w; w = w->next) {
        RECT r = w->rc;
        if ((w->style & WS_MINIMIZE) && w->parent == U.desktop)
            user_icon_slot(w, &r);
        if (w->parent && w->parent != U.desktop)
            OffsetRect(&r, -w->parent->client.left, -w->parent->client.top);
        SetWindowPos(w->h, 0, r.left, r.top, r.right - r.left, r.bottom - r.top,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        reframe(w->child);
    }
}

int WINAPI SetLookN(int look)
{
    int was = GetLookN(), now = look >= 95;
    if (now != U.look95) {
        U.look95 = now;
        U.hide_min = now;
        user_look_colors();
        reframe(U.desktop->child);
        user_repaint_all();
        SendMessage(0xFFFF, WM_SYSCOLORCHANGE, 0, 0);
    }
    look_task = now ? GetCurrentTask() : 0;
    return was;
}

void user_work_area(RECT *r)
{
    if (IsRectEmpty(&U.work))
        SetRect(r, 0, 0, win_sys.screen.width, win_sys.screen.height);
    else
        *r = U.work;
}

/* ---------------------------------------------------------------- the shell's windows */

BOOL WINAPI SetShellWindow(HWND h)
{
    if ((h && !IsWindow(h)) || (h && IsWindow(U.shell_wnd) && U.shell_wnd != h))
        return FALSE;
    user_set_shell_wnd(h);
    return TRUE;
}

BOOL WINAPI SetTaskmanWindow(HWND h)
{
    if ((h && !IsWindow(h)) || (h && IsWindow(U.taskman_wnd) && U.taskman_wnd != h))
        return FALSE;
    U.taskman_wnd = h;
    return TRUE;
}

HWND WINAPI GetTaskmanWindow(void) { return IsWindow(U.taskman_wnd) ? U.taskman_wnd : 0; }

/* Ctrl+Esc, the Windows key, "Switch To...": the Start menu, if there is a
 * taskbar; a menu that is open goes away */
int user_shell_taskman(void)
{
    HWND h = GetTaskmanWindow();
    if (!h)
        return 0;
    user_menu_end_but(h);               /* its own it closes itself: the key again */
    PostMessage(h, WM_SYSCOMMAND, SC_TASKLIST, 0);
    return 1;
}

BOOL WINAPI PaintDesktop(HDC dc)
{
    RECT all = { 0, 0, win_sys.screen.width, win_sys.screen.height };
    if (!dc)
        return FALSE;
    HBRUSH pat = user_desktop_pattern();
    if (pat) {
        /* the pattern's set bits in black, the rest in the desktop colour */
        SetTextColor(dc, GetSysColor(COLOR_BACKGROUND));
        SetBkColor(dc, RGB(0, 0, 0));
        FillRect(dc, &all, pat);
    } else {
        FillRect(dc, &all, user_sys_brush(COLOR_BACKGROUND));
    }
    user_draw_wallpaper(dc, &all);
    return TRUE;
}

int user_task_window(const wwnd *w)
{
    return user_is_visible(w) && w->h != U.shell_wnd &&
           ((w->exstyle & WS_EX_APPWINDOW) ||
            (!w->owner && !(w->exstyle & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE))));
}

HICON WINAPI GetWindowIconN(HWND h, BOOL big)
{
    wwnd *w = user_wnd(h);
    return w ? user_window_icon(w, big != 0) : 0;
}

/* ---------------------------------------------------------------- shell hooks */

#define HOOKS 4
static HWND hooks[HOOKS];
static UINT hook_msg;

BOOL WINAPI RegisterShellHookWindow(HWND h)
{
    int at = -1;
    if (!IsWindow(h))
        return FALSE;
    for (int i = 0; i < HOOKS; i++) {
        if (hooks[i] == h)
            return TRUE;
        if (at < 0 && !IsWindow(hooks[i]))
            at = i;
    }
    if (at < 0)
        return FALSE;
    hook_msg = RegisterWindowMessage("SHELLHOOK");
    hooks[at] = h;
    return TRUE;
}

BOOL WINAPI DeregisterShellHookWindow(HWND h)
{
    for (int i = 0; i < HOOKS; i++)
        if (h && hooks[i] == h) {
            hooks[i] = 0;
            return TRUE;
        }
    return FALSE;
}

/* A top-level window (NULL: none) did something: told once, however often
 * it does it before the message is taken */
void user_shell_notify(int code, wwnd *w)
{
    if (w && ((w->style & WS_CHILD) || w == U.desktop || (w->owner && code != HSHELL_WINDOWACTIVATED)))
        return;
    for (int i = 0; i < HOOKS; i++) {
        LPARAM lp = w ? w->h : 0;
        if (hooks[i] && hooks[i] != lp && !user_posted(hooks[i], hook_msg, (WPARAM)code, lp))
            user_post(hooks[i], hook_msg, (WPARAM)code, lp);
    }
}

BOOL WINAPI FlashWindowEx(const FLASHWINFO *f)
{
    return f && FlashWindow(f->hwnd, (f->dwFlags & FLASHW_ALL) != 0);
}

/* ---------------------------------------------------------------- the icons beside the clock */

typedef struct tray_icon {
    struct tray_icon *next;
    NOTIFYICONDATA d;               /* its icon a copy of the program's */
} tray_icon;

static tray_icon *tray;

static void tray_changed(void)
{
    HWND h = GetTaskmanWindow();
    UINT m = RegisterWindowMessage("TrayNotify");
    if (h && !user_posted(h, m, 0, 0))
        user_post(h, m, 0, 0);
}

static void tray_drop(tray_icon **at)
{
    tray_icon *t = *at;
    *at = t->next;
    if (t->d.hIcon)
        DestroyIcon(t->d.hIcon);
    win_free(t);
    tray_changed();
}

BOOL WINAPI Shell_NotifyIcon(DWORD msg, NOTIFYICONDATA *n)
{
    if (!n || !IsWindow(n->hWnd) || msg > NIM_DELETE)
        return FALSE;
    tray_icon **at = &tray;
    while (*at && ((*at)->d.hWnd != n->hWnd || (*at)->d.uID != n->uID))
        at = &(*at)->next;
    if (msg == NIM_DELETE) {
        if (!*at)
            return FALSE;
        tray_drop(at);
        return TRUE;
    }
    if ((msg == NIM_ADD) == (*at != NULL))
        return FALSE;
    tray_icon *t = *at;
    if (!t) {
        t = (tray_icon *)win_alloc(sizeof(*t));
        if (!t)
            return FALSE;
        t->d.cbSize = sizeof(t->d);
        t->d.hWnd = n->hWnd;
        t->d.uID = n->uID;
        *at = t;
    }
    if (n->uFlags & NIF_MESSAGE)
        t->d.uCallbackMessage = n->uCallbackMessage;
    if (n->uFlags & NIF_ICON) {
        HICON was = t->d.hIcon;
        t->d.hIcon = n->hIcon ? CopyIcon(0, n->hIcon) : 0;
        if (was)
            DestroyIcon(was);
    }
    if (n->uFlags & NIF_TIP)
        lstrcpyn(t->d.szTip, n->szTip, sizeof(t->d.szTip));
    t->d.uFlags |= n->uFlags & (NIF_MESSAGE | NIF_ICON | NIF_TIP);
    tray_changed();
    return TRUE;
}

BOOL WINAPI GetTrayIconN(int n, NOTIFYICONDATA *nid)
{
    tray_icon *t = tray;
    while (t && n-- > 0)
        t = t->next;
    if (!t || n >= 0 || !nid)
        return FALSE;
    *nid = t->d;
    return TRUE;
}

/* ---------------------------------------------------------------- the taskbar and other bars at the edges */

/* The taskbar is the outermost one: it says what room it leaves
 * (SPI_SETWORKAREA). Within that the bars of programs (ABM_NEW) have their
 * places, at one edge the older one outside; those at the left and the
 * right are between those at the top and the bottom. What all of them
 * leave is the work area. */
typedef struct app_bar {
    struct app_bar *next;               /* the older one first */
    HWND h;
    UINT msg;
    int  edge;                          /* -1: no place yet */
    int  auto_hide;                     /* the edge + 1 it hides at */
    RECT rc;
} app_bar;
static app_bar *bars;
static const app_bar nobody;           /* a program that only asks */
static RECT bar_room;                   /* without the taskbar; empty: the whole screen */

static void whole_screen(RECT *r) { SetRect(r, 0, 0, win_sys.screen.width, win_sys.screen.height); }

/* the room less that of the bars: all of them, or those that go before one */
static void less_bars(RECT *r, const app_bar *me, int edge)
{
    int older = 1;
    if (IsRectEmpty(&bar_room))
        whole_screen(r);
    else
        *r = bar_room;
    for (const app_bar *b = bars; b; b = b->next) {
        if (b == me)
            older = 0;
        if (b == me || b->edge < 0 ||
            (me && !(b->edge == edge ? older : (edge == ABE_LEFT || edge == ABE_RIGHT) &&
                                               (b->edge == ABE_TOP || b->edge == ABE_BOTTOM))))
            continue;
        switch (b->edge) {
        case ABE_LEFT:   r->left = max(r->left, b->rc.right); break;
        case ABE_TOP:    r->top = max(r->top, b->rc.bottom); break;
        case ABE_RIGHT:  r->right = min(r->right, b->rc.left); break;
        case ABE_BOTTOM: r->bottom = min(r->bottom, b->rc.top); break;
        }
    }
}

static void tell_bars(const app_bar *but, UINT code, LPARAM lp)
{
    for (const app_bar *b = bars; b; b = b->next)
        if (b != but && b->msg)
            PostMessage(b->h, b->msg, code, lp);
}

/* a bar has another place: the others look for theirs, the windows follow */
static void bars_changed(const app_bar *by)
{
    RECT was = U.work, all;
    whole_screen(&all);
    less_bars(&U.work, NULL, 0);
    if (EqualRect(&U.work, &all) || IsRectEmpty(&U.work))
        SetRectEmpty(&U.work);
    tell_bars(by, ABN_POSCHANGED, 0);
    if (EqualRect(&was, &U.work))
        return;
    user_work_area_changed();
    if (IsWindow(U.shell_wnd))
        PostMessage(U.shell_wnd, WM_SETTINGCHANGE, SPI_SETWORKAREA, 0);
}

/* SPI_SETWORKAREA: NULL the whole screen */
void user_set_work_area(const RECT *r)
{
    RECT all;
    whole_screen(&all);
    if (!r || !IntersectRect(&bar_room, r, &all))
        SetRectEmpty(&bar_room);
    bars_changed(NULL);
}

static app_bar *bar_of(HWND h)
{
    app_bar *b = bars;
    while (b && b->h != h)
        b = b->next;
    return b;
}

static void bar_drop(HWND h)
{
    for (app_bar **at = &bars; *at; at = &(*at)->next)
        if ((*at)->h == h) {
            app_bar *b = *at;
            const int had = b->edge >= 0;
            *at = b->next;
            win_free(b);
            if (had)
                bars_changed(NULL);
            return;
        }
}

static UINT taskbar_edge(const wwnd *w)
{
    const int sw = win_sys.screen.width, sh = win_sys.screen.height;
    if (w->rc.right - w->rc.left >= sw)
        return w->rc.top + w->rc.bottom > sh ? ABE_BOTTOM : ABE_TOP;
    return w->rc.left + w->rc.right > sw ? ABE_RIGHT : ABE_LEFT;
}

/* as Windows', which has the taskbar's program do it: nothing without one */
DWORD WINAPI SHAppBarMessage(DWORD msg, APPBARDATA *d)
{
    HWND h = GetTaskmanWindow();
    wwnd *w = user_wnd(h);
    if (!d || !w)
        return 0;
    app_bar *b = bar_of(d->hWnd);
    RECT room;
    switch (msg) {
    case ABM_NEW: {
        app_bar **at = &bars;
        if (b || !IsWindow(d->hWnd))
            return FALSE;
        b = (app_bar *)win_alloc(sizeof(*b));
        if (!b)
            return FALSE;
        b->h = d->hWnd;
        b->msg = d->uCallbackMessage;
        b->edge = -1;
        while (*at)
            at = &(*at)->next;
        *at = b;
        return TRUE;
    }
    case ABM_REMOVE:
        bar_drop(d->hWnd);
        return TRUE;
    case ABM_QUERYPOS:
    case ABM_SETPOS:
        if (d->uEdge > ABE_BOTTOM || (!b && msg == ABM_SETPOS))
            return FALSE;
        less_bars(&room, b ? b : &nobody, (int)d->uEdge);
        d->rc.left = max(d->rc.left, room.left);
        d->rc.top = max(d->rc.top, room.top);
        d->rc.right = min(d->rc.right, room.right);
        d->rc.bottom = min(d->rc.bottom, room.bottom);
        if (msg == ABM_SETPOS && (b->edge != (int)d->uEdge || !EqualRect(&b->rc, &d->rc))) {
            b->edge = (int)d->uEdge;
            b->rc = d->rc;
            bars_changed(b);
        }
        return TRUE;
    case ABM_GETSTATE:
        return ((w->exstyle & WS_EX_TOPMOST) ? ABS_ALWAYSONTOP : 0) |
               (IsRectEmpty(&bar_room) ? ABS_AUTOHIDE : 0);
    case ABM_GETTASKBARPOS:
        d->hWnd = h;
        d->rc = w->rc;
        d->uEdge = taskbar_edge(w);
        return TRUE;
    case ABM_ACTIVATE:
    case ABM_WINDOWPOSCHANGED:
        return b != NULL;
    case ABM_GETAUTOHIDEBAR:
        if (IsRectEmpty(&bar_room) && taskbar_edge(w) == d->uEdge)
            return h;
        for (b = bars; b; b = b->next)
            if (b->auto_hide == (int)d->uEdge + 1)
                return b->h;
        return 0;
    case ABM_SETAUTOHIDEBAR: {
        APPBARDATA q = *d;
        const HWND there = (HWND)SHAppBarMessage(ABM_GETAUTOHIDEBAR, &q);
        if (!b || d->uEdge > ABE_BOTTOM || (d->lParam && there && there != d->hWnd))
            return FALSE;
        b->auto_hide = d->lParam ? (int)d->uEdge + 1 : 0;
        return TRUE;
    }
    case ABM_NOTIFYN:
        if (d->hWnd != h)
            return FALSE;
        tell_bars(NULL, d->uEdge, d->lParam);
        return TRUE;
    default:
        return 0;
    }
}

/* ---------------------------------------------------------------- windows and tasks that end */

void user_shell_window_gone(HWND h)
{
    DeregisterShellHookWindow(h);
    for (tray_icon **at = &tray; *at;)
        if ((*at)->d.hWnd == h)
            tray_drop(at);
        else
            at = &(*at)->next;
    bar_drop(h);
    if (U.shell_wnd == h)
        U.shell_wnd = 0;
    if (U.taskman_wnd == h) {           /* its room is free again, the other bars' too */
        U.taskman_wnd = 0;
        while (bars)
            bar_drop(bars->h);
        SetRectEmpty(&bar_room);
        SetRectEmpty(&U.work);
    }
}

void user_shell_task_ended(HTASK task)
{
    if (look_task && look_task == task)
        SetLookN(31);
}
