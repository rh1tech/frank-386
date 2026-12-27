/*
 * shell95.c - Windows 95's shell services for a shell in that style
 * (PROG98.EXE) and for the programs that talk to it: the look (SetLookN),
 * the desktop's window and the taskbar's (SetShellWindow,
 * SetTaskmanWindow), the windows told of the top-level windows
 * (RegisterShellHookWindow), the icons beside the clock (Shell_NotifyIcon)
 * and where the taskbar is (SHAppBarMessage).
 *
 * The icons are kept here, not in the shell: a program may add its own
 * before the taskbar is there, and the taskbar shows what there is
 * (GetTrayIconN). A window's icons go with it.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include <string.h>
#include "user.h"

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

/* Ctrl+Esc, "Switch To...": the Start menu, if there is a taskbar */
int user_shell_taskman(void)
{
    HWND h = GetTaskmanWindow();
    if (!h)
        return 0;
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

/* ---------------------------------------------------------------- the taskbar's place */

/* where the taskbar is, how it behaves; no other bars at the edges */
DWORD WINAPI SHAppBarMessage(DWORD msg, APPBARDATA *d)
{
    HWND h = GetTaskmanWindow();
    wwnd *w = user_wnd(h);
    if (!d || !w)
        return 0;
    switch (msg) {
    case ABM_GETSTATE:
        return ((w->exstyle & WS_EX_TOPMOST) ? ABS_ALWAYSONTOP : 0) |
               (IsRectEmpty(&U.work) ? ABS_AUTOHIDE : 0);
    case ABM_GETTASKBARPOS: {
        int sw = win_sys.screen.width, sh = win_sys.screen.height;
        d->hWnd = h;
        d->rc = w->rc;
        if (w->rc.right - w->rc.left >= sw)
            d->uEdge = w->rc.top + w->rc.bottom > sh ? ABE_BOTTOM : ABE_TOP;
        else
            d->uEdge = w->rc.left + w->rc.right > sw ? ABE_RIGHT : ABE_LEFT;
        return TRUE;
    }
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
    if (U.shell_wnd == h)
        U.shell_wnd = 0;
    if (U.taskman_wnd == h) {
        U.taskman_wnd = 0;
        SetRectEmpty(&U.work);          /* the taskbar's room is free again */
    }
}

void user_shell_task_ended(HTASK task)
{
    if (look_task && look_task == task)
        SetLookN(31);
}
